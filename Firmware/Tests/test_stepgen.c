/**
 * @file    test_stepgen.c
 * @brief   Host verification of the STEP/DIR generator.
 *
 * These tests measure the reconstructed pin waveform in nanoseconds, not
 * engine internals, so what they assert is the same thing an oscilloscope
 * is asked to confirm on real hardware (Docs/HARDWARE-VALIDATION.md).
 */
#include "stepgen.h"
#include "stepgen_core.h"
#include "stepgen_port.h"
#include "sim_trace.h"
#include "test_util.h"

#include <string.h>

int g_fail = 0, g_checks = 0, g_case_failed = 0;
const char *g_case = "";

#define TICK_NS   (1000000000.0 / (double)STEPGEN_TICK_HZ)

/* Every rate and duration below is expressed relative to the configured
 * ceiling / tick (cnc_motion_config.h) so the suite is meaningful for any
 * ceiling, not just the one it was first written against. CEIL is the
 * per-axis STEP ceiling in Hz; TICKS_PER_MS converts wall time to ticks.
 * `make test-2mhz` rebuilds the whole suite at the original 2 MHz ceiling. */
#define CEIL            ((double)MOTION_STEP_RATE_MAX_HZ)
#define CEIL_HZ         ((uint32_t)MOTION_STEP_RATE_MAX_HZ)
#define TICKS_PER_MS    ((uint32_t)(STEPGEN_TICK_HZ / 1000u))

/* ------------------------------------------------------------------ */
/* Trace helpers                                                       */
/* ------------------------------------------------------------------ */

static uint32_t count_rising(const sim_trace_t *t, uint32_t axis)
{
    const uint8_t m = (uint8_t)(1u << axis);
    uint32_t n = 0;
    uint8_t prev = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        const uint8_t cur = (uint8_t)(t->step[i] & m);
        if (cur && !prev) { n++; }
        prev = cur;
    }
    return n;
}

static uint32_t max_high_run(const sim_trace_t *t, uint32_t axis)
{
    const uint8_t m = (uint8_t)(1u << axis);
    uint32_t best = 0, run = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->step[i] & m) { run++; if (run > best) best = run; }
        else                { run = 0; }
    }
    return best;
}

static uint32_t min_low_run_between_pulses(const sim_trace_t *t, uint32_t axis)
{
    const uint8_t m = (uint8_t)(1u << axis);
    uint32_t best = 0xFFFFFFFFu, run = 0;
    int seen = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->step[i] & m) {
            if (seen && run < best) { best = run; }
            seen = 1;
            run = 0;
        } else if (seen) {
            run++;
        }
    }
    return best;
}

static int last_step_before(const sim_trace_t *t, uint32_t axis, uint32_t idx,
                            uint32_t *at)
{
    const uint8_t m = (uint8_t)(1u << axis);
    for (uint32_t i = idx; i-- > 0; ) {
        if (t->step[i] & m) { *at = i; return 1; }
    }
    return 0;
}

static int first_step_after(const sim_trace_t *t, uint32_t axis, uint32_t idx,
                            uint32_t *at)
{
    const uint8_t m = (uint8_t)(1u << axis);
    for (uint32_t i = idx; i < t->n; i++) {
        if (t->step[i] & m) { *at = i; return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------------ */

static void submit(uint32_t ticks, const double hz[MOTION_AXIS_COUNT], uint32_t seq)
{
    motion_segment_t s;
    memset(&s, 0, sizeof(s));
    s.duration_ticks = ticks;
    s.seq            = seq;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        s.rate[a] = stepgen_rate_from_hz(hz[a]);
    }
    CHECK(stepgen_submit_segment(&s));
}

/* Submit without asserting: used where the queue is expected to back up. */
static bool try_submit(uint32_t ticks, const double hz[MOTION_AXIS_COUNT],
                       uint32_t seq)
{
    motion_segment_t s;
    memset(&s, 0, sizeof(s));
    s.duration_ticks = ticks;
    s.seq            = seq;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        s.rate[a] = stepgen_rate_from_hz(hz[a]);
    }
    return stepgen_submit_segment(&s);
}

static void begin(void)
{
    CHECK(stepgen_init());
    CHECK(stepgen_enable_drives());
    sim_trace_reset(&g_sim_trace);
}

/* The first commanded move always arms a DIR write for logical half 0 and
 * reserves its leading guard ticks (ADR-006), so the first guard ticks of
 * any run carry no steps. The guard is per axis (ADR-018). */
static uint32_t guard_of(uint32_t axis)
{
    stepgen_axis_timing_t t;
    CHECK(stepgen_get_axis_timing(axis, &t));
    return t.guard_ticks;
}

/* Re-initialise with a per-axis maximum rate profile (ADR-018), enable the
 * drives and clear the trace. */
static void begin_profile(const uint32_t hz[MOTION_AXIS_COUNT])
{
    CHECK(stepgen_init());
    CHECK(stepgen_configure_axis_rates(hz));
    CHECK(stepgen_enable_drives());
    sim_trace_reset(&g_sim_trace);
}

/* Every axis at its own configured maximum. */
static void axis_max_hz(double out[MOTION_AXIS_COUNT])
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        out[a] = (double)stepgen_axis_max_rate_hz(a);
    }
}

/* ------------------------------------------------------------------ */
/* 1. Waveform shape at the configured maximum rate                   */
/* ------------------------------------------------------------------ */
static void test_max_rate_waveform(void)
{
    TCASE("ceiling rate on X: one-tick pulse, one-tick gap, exact count");
    begin();

    const uint32_t D = 50u * TICKS_PER_MS;    /* 50 ms */
    double hz[MOTION_AXIS_COUNT] = {0};
    hz[MOTION_AXIS_X] = CEIL;
    submit(D, hz, 1);
    CHECK(stepgen_start());
    sim_port_run_ticks(D);

    /* rate == tick/2 exactly => inc == 2^31 => a carry every second tick */
    CHECK_EQI(count_rising(&g_sim_trace, MOTION_AXIS_X),
              (D - guard_of(MOTION_AXIS_X)) / 2u);
    CHECK_EQI(max_high_run(&g_sim_trace, MOTION_AXIS_X), 1u);
    CHECK_EQI(min_low_run_between_pulses(&g_sim_trace, MOTION_AXIS_X), 1u);
    CHECK_GE((long long)(1.0 * TICK_NS), (long long)MOTION_STEP_WIDTH_MIN_NS);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 2. Five axes simultaneously at the ceiling, zero cross-axis skew   */
/* ------------------------------------------------------------------ */
static void test_five_axes_max_rate(void)
{
    TCASE("5 axes @ ceiling, single GPIOA word, zero skew");
    begin();

    const uint32_t D = 100u * TICKS_PER_MS;   /* 100 ms */
    double hz[MOTION_AXIS_COUNT];
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) { hz[a] = CEIL; }
    submit(D, hz, 7);
    CHECK(stepgen_start());
    sim_port_run_ticks(D);

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        CHECK_EQI(count_rising(&g_sim_trace, a), (D - guard_of(a)) / 2u);
        CHECK_EQI(max_high_run(&g_sim_trace, a), 1u);
    }
    /* ADR-005: all five pins share one BSRR word, so every tick is either
     * all five high or all five low - never a partial set. */
    uint32_t misaligned = 0;
    for (uint32_t i = 0; i < g_sim_trace.n; i++) {
        const uint8_t s = g_sim_trace.step[i];
        if (s != 0u && s != 0x1Fu) { misaligned++; }
    }
    CHECK_EQI(misaligned, 0u);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 3. Long-run rate accuracy                                           */
