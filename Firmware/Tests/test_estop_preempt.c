/**
 * @file    test_estop_preempt.c
 * @brief   E-STOP landing in the middle of everything else.
 *
 * On target the E-STOP interrupt has the highest priority, so it can run
 * between any two instructions of the ring refill or of a main-loop call,
 * and the interrupted code then carries on. This reproduces that on the host:
 * the engine is built with -finstrument-functions, and for every function
 * entry and exit an operation passes through, one run fires the stop there.
 * Whatever the point, the stop must be what is left standing.
 */
#include <stdio.h>
#include <string.h>

#include "stepgen.h"
#include "stepgen_port.h"

void sim_port_run_ticks(uint32_t ticks);

#define NI __attribute__((no_instrument_function))

static long s_count, s_fire_at = -1;
static int  s_inside;
static int  s_pin_down;       /* what the safety layer's interlock would see */

NI void __cyg_profile_func_enter(void *fn, void *site);
NI void __cyg_profile_func_exit(void *fn, void *site);

NI static void point(void)
{
    if (s_fire_at < 0 || s_inside) { return; }
    if (s_count++ == s_fire_at) {
        s_inside = 1;
        s_pin_down = 1;
        stepgen_emergency_stop();
        s_inside = 0;
    }
}
NI void __cyg_profile_func_enter(void *fn, void *site) { (void)fn; (void)site; point(); }
NI void __cyg_profile_func_exit(void *fn, void *site)  { (void)fn; (void)site; point(); }

static motion_segment_t s_seg;

static bool released(void) { return !s_pin_down; }

static void submit(uint32_t ticks)
{
    s_seg.duration_ticks = ticks;
    if (stepgen_submit_segment(&s_seg)) { s_seg.seq++; }
}

static void fresh(void)
{
    (void)stepgen_init();
    stepgen_set_estop_gate(released);
    s_pin_down = 0;
    memset(&s_seg, 0, sizeof(s_seg));
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        s_seg.rate[a] = stepgen_rate_from_hz(200000.0 + 1000.0 * a);
    }
}

static void ready(void)   { fresh(); (void)stepgen_enable_drives(); }
static void running(void)
{
    ready();
    (void)stepgen_start();
    /* Short segments, so a refill takes several of them from the queue. */
    for (int i = 0; i < 6; i++) { submit(100u); }
}
static void faulted(void) { running(); stepgen_on_overrun(); }
/* Stopped, button released again: the state an operator clears from. */
static void stopped(void) { running(); stepgen_emergency_stop(); }

static void op_enable(void)    { (void)stepgen_enable_drives(); }
static void op_disable(void)   { (void)stepgen_disable_drives(); }
static void op_start(void)     { (void)stepgen_start(); }
static void op_refill(void)    { sim_port_run_ticks(STEPGEN_RING_TICKS / 2u); }
static void op_submit(void)    { submit(100u); }
static void op_stop(void)      { stepgen_stop(); }
static void op_underrun(void)  { stepgen_on_overrun(); }
static void op_clear(void)     { (void)stepgen_clear_fault(); }
static void op_clear_es(void)  { (void)stepgen_clear_emergency_stop(); }

/* NULL if the stop held, else what was wrong. */
static const char *verdict(int want_no_fault)
{
    stepgen_status_t st;
    stepgen_get_status(&st);
    if (st.state != STEPGEN_STATE_EMERGENCY_STOP) { return "state is not E-STOP"; }
    if (st.drives_enabled)                        { return "drives enabled"; }
    if (want_no_fault && st.faults != 0u)         { return "fault bit set"; }
    if (want_no_fault && st.underruns != 0u)      { return "underrun counted"; }
    if (st.queue_free != MOTION_SEGMENT_QUEUE_DEPTH) { return "segment left queued"; }

    const uint32_t before = stepgen_port_ndtr();
    sim_port_run_ticks(7u);
    if (stepgen_port_ndtr() != before)            { return "ring still playing"; }

    /* Nothing may survive into the next run: release, clear, start, feed
     * nothing. */
    s_pin_down = 0;
    if (!stepgen_clear_emergency_stop() || !stepgen_enable_drives()
        || !stepgen_start()) {
        return "cannot recover";
    }
    sim_port_run_ticks(4u * STEPGEN_RING_TICKS);
    const uint32_t *ring = stepgen_debug_buffer_base();
    for (uint32_t i = 0; i < STEPGEN_RING_TICKS; i++) {
        if ((ring[i] & 0xFFFFu) != 0u) { return "stale motion after clear"; }
    }
    return NULL;
}

int main(void)
{
    static const struct {
        const char *name;
        void (*setup)(void);
        void (*op)(void);
        int want_no_fault;
    } cases[] = {
        { "enable drives",     fresh,   op_enable,   1 },
        { "disable drives",    ready,   op_disable,  1 },
        { "start",             ready,   op_start,    1 },
        { "ring refill",       running, op_refill,   1 },
        { "submit segment",    running, op_submit,   1 },
        { "stop",              running, op_stop,     1 },
        { "underrun handling", running, op_underrun, 0 },
        { "clear fault",       faulted, op_clear,    0 },
        { "clear E-STOP",      stopped, op_clear_es, 0 },
    };
    int failed = 0;
    long total = 0;

    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        /* How many points the operation passes through. */
        cases[c].setup();
        s_count = 0;
        s_fire_at = 1000000000L;
        cases[c].op();
        const long points = s_count;
        s_fire_at = -1;

        long bad = 0, first = -1;
        const char *why = NULL;
        for (long n = 0; n < points; n++) {
            cases[c].setup();
            s_count = 0;
            s_fire_at = n;
            cases[c].op();
            s_fire_at = -1;
            const char *v = verdict(cases[c].want_no_fault);
            if (v != NULL) {
                bad++;
                if (first < 0) { first = n; why = v; }
            }
        }
        total += points;
        if (bad != 0) {
            failed = 1;
            printf("FAIL %-18s %ld of %ld points (first %ld: %s)\n",
                   cases[c].name, bad, points, first, why);
        }
    }
    printf("E-STOP preemption: %ld points, %s\n", total, failed ? "FAILED" : "all held");
    return failed;
}
