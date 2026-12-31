/**
 * @file    stepgen_core.c
 * @brief   Portable STEP/DIR waveform generator (see stepgen_core.h).
 */
#include "stepgen_core.h"

#include <string.h>

/* The emission loop below is the only piece of this subsystem with a hard
 * deadline, and it is entirely register-resident at -O2. STM32CubeIDE's
 * Debug configuration builds at -Og, which spills three values back to the
 * stack and costs roughly 30% more per tick - margin that vanishes without
 * anything visibly failing, and only on the configuration people actually
 * debug with. This translation unit therefore pins its own optimisation
 * level instead of inheriting one. Define STEPGEN_NO_OPT_PRAGMA to opt out
 * (e.g. to single-step through the generator). */
#if defined(__GNUC__) && !defined(STEPGEN_NO_OPT_PRAGMA)
#pragma GCC optimize ("O2")
#endif

/* The emission loop shifts the five accumulator carries straight into
 * PA8..PA12 instead of OR-ing per-axis masks, which is only valid while the
 * pinout keeps those pins consecutive and in axis order X,Y,Z,A,B. */
_Static_assert(STEP_Y_PIN == STEP_X_PIN + 1u &&
               STEP_Z_PIN == STEP_X_PIN + 2u &&
               STEP_A_PIN == STEP_X_PIN + 3u &&
               STEP_B_PIN == STEP_X_PIN + 4u,
               "GPIOA STEP pins must stay consecutive in axis order "
               "X,Y,Z,A,B - see Docs/PINOUT.md, ADR-005 and emit_run()");

/* The single-asm-block emission loop is for Cortex-M4 (ARMv7E-M) only. Opt
 * out with STEPGEN_NO_ASM to build the portable C loop for the same target,
 * which is how `make test-arm` proves the two bit-exact. It is also off when
 * STEPGEN_NO_OPT_PRAGMA is set: that opt-out exists for single-stepping, and
 * at -O0 the asm operand set cannot be allocated ("impossible constraints"),
 * so the two must agree on the C loop. */
#if defined(__ARM_ARCH_7EM__) && !defined(STEPGEN_NO_ASM) && \
    !defined(STEPGEN_NO_OPT_PRAGMA)
#define STEPGEN_USE_ASM 1
#else
#define STEPGEN_USE_ASM 0
#endif

/* Wrap-safe tick comparison: true when a is at or after b. */
static inline bool tick_ge(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) >= 0;
}

static inline uint32_t abs_rate(motion_rate_q32_t r)
{
    return (uint32_t)((r < 0) ? -r : r);
}

/* Absolute tick at which logical half @p h starts playing. */
static inline uint32_t half_start_tick(const stepgen_core_t *c, uint32_t h)
{
    return h * c->half_ticks;
}

uint32_t stepgen_core_step_idle_word(const stepgen_core_t *c)
{
    return ((uint32_t)c->step_mask) << 16;      /* reset all, set none */
}

uint32_t stepgen_core_dir_word(const stepgen_core_t *c)
{
    uint32_t set = 0;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        if (c->axis[a].dir_level) {
            set |= c->axis_cfg[a].dir_bit;
        }
    }
    return set | (((uint32_t)c->dir_mask) << 16);
}

bool stepgen_core_validate_segment(const motion_segment_t *seg)
{
    if (seg->duration_ticks == 0u) {
        return false;
    }
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const motion_rate_q32_t r = seg->rate[a];
        if (r > STEPGEN_RATE_MAX_Q32 || r < -STEPGEN_RATE_MAX_Q32) {
            return false;       /* above the ceiling / breaks the 1-tick gap */
        }
    }
    return true;
}

/* ---------------------------------------------------------------------- */
/* ADR-018: derived STEP/DIR timing                                        */
/* ---------------------------------------------------------------------- */

