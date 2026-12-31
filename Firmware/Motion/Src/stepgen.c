/**
 * @file    stepgen.c
 * @brief   STEP/DIR motion engine facade and ADR-010 state machine.
 */
#include "stepgen.h"
#include "stepgen_core.h"
#include "stepgen_port.h"

#include <string.h>

/* ---------------------------------------------------------------------- */
/* STEP DMA ring.
 *
 * Placed in SRAM2 by the linker fragment in Platform/STM32F407/linker/.
 * SRAM1 and SRAM2 are separate slave ports on the STM32F407 bus matrix
 * (RM0090 §2.1), and the Ethernet MAC's DMA is a separate master, so
 * keeping this ring in SRAM2 while Ethernet descriptors and the LwIP pbuf
 * pool stay in SRAM1 means the two never contend for the same slave port.
 * That is the structural half of the Ethernet-isolation requirement; the
 * NVIC priority table in stepgen_hw_map.h is the other half.
 * ---------------------------------------------------------------------- */
/* On the target the section name is a property of THIS project - both
 * STM32CubeIDE build configurations link STM32F407VETX_FLASH.ld, which
 * defines .stepgen_ram - so it defaults here rather than depending on
 * somebody remembering to add a -D in the IDE's project properties.
 * Forgetting it does not fail the build: the ring silently falls back into
 * SRAM1 next to the Ethernet buffers and the ADR-012 bus isolation
 * disappears, which only HV-03 would catch, and only at runtime.
 *
 * A command-line -D still wins (the Makefile passes one), and a host build
 * defines nothing, so the unit tests place the ring normally. */
#if !defined(STEPGEN_BUFFERS_SECTION) && defined(STM32F407xx)
#  define STEPGEN_BUFFERS_SECTION ".stepgen_ram"
#endif

#if defined(STEPGEN_BUFFERS_SECTION)
#  define STEPGEN_BUF_ATTR __attribute__((section(STEPGEN_BUFFERS_SECTION), aligned(32)))
#else
#  define STEPGEN_BUF_ATTR __attribute__((aligned(32)))
#endif

static uint32_t g_step_buf[STEPGEN_RING_TICKS] STEPGEN_BUF_ATTR;

static stepgen_core_t           g_core;
static motion_segment_queue_t   g_queue;
static volatile stepgen_state_t g_state = STEPGEN_STATE_UNINIT;

/* Physical E-STOP release interlock, registered by the safety subsystem
 * (M3). NULL means no interlock - see stepgen.h. Deliberately NOT cleared
 * by stepgen_init(): the registration happens once at boot and must
 * survive a re-init, because an interlock that can be dropped by a call
 * into an unrelated module is not one. */
static stepgen_estop_gate_t g_estop_gate;

/* Bumped by every emergency stop. The E-STOP interrupt has the highest
 * priority, so it can land in the middle of anything below, and the
 * interrupted code then carries on: it could restart the timer, re-enable the
 * drives, overwrite the latched state or keep filling from a segment the stop
 * had just discarded. So each operation reads this on entry and, if it moved,
 * applies the stop again after its own last write. */
static volatile uint32_t g_estop_count;

/* Underrun detection: set by the fill, cleared when the DMA enters a half. */
static volatile uint8_t  g_half_ready[2];
static volatile uint32_t g_underruns;
static volatile uint32_t g_fill_cycles_max;
static volatile uint32_t g_next_logical;     /**< logical index being filled */

/* Axis map, transcribed from Docs/PINOUT.md via cnc_motion_config.h. */
static const stepgen_axis_config_t g_axis_cfg[MOTION_AXIS_COUNT] = {
    [MOTION_AXIS_X] = { (1u << STEP_X_PIN), (1u << DIR_X_PIN), false },
    [MOTION_AXIS_Y] = { (1u << STEP_Y_PIN), (1u << DIR_Y_PIN), false },
    [MOTION_AXIS_Z] = { (1u << STEP_Z_PIN), (1u << DIR_Z_PIN), false },
    [MOTION_AXIS_A] = { (1u << STEP_A_PIN), (1u << DIR_A_PIN), false },
    [MOTION_AXIS_B] = { (1u << STEP_B_PIN), (1u << DIR_B_PIN), false },
};

_Static_assert(((1u << STEP_X_PIN) | (1u << STEP_Y_PIN) | (1u << STEP_Z_PIN) |
                (1u << STEP_A_PIN) | (1u << STEP_B_PIN)) == STEP_PINS_MASK_GPIOA,
               "GPIOA STEP mask disagrees with Docs/PINOUT.md");
_Static_assert(((1u << DIR_X_PIN) | (1u << DIR_Y_PIN) | (1u << DIR_Z_PIN) |
                (1u << DIR_A_PIN) | (1u << DIR_B_PIN)) == DIR_PINS_MASK_GPIOD,
               "GPIOD DIR mask disagrees with Docs/PINOUT.md");