/* ------------------------------------------------------------------ */
static void test_rate_accuracy(void)
{
    TCASE("DDA long-run accuracy across mixed axis rates");
    begin();

    const uint32_t D = 1000u * TICKS_PER_MS;  /* 1 s */
    double hz[MOTION_AXIS_COUNT] = { 1000.0, 123456.0, CEIL - 1.0, CEIL, 17.0 };
    submit(D, hz, 11);
    CHECK(stepgen_start());
    sim_port_run_ticks(D);

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const int64_t inc   = stepgen_rate_from_hz(hz[a]);
        const int64_t ticks = (int64_t)D - (int64_t)guard_of(a);
        /* What the first move's DIR guard held back is repaid with the room
         * the axis has below the ceiling: none at all at the ceiling. */
        const int64_t held  = inc * (int64_t)guard_of(a);
        const int64_t room  = (stepgen_rate_from_hz(CEIL) - inc) * ticks;
        const int64_t repaid = (room < held) ? room : held;
        const int64_t exact = (inc * ticks + repaid) >> 32; /* phase0 == 0 */
        CHECK_EQI(count_rising(&g_sim_trace, a), exact);
    }
    stepgen_status_t st;
    stepgen_get_status(&st);
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const int64_t emitted = (int64_t)count_rising(&g_sim_trace, a);
        /* pos_output lags by at most the half not yet committed. */
        CHECK(st.pos_output[a] <= emitted);
        CHECK_GE(st.pos_output[a], emitted - (int64_t)STEPGEN_HALF_TICKS);
        CHECK_EQI(st.pos_planned[a], emitted);
    }
    TDONE();
}

/* ------------------------------------------------------------------ */
/* DIR margins on the HARDWARE timeline (ADR-018)                       */
/* ------------------------------------------------------------------ */

/* The simulation stamps a DIR write at trace index i, the first tick of the
 * new half: as if the interrupt took exactly one tick. On the hardware the
 * write lands at (i - 1) ticks + L, with 0 <= L <= STEPGEN_DIR_LATENCY_NS
 * (the interrupt is asserted one tick before the half starts, ADR-006).
 * The worst case for each margin is therefore
 *
 *   setup  (L = budget) = (first STEP rise - (i - 1)) * T - budget
 *   hold   (L = 0)      = ((i - 1) - FALLING edge of the last pulse) * T
 *
 * Hold is measured from the falling edge, the strictest reading. These are
 * the numbers the on-target HV-14 measures, so the host run and the bench
 * agree on what is being checked. */
typedef struct {
    bool   have_hold, have_setup;
    double hold_ns, setup_ns;
} dir_margin_t;

static dir_margin_t dir_margins(const sim_trace_t *t, uint32_t axis, uint32_t i)
{
    const double T = 1.0e9 / (double)stepgen_tick_hz();
    const uint8_t m = (uint8_t)(1u << axis);
    dir_margin_t r = { false, false, 0.0, 0.0 };

    uint32_t e;
    if (last_step_before(t, axis, i, &e)) {
        while (e + 1u < t->n && (t->step[e + 1u] & m)) { e++; }  /* straddles i */
        r.hold_ns   = ((double)(i - 1u) - (double)(e + 1u)) * T;
        r.have_hold = true;
    }
    uint32_t fa;
    if (first_step_after(t, axis, i, &fa)) {
        r.setup_ns   = ((double)fa - (double)(i - 1u)) * T
                     - (double)STEPGEN_DIR_LATENCY_NS;
        r.have_setup = true;
    }
    return r;
}

typedef struct {
    uint32_t reversals;
    uint32_t violations;
    double   min_setup_ns, min_hold_ns;
} margin_report_t;

/* Check every DIR change of @p axis in the current trace against the
 * requested times of that axis AND the FIXED minimums. */
static margin_report_t check_reversals(uint32_t axis)
{
    margin_report_t rep = { 0, 0, 1.0e18, 1.0e18 };
    stepgen_axis_timing_t tm;
    CHECK(stepgen_get_axis_timing(axis, &tm));
    const uint8_t m = (uint8_t)(1u << axis);

    for (uint32_t i = 1; i < g_sim_trace.n; i++) {
        if ((g_sim_trace.dir[i] & m) == (g_sim_trace.dir[i - 1] & m)) { continue; }
        rep.reversals++;
        const dir_margin_t r = dir_margins(&g_sim_trace, axis, i);
        if (r.have_hold) {
            if (r.hold_ns < rep.min_hold_ns) { rep.min_hold_ns = r.hold_ns; }
            if (r.hold_ns + 0.5 < (double)tm.hold_req_ns ||
                r.hold_ns + 0.5 < (double)MOTION_DIR_HOLD_MIN_NS) {
                rep.violations++;
            }
        }
        if (r.have_setup) {
            if (r.setup_ns < rep.min_setup_ns) { rep.min_setup_ns = r.setup_ns; }
            if (r.setup_ns + 0.5 < (double)tm.setup_req_ns ||
                r.setup_ns + 0.5 < (double)MOTION_DIR_SETUP_MIN_NS) {
                rep.violations++;
            }
        }
        /* No STEP may be high on the tick the DIR line changes. */
        if (g_sim_trace.step[i] & m) { rep.violations++; }
    }
    return rep;
}