static uint32_t ns_to_ticks_ceil(uint32_t ns, uint32_t tick_hz)
{
    return (uint32_t)(((uint64_t)ns * tick_hz + 999999999ull) / 1000000000ull);
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

bool stepgen_timing_compute(uint32_t max_rate_hz, uint32_t tick_hz,
                            uint32_t half_ticks, stepgen_axis_timing_t *out)
{
    if (out == NULL || max_rate_hz == 0u || tick_hz == 0u || half_ticks == 0u) {
        return false;
    }
    /* A pulse needs at least one low tick after it. */
    if ((uint64_t)max_rate_hz * 2u > (uint64_t)tick_hz) {
        return false;
    }

    /* Shortest step period, rounded UP so the derived times never exceed
     * what the period allows. */
    const uint32_t period_ns =
        (uint32_t)((1000000000ull + max_rate_hz - 1u) / max_rate_hz);

    /* STEP width: half the shortest period, in whole ticks, within bounds. */
    uint32_t w_min = ns_to_ticks_ceil(MOTION_STEP_WIDTH_MIN_NS, tick_hz);
    if (w_min == 0u) { w_min = 1u; }
    const uint32_t w_max = (uint32_t)(((uint64_t)MOTION_STEP_WIDTH_MAX_NS * tick_hz)
                                      / 1000000000ull);
    if (w_max < w_min) {
        return false;
    }
    const uint32_t w = clamp_u32((uint32_t)((uint64_t)tick_hz / (2ull * max_rate_hz)),
                                 w_min, w_max);
    /* The low time after a pulse must not be shorter than the pulse. */
    if ((uint64_t)w * 2u * max_rate_hz > (uint64_t)tick_hz) {
        return false;
    }

    /* DIR setup and hold: one shortest period, within bounds. */
    const uint32_t setup_req = clamp_u32(period_ns, MOTION_DIR_SETUP_MIN_NS,
                                         MOTION_DIR_SETUP_MAX_NS);
    const uint32_t hold_req  = clamp_u32(period_ns, MOTION_DIR_HOLD_MIN_NS,
                                         MOTION_DIR_HOLD_MAX_NS);

    /* Leading guard: the write lands at most L after (boundary - 1 tick),
     * the first new-direction STEP is g ticks after the boundary, so
     * setup = (g + 1) * T - L >= setup_req. */
    uint32_t g = ns_to_ticks_ceil(setup_req + STEPGEN_DIR_LATENCY_NS, tick_hz) - 1u;
    if (g < 1u) { g = 1u; }

    /* Trailing window: the last pulse starts at s, ends at s + w, and the
     * write lands no earlier than (boundary - 1 tick). hold from the
     * falling edge is (boundary - 1 - s - w) * T, so no pulse may start in
     * the q = w + ceil(hold_req / T) ticks before the boundary. */
    const uint32_t hold_ticks = ns_to_ticks_ceil(hold_req, tick_hz);
    const uint32_t q = w + hold_ticks;

    /* Both windows have to fit in one half, or a reversal could not be
     * placed at all. */
    if ((uint64_t)g + q >= (uint64_t)half_ticks) {
        return false;
    }

    const uint64_t inc = ((uint64_t)max_rate_hz << 32) / tick_hz;
    if (inc > (uint64_t)STEPGEN_RATE_MAX_Q32) {
        return false;
    }

    const uint64_t setup_ns_floor = ((uint64_t)(g + 1u) * 1000000000ull) / tick_hz;

    out->max_rate_hz  = max_rate_hz;
    out->max_inc      = (uint32_t)inc;
    out->width_ticks  = w;
    out->guard_ticks  = g;
    out->trail_ticks  = q;
    out->width_ns     = (uint32_t)(((uint64_t)w * 1000000000ull) / tick_hz);
    out->setup_req_ns = setup_req;
    out->hold_req_ns  = hold_req;
    out->setup_min_ns = (setup_ns_floor > STEPGEN_DIR_LATENCY_NS)
                      ? (uint32_t)(setup_ns_floor - STEPGEN_DIR_LATENCY_NS) : 0u;
    out->hold_min_ns  = (uint32_t)(((uint64_t)hold_ticks * 1000000000ull) / tick_hz);
    return true;
}

static void refresh_any_wide(stepgen_core_t *c)
{
    c->any_wide = false;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        if (c->timing[a].width_ticks > 1u) { c->any_wide = true; }
    }
}

void stepgen_core_set_timing(stepgen_core_t *c,
                             const stepgen_axis_timing_t t[MOTION_AXIS_COUNT])
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->timing[a] = t[a];
    }
    refresh_any_wide(c);
}

bool stepgen_core_segment_ok(const stepgen_core_t *c, const motion_segment_t *seg)
{
    if (!stepgen_core_validate_segment(seg)) {
        return false;
    }
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        /* max_inc is truncated; a rate converted by rounding to nearest
         * (stepgen_rate_from_hz(), the protocol) can be one LSB above it
         * when it asks for exactly the axis maximum. apply_segment() clamps
         * that LSB, so the DDA never runs faster than max_inc. */
        if (abs_rate(seg->rate[a]) > c->timing[a].max_inc + 1u) {
            return false;       /* faster than this axis was configured for */
        }
    }
    return true;
}

void stepgen_core_init(stepgen_core_t              *c,
                       const stepgen_axis_config_t *axis_cfg,
                       motion_segment_queue_t      *queue,
                       uint32_t                    *step_buf,
                       uint32_t                     ring_ticks)
{
    memset(c, 0, sizeof(*c));

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->axis_cfg[a] = axis_cfg[a];
        c->step_mask  |= axis_cfg[a].step_bit;
        c->dir_mask   |= axis_cfg[a].dir_bit;
        /* Power-on assumption only; dir_known stays false so the first
         * commanded move still arms an explicit DIR write with a guard. */
        c->axis[a].dir_level = axis_cfg[a].dir_invert ? 1u : 0u;
    }

    /* emit_run() uses the PINOUT.md mask as a compile-time constant; the
     * configured axis map must agree with it. */
    c->cfg_ok = (c->step_mask == STEP_PINS_MASK_GPIOA)
             && (c->dir_mask  == DIR_PINS_MASK_GPIOD);

    c->step_buf    = step_buf;
    c->ring_ticks  = ring_ticks;
    c->half_ticks  = ring_ticks / 2u;
    c->queue       = queue;

    /* Default timing: every axis at the variant ceiling. stepgen.c replaces
     * it through stepgen_configure_axis_rates(). */
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        if (!stepgen_timing_compute(MOTION_STEP_RATE_MAX_HZ, STEPGEN_TICK_HZ,
                                    c->half_ticks, &c->timing[a])) {
            c->cfg_ok = false;
        }
    }
    refresh_any_wide(c);

    stepgen_core_blank(c);
}