_Static_assert((STEPGEN_RING_TICKS & (STEPGEN_RING_TICKS - 1u)) == 0u,
               "ring size must be a power of two");
_Static_assert(STEPGEN_TICK_HZ == 2u * MOTION_STEP_RATE_MAX_HZ,
               "a one-tick pulse requires tick = 2 x max step rate");

/* ---------------------------------------------------------------------- */
/* ADR-010 fault handling                                                  */
/* ---------------------------------------------------------------------- */

/** True if an emergency stop arrived since @p seen was read, in which case it
 *  has been applied again on top of whatever was written after it. */
static bool estop_landed(uint32_t seen)
{
    if (g_estop_count == seen) {
        return false;
    }
    stepgen_port_emergency_stop();
    g_state = STEPGEN_STATE_EMERGENCY_STOP;
    stepgen_core_abort(&g_core, 0u);
    return true;
}

/**
 * Enter FAULT. Integrity faults deassert the drives; a merely paused or
 * empty command stream holds position with the drives still energised, so
 * a stalled link never lets an axis drift or drop under load.
 */
static void enter_fault(uint32_t bits)
{
    const uint32_t seen = g_estop_count;
    if ((bits & STEPGEN_FAULTS_INTEGRITY) != 0u) {
        stepgen_port_emergency_stop();       /* stops DMA and drops EN */
    } else {
        stepgen_port_halt_hold();            /* STEP stops, EN stays on */
    }
    stepgen_core_abort(&g_core, bits);
    if (g_state != STEPGEN_STATE_EMERGENCY_STOP) {
        g_state = STEPGEN_STATE_FAULT;
    }
    (void)estop_landed(seen);
}

void stepgen_on_overrun(void)
{
    /* The E-STOP stops the ring itself; disabling the stream raises its
     * transfer-complete flag, which can look like a missed boundary. */
    if (g_state == STEPGEN_STATE_EMERGENCY_STOP) {
        return;
    }
    g_underruns++;
    enter_fault(STEPGEN_FAULT_BUFFER_UNDERRUN);
}

/* ---------------------------------------------------------------------- */
/* Ring boundary                                                           */
/* ---------------------------------------------------------------------- */

/**
 * The DMA has finished physical half @p phalf and is now playing the other
 * one. Two things happen here, in this order, and the order is the whole
 * point of ADR-006:
 *
 *   1. Play-time DIR write, FIRST, before anything else. The half now
 *      starting to play is the one any armed reversal was targeted at, and
 *      its leading guard ticks were reserved idle for that axis at fill
 *      time, so writing GPIOD here lands inside that gap.
 *   2. Commit the step counts of the half that just played, then refill it
 *      as the half after next.
 */
void stepgen_on_boundary(uint32_t phalf)
{
    const uint32_t t0 = stepgen_port_cycle_count();
    const uint32_t seen = g_estop_count;

    /* A boundary that was already pending when the stop arrived. */
    if (g_state == STEPGEN_STATE_EMERGENCY_STOP) {
        return;
    }
    const uint32_t faults_before = g_core.faults;

    /* The half now playing is the logical successor of the one just done. */
    const uint32_t playing_logical = g_core.play_half_index + 1u;

    uint32_t dir_bsrr;
    if (stepgen_core_take_dir_write(&g_core, playing_logical, &dir_bsrr)) {
        stepgen_port_write_dir(dir_bsrr);
    }

    const uint32_t running = phalf ^ 1u;
    g_half_ready[phalf] = 0u;                 /* its contents are spent */

    if (!g_half_ready[running]) {
        /* Stale BSRR words are about to replay as uncommanded motion. */
        stepgen_on_overrun();
        return;
    }

    stepgen_core_commit_half(&g_core, phalf);
    stepgen_core_fill_half(&g_core, phalf, playing_logical + 1u);
    g_half_ready[phalf] = 1u;
    g_next_logical      = playing_logical + 2u;

    /* A refill cut through by the stop finds its queue flushed: that is not
     * a starved or bad command stream, so it leaves no fault behind. */
    if (estop_landed(seen)) {
        g_core.faults = faults_before;
        return;                          /* its time is not a refill time */
    }

    const uint32_t dt = stepgen_port_cycle_count() - t0;
    if (dt > g_fill_cycles_max) {
        g_fill_cycles_max = dt;
    }
}

/* ---------------------------------------------------------------------- */
/* Lifecycle                                                               */
/* ---------------------------------------------------------------------- */

