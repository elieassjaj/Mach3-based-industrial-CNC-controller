/**
 * @file    stepgen_core.h
 * @brief   Portable, hardware-independent STEP/DIR waveform generator.
 *
 * Turns a stream of motion segments into the exact sequence of 32-bit
 * GPIOA BSRR words the DMA will push, one word per base tick, plus the
 * armed-direction bookkeeping ADR-006 requires. It contains no STM32, HAL,
 * CMSIS or register knowledge, which is what makes it unit-testable on a
 * host and what keeps the Phase 2/3 network layers independent of it.
 *
 * Waveform contract (Docs/MOTION-ENGINE.md §4, §5, §7, §10):
 *
 *   - Every word written to GPIOA->BSRR is
 *         (set bits of the axes stepping this tick)
 *       | (reset bits of all five STEP pins, in BSRR[31:16])
 *     BSRR gives BS priority over BR for the same pin, so one write both
 *     raises the stepping axes and lowers the rest. The waveform is
 *     self-clearing: every word carries the reset bits of all five STEP
 *     pins, so a pulse can never latch high if the CPU stalls.
 *
 *   - A pulse is width_ticks words wide (ADR-018). The DDA still produces a
 *     one-tick event; widen_run() repeats the set bit over the following
 *     width_ticks - 1 words (the repeat is harmless: BS has priority, the
 *     pin is simply held). width_ticks is 1 for an axis whose maximum rate
 *     is tick/2, which is the case the tick itself is derived from, and the
 *     portable/asm emission loop is then the only code that runs.
 *
 *   - Rate magnitude is clamped per axis to its configured maximum (and
 *     globally to 2^31 = tick/2). The width is chosen as half the shortest
 *     period, so every pulse is followed by at least as long a low time:
 *     500 ns high / 500 ns low at the 1 MHz ceiling (2 MHz tick, ADR-017),
 *     2.5 us / 2.5 us for a 200 kHz axis (ADR-018).
 *
 *   - All five STEP pins are on GPIOA (ADR-005), so a multi-axis tick is a
 *     single bus cycle with no cross-port skew whatsoever.
 *
 * DIR (ADR-006) is NOT in the DMA stream. A reversal is *armed* while the
 * target half is being filled, and the GPIOD write happens at *play time*,
 * as the first action of the boundary interrupt for that half. Two windows
 * keep the DIR edge away from the STEP edges (ADR-018, per axis):
 *
 *   - a LEADING guard of guard_ticks at the start of the target half, which
 *     buys the setup margin even when the write is late by up to the
 *     STEPGEN_DIR_LATENCY_NS budget, and
 *   - a TRAILING quiet window of trail_ticks before the half boundary in
 *     which no pulse may start, which buys the hold margin without relying
 *     on the (short, load-dependent) software latency. The target half is
 *     chosen so that window is free; this may defer a reversal by one more
 *     half.
 *
 * Setup is measured from the DIR change to the next STEP rising edge, hold
 * from the FALLING edge of the last pulse to the DIR change (the strictest
 * reading: a driver that samples DIR on the rising edge is satisfied too).
 */
#ifndef STEPGEN_CORE_H
#define STEPGEN_CORE_H

#include "motion_types.h"
#include "motion_segment_queue.h"

/**
 * Derived STEP/DIR timing of one axis (ADR-018), all in base ticks of the
 * tick it was computed for. Produced by stepgen_timing_compute().
 */
typedef struct {
    uint32_t max_rate_hz;       /**< the configured per-axis maximum        */
    uint32_t max_inc;           /**< same, as a Q32 increment (<= 2^31)     */
    uint32_t width_ticks;       /**< STEP high time, >= 1                   */
    uint32_t guard_ticks;       /**< g: idle ticks after the DIR write      */
    uint32_t trail_ticks;       /**< q: no pulse START this close before it */
    uint32_t width_ns;          /**< width_ticks in ns (nominal)            */
    uint32_t setup_req_ns;      /**< requested DIR setup                    */
    uint32_t hold_req_ns;       /**< requested DIR hold                     */
    uint32_t setup_min_ns;      /**< guaranteed setup at L = latency budget */
    uint32_t hold_min_ns;       /**< guaranteed hold at L = 0               */
} stepgen_axis_timing_t;

/**
 * The ADR-018 rule. Pure function (no hardware, no state), so the host
 * suite checks it exhaustively.
 *
 * @param max_rate_hz  the axis' configured maximum step rate, > 0
 * @param tick_hz      the base tick the engine will run at
 * @param half_ticks   ring half size, in ticks
 * @return false if the rate is above tick/2, or the guard and trailing
 *         windows together would not fit in one ring half.
 */
bool stepgen_timing_compute(uint32_t max_rate_hz, uint32_t tick_hz,
                            uint32_t half_ticks, stepgen_axis_timing_t *out);

/** Most steps an axis may owe from the time it was held silent for a DIR
 *  change; anything beyond is dropped (and pos_output shows it). */
#define STEPGEN_DIR_DEBT_MAX_STEPS   8