void stepgen_core_rewind(stepgen_core_t *c)
{
    c->fill_half_index = 0;
    c->play_half_index = 0;
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->axis[a].block_until_tick = 0u;
        c->axis[a].has_last_step    = 0u;
        c->axis[a].hi_left          = 0u;
        c->axis[a].armed            = 0u;
        c->axis[a].debt             = 0;
        c->axis[a].steps_in_half[0] = 0;
        c->axis[a].steps_in_half[1] = 0;
    }
}

void stepgen_core_blank(stepgen_core_t *c)
{
    const uint32_t iw = stepgen_core_step_idle_word(c);
    for (uint32_t i = 0; i < c->ring_ticks; i++) {
        c->step_buf[i] = iw;
    }
}

void stepgen_core_abort(stepgen_core_t *c, uint32_t fault_bits)
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->axis[a].inc              = 0;
        c->axis[a].dir_sign         = 0;
        c->axis[a].armed            = 0;
        c->axis[a].hi_left          = 0u;
        c->axis[a].has_last_step    = 0u;
        c->axis[a].debt             = 0;
        c->axis[a].steps_in_half[0] = 0;
        c->axis[a].steps_in_half[1] = 0;
    }
    c->seg_valid         = false;
    c->seg_pending_valid = false;
    c->seg_remaining     = 0;
    c->moving            = false;
    c->faults       |= fault_bits;
    if (c->queue != NULL) {
        msq_flush(c->queue);
    }
    stepgen_core_blank(c);
}

/* ---------------------------------------------------------------------- */
/* ADR-006 play-time DIR write                                             */
/* ---------------------------------------------------------------------- */

bool stepgen_core_take_dir_write(stepgen_core_t *c, uint32_t logical_index,
                                 uint32_t *bsrr)
{
    bool any = false;

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        stepgen_axis_t *ax = &c->axis[a];
        if (ax->armed && ax->armed_half == logical_index) {
            ax->dir_level = ax->armed_level;
            ax->dir_known = 1u;
            ax->armed     = 0u;
            any           = true;
        }
    }
    if (any) {
        *bsrr = stepgen_core_dir_word(c);
    }
    c->play_half_index = logical_index;
    return any;
}

/* ---------------------------------------------------------------------- */
/* Segment loading and reversal arming                                     */
/* ---------------------------------------------------------------------- */

/**
 * Apply a new segment's rates, arming any required DIR change.
 *
 * ADR-006, fill time: the reversal targets the half currently being filled
 * if its leading guard ticks are still free, otherwise the next one. Either
 * way the axis emits no STEP until guard_ticks into the target half, and
 * this function never touches GPIOD - doing so here would flip the pin
 * while the previous half is still autonomously playing, which is the exact
 * hazard the two-stage mechanism exists to avoid.
 *
 * ADR-018 adds the trailing window: the target is pushed to a later half
 * until the last pulse of this axis started at least trail_ticks + 1 ticks
 * before the target half begins. The axis is silent from at_tick on, so
 * that last pulse is the one already in the ring.
 */
bool stepgen_core_reversal_armed(const stepgen_core_t *c)
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        if (c->axis[a].armed) { return true; }
    }
    return false;
}

/** The DIR level axis @p a needs for the rate in @p seg, or -1 if the rate
 *  is zero and the line may stay where it is. */
static int wanted_dir_level(const stepgen_core_t *c, const motion_segment_t *seg,
                            uint32_t a)
{
    const motion_rate_q32_t r = seg->rate[a];
    if (r == 0) {
        return -1;
    }
    const bool positive = (r > 0);
    return c->axis_cfg[a].dir_invert ? (positive ? 0 : 1) : (positive ? 1 : 0);
}

/**
 * True if applying @p seg would have to overwrite a reversal that is armed
 * but not yet written to GPIOD. The armed slot is depth one (ADR-006), so
 * the caller holds the segment back rather than discarding the pending
 * direction change - discarding it would run the axis the wrong way.
 */
static bool conflicts_with_armed(const stepgen_core_t *c,
                                 const motion_segment_t *seg)
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const stepgen_axis_t *ax = &c->axis[a];
        if (!ax->armed) {
            continue;
        }
        const int want = wanted_dir_level(c, seg, a);
        if (want >= 0 && (uint8_t)want != ax->armed_level) {
            return true;
        }
    }
    return false;
}