/* ------------------------------------------------------------------ */
/* 4. DIR setup / hold around a reversal (ADR-006, ADR-018)            */
/* ------------------------------------------------------------------ */
static void test_dir_setup_hold(void)
{
    TCASE("DIR setup/hold met around a ceiling-rate reversal");
    begin();

    double fwd[MOTION_AXIS_COUNT] = {0}, rev[MOTION_AXIS_COUNT] = {0};
    fwd[MOTION_AXIS_Y] =  CEIL;
    rev[MOTION_AXIS_Y] = -CEIL;
    submit(2000u, fwd, 1);
    submit(2000u, rev, 2);
    CHECK(stepgen_start());
    sim_port_run_ticks(6000u);

    /* The initial DIR assertion happens before the first tick is played,
     * so the only change inside the trace is the reversal itself. */
    const margin_report_t r = check_reversals(MOTION_AXIS_Y);
    CHECK_EQI(r.reversals, 1u);
    CHECK_EQI(r.violations, 0u);
    printf("\n      worst-case setup=%.0f ns hold=%.0f ns%*s",
           r.min_setup_ns, r.min_hold_ns, 18, "");
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 5. Every reversal in a long alternating run honours the guard       */
/* ------------------------------------------------------------------ */
static void test_dir_guard_exhaustive(void)
{
    TCASE("every reversal in a 200-segment run honours the guard");
    begin();

    double fwd[MOTION_AXIS_COUNT] = {0}, rev[MOTION_AXIS_COUNT] = {0};
    fwd[MOTION_AXIS_Z] =  0.75 * CEIL;
    rev[MOTION_AXIS_Z] = -0.85 * CEIL;
    CHECK(stepgen_start());

    for (uint32_t k = 0; k < 200u; k++) {
        /* Reversal cadence deliberately slower than one buffer period
         * (ADR-006's stated operating regime); a faster cadence is
         * handled by stalling, exercised separately below. */
        submit(2048u, (k & 1u) ? rev : fwd, k);
        sim_port_run_ticks(2048u);
    }

    const margin_report_t r = check_reversals(MOTION_AXIS_Z);
    CHECK_EQI(r.violations, 0u);
    CHECK_GE(r.reversals, 190);
    printf("\n      %u reversals checked, worst setup %.0f ns, hold %.0f ns%*s",
           r.reversals, r.min_setup_ns, r.min_hold_ns, 4, "");
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 5b. Reversals faster than one buffer period must not be lost         */
/* ------------------------------------------------------------------ */
static void test_fast_reversal_stall(void)
{
    TCASE("reversals faster than a buffer period stall, never drop");
    begin();

    /* The armed DIR slot is depth one (ADR-006). A reversal arriving
     * before the previous one has been written to GPIOD must make the new
     * segment wait, not overwrite the pending change - overwriting would
     * silently run the axis the wrong way. */
    double fwd[MOTION_AXIS_COUNT] = {0}, rev[MOTION_AXIS_COUNT] = {0};
    fwd[MOTION_AXIS_X] =  0.5 * CEIL;
    rev[MOTION_AXIS_X] = -0.5 * CEIL;
    CHECK(stepgen_start());

    const uint32_t SEG = 64u;           /* far below one ring period */
    uint32_t rejected = 0;
    for (uint32_t k = 0; k < 400u; k++) {
        /* The queue is expected to back up: stalling for a pending
         * reversal is exactly the backpressure ADR-008 requires the
         * protocol layer to respect. A rejected push is correct
         * behaviour here, not a failure. */
        if (!try_submit(SEG, (k & 1u) ? rev : fwd, k)) { rejected++; }
        sim_port_run_ticks(SEG);
    }

    /* Every STEP edge must occur while DIR holds the level that edge was
     * commanded with. The check that matters is not how many reversals
     * got through, but that no edge was ever emitted under a stale DIR. */
    const margin_report_t r = check_reversals(MOTION_AXIS_X);
    uint32_t edges = count_rising(&g_sim_trace, MOTION_AXIS_X);
    CHECK_EQI(r.violations, 0u);
    CHECK_GE(edges, 1);

    /* The engine must still be running normally: stalling is flow control,
     * not a fault. */
    stepgen_status_t st;
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_RUNNING);
    CHECK_EQI(st.faults & STEPGEN_FAULTS_INTEGRITY, 0u);
    printf("\n      %u edges, %u guard violations, %u back-pressured%*s",
           edges, r.violations, rejected, 6, "");
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 6. Starvation: reported, holds position, drives stay enabled        */
/* ------------------------------------------------------------------ */
static void test_starvation(void)
{
    TCASE("starvation holds position with drives still enabled");
    begin();

    double hz[MOTION_AXIS_COUNT] = {0};
    hz[MOTION_AXIS_A] = 0.25 * CEIL;
    submit(1000u, hz, 1);
    CHECK(stepgen_start());
    sim_port_run_ticks(STEPGEN_RING_TICKS * 4u);

    stepgen_status_t st;
    stepgen_get_status(&st);
    CHECK((st.faults & STEPGEN_FAULT_SEGMENT_STARVED) != 0u);
    CHECK_GE(st.starved_ticks, 1);

    const uint32_t n   = count_rising(&g_sim_trace, MOTION_AXIS_A);
    const int64_t  inc = stepgen_rate_from_hz(hz[MOTION_AXIS_A]);
    CHECK_EQI(n, (inc * 1000) >> 32);     /* the guard's share repaid */

    /* ADR-010, owner-confirmed: a paused command stream must NOT
     * de-energise the drives, or an axis can drift or drop under load. */
    CHECK(st.drives_enabled);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 7. A missed refill deadline is a hard integrity fault               */
/* ------------------------------------------------------------------ */
static void test_underrun_is_fatal(void)
{
    TCASE("missed refill deadline faults and drops the drives");
    begin();

    double hz[MOTION_AXIS_COUNT] = {0};
    hz[MOTION_AXIS_B] = CEIL;
    for (uint32_t k = 0; k < 8u; k++) { submit(STEPGEN_RING_TICKS, hz, k); }
    CHECK(stepgen_start());

    sim_port_run_ticks(STEPGEN_HALF_TICKS);
    sim_port_run_ticks_no_refill(STEPGEN_RING_TICKS);
    sim_port_run_ticks(1u);

    stepgen_status_t st;
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_FAULT);
    CHECK((st.faults & STEPGEN_FAULT_BUFFER_UNDERRUN) != 0u);
    CHECK_EQI(st.underruns, 1u);
    /* Integrity fault: the engine cannot trust its own step generation,
     * so unlike starvation this one must disable the drives. */
    CHECK(!st.drives_enabled);
    CHECK(g_sim_trace.estop_tick != 0xFFFFFFFFu);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 8. Emergency stop and the ADR-010 recovery rules                    */
/* ------------------------------------------------------------------ */
static void test_estop_and_recovery(void)
{
    TCASE("E-STOP latches and cannot be cleared by a fault clear");
    begin();

    double hz[MOTION_AXIS_COUNT] = {0};
    hz[MOTION_AXIS_X] = CEIL;
    for (uint32_t k = 0; k < 8u; k++) { submit(STEPGEN_RING_TICKS, hz, k); }
    CHECK(stepgen_start());
    sim_port_run_ticks(1000u);
    const uint32_t before = g_sim_trace.n;

    stepgen_emergency_stop();
    sim_port_run_ticks(10000u);

    CHECK_EQI(g_sim_trace.n, before);          /* not one further tick */
    CHECK_EQI(g_sim_trace.estop_tick, before);

    stepgen_status_t st;
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_EMERGENCY_STOP);
    CHECK(!st.drives_enabled);

    /* ADR-010: recovery is never automatic, and a generic fault clear must
     * never clear an E-stop. */
    CHECK(!stepgen_clear_fault());
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_EMERGENCY_STOP);

    CHECK(stepgen_clear_emergency_stop());
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_SAFE_IDLE);
    CHECK(!st.drives_enabled);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 9. State machine gating                                             */
/* ------------------------------------------------------------------ */
static void test_state_machine(void)
{
    TCASE("ADR-010 state transitions are gated");
    CHECK(stepgen_init());

    stepgen_status_t st;
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_SAFE_IDLE);
    CHECK(!st.drives_enabled);

    CHECK(!stepgen_start());                 /* not READY yet */
    CHECK(stepgen_enable_drives());
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_READY);
    CHECK(st.drives_enabled);

    CHECK(!stepgen_enable_drives());         /* already READY */
    CHECK(stepgen_start());
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_RUNNING);

    CHECK(!stepgen_clear_fault());           /* no fault to clear */
    stepgen_stop();
    stepgen_get_status(&st);
    CHECK_EQI(st.state, STEPGEN_STATE_READY);
    CHECK(st.drives_enabled);                /* a stop is not a fault */
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 9b. Configurable max rate / base tick                               */
/* ------------------------------------------------------------------ */
static void test_configurable_tick(void)
{
    TCASE("max-rate lever scales the tick and stays exact");
    CHECK(stepgen_init());

    /* Default is the project ceiling. */
    CHECK_EQI(stepgen_tick_hz(), STEPGEN_TICK_HZ);
    CHECK_EQI(stepgen_max_rate_hz(), MOTION_STEP_RATE_MAX_HZ);

    /* A machine that never needs the full ceiling gets the CPU back: the
     * refill cost follows the tick, not the commanded speed. Halving the
     * ceiling halves the tick. */
    const uint32_t HALF = MOTION_STEP_RATE_MAX_HZ / 2u;
    CHECK(stepgen_configure_max_rate(HALF));
    CHECK_EQI(stepgen_tick_hz(), 2u * HALF);
    CHECK_EQI(stepgen_max_rate_hz(), HALF);

    /* The rate clamp is tick-relative, so 2^31 now means HALF Hz, and a
     * request above the configured maximum saturates rather than wrapping. */
    CHECK_EQI(stepgen_rate_from_hz((double)HALF), STEPGEN_RATE_MAX_Q32);
    CHECK_EQI(stepgen_rate_from_hz(CEIL),         STEPGEN_RATE_MAX_Q32);
    CHECK_EQI(stepgen_rate_from_hz((double)HALF / 2.0), STEPGEN_RATE_MAX_Q32 / 2);

    /* Above the project ceiling is refused. */
    CHECK(!stepgen_configure_max_rate(MOTION_STEP_RATE_MAX_HZ + 1u));
    CHECK(!stepgen_configure_max_rate(0u));
    CHECK_EQI(stepgen_max_rate_hz(), HALF);       /* unchanged by a refusal */

    /* Not legal once the drives are live. */
    CHECK(stepgen_enable_drives());
    CHECK(!stepgen_configure_max_rate(HALF / 2u));
    CHECK_EQI(stepgen_max_rate_hz(), HALF);

    /* The waveform at the reduced ceiling is still one tick high, one low. */
    sim_trace_reset(&g_sim_trace);
    double hz[MOTION_AXIS_COUNT] = {0};
    hz[MOTION_AXIS_Z] = (double)HALF;
    submit(20000u, hz, 1);
    CHECK(stepgen_start());
    sim_port_run_ticks(20000u);
    CHECK_EQI(count_rising(&g_sim_trace, MOTION_AXIS_Z),
              (20000u - guard_of(MOTION_AXIS_Z)) / 2u);
    CHECK_EQI(max_high_run(&g_sim_trace, MOTION_AXIS_Z), 1u);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 10. Segment validation                                              */
/* ------------------------------------------------------------------ */
static void test_validation(void)
{
    TCASE("segments above the ceiling or of zero length are rejected");
    begin();

    motion_segment_t s;
    memset(&s, 0, sizeof(s));

    s.duration_ticks = 0;
    CHECK(!stepgen_submit_segment(&s));

    s.duration_ticks = 100;
    s.rate[MOTION_AXIS_X] = STEPGEN_RATE_MAX_Q32 + 1;
    CHECK(!stepgen_submit_segment(&s));
    s.rate[MOTION_AXIS_X] = -(STEPGEN_RATE_MAX_Q32 + 1);
    CHECK(!stepgen_submit_segment(&s));

    s.rate[MOTION_AXIS_X] = STEPGEN_RATE_MAX_Q32;
    CHECK(stepgen_submit_segment(&s));

    CHECK_EQI(stepgen_rate_from_hz(1.0e9), STEPGEN_RATE_MAX_Q32);
    CHECK_EQI(stepgen_rate_from_hz(CEIL), STEPGEN_RATE_MAX_Q32);
    CHECK_EQI(stepgen_rate_from_hz(2.0 * CEIL), STEPGEN_RATE_MAX_Q32);
    TDONE();
}

/* ------------------------------------------------------------------ */
/* 11. Queue behaviour                                                 */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Position accounting through reversals                               */
/* ------------------------------------------------------------------ */
static void test_reversal_accounting(void)
{
    TCASE("2000 reversals, wherever they fall, end where commanded");
    begin();

    /* Out and back again, with a length that changes from pair to pair so
     * that reversals land all over the ring halves. Speed is what a planner
     * would leave around a reversal: slow. */
    double fwd[MOTION_AXIS_COUNT] = {0}, rev[MOTION_AXIS_COUNT] = {0};
    fwd[MOTION_AXIS_X] =  CEIL / 64.0;
    rev[MOTION_AXIS_X] = -CEIL / 64.0;
    fwd[MOTION_AXIS_Y] =  CEIL / 40.0;
    rev[MOTION_AXIS_Y] = -CEIL / 40.0;
    const double rest[MOTION_AXIS_COUNT] = {0};

    CHECK(stepgen_start());
    const uint32_t PAIRS = 1000u;
    uint32_t sent = 0;
    while (sent < 2u * PAIRS) {
        const uint32_t len = 1100u + ((sent / 2u) * 97u) % 900u;
        if (try_submit(len, (sent & 1u) ? rev : fwd, sent)) {
            sent++;
        } else {
            sim_port_run_ticks(64u);
        }
    }
    while (!try_submit(4000u, rest, sent)) { sim_port_run_ticks(64u); }
    sim_port_run_ticks(MOTION_SEGMENT_QUEUE_DEPTH * 2000u + 8u * STEPGEN_HALF_TICKS);

    stepgen_status_t st;
    stepgen_get_status(&st);
    /* The rates are not whole fractions of 2^32, so allow the last step. */
    CHECK(st.pos_output[MOTION_AXIS_X] >= -1 && st.pos_output[MOTION_AXIS_X] <= 1);
    CHECK(st.pos_output[MOTION_AXIS_Y] >= -1 && st.pos_output[MOTION_AXIS_Y] <= 1);
    CHECK_EQI(st.faults, STEPGEN_FAULT_NONE);
    printf("\n      after %u reversals: X %lld, Y %lld steps from the start%*s",
           2u * PAIRS - 1u, (long long)st.pos_output[MOTION_AXIS_X],
           (long long)st.pos_output[MOTION_AXIS_Y], 4, "");
    TDONE();
}

static void test_first_move_is_whole(void)
{
    TCASE("the first move loses nothing to its DIR write");
    begin();

    double hz[MOTION_AXIS_COUNT];
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) { hz[a] = CEIL / 4.0; }
    const double rest[MOTION_AXIS_COUNT] = {0};
    submit(4000u, hz, 1);
    submit(2000u, rest, 2);
    CHECK(stepgen_start());
    sim_port_run_ticks(8u * STEPGEN_HALF_TICKS + 6000u);

    const int64_t want = (stepgen_rate_from_hz(hz[0]) * 4000) >> 32;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        CHECK_EQI(count_rising(&g_sim_trace, a), want);
    }
    TDONE();
}