typedef struct {
    uint32_t phase;             /**< DDA accumulator                        */
    uint32_t inc;               /**< |rate|, <= the axis cap                */
    int8_t   dir_sign;          /**< -1 / 0 / +1, commanded motion sign     */
    uint8_t  dir_level;         /**< level currently on the DIR pin         */
    int8_t   phase_sign;        /**< direction phase counts in; 0 = not yet */
    uint8_t  dir_known;         /**< a DIR level has been committed once    */
    uint8_t  armed;             /**< a reversal is armed (queue depth 1)    */
    uint8_t  armed_level;       /**< level to write at the target half      */
    uint32_t armed_half;        /**< logical half index this is armed for   */
    uint32_t block_until_tick;  /**< no STEP before this absolute tick      */
    uint32_t last_step_tick;    /**< absolute tick the last pulse STARTED   */
    uint32_t hi_left;           /**< pulse ticks still owed to the next fill*/
    uint8_t  has_last_step;     /**< last_step_tick is valid                */
    /* Motion commanded but not emitted while held for DIR, in steps Q32,
     * signed in the direction of phase_sign. Repaid while moving. */
    int64_t  debt;
    int64_t  pos_planned;       /**< steps written into the ring (ADR-009)  */
    int64_t  pos_output;        /**< steps the DMA has actually emitted     */
    int32_t  steps_in_half[2];  /**< staged step delta per physical half    */
} stepgen_axis_t;

typedef struct {
    /* Static configuration ------------------------------------------- */
    stepgen_axis_config_t   axis_cfg[MOTION_AXIS_COUNT];
    uint16_t                step_mask;
    uint16_t                dir_mask;
    stepgen_axis_timing_t   timing[MOTION_AXIS_COUNT];
    bool                    any_wide;       /**< some axis has width > 1    */
    bool                    cfg_ok;

    /* DMA ring (owned by the port) ----------------------------------- */
    uint32_t               *step_buf;       /**< [ring_ticks] GPIOA BSRR    */
    uint32_t                ring_ticks;
    uint32_t                half_ticks;

    /* Runtime state ---------------------------------------------------- */
    stepgen_axis_t          axis[MOTION_AXIS_COUNT];
    motion_segment_queue_t *queue;
    motion_segment_t        cur_seg;
    uint32_t                seg_remaining;
    bool                    seg_valid;
    /* A segment popped but not yet applied, because applying it would
     * overwrite a DIR reversal that has been armed and not yet realized.
     * ADR-006 gives each axis an armed slot of depth one, so a second
     * reversal waits for the first rather than replacing it. */
    motion_segment_t        seg_pending;
    bool                    seg_pending_valid;
    uint32_t                fill_half_index; /**< logical index being filled */
    uint32_t                play_half_index; /**< logical index now playing  */
    uint32_t                faults;
    uint32_t                starved_ticks;
    uint32_t                segments_consumed;
    uint32_t                last_seq;
    bool                    moving;
    bool                    starved_now;
} stepgen_core_t;

void stepgen_core_init(stepgen_core_t              *c,
                       const stepgen_axis_config_t *axis_cfg,
                       motion_segment_queue_t      *queue,
                       uint32_t                    *step_buf,
                       uint32_t                     ring_ticks);

bool stepgen_core_validate_segment(const motion_segment_t *seg);

/** validate_segment() plus the per-axis maximum rates (ADR-018). */
bool stepgen_core_segment_ok(const stepgen_core_t *c, const motion_segment_t *seg);

/**
 * Install the derived timing of every axis at once. Only legal while the
 * engine is stopped. Takes effect at the next fill.
 */
void stepgen_core_set_timing(stepgen_core_t *c,
                             const stepgen_axis_timing_t t[MOTION_AXIS_COUNT]);

/** Reset the logical half counters. Only legal while stopped. */
void stepgen_core_rewind(stepgen_core_t *c);

/**
 * Fill the physical half @p phalf, which will play as logical half
 * @p logical_index. Must complete before the DMA reaches it.
 */
void stepgen_core_fill_half(stepgen_core_t *c, uint32_t phalf,
                            uint32_t logical_index);

/** Commit the step counts staged for a physical half once it has played. */
void stepgen_core_commit_half(stepgen_core_t *c, uint32_t phalf);

/**
 * ADR-006 play-time step. Returns true and sets @p bsrr if any axis is
 * armed for logical half @p logical_index, i.e. if GPIOD must be written
 * now. Called as the FIRST action of the boundary interrupt.
 */
bool stepgen_core_take_dir_write(stepgen_core_t *c, uint32_t logical_index,
                                 uint32_t *bsrr);

/** Write the idle (all STEP low) pattern over the whole ring. */
void stepgen_core_blank(stepgen_core_t *c);

/** True while a reversal is armed and not yet written to GPIOD. */
bool stepgen_core_reversal_armed(const stepgen_core_t *c);

/** Immediate stop: drop the queue, zero all rates, blank the ring. */
void stepgen_core_abort(stepgen_core_t *c, uint32_t fault_bits);

/** BSRR word that clears every STEP pin. */
uint32_t stepgen_core_step_idle_word(const stepgen_core_t *c);

/** BSRR word asserting the current DIR levels of all five axes. */
uint32_t stepgen_core_dir_word(const stepgen_core_t *c);

#endif /* STEPGEN_CORE_H */