static void apply_segment(stepgen_core_t *c, uint32_t at_tick)
{
    const uint32_t fill_start = half_start_tick(c, c->fill_half_index);

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        stepgen_axis_t *ax = &c->axis[a];
        const motion_rate_q32_t r = c->cur_seg.rate[a];
        const int8_t new_sign = (r > 0) ? (int8_t)1 : ((r < 0) ? (int8_t)-1 : (int8_t)0);

        ax->inc = abs_rate(r);
        if (ax->inc > c->timing[a].max_inc) {
            ax->inc = c->timing[a].max_inc;     /* the rounding LSB */
        }

        if (new_sign == 0) {
            ax->dir_sign = 0;       /* rate zero: leave DIR where it is */
            continue;
        }

        const uint8_t want = c->axis_cfg[a].dir_invert
                           ? (uint8_t)(new_sign < 0)
                           : (uint8_t)(new_sign > 0);
        ax->dir_sign = new_sign;

        /* The accumulator holds progress towards the next step in the old
         * direction. Seen from the new one it is the distance still to go,
         * so it is mirrored; left as it was, each reversal moved the axis'
         * zero by up to two steps, and the errors added up. */
        if (ax->phase_sign != 0 && ax->phase_sign != new_sign) {
            ax->phase = ~ax->phase;
            ax->debt  = -ax->debt;
        }
        ax->phase_sign = new_sign;

        if (ax->dir_known && want == ax->dir_level && !ax->armed) {
            continue;                           /* no reversal, no guard */
        }
        if (ax->armed && ax->armed_level == want) {
            continue;                           /* already arming this way */
        }

        /* Queue depth one (ADR-006): if a reversal is already armed, the
         * new one must wait for it, so target the following half. */
        uint32_t target = c->fill_half_index;
        if (at_tick != fill_start || ax->armed) {
            target = c->fill_half_index + 1u;   /* leading guard already spent */
        }

        /* Trailing quiet window (ADR-018). `age` is how long ago the last
         * pulse started; a pulse older than 2^31 ticks is treated as none,
         * which also keeps the distance below inside int32 range. The loop
         * runs at most twice: trail_ticks + 1 <= half_ticks by validation. */
        if (ax->has_last_step) {
            const uint32_t age = at_tick - ax->last_step_tick;
            if (age < 0x80000000u) {
                const int64_t need = (int64_t)c->timing[a].trail_ticks + 1;
                int64_t dist = (int64_t)(int32_t)(half_start_tick(c, target) - at_tick)
                             + (int64_t)age;
                while (dist < need) {
                    target++;
                    dist += (int64_t)c->half_ticks;
                }
            }
        }

        ax->armed            = 1u;
        ax->armed_level      = want;
        ax->armed_half       = target;
        ax->block_until_tick = half_start_tick(c, target) + c->timing[a].guard_ticks;
    }
}

typedef enum { SEG_LOADED, SEG_STALLED, SEG_NONE } seg_result_t;

static seg_result_t next_segment(stepgen_core_t *c, uint32_t at_tick)
{
    motion_segment_t seg;
    bool have;

    if (c->seg_pending_valid) {
        seg  = c->seg_pending;
        have = true;
    } else {
        have = (c->queue != NULL) && msq_pop(c->queue, &seg);
    }

    if (have) {
        if (!stepgen_core_segment_ok(c, &seg)) {
            c->seg_pending_valid = false;
            c->faults |= STEPGEN_FAULT_BAD_SEGMENT;
            return SEG_NONE;
        }
        if (conflicts_with_armed(c, &seg)) {
            /* Hold it until the armed reversal is realized at the next
             * half-boundary. At most one half-period of delay. */
            c->seg_pending       = seg;
            c->seg_pending_valid = true;
            return SEG_STALLED;
        }
        c->seg_pending_valid = false;
        c->cur_seg       = seg;
        c->seg_remaining = seg.duration_ticks;
        c->seg_valid     = true;
        c->last_seq      = seg.seq;
        c->segments_consumed++;
        apply_segment(c, at_tick);
        c->moving = false;
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            if (c->axis[a].inc != 0u) { c->moving = true; break; }
        }
        return SEG_LOADED;
    }

    /* Queue empty. Starving while moving is a COMMAND-STREAM fault: the
     * engine reports it and emits nothing further. ADR-010 fixes the
     * reaction (hold position, drives stay enabled); the core only reports,
     * the facade applies the policy. */
    if (c->moving) {
        c->faults     |= STEPGEN_FAULT_SEGMENT_STARVED;
        c->starved_now = true;
        c->moving      = false;
    }
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->axis[a].inc      = 0;
        c->axis[a].dir_sign = 0;
    }
    c->seg_valid = false;
    return SEG_NONE;
}

/* ---------------------------------------------------------------------- */
/* STEP waveform emission                                                  */
/*                                                                          */
/* One pass builds the GPIOA word for each tick in registers and stores it  */
/* once. An earlier per-axis formulation that OR-ed into a pre-blanked      */
/* buffer compiled to roughly 8 Cortex-M4 cycles per axis per tick - about  */
/* 95% of a 168 MHz core at the original 4 MHz tick, which fails the CPU-  */
/* headroom requirement of Docs/MOTION-ENGINE.md §19. This form removes the */
/* read-modify-write, the blanking pass, and all per-tick bookkeeping.      */
/*                                                                          */
/* On Cortex-M4 the hot loop is a single inline-asm block (see below); the */
/* portable C loop is the reference and the fallback. Cycle figures quoted  */
/* in comments and docs are ESTIMATES from the generated code until HV-04   */
/* measures them on the board.                                              */
/* ---------------------------------------------------------------------- */