/* The core is driven directly: 18 minutes of ticks through the port
 * simulation would take far too long. */
static void test_axis_still_moves_after_2_31_ticks(void)
{
    TCASE("an axis still moves after 2^31 ticks of running");

    static motion_segment_queue_t q;
    static stepgen_core_t c;
    static uint32_t ring[STEPGEN_RING_TICKS];
    static const stepgen_axis_config_t cfg[MOTION_AXIS_COUNT] = {
        {1u << 8, 1u << 8, false},   {1u << 9, 1u << 9, false},
        {1u << 10, 1u << 10, false}, {1u << 11, 1u << 11, false},
        {1u << 12, 1u << 12, false}};
    msq_init(&q);
    stepgen_core_init(&c, cfg, &q, ring, STEPGEN_RING_TICKS);
    stepgen_core_fill_half(&c, 0u, 0u);
    stepgen_core_fill_half(&c, 1u, 1u);

    uint32_t now = 0;               /* logical half now playing */
    const uint32_t wrap_halves = (uint32_t)(0x80000000ull / STEPGEN_HALF_TICKS);
    for (uint32_t round = 0; round < 3u; round++) {
        if (round != 0u) {          /* idle, still running */
            for (uint32_t i = 0; i < wrap_halves + 100u; i++) {
                now++;
                stepgen_core_fill_half(&c, (now - 1u) & 1u, now + 1u);
            }
        }
        const int64_t before = c.axis[MOTION_AXIS_X].pos_output;
        motion_segment_t s;
        memset(&s, 0, sizeof(s));
        s.duration_ticks = 4000u;
        s.rate[MOTION_AXIS_X] = 1 << 30;           /* 1000 steps */
        CHECK(msq_push(&q, &s));
        for (uint32_t i = 0; i < 40u; i++) {
            uint32_t bsrr;
            now++;
            (void)stepgen_core_take_dir_write(&c, now, &bsrr);
            stepgen_core_commit_half(&c, (now - 1u) & 1u);
            stepgen_core_fill_half(&c, (now - 1u) & 1u, now + 1u);
        }
        CHECK_EQI(c.axis[MOTION_AXIS_X].pos_output - before, 1000);
    }
    TDONE();
}