bool stepgen_init(void)
{
    msq_init(&g_queue);
    stepgen_core_init(&g_core, g_axis_cfg, &g_queue, g_step_buf,
                      STEPGEN_RING_TICKS);

    g_underruns       = 0;
    g_fill_cycles_max = 0;
    g_half_ready[0]   = 1u;
    g_half_ready[1]   = 1u;

    if (!g_core.cfg_ok) {
        g_state = STEPGEN_STATE_FAULT;      /* axis map contradicts PINOUT */
        g_core.faults |= STEPGEN_FAULT_CONFIG;
        return false;
    }
    if (!stepgen_port_init(stepgen_on_boundary, g_step_buf, STEPGEN_RING_TICKS)) {
        g_state = STEPGEN_STATE_FAULT;
        g_core.faults |= STEPGEN_FAULT_HW;
        return false;
    }
    if (!stepgen_port_set_tick_hz(STEPGEN_TICK_HZ)) {
        g_state = STEPGEN_STATE_FAULT;
        g_core.faults |= STEPGEN_FAULT_HW;
        return false;
    }
    stepgen_port_set_enable(false);
    g_state = STEPGEN_STATE_SAFE_IDLE;
    return true;
}

bool stepgen_configure_axis_rates(const uint32_t max_rate_hz[MOTION_AXIS_COUNT])
{
    if (g_state != STEPGEN_STATE_SAFE_IDLE) {
        return false;                    /* only while stopped */
    }
    uint32_t fastest = 0u;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        if (max_rate_hz[a] == 0u || max_rate_hz[a] > MOTION_STEP_RATE_MAX_HZ) {
            return false;
        }
        if (max_rate_hz[a] > fastest) { fastest = max_rate_hz[a]; }
    }
    /* The fastest axis needs a one-tick pulse and a one-tick gap, so the
     * tick is twice its rate. Every slower axis is then a whole number of
     * ticks wide (ADR-018). Everything is computed and checked BEFORE
     * anything is changed, so a rejected call leaves the old setup intact. */
    const uint32_t tick_hz = 2u * fastest;
    stepgen_axis_timing_t t[MOTION_AXIS_COUNT];
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        if (!stepgen_timing_compute(max_rate_hz[a], tick_hz, g_core.half_ticks, &t[a])) {
            return false;
        }
    }
    if (!stepgen_port_set_tick_hz(tick_hz)) {
        return false;                    /* not an exact divider of the clock */
    }
    stepgen_core_set_timing(&g_core, t);
    return true;
}

bool stepgen_configure_max_rate(uint32_t max_step_rate_hz)
{
    const uint32_t all[MOTION_AXIS_COUNT] = {
        max_step_rate_hz, max_step_rate_hz, max_step_rate_hz,
        max_step_rate_hz, max_step_rate_hz
    };
    return stepgen_configure_axis_rates(all);
}

uint32_t stepgen_max_rate_hz(void)
{
    return stepgen_port_get_tick_hz() / 2u;
}

uint32_t stepgen_axis_max_rate_hz(uint32_t axis)
{
    return (axis < MOTION_AXIS_COUNT) ? g_core.timing[axis].max_rate_hz : 0u;
}

bool stepgen_get_axis_timing(uint32_t axis, stepgen_axis_timing_t *out)
{
    if (axis >= MOTION_AXIS_COUNT || out == NULL) {
        return false;
    }
    *out = g_core.timing[axis];
    return true;
}

bool stepgen_enable_drives(void)
{
    const uint32_t seen = g_estop_count;
    if (g_state != STEPGEN_STATE_SAFE_IDLE) {
        return false;
    }
    stepgen_port_set_enable(true);
    g_state = STEPGEN_STATE_READY;
    return !estop_landed(seen);
}

bool stepgen_disable_drives(void)
{
    const uint32_t seen = g_estop_count;
    if (g_state != STEPGEN_STATE_READY) {
        return false;                    /* not while the timebase runs */
    }
    stepgen_port_set_enable(false);
    g_state = STEPGEN_STATE_SAFE_IDLE;
    return !estop_landed(seen);
}

bool stepgen_start(void)
{
    const uint32_t seen = g_estop_count;
    if (g_state != STEPGEN_STATE_READY) {
        return false;
    }
    /* Pre-fill both halves so the first DMA pass is never stale. Logical
     * halves 0 and 1; playback begins with 0. */
    stepgen_core_rewind(&g_core);
    stepgen_core_fill_half(&g_core, 0u, 0u);
    stepgen_core_fill_half(&g_core, 1u, 1u);
    /* Logical half 0 begins playing the instant the timer starts, and no
     * boundary interrupt precedes it, so its play-time DIR write has to
     * happen here. Doing it before the timer runs gives that first write
     * unbounded setup margin, which is exactly what ADR-006 wants at the
     * start of motion. */
    {
        uint32_t dir_bsrr;
        if (stepgen_core_take_dir_write(&g_core, 0u, &dir_bsrr)) {
            stepgen_port_write_dir(dir_bsrr);
        }
    }
    g_core.play_half_index = 0u;    /* half 0 is about to play */
    g_next_logical         = 2u;
    g_half_ready[0]        = 1u;
    g_half_ready[1]        = 1u;

    if (estop_landed(seen)) {
        return false;                    /* never start the timer after it */
    }
    g_state = STEPGEN_STATE_RUNNING;
    stepgen_port_start();
    return !estop_landed(seen);
}