static void emit_run(stepgen_core_t *c, uint32_t abs0, uint32_t at,
                     uint32_t n, const uint32_t eff[MOTION_AXIS_COUNT],
                     uint32_t phalf)
{
    stepgen_axis_t *const ax = c->axis;

    /* Compile-time constant, not a struct read: it encodes as a Thumb-2
     * modified immediate, keeping one more value out of the register
     * budget. stepgen_core_init() asserts the configured mask matches. */
    const uint32_t idle = ((uint32_t)STEP_PINS_MASK_GPIOA) << 16;
    uint32_t *const buf = c->step_buf + at;

    uint32_t px = ax[MOTION_AXIS_X].phase, py = ax[MOTION_AXIS_Y].phase;
    uint32_t pz = ax[MOTION_AXIS_Z].phase, pA = ax[MOTION_AXIS_A].phase;
    uint32_t pB = ax[MOTION_AXIS_B].phase;

    const uint32_t ix = eff[MOTION_AXIS_X], iy = eff[MOTION_AXIS_Y];
    const uint32_t iz = eff[MOTION_AXIS_Z], iA = eff[MOTION_AXIS_A];
    const uint32_t iB = eff[MOTION_AXIS_B];

    const uint32_t s0[MOTION_AXIS_COUNT] = { px, py, pz, pA, pB };

#if STEPGEN_USE_ASM
    /* One asm statement holds the whole loop, all five axes and the loop
     * control, so the carry flag never has to survive between two asm
     * statements (the compiler may schedule flag-clobbering code between
     * them) and the allocator sees a fixed set of 13 live registers it can
     * always satisfy: no stack spills at any optimisation level.
     *
     * Per axis: `adds p, p, inc` adds and leaves the carry in C; `adcs b, b,
     * b` then computes b = 2*b + C. Highest pin first, so X ends in bit 0.
     * b is re-seeded each tick with SEED = idle >> (STEP_X_PIN + 5): the five
     * doublings shift it up by 5 and the final `lsls #STEP_X_PIN` by another
     * STEP_X_PIN, which lands it exactly on `idle` (the BSRR reset bits of
     * the five STEP pins, bits 24..28), while the five carries end up at
     * bits 8..12 = the BSRR set bits of the axes that stepped. So b is the
     * finished BSRR word: one store, zero cross-axis skew (ADR-005). SEED
     * (0xF800) fits MOVW's 16-bit immediate.
     *
     * Two ticks per iteration (loop overhead is amortised over twice the
     * work); an odd n is handled by one tick executed before the loop.
     * Behaviour is bit-exact with the C loop below; Tests/test_emit_arm.c
     * proves that on a Cortex-M4 model (`make test-arm`). */
#define STEPGEN_SEED ((((uint32_t)STEP_PINS_MASK_GPIOA) << 16) >> (STEP_X_PIN + 5u))
    _Static_assert((STEPGEN_SEED << (STEP_X_PIN + 5u)) == (((uint32_t)STEP_PINS_MASK_GPIOA) << 16),
                   "STEPGEN_SEED must reproduce the idle BSRR word exactly");
    _Static_assert(STEPGEN_SEED <= 0xFFFFu, "STEPGEN_SEED must fit MOVW");
#define STEPGEN_TICK_ASM                                                    \
        "movw   %[b], %[seed]\n\t"                                          \
        "adds   %[pB], %[pB], %[iB]\n\t" "adcs   %[b], %[b], %[b]\n\t"      \
        "adds   %[pA], %[pA], %[iA]\n\t" "adcs   %[b], %[b], %[b]\n\t"      \
        "adds   %[pz], %[pz], %[iz]\n\t" "adcs   %[b], %[b], %[b]\n\t"      \
        "adds   %[py], %[py], %[iy]\n\t" "adcs   %[b], %[b], %[b]\n\t"      \
        "adds   %[px], %[px], %[ix]\n\t" "adcs   %[b], %[b], %[b]\n\t"      \
        "lsls   %[b], %[b], %[sh]\n\t"                                      \
        "str    %[b], [%[p]], #4\n\t"
#define STEPGEN_ASM_OPERANDS_OUT                                            \
        [b] "=&r" (b), [p] "+r" (p),                                        \
        [px] "+r" (px), [py] "+r" (py), [pz] "+r" (pz),                     \
        [pA] "+r" (pA), [pB] "+r" (pB)
#define STEPGEN_ASM_OPERANDS_IN                                             \
        [ix] "r" (ix), [iy] "r" (iy), [iz] "r" (iz),                        \
        [iA] "r" (iA), [iB] "r" (iB),                                       \
        [seed] "i" (STEPGEN_SEED), [sh] "i" (STEP_X_PIN)

    (void)idle;                 /* folded into SEED in this path */
    uint32_t *p = buf;
    uint32_t *const end = buf + n;
    uint32_t b;

    if ((n & 1u) != 0u) {
        __asm__ volatile (STEPGEN_TICK_ASM
            : STEPGEN_ASM_OPERANDS_OUT
            : STEPGEN_ASM_OPERANDS_IN
            : "cc", "memory");
    }
    if (p != end) {
        __asm__ volatile (
            "1:\n\t"
            STEPGEN_TICK_ASM
            STEPGEN_TICK_ASM
            "cmp    %[p], %[end]\n\t"
            "bne    1b\n\t"
            : STEPGEN_ASM_OPERANDS_OUT
            : STEPGEN_ASM_OPERANDS_IN, [end] "r" (end)
            : "cc", "memory");
    }
#undef STEPGEN_ASM_OPERANDS_IN
#undef STEPGEN_ASM_OPERANDS_OUT
#undef STEPGEN_TICK_ASM
#undef STEPGEN_SEED
#else
    /* Portable reference loop (host builds, other cores, STEPGEN_NO_ASM). */
    for (uint32_t k = 0; k < n; k++) {
        uint32_t b;
        uint32_t q;

        /* Highest pin first, so the last axis shifted in lands in bit 0.
         * `b = b + b + carry` is a single ADC-class operation and needs no
         * per-axis bit constant, because PA8..PA12 are consecutive. */
        q = pB + iB; b = (uint32_t)(q < pB);         pB = q;
        q = pA + iA; b = b + b + (uint32_t)(q < pA); pA = q;
        q = pz + iz; b = b + b + (uint32_t)(q < pz); pz = q;
        q = py + iy; b = b + b + (uint32_t)(q < py); py = q;
        q = px + ix; b = b + b + (uint32_t)(q < px); px = q;

        buf[k] = (b << STEP_X_PIN) | idle;
    }
#endif

    ax[MOTION_AXIS_X].phase = px; ax[MOTION_AXIS_Y].phase = py;
    ax[MOTION_AXIS_Z].phase = pz; ax[MOTION_AXIS_A].phase = pA;
    ax[MOTION_AXIS_B].phase = pB;

    const uint32_t s1[MOTION_AXIS_COUNT] = { px, py, pz, pA, pB };

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const uint32_t inc = eff[a];
        if (inc == 0u) {
            continue;
        }
        /* Step count in closed form: the accumulator is linear, so the
         * number of carries over n ticks is exactly the high word of
         * (phase_at_start + inc*n) - the same arithmetic the loop just
         * performed, so it cannot drift from the emitted waveform, and it
         * costs nothing per tick. */
        const uint64_t total = (uint64_t)s0[a] + (uint64_t)inc * (uint64_t)n;
        const int32_t  steps = (int32_t)(uint32_t)(total >> 32);
        if (steps == 0) {
            continue;
        }
        /* Tick of the last carry (ADR-018 trailing window). Right after a
         * carry the accumulator is below inc, and every later tick adds inc
         * without wrapping, so the final phase divided by inc is exactly
         * the number of ticks since that carry. One division per axis per
         * run, nothing in the per-tick loop. */
        ax[a].last_step_tick = abs0 + n - 1u - (s1[a] / inc);
        ax[a].has_last_step  = 1u;
        const int32_t sgn = (ax[a].dir_sign < 0) ? -steps : steps;
        ax[a].steps_in_half[phalf] += sgn;
        ax[a].pos_planned          += sgn;
    }
}