static void test_queue(void)
{
    TCASE("segment queue is exact at the full/empty boundaries");
    motion_segment_queue_t q;
    motion_segment_t s, o;
    memset(&s, 0, sizeof(s));
    s.duration_ticks = 1;

    msq_init(&q);
    CHECK_EQI(msq_count(&q), 0u);
    CHECK_EQI(msq_free(&q), MOTION_SEGMENT_QUEUE_DEPTH);
    CHECK(!msq_pop(&q, &o));

    for (uint32_t i = 0; i < MOTION_SEGMENT_QUEUE_DEPTH; i++) {
        s.seq = i;
        CHECK(msq_push(&q, &s));
    }
    CHECK(!msq_push(&q, &s));
    CHECK_EQI(msq_free(&q), 0u);

    for (uint32_t i = 0; i < MOTION_SEGMENT_QUEUE_DEPTH; i++) {
        CHECK(msq_pop(&q, &o));
        CHECK_EQI(o.seq, i);
    }
    CHECK(!msq_pop(&q, &o));
    TDONE();
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* ADR-018: derived STEP/DIR timing                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t f, tick, w, g, q, width_ns, setup_req_ns;
} rule_row_t;

static void test_timing_rule(void)
{
    TCASE("timing rule: width = P/2, setup = hold = P, within the bounds");

    /* Hand-computed from the rule in cnc_motion_config.h with the 2 us
     * latency budget; the same numbers are printed in ADR-018. */
    static const rule_row_t rows[] = {
        { 1000000u, 2000000u, 1u, 5u, 3u,   500u,   1000u },
        {  250000u,  500000u, 1u, 2u, 3u,  2000u,   4000u },
        {  200000u,  400000u, 1u, 2u, 3u,  2500u,   5000u },
        {  100000u,  200000u, 1u, 2u, 3u,  5000u,  10000u },
        {   10000u,   20000u, 1u, 2u, 3u, 50000u, 100000u },
        {   50000u,  400000u, 4u, 8u, 12u, 10000u, 20000u },
    };
    for (uint32_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        stepgen_axis_timing_t t;
        CHECK(stepgen_timing_compute(rows[i].f, rows[i].tick, STEPGEN_HALF_TICKS, &t));
        CHECK_EQI(t.width_ticks,  rows[i].w);
        CHECK_EQI(t.guard_ticks,  rows[i].g);
        CHECK_EQI(t.trail_ticks,  rows[i].q);
        CHECK_EQI(t.width_ns,     rows[i].width_ns);
        CHECK_EQI(t.setup_req_ns, rows[i].setup_req_ns);
        CHECK_EQI(t.hold_req_ns,  rows[i].setup_req_ns);
        CHECK_EQI(t.max_inc, ((uint64_t)rows[i].f << 32) / rows[i].tick);
    }

    stepgen_axis_timing_t t;
    CHECK(!stepgen_timing_compute(0u,       2000000u, STEPGEN_HALF_TICKS, &t));
    CHECK(!stepgen_timing_compute(1000001u, 2000000u, STEPGEN_HALF_TICKS, &t));
    CHECK(!stepgen_timing_compute(1000000u, 2000000u, STEPGEN_HALF_TICKS, NULL));
    /* 5 kHz beside a 1 MHz axis: its 200 us setup and hold do not fit in
     * half a ring at the 2 MHz tick, so it is refused rather than guessed. */
    CHECK(!stepgen_timing_compute(5000u, 2000000u, STEPGEN_HALF_TICKS, &t));

    /* Properties over a sweep of rates at several ticks. */
    static const uint32_t ticks[] = { 2000000u, 1000000u, 400000u, 1680000u, 84000u };
    for (uint32_t ti = 0; ti < sizeof(ticks) / sizeof(ticks[0]); ti++) {
        const uint32_t tick = ticks[ti];
        uint32_t prev_w = 0, prev_req = 0, prev_g = 0;
        for (uint32_t f = tick / 2u; f >= 500u; f -= (f > 20000u ? f / 7u + 1u : 250u)) {
            stepgen_axis_timing_t u;
            if (!stepgen_timing_compute(f, tick, STEPGEN_HALF_TICKS, &u)) { continue; }
            CHECK_GE(u.width_ticks, 1);
            CHECK((uint64_t)u.width_ticks * 2u * f <= tick);   /* low >= high */
            CHECK_GE((long long)u.width_ns + 1, (long long)MOTION_STEP_WIDTH_MIN_NS);
            CHECK(u.width_ns <= MOTION_STEP_WIDTH_MAX_NS);
            CHECK(u.setup_req_ns >= MOTION_DIR_SETUP_MIN_NS &&
                  u.setup_req_ns <= MOTION_DIR_SETUP_MAX_NS);
            CHECK(u.hold_req_ns  >= MOTION_DIR_HOLD_MIN_NS &&
                  u.hold_req_ns  <= MOTION_DIR_HOLD_MAX_NS);
            CHECK_GE((long long)u.setup_min_ns + 1, (long long)u.setup_req_ns);
            CHECK_GE((long long)u.hold_min_ns  + 1, (long long)u.hold_req_ns);
            CHECK(u.guard_ticks + u.trail_ticks < STEPGEN_HALF_TICKS);
            CHECK(u.max_inc <= (uint32_t)STEPGEN_RATE_MAX_Q32);
            CHECK(((uint64_t)u.max_inc * tick) >> 32 <= f);     /* never above f */
            /* Slower axis (f falls through the sweep): never narrower, never
             * shorter setup, never a smaller guard. */
            if (prev_w != 0u) {
                CHECK_GE(u.width_ticks, prev_w);
                CHECK_GE(u.setup_req_ns, prev_req);
                CHECK_GE(u.guard_ticks, prev_g);
            }
            prev_w = u.width_ticks; prev_req = u.setup_req_ns; prev_g = u.guard_ticks;
        }
    }
    TDONE();
}