void stepgen_stop(void)
{
    const uint32_t seen = g_estop_count;
    stepgen_port_stop();
    stepgen_core_abort(&g_core, 0u);
    if (g_state == STEPGEN_STATE_RUNNING) {
        g_state = STEPGEN_STATE_READY;
    }
    (void)estop_landed(seen);
}

void stepgen_emergency_halt(void)
{
    stepgen_port_emergency_stop();
}

void stepgen_emergency_stop(void)
{
    stepgen_port_emergency_stop();          /* register writes only */
    g_state = STEPGEN_STATE_EMERGENCY_STOP; /* latching, set before abort */
    g_estop_count++;
    stepgen_core_abort(&g_core, 0u);
}

bool stepgen_clear_fault(void)
{
    const uint32_t seen = g_estop_count;
    /* ADR-010: EMERGENCY_STOP is structurally distinct so a generic
     * fault-clear can never clear it. */
    if (g_state != STEPGEN_STATE_FAULT) {
        return false;
    }
    g_core.faults        = STEPGEN_FAULT_NONE;
    g_core.starved_ticks = 0;
    g_underruns          = 0;
    stepgen_core_blank(&g_core);
    stepgen_core_rewind(&g_core);
    g_half_ready[0] = 1u;
    g_half_ready[1] = 1u;
    stepgen_port_set_enable(false);
    g_state = STEPGEN_STATE_SAFE_IDLE;
    return !estop_landed(seen);
}

void stepgen_set_estop_gate(stepgen_estop_gate_t gate)
{
    g_estop_gate = gate;
}

bool stepgen_has_estop_gate(void)
{
    return g_estop_gate != NULL;
}

bool stepgen_clear_emergency_stop(void)
{
    const uint32_t seen = g_estop_count;
    if (g_state != STEPGEN_STATE_EMERGENCY_STOP) {
        return false;
    }
    /* ADR-010: never while the physical input still reads asserted. The
     * engine cannot read PE2 itself; M3 registers the predicate that can. */
    if (g_estop_gate != NULL && !g_estop_gate()) {
        return false;
    }
    g_state = STEPGEN_STATE_FAULT;      /* demote, then the normal clear */
    const bool cleared = stepgen_clear_fault();
    return !estop_landed(seen) && cleared;
}

bool stepgen_submit_segment(const motion_segment_t *seg)
{
    const uint32_t seen = g_estop_count;
    if (!stepgen_core_segment_ok(&g_core, seg)) {
        return false;                    /* includes the per-axis maximum */
    }
    if (g_state != STEPGEN_STATE_READY && g_state != STEPGEN_STATE_RUNNING) {
        return false;
    }
    const bool pushed = msq_push(&g_queue, seg);
    return !estop_landed(seen) && pushed;   /* flushes a late push */
}

uint32_t stepgen_queue_free(void) { return msq_free(&g_queue); }
uint32_t stepgen_tick_hz(void)    { return stepgen_port_get_tick_hz(); }

motion_rate_q32_t stepgen_rate_from_hz(double hz)
{
    const double tick = (double)stepgen_port_get_tick_hz();
    const int    neg  = (hz < 0.0);
    const double mag  = neg ? -hz : hz;
    double       q    = (mag / tick) * 4294967296.0;   /* 2^32 */

    if (q > (double)STEPGEN_RATE_MAX_Q32) {
        q = (double)STEPGEN_RATE_MAX_Q32;
    }
    const motion_rate_q32_t v = (motion_rate_q32_t)(q + 0.5);
    return neg ? -v : v;
}

void stepgen_get_status(stepgen_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state             = g_state;
    out->faults            = g_core.faults;
    out->segments_consumed = g_core.segments_consumed;
    out->queue_free        = msq_free(&g_queue);
    out->starved_ticks     = g_core.starved_ticks;
    out->underruns         = g_underruns;
    out->last_seq          = g_core.last_seq;
    out->fill_cycles_max   = g_fill_cycles_max;
    out->drives_enabled    = stepgen_port_get_enable();
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        out->pos_output[a]  = g_core.axis[a].pos_output;
        out->pos_planned[a] = g_core.axis[a].pos_planned;
    }
}

uint32_t *stepgen_debug_buffer_base(void) { return g_step_buf; }