/* ---------------------------------------------------------------------- */

/* OR @p bit into the @p cnt words from @p x. */
static inline __attribute__((always_inline))
void or_words(uint32_t *x, uint32_t cnt, uint32_t bit)
{
    if ((cnt & 1u) != 0u) {
        *x++ |= bit;
    }
    /* In pairs: two loads and two stores back to back pipeline. */
    for (cnt >>= 1u; cnt != 0u; cnt--) {
        const uint32_t a = x[0], b = x[1];
        x[0] = a | bit;
        x[1] = b | bit;
        x += 2;
    }
}

/* The per-pulse loop, with @p k = width - 1 words to add to each pulse.
 * Inlined once per constant k below, so that the narrow widths (the ones
 * with the most pulses) have no inner loop at all. */
static inline __attribute__((always_inline))
uint32_t widen_k(uint32_t *buf, uint32_t n, uint32_t inc, uint32_t phase0,
                 uint32_t k, uint32_t bit)
{
    uint32_t i = ~phase0 / inc;                 /* tick of the first carry */
    if (i >= n) {
        return 0u;
    }
    uint32_t p = phase0 + inc * (i + 1u);       /* phase right after it */

    /* Carries are q or q + 1 ticks apart, with no further division. */
    const uint32_t q    = UINT32_MAX / inc;
    const uint32_t qinc = q * inc;
    /* Clamped so that i cannot overflow; >= n means "past the run" anyway. */
    const uint32_t step = (q < n) ? q : n;

    /* Pulses lying wholly inside the run. */
    while (i + k < n) {
        or_words(buf + i + 1u, k, bit);
        const uint32_t t = p + qinc;
        const uint32_t late = (t >= p) ? 1u : 0u;   /* q + 1 ticks, not q */
        p = (late != 0u) ? t + inc : t;
        i += step + late;
    }

    /* At most one more, cut by the end of the run. */
    if (i >= n) {
        return 0u;
    }
    or_words(buf + i + 1u, n - i - 1u, bit);
    return i + k + 1u - n;
}