/* Shortest LOW run between two high runs of one axis. Unlike
 * min_low_run_between_pulses() this treats a multi-tick pulse as one pulse. */
static uint32_t min_gap_between_pulses(const sim_trace_t *t, uint32_t axis)
{
    const uint8_t m = (uint8_t)(1u << axis);
    uint32_t best = 0xFFFFFFFFu, run = 0;
    bool seen = false;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->step[i] & m) {
            if (seen && run != 0u && run < best) { best = run; }
            seen = true;
            run = 0;
        } else if (seen) {
            run++;
        }
    }
    return best;
}

/* Complete high runs of one axis (a run still open at the end of the trace
 * is ignored). */
static void pulse_widths(const sim_trace_t *t, uint32_t axis,
                         uint32_t *minw, uint32_t *maxw, uint32_t *count)
{
    const uint8_t m = (uint8_t)(1u << axis);
    uint32_t run = 0;
    *minw = 0xFFFFFFFFu; *maxw = 0; *count = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->step[i] & m) { run++; continue; }
        if (run != 0u) {
            if (run < *minw) { *minw = run; }
            if (run > *maxw) { *maxw = run; }
            (*count)++;
            run = 0;
        }
    }
}

static const uint32_t PROFILE_ALL_CEIL[MOTION_AXIS_COUNT] = {
    MOTION_STEP_RATE_MAX_HZ, MOTION_STEP_RATE_MAX_HZ, MOTION_STEP_RATE_MAX_HZ,
    MOTION_STEP_RATE_MAX_HZ, MOTION_STEP_RATE_MAX_HZ
};
static const uint32_t PROFILE_200K[MOTION_AXIS_COUNT] = {
    200000u, 200000u, 200000u, 200000u, 200000u
};
static const uint32_t PROFILE_MIXED[MOTION_AXIS_COUNT] = {
    200000u, 200000u, 200000u, 50000u, 50000u
};
static const uint32_t PROFILE_WIDE_SPREAD[MOTION_AXIS_COUNT] = {
    MOTION_STEP_RATE_MAX_HZ, MOTION_STEP_RATE_MAX_HZ, MOTION_STEP_RATE_MAX_HZ / 2u,
    MOTION_STEP_RATE_MAX_HZ / 10u, MOTION_STEP_RATE_MAX_HZ / 25u
};

static void test_wide_pulses(void)
{
    TCASE("slow axes get wide pulses, fast axes stay one tick, counts exact");
    begin_profile(PROFILE_MIXED);
    CHECK_EQI(stepgen_tick_hz(), 400000u);

    const uint32_t D = 100000u;                       /* 250 ms, ~195 halves */
    double hz[MOTION_AXIS_COUNT];
    axis_max_hz(hz);
    submit(D, hz, 1);
    CHECK(stepgen_start());
    sim_port_run_ticks(D);

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        stepgen_axis_timing_t t;
        CHECK(stepgen_get_axis_timing(a, &t));
        uint32_t minw, maxw, n;
        pulse_widths(&g_sim_trace, a, &minw, &maxw, &n);
        CHECK_GE(n, 100);
        CHECK_EQI(minw, t.width_ticks);                 /* every pulse the same */
        CHECK_EQI(maxw, t.width_ticks);
        CHECK_GE(min_gap_between_pulses(&g_sim_trace, a), t.width_ticks);
        const int64_t inc = stepgen_rate_from_hz(hz[a]);
        CHECK_EQI(count_rising(&g_sim_trace, a), (inc * ((int64_t)D - guard_of(a))) >> 32);
    }
    CHECK_EQI(MOTION_AXIS_X, 0u);
    stepgen_axis_timing_t tx, ta;
    CHECK(stepgen_get_axis_timing(MOTION_AXIS_X, &tx));
    CHECK(stepgen_get_axis_timing(MOTION_AXIS_A, &ta));
    CHECK_EQI(tx.width_ticks, 1u);
    CHECK_EQI(ta.width_ticks, 4u);
    CHECK_EQI(ta.width_ns, 10000u);
    TDONE();

    TCASE("a slow axis driven below its maximum keeps its wide pulse");
    begin_profile(PROFILE_MIXED);
    double slow[MOTION_AXIS_COUNT] = {0};
    slow[MOTION_AXIS_A] = 0.37 * 50000.0;
    slow[MOTION_AXIS_B] = 0.011 * 50000.0;           /* a few pulses only */
    submit(D, slow, 1);
    CHECK(stepgen_start());
    sim_port_run_ticks(D);
    for (uint32_t a = MOTION_AXIS_A; a <= MOTION_AXIS_B; a++) {
        uint32_t minw, maxw, n;
        pulse_widths(&g_sim_trace, a, &minw, &maxw, &n);
        CHECK_GE(n, 1);
        CHECK_EQI(minw, 4u);
        CHECK_EQI(maxw, 4u);
        const int64_t inc = stepgen_rate_from_hz(slow[a]);
        CHECK_EQI(count_rising(&g_sim_trace, a), (inc * ((int64_t)D - guard_of(a))) >> 32);
    }
    TDONE();
}

