/**
 * @file    stepgen.h
 * @brief   STEP/DIR motion engine facade.
 *
 * The only interface the rest of the firmware - and, from Phase 3, the UDP
 * protocol layer - may use. Nothing above this line touches a timer, a DMA
 * stream or a GPIO register.
 */
#ifndef STEPGEN_H
#define STEPGEN_H

#include "motion_types.h"
#include "motion_segment_queue.h"
#include "stepgen_core.h"      /* stepgen_axis_timing_t */

/** Initialise engine and hardware. Ends in SAFE_IDLE with drives disabled. */
bool stepgen_init(void);

/**
 * Set the maximum STEP rate of every axis individually (ADR-018).
 *
 * This one call decides three things, all derived from the rates:
 *
 *   - the engine base tick: tick = 2 x the FASTEST axis. The refill cost is
 *     proportional to the tick rate, not to how fast an axis is commanded
 *     to move, so a machine that never needs the full ceiling should say
 *     so here and get the CPU back:
 *
 *         fastest axis   tick      refill cost (relative to the 1 MHz ceiling)
 *         1 MHz          2 MHz     1.00   <- the STM32F407xx variant ceiling
 *         500 kHz        1 MHz     0.50
 *         250 kHz        500 kHz   0.25
 *
 *   - for every axis, the STEP pulse width and the DIR setup and hold
 *     times: width = half the shortest period, setup = hold = the shortest
 *     period, each within the bounds in cnc_motion_config.h. A slower
 *     axis gets wider pulses and longer setup/hold. See
 *     stepgen_get_axis_timing() for the resulting numbers.
 *
 *   - the largest rate a segment may command on that axis: a segment above
 *     it is rejected by stepgen_submit_segment().
 *
 * Only exact integer dividers of the timer clock are accepted, so no
 * commanded feed rate ever carries a systematic divider error. Rejected
 * (and nothing changed) if any rate is 0 or above MOTION_STEP_RATE_MAX_HZ,
 * if the engine is not in SAFE_IDLE, or if the spread between the fastest
 * and slowest axis is so large that the DIR windows of the slow axis would
 * not fit in half a ring (roughly 100:1 at the default ring).
 */
bool stepgen_configure_axis_rates(const uint32_t max_rate_hz[MOTION_AXIS_COUNT]);

/** Same maximum for all five axes. Kept for the pre-ADR-018 callers. */
bool stepgen_configure_max_rate(uint32_t max_step_rate_hz);

/** The derived timing of one axis (ADR-018). False for a bad axis. */
bool stepgen_get_axis_timing(uint32_t axis, stepgen_axis_timing_t *out);

/** Configured maximum STEP rate of one axis, 0 for a bad axis. */
uint32_t stepgen_axis_max_rate_hz(uint32_t axis);

/** Rate of the FASTEST axis (= tick / 2), the ceiling a rate is clamped to. */
uint32_t stepgen_max_rate_hz(void);

/** SAFE_IDLE -> READY: energise the drives. */
bool stepgen_enable_drives(void);

/** READY -> SAFE_IDLE: de-energise the drives so the engine can be
 *  reconfigured. Refused while the timebase runs. */
bool stepgen_disable_drives(void);

/** READY -> RUNNING: start the timebase. */
bool stepgen_start(void);

/** RUNNING -> READY: stop at the next tick boundary, drives stay enabled. */
void stepgen_stop(void);

/** Interrupt-safe latching emergency stop. Callable from the E-STOP handler. */
void stepgen_emergency_stop(void);

/**
 * Only the pin writes of the emergency stop: timebase off, STEP low, EN
 * disabled. For a handler that has something else to switch off before the
 * engine's bookkeeping, which takes tens of microseconds. It latches nothing:
 * stepgen_emergency_stop() must follow before the handler returns.
 */
void stepgen_emergency_halt(void);

/**
 * Explicit fault clear (ADR-010: recovery is never automatic).
 * Cannot clear EMERGENCY_STOP - that is structurally distinct and needs
 * stepgen_clear_emergency_stop().
 */
bool stepgen_clear_fault(void);

/**
 * Physical E-STOP release interlock.
 *
 * The engine owns the STEP/DIR pins, not the input pins, so it cannot see
 * PE2. ADR-010 nonetheless requires that EMERGENCY_STOP only ever clear
 * once the physical input has actually been released, so the safety
 * subsystem (M3) hands the engine that question as a predicate and
 * safety_input_init() registers it. Returning false blocks the clear.
 *
 * With no gate registered there is no physical interlock and a clear
 * succeeds on the state machine alone - which is the host test suite's
 * configuration, and is why the on-target self-test HV-40 checks that a
 * gate really is registered on a real board.
 */
typedef bool (*stepgen_estop_gate_t)(void);
void stepgen_set_estop_gate(stepgen_estop_gate_t gate);

/** True if an E-STOP gate is registered. Used by the on-target self-test. */
bool stepgen_has_estop_gate(void);

/** Explicit E-STOP reset. Only legal once the physical input has released. */
bool stepgen_clear_emergency_stop(void);

/** Queue a motion segment. False if invalid, or the queue is full. */
bool stepgen_submit_segment(const motion_segment_t *seg);

/** Free slots - the protocol layer's backpressure input (ADR-008). */
uint32_t stepgen_queue_free(void);

void stepgen_get_status(stepgen_status_t *out);
uint32_t stepgen_tick_hz(void);

/** Convert a step rate in Hz to the Q32 increment. Saturates at the
 *  configured maximum step rate (stepgen_max_rate_hz()). */
motion_rate_q32_t stepgen_rate_from_hz(double hz);

/** Ring-boundary worker. Invoked by the port's DMA HT/TC interrupt. */
void stepgen_on_boundary(uint32_t phalf);

/** Reported by the port when a refill deadline was provably missed. */
void stepgen_on_overrun(void);

/** Base address of the ring, for the HV-04 placement check. */
uint32_t *stepgen_debug_buffer_base(void);

#endif /* STEPGEN_H */