/**
 * Widen one axis pulse by pulse: the DDA is linear, so the tick of every
 * carry follows from the phase and no word has to be searched. @p phase0 is
 * the accumulator before these @p n ticks, @p w the width in ticks (>= 2).
 * Returns the high ticks still owed after the run. Kept out of line so that
 * the loop has the registers to itself.
 */
static __attribute__((noinline))
uint32_t widen_pulses(uint32_t *buf, uint32_t n, uint32_t inc, uint32_t phase0,
                      uint32_t w, uint32_t bit)
{
    if (w == 2u) {
        return widen_k(buf, n, inc, phase0, 1u, bit);
    }
    if (w == 3u) {
        return widen_k(buf, n, inc, phase0, 2u, bit);
    }
    return widen_k(buf, n, inc, phase0, w - 1u, bit);
}

/**
 * ADR-018: widen the one-tick pulses of every axis whose width is more than
 * one tick, over the freshly emitted words [at, at + n) of the ring.
 *
 * emit_run() puts the set bit of a stepping axis in exactly one word. Here
 * the set bit is repeated in the following width_ticks - 1 words. BSRR
 * gives set priority over reset, so the repeat simply holds the pin high,
 * and the first word without it resets the pin as before: the waveform
 * stays self-clearing. A pulse that runs past the end of the run is owed to
 * the next fill (hi_left), which is also what carries it across a ring
 * half. The rate cap guarantees the low time after a pulse is at least as
 * long as the pulse, so two widened pulses never merge.
 *
 * The words are not searched for the pulses: the DDA is linear, so the tick
 * of every carry follows from the phase. Searching cost about 10,000 cycles
 * per wide axis and half (HV-60d: 29,913 of 43,008 cycles).
 */
static void widen_run(stepgen_core_t *c, uint32_t at, uint32_t n,
                      const uint32_t eff[MOTION_AXIS_COUNT])
{
    uint32_t *const buf = c->step_buf + at;

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const uint32_t w = c->timing[a].width_ticks;
        if (w <= 1u) {
            continue;
        }
        stepgen_axis_t *const ax = &c->axis[a];
        const uint32_t bit = c->axis_cfg[a].step_bit;

        for (uint32_t j = 0u; ax->hi_left != 0u && j < n; j++) {  /* carry-in */
            buf[j] |= bit;
            ax->hi_left--;
        }

        const uint32_t inc = eff[a];
        if (inc == 0u) {
            continue;
        }
        /* emit_run() has already advanced the accumulator over these n
         * ticks. Tick i carries when the phase wraps on its (i+1)th add. */
        const uint32_t owed = widen_pulses(buf, n, inc, ax->phase - inc * n,
                                           w, bit);
        if (owed != 0u) {
            ax->hi_left = owed;     /* a new pulse: any older one is over */
        }
    }
}

/**
 * Rate to add to a moving axis (negative: to take away) so that it repays
 * what it owes, at no more than twice its speed and never above its cap.
 * Shortens @p k so that the run cannot repay more than is owed.
 */
static int64_t plan_repay(const stepgen_core_t *c, uint32_t a, uint32_t inc,
                          uint32_t *k)
{
    const int64_t  debt = c->axis[a].debt;
    const bool     owes = (debt > 0);
    const uint64_t mag  = owes ? (uint64_t)debt : (uint64_t)-debt;
    uint32_t b = inc;

    if (owes && b > c->timing[a].max_inc - inc) {
        b = c->timing[a].max_inc - inc;     /* nothing at the cap itself */
    }
    if ((uint64_t)b > mag) {
        b = (uint32_t)mag;
    }
    if (b == 0u) {
        return 0;
    }
    if (mag < (uint64_t)b * *k) {
        *k = (uint32_t)(mag / b);
    }
    return owes ? (int64_t)b : -(int64_t)b;
}

/**
 * Trailing quiet window (ADR-018), reserved BEFORE the pulses are written.
 *
 * apply_segment() can only choose a target half for pulses that are already
 * in the ring: if a reversing segment starts on (or just before) a half
 * boundary, the last pulse is too close and the whole reversal slips by a
 * half, idling the axis for half_ticks. So when the current segment ends
 * within trail_ticks of this half's boundary and the next one reverses the
 * axis, the axis stops trail_ticks before that boundary instead.
 *
 * @param rel_boundary  ticks from the start of this run to the half boundary.
 * @param[out] stop     per axis: ticks from the start of this run after which
 *                      the axis must not start a pulse; UINT32_MAX if none.
 *
 * Purely an optimisation of where the axis goes quiet: the hold time is
 * still enforced by apply_segment() whatever this function does.
 */