static void test_axis_cap_and_config(void)
{
    TCASE("a segment above its axis' configured maximum is rejected");
    begin_profile(PROFILE_MIXED);
    motion_segment_t s;
    memset(&s, 0, sizeof(s));
    s.duration_ticks = 100;
    stepgen_axis_timing_t ta;
    CHECK(stepgen_get_axis_timing(MOTION_AXIS_A, &ta));
    CHECK_EQI(ta.max_inc, 0x20000000u);               /* 50 kHz of a 400 kHz tick */

    s.rate[MOTION_AXIS_A] = (motion_rate_q32_t)ta.max_inc;
    CHECK(stepgen_submit_segment(&s));
    s.rate[MOTION_AXIS_A] = (motion_rate_q32_t)ta.max_inc + 1;  /* rounding */
    CHECK(stepgen_submit_segment(&s));
    s.rate[MOTION_AXIS_A] = (motion_rate_q32_t)ta.max_inc + 2;
    CHECK(!stepgen_submit_segment(&s));
    s.rate[MOTION_AXIS_A] = -((motion_rate_q32_t)ta.max_inc + 2);
    CHECK(!stepgen_submit_segment(&s));
    s.rate[MOTION_AXIS_A] = 0;
    s.rate[MOTION_AXIS_X] = STEPGEN_RATE_MAX_Q32;     /* fast axis: 2^31 is fine */
    CHECK(stepgen_submit_segment(&s));
    TDONE();

    TCASE("axis-rate configuration is atomic and legal only in SAFE_IDLE");
    CHECK(stepgen_init());
    const uint32_t tick0 = stepgen_tick_hz();

    uint32_t bad[MOTION_AXIS_COUNT];
    memcpy(bad, PROFILE_ALL_CEIL, sizeof(bad));
    bad[MOTION_AXIS_B] = 0u;
    CHECK(!stepgen_configure_axis_rates(bad));
    memcpy(bad, PROFILE_ALL_CEIL, sizeof(bad));
    bad[MOTION_AXIS_Y] = MOTION_STEP_RATE_MAX_HZ + 1u;
    CHECK(!stepgen_configure_axis_rates(bad));
    memcpy(bad, PROFILE_ALL_CEIL, sizeof(bad));
    bad[MOTION_AXIS_B] = 5000u;                       /* windows do not fit */
    CHECK(!stepgen_configure_axis_rates(bad));
    CHECK_EQI(stepgen_tick_hz(), tick0);              /* nothing changed */
    stepgen_axis_timing_t t0;
    CHECK(stepgen_get_axis_timing(MOTION_AXIS_B, &t0));
    CHECK_EQI(t0.max_rate_hz, MOTION_STEP_RATE_MAX_HZ);

    CHECK(stepgen_configure_axis_rates(PROFILE_MIXED));
    CHECK_EQI(stepgen_tick_hz(), 400000u);
    CHECK_EQI(stepgen_max_rate_hz(), 200000u);
    CHECK_EQI(stepgen_axis_max_rate_hz(MOTION_AXIS_B), 50000u);
    CHECK_EQI(stepgen_axis_max_rate_hz(MOTION_AXIS_COUNT), 0u);
    CHECK(!stepgen_get_axis_timing(MOTION_AXIS_COUNT, &t0));

    CHECK(stepgen_enable_drives());
    CHECK(!stepgen_configure_axis_rates(PROFILE_ALL_CEIL));   /* READY */
    CHECK_EQI(stepgen_tick_hz(), 400000u);
    CHECK(stepgen_disable_drives());                          /* READY -> SAFE_IDLE */
    CHECK(stepgen_configure_axis_rates(PROFILE_ALL_CEIL));
    CHECK_EQI(stepgen_tick_hz(), STEPGEN_TICK_HZ);

    CHECK(stepgen_enable_drives());
    CHECK(stepgen_start());
    CHECK(!stepgen_disable_drives());                         /* RUNNING */
    TDONE();
}

/* Reversal margins of every axis, for one profile, over a run of reversals
 * at awkward cadences: segment lengths that are not multiples of the ring
 * half, short ones, and one long one, with each axis reversing on its own
 * pattern so reversals land at every phase of the half. */
static void test_dir_margins_profile(const char *name, const uint32_t prof[MOTION_AXIS_COUNT])
{
    TCASE(name);
    begin_profile(prof);
    CHECK(stepgen_start());

    static const uint32_t dur[] = { 2048u, 1024u, 700u, 513u, 301u, 4096u, 97u,
                                    1500u, 2600u, 511u, 1u + STEPGEN_HALF_TICKS };
    double mx[MOTION_AXIS_COUNT];
    axis_max_hz(mx);

    for (uint32_t k = 0; k < 400u; k++) {
        double hz[MOTION_AXIS_COUNT];
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            const double frac = 0.30 + 0.07 * (double)((k + a) % 10u);
            const bool   neg  = (((k >> (a % 3u)) & 1u) != 0u);
            hz[a] = (neg ? -frac : frac) * mx[a];
        }
        const uint32_t d = dur[k % (sizeof(dur) / sizeof(dur[0]))];
        (void)try_submit(d, hz, k);
        sim_port_run_ticks(d);
    }
    sim_port_run_ticks(4u * STEPGEN_RING_TICKS);      /* flush what was queued */

    uint32_t total = 0, viol = 0;
    double min_setup = 1.0e18, min_hold = 1.0e18;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const margin_report_t r = check_reversals(a);
        total += r.reversals;
        viol  += r.violations;
        if (r.min_setup_ns < min_setup) { min_setup = r.min_setup_ns; }
        if (r.min_hold_ns  < min_hold)  { min_hold  = r.min_hold_ns;  }
    }
    stepgen_status_t st;
    stepgen_get_status(&st);
    CHECK_EQI(viol, 0u);
    CHECK_GE(total, 200);
    CHECK_EQI(st.faults & STEPGEN_FAULTS_INTEGRITY, 0u);
    printf("\n      %u reversals, %u violations, worst setup %.0f ns, hold %.0f ns%*s",
           total, viol, min_setup, min_hold, 2, "");
    TDONE();
}

/* A reversal that lands on, or just before, a ring-half boundary must cost
 * only the quiet window plus the guard - not a whole half (HV-60a found 252
 * steps lost per reversal at the ceiling). Run for every axis of a profile,
 * at that axis' own maximum, so wide-pulse profiles are covered too. */
static void reversal_at_half_boundary(const uint32_t prof[MOTION_AXIS_COUNT])
{
    for (uint32_t axis = 0; axis < MOTION_AXIS_COUNT; axis++) {
        stepgen_axis_timing_t tm;
        begin_profile(prof);
        CHECK(stepgen_get_axis_timing(axis, &tm));
        const uint32_t q = tm.trail_ticks, g = tm.guard_ticks;
        const double   f = (double)prof[axis];
        const double per_tick = f / (double)stepgen_tick_hz();

        for (uint32_t d = 0; d <= q + 1u; d++) {
            begin_profile(prof);
            const uint32_t D = 4u * STEPGEN_HALF_TICKS;
            const uint32_t nseg = 12u;
            for (uint32_t i = 0; i < nseg; i++) {
                double hz[MOTION_AXIS_COUNT] = {0};
                hz[axis] = (i & 1u) ? -f : f;
                submit((i == 0u) ? D - d : D, hz, i + 1u); /* ends at k*D - d */
            }
            double zero[MOTION_AXIS_COUNT] = {0};
            submit(4u * D, zero, nseg + 1u);
            CHECK(stepgen_start());
            sim_port_run_ticks(nseg * D + 2u * D);

            const double commanded = (double)(nseg * D - d) * per_tick;
            const double emitted = (double)count_rising(&g_sim_trace, axis);
            CHECK(emitted <= commanded + 1.0);
            CHECK(commanded - emitted
                  <= (double)nseg * ((double)(q + g) * per_tick + 1.0));
        }
    }
}

static void test_reversal_at_half_boundary(void)
{
    TCASE("reversal on a half boundary: ceiling profile");
    reversal_at_half_boundary(PROFILE_ALL_CEIL);
    TDONE();
    TCASE("reversal on a half boundary: 200 kHz profile");
    reversal_at_half_boundary(PROFILE_200K);
    TDONE();
    TCASE("reversal on a half boundary: 200/50 kHz profile");
    reversal_at_half_boundary(PROFILE_MIXED);
    TDONE();
    TCASE("reversal on a half boundary: wide spread profile");
    reversal_at_half_boundary(PROFILE_WIDE_SPREAD);
    TDONE();
}

/* Commanding an axis at exactly its configured maximum must be accepted for
 * ANY maximum, including one that is not a whole fraction of the tick. */