static void plan_quiet_stop(const stepgen_core_t *c, uint32_t rel_boundary,
                            uint32_t stop[MOTION_AXIS_COUNT])
{
    motion_segment_t next;

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) { stop[a] = UINT32_MAX; }

    if (c->seg_remaining > rel_boundary || c->queue == NULL
        || !msq_peek(c->queue, &next)) {
        return;                 /* segment outlives this half, or unknown */
    }
    const uint32_t short_by = rel_boundary - c->seg_remaining;

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const stepgen_axis_t *ax = &c->axis[a];
        const uint32_t q = c->timing[a].trail_ticks;
        const int want = wanted_dir_level(c, &next, a);
        if (want < 0 || !ax->dir_known || short_by >= q) {
            continue;
        }
        const uint8_t level = ax->armed ? ax->armed_level : ax->dir_level;
        if ((uint8_t)want != level) {
            stop[a] = (rel_boundary > q) ? rel_boundary - q : 0u;
        }
    }
}

void stepgen_core_fill_half(stepgen_core_t *c, uint32_t phalf,
                            uint32_t logical_index)
{
    const uint32_t start = phalf * c->half_ticks;
    const uint32_t n     = c->half_ticks;
    uint32_t eff[MOTION_AXIS_COUNT];

    c->fill_half_index = logical_index;
    const uint32_t abs_start = half_start_tick(c, logical_index);

    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->axis[a].steps_in_half[phalf] = 0;
        /* A guard that has expired is brought up to date. tick_ge() is only
         * good for 2^31 ticks (18 minutes at 2 MHz); an older value reads
         * as being in the future and the axis stops moving. */
        if (!tick_ge(c->axis[a].block_until_tick, abs_start + 1u)) {
            c->axis[a].block_until_tick = abs_start;
        }
    }

    uint32_t done = 0;
    while (done < n) {
        const uint32_t t0 = abs_start + done;

        if (!c->seg_valid || c->seg_remaining == 0u) {
            c->starved_now = false;
            const seg_result_t r = next_segment(c, t0);
            if (r != SEG_LOADED) {
                /* Idle, stalled behind an armed reversal, or starved: emit
                 * silent ticks for the rest of the half. Only starvation
                 * is a fault; a stall is normal flow control. */
                const uint32_t rest = n - done;
                for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) { eff[a] = 0u; }
                emit_run(c, t0, start + done, rest, eff, phalf);
                if (c->any_wide) {
                    widen_run(c, start + done, rest, eff);
                }
                if (c->starved_now) {
                    c->starved_ticks += rest;
                    c->starved_now    = false;
                }
                done = n;
                break;
            }
            continue;               /* re-evaluate with the new segment */
        }

        uint32_t k = n - done;
        if (k > c->seg_remaining) {
            k = c->seg_remaining;
        }

        /* A DIR guard pauses one axis for a few ticks. Rather than testing
         * it inside the hot loop, the run is cut at the tick the guard
         * expires and the axis runs at zero rate until then - which also
         * freezes its accumulator. The segment's time runs on, so what the
         * axis should have moved is owed, and repaid once it moves again. */
        uint32_t stop[MOTION_AXIS_COUNT];
        plan_quiet_stop(c, n - done, stop);

        uint32_t held = 0u;             /* bit a: axis a is silent for DIR */
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            stepgen_axis_t *ax = &c->axis[a];
            if (ax->inc != 0u && tick_ge(ax->block_until_tick, t0 + 1u)) {
                const uint32_t until = ax->block_until_tick - t0;
                eff[a] = 0u;
                held  |= 1u << a;
                if (until < k) { k = until; }
            } else if (stop[a] == 0u) {
                eff[a] = 0u;            /* quiet ahead of a reversal */
                held  |= 1u << a;
            } else {
                eff[a] = ax->inc;
                if (ax->inc != 0u && stop[a] < k) { k = stop[a]; }
            }
        }

        int64_t extra[MOTION_AXIS_COUNT] = {0};
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            if (c->axis[a].debt != 0 && eff[a] != 0u) {
                extra[a] = plan_repay(c, a, eff[a], &k);
                eff[a]   = (uint32_t)((int64_t)eff[a] + extra[a]);
            }
        }

        emit_run(c, t0, start + done, k, eff, phalf);
        if (c->any_wide) {
            widen_run(c, start + done, k, eff);
        }

        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            stepgen_axis_t *ax = &c->axis[a];
            if ((held & (1u << a)) != 0u) {
                const int64_t max = (int64_t)STEPGEN_DIR_DEBT_MAX_STEPS << 32;
                ax->debt += (int64_t)((uint64_t)ax->inc * k);
                if (ax->debt > max) { ax->debt = max; }
            } else {
                ax->debt -= extra[a] * (int64_t)k;
            }
        }

        c->seg_remaining -= k;
        done             += k;
    }
}

void stepgen_core_commit_half(stepgen_core_t *c, uint32_t phalf)
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        c->axis[a].pos_output        += c->axis[a].steps_in_half[phalf];
        c->axis[a].steps_in_half[phalf] = 0;
    }
}