static void test_exact_axis_max_accepted(void)
{
    TCASE("every axis maximum can be commanded exactly");
    uint32_t prof[MOTION_AXIS_COUNT];
    for (uint32_t i = 0; i < MOTION_AXIS_COUNT; i++) { prof[i] = CEIL_HZ; }

    for (uint32_t f = CEIL_HZ / 100u; f <= CEIL_HZ; f += 997u) {
        prof[1] = f;
        CHECK(stepgen_init());
        CHECK(stepgen_configure_axis_rates(prof));
        CHECK(stepgen_enable_drives());
        double hz[MOTION_AXIS_COUNT] = {0};
        hz[1] = (double)f;
        submit(STEPGEN_HALF_TICKS, hz, 1u);
        hz[1] = -(double)f;
        submit(STEPGEN_HALF_TICKS, hz, 2u);
        hz[1] = (double)f + 2.0;
        CHECK(!try_submit(STEPGEN_HALF_TICKS, hz, 3u));
    }
    TDONE();
}

/* Wide pulses under changing rates: the widening pass computes each pulse's
 * tick from the DDA phase, so every pulse must still be exactly width_ticks
 * long and there must be exactly one per counted step, whatever the run
 * boundaries and rates are. */
static void wide_pulses_changing_rates(const uint32_t profile[MOTION_AXIS_COUNT])
{
    begin_profile(profile);

    uint32_t lfsr = 0xACE1u;
    uint32_t total = 0u;
    for (uint32_t i = 0; i < 48u; i++) {
        double hz[MOTION_AXIS_COUNT] = {0};
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            lfsr = (lfsr >> 1) ^ ((0u - (lfsr & 1u)) & 0xB400u);
            const double f = (double)profile[a];
            hz[a] = ((lfsr % 5u) == 0u) ? 0.0
                  : ((lfsr % 5u) == 1u) ? f : f * (double)(lfsr % 997u) / 997.0;
        }
        const uint32_t d = 37u + (lfsr % 1500u);
        submit(d, hz, i + 1u);
        total += d;
    }
    double zero[MOTION_AXIS_COUNT] = {0};
    submit(4u * STEPGEN_HALF_TICKS, zero, 49u);
    CHECK(stepgen_start());
    sim_port_run_ticks(total + 2u * STEPGEN_HALF_TICKS);

    stepgen_status_t st;
    stepgen_get_status(&st);
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        stepgen_axis_timing_t tm;
        CHECK(stepgen_get_axis_timing(a, &tm));
        const uint8_t m = (uint8_t)(1u << a);
        uint32_t run = 0u, pulses = 0u, wrong = 0u;
        for (uint32_t i = 0; i < g_sim_trace.n; i++) {
            if (g_sim_trace.step[i] & m) {
                run++;
            } else if (run != 0u) {
                pulses++;
                if (run != tm.width_ticks) { wrong++; }
                run = 0u;
            }
        }
        CHECK_EQI(wrong, 0u);
        CHECK(pulses > 0u);
        CHECK_EQI(pulses, (uint32_t)st.pos_planned[a]);
    }
}

static void test_wide_pulses_changing_rates(void)
{
    TCASE("wide pulses stay exact while rates change");
    /* Widths 2 and 3 have their own loops in the widening pass. */
    static const uint32_t narrow[MOTION_AXIS_COUNT] =
        { 1000000u, 500000u, 333333u, 250000u, 500000u };
    wide_pulses_changing_rates(PROFILE_WIDE_SPREAD);
    wide_pulses_changing_rates(narrow);
    TDONE();
}

static void test_dir_margins_all_profiles(void)
{
    test_dir_margins_profile("DIR margins: all axes at the ceiling", PROFILE_ALL_CEIL);
    test_dir_margins_profile("DIR margins: all axes at 200 kHz", PROFILE_200K);
    test_dir_margins_profile("DIR margins: 200 kHz and 50 kHz axes together", PROFILE_MIXED);
    test_dir_margins_profile("DIR margins: ceiling, ceiling, /2, /10, /25", PROFILE_WIDE_SPREAD);
}

/* ------------------------------------------------------------------ */
/* EN polarity (CNC_EN_ACTIVE_HIGH)                                     */
/* ------------------------------------------------------------------ */

/* The rule every port uses for PD15, checked for BOTH polarities here, so
 * flipping the macro on the bench cannot flip an edge case nobody tested.
 * The STM32 port applies it through en_bsrr(); HV-06 checks the board. */
static void test_en_polarity(void)
{
    TCASE("active high: enabled drives PD15 high, disabled drives it low");
    CHECK(stepgen_en_pin_level(true,  true)  == true);
    CHECK(stepgen_en_pin_level(false, true)  == false);
    TDONE();

    TCASE("active low: enabled drives PD15 low, disabled drives it high");
    CHECK(stepgen_en_pin_level(true,  false) == false);
    CHECK(stepgen_en_pin_level(false, false) == true);
    TDONE();

    TCASE("reading the pin back inverts the rule exactly, both polarities");
    for (int ah = 0; ah <= 1; ah++) {
        for (int en = 0; en <= 1; en++) {
            const bool pin = stepgen_en_pin_level(en != 0, ah != 0);
            CHECK(stepgen_en_enabled_from_pin(pin, ah != 0) == (en != 0));
        }
    }
    TDONE();

    TCASE("the disabled level is never the enabled level");
    for (int ah = 0; ah <= 1; ah++) {
        CHECK(stepgen_en_pin_level(false, ah != 0)
              != stepgen_en_pin_level(true, ah != 0));
    }
    TDONE();

    TCASE("the build's polarity is 0 or 1 and the engine starts disabled");
    CHECK(CNC_EN_ACTIVE_HIGH == 0 || CNC_EN_ACTIVE_HIGH == 1);
    CHECK(stepgen_init());
    {
        stepgen_status_t st;
        stepgen_get_status(&st);
        CHECK(!st.drives_enabled);
    }
    TDONE();
}

int main(void)
{
    printf("CNC5AX-ETH stepgen host verification\n");
    printf("  tick = %u Hz (%.1f ns), ring = %u ticks (%.1f us), "
           "half deadline = %.1f us\n", STEPGEN_TICK_HZ, TICK_NS,
           STEPGEN_RING_TICKS, STEPGEN_RING_TICKS * TICK_NS / 1000.0,
           STEPGEN_HALF_TICKS * TICK_NS / 1000.0);
    {
        /* Default profile: every axis at the variant ceiling (ADR-018). */
        CHECK(stepgen_init());
        stepgen_axis_timing_t t;
        CHECK(stepgen_get_axis_timing(MOTION_AXIS_X, &t));
        printf("  default axis timing: width %u ns, DIR guard %u ticks, "
               "trailing window %u ticks, setup >= %u ns, hold >= %u ns\n\n",
               t.width_ns, t.guard_ticks, t.trail_ticks, t.setup_min_ns,
               t.hold_min_ns);
    }

    test_max_rate_waveform();
    test_five_axes_max_rate();
    test_rate_accuracy();
    test_dir_setup_hold();
    test_dir_guard_exhaustive();
    test_fast_reversal_stall();
    test_timing_rule();
    test_wide_pulses();
    test_axis_cap_and_config();
    test_dir_margins_all_profiles();
    test_reversal_at_half_boundary();
    test_exact_axis_max_accepted();
    test_wide_pulses_changing_rates();
    test_starvation();
    test_reversal_accounting();
    test_first_move_is_whole();
    test_axis_still_moves_after_2_31_ticks();
    test_underrun_is_fatal();
    test_estop_and_recovery();
    test_state_machine();
    test_configurable_tick();
    test_validation();
    test_queue();
    test_en_polarity();

    printf("\n%d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
