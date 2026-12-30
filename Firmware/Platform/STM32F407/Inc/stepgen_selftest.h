/**
 * @file    stepgen_selftest.h
 * @brief   On-target hardware validation for the STEP/DIR generator.
 *
 * These exist so the claims in Docs/MOTION-ENGINE.md §29-§30 can be
 * MEASURED rather than asserted. Each corresponds to a numbered test in
 * Docs/HARDWARE-VALIDATION.md and either self-checks in firmware or drives
 * a stimulus intended for a scope or logic analyser.
 *
 * Nothing in this project may claim the 1 MHz ceiling (STM32F407xx variant,
 * ADR-017) or 3-axis compliance until the relevant test has been run on the
 * real board and its result recorded.
 */
#ifndef STEPGEN_SELFTEST_H
#define STEPGEN_SELFTEST_H

#include <stdint.h>
#include <stdbool.h>

#include "stepgen_core.h"      /* stepgen_axis_timing_t */

typedef enum {
    HV_00_DMA_PATH = 0,     /**< DMA2 really can write GPIOA->BSRR         */
    HV_01_BSRR_PRIORITY,    /**< BSRR set bits win over reset bits         */
    HV_02_TICK_FREQUENCY,   /**< the base tick is exactly the configured tick (2 MHz, ARR = 83) */
    HV_03_SRAM2_PLACEMENT,  /**< the ring really is in SRAM2               */
    HV_04_REFILL_COST,      /**< worst-case refill cycles (DWT)            */
    HV_05_ESTOP_LATENCY,    /**< emergency-stop path duration              */
    HV_06_EN_POLARITY,      /**< EN was never at its enabled level at boot */
    HV_TEST_COUNT
} stepgen_hv_test_t;

typedef struct {
    bool     run;
    bool     pass;
    uint32_t measured;
    uint32_t expected;
} stepgen_hv_result_t;

/** Run every firmware-checkable test. Engine must be initialised, stopped,
 *  and the drives disconnected or unpowered. True only if all pass. */
bool stepgen_selftest_run_all(void);

const stepgen_hv_result_t *stepgen_selftest_results(void);

/* Scope / logic-analyser stimulus. Each queues segments and starts the
 * engine; call stepgen_stop() when the capture is done. */

/* Every stimulus drives each axis at ITS OWN configured maximum rate
 * (ADR-018), so with the default profile they behave exactly as before and
 * with any other profile they stay legal. */

/** Select a per-axis maximum-rate profile (ADR-018). Callable after a
 *  previous stimulus (READY); rejected while the timebase runs. The derived
 *  timing is copied to g_stepgen_stim_timing[] for inspection. */
bool stepgen_stim_set_rates(uint32_t x, uint32_t y, uint32_t z,
                            uint32_t a, uint32_t b);

/** Refresh g_stepgen_stim_timing[] from the engine (no side effects). */
void stepgen_stim_dump_timing(void);

/** Derived width/guard/trailing window of every axis, for the debugger. */
extern stepgen_axis_timing_t g_stepgen_stim_timing[MOTION_AXIS_COUNT];

/** HV-10/11/12: n_axes (1..5) at exactly each axis' configured maximum, continuously. */
bool stepgen_stim_max_rate(uint32_t n_axes, uint32_t seconds);

/** HV-14: Y reversing at its maximum rate, to capture DIR setup/hold. */
bool stepgen_stim_dir_reversal(uint32_t seconds);

/** HV-60: the same for any axis (0..4 = X, Y, Z, A, B). */
bool stepgen_stim_dir_reversal_axis(uint32_t axis, uint32_t seconds);

/** HV-13: five axes at deliberately incommensurate rates. */
bool stepgen_stim_mixed_rates(uint32_t seconds);

/** HV-16: every axis at its maximum for 100 ms, then the refill interrupt is
 *  held off for @p stall_ms (1..1000) and released. The ring replays during
 *  the stall; the engine must fault and stop as soon as the interrupt runs.
 *  Leaves the engine in FAULT: reset before the next test. */
bool stepgen_stim_underrun(uint32_t stall_ms);

/** HV-16b: every axis at its maximum for 100 ms, then an undefined
 *  instruction. The fault handler must stop STEP and disable the drives.
 *  Never returns; reset afterwards. */
bool stepgen_stim_cpu_fault(void);

/** HV-17: every axis at its maximum for 100 ms, then nothing more is fed.
 *  STEP stops when the queue runs out and the drives stay enabled; returns
 *  200 ms later. Read the state before resuming, then reset: the halt after
 *  the call makes a later Resume report an underrun. */
bool stepgen_stim_starve(void);

/** Why stepgen_stim_estop_auto() stopped early. */
typedef enum {
    ESTOP_AUTO_OK = 0,
    ESTOP_AUTO_NO_START,               /* engine not SAFE_IDLE or READY   */
    ESTOP_AUTO_NO_PRESS,               /* PB8 not wired to PE2            */
    ESTOP_AUTO_BAD_STOP,               /* not E-STOP, or a fault/underrun */
    ESTOP_AUTO_CLEARED_WHILE_PRESSED,
    ESTOP_AUTO_NOT_RELEASED,           /* PE2 stayed low                  */
    ESTOP_AUTO_LEFT_BY_ITSELF,         /* E-STOP dropped without a clear  */
    ESTOP_AUTO_CLEAR_REFUSED
} stepgen_estop_auto_err_t;

typedef struct {
    uint32_t presses;                  /* completed without an error      */
    uint32_t error;                    /* stepgen_estop_auto_err_t        */
    uint32_t test_case;                /* 0..3: 1, 3, 5 axes, mixed       */
} stepgen_estop_auto_t;

extern volatile stepgen_estop_auto_t g_estop_auto;

/** ESTOP-02 with PB8 (relay output, nothing fitted) wired to PE2: for 1, 3
 *  and 5 axes at maximum and for mixed rates, start motion, pull PB8 low at
 *  a random moment, release, clear and repeat. DRIVERS DISCONNECTED: it
 *  restarts motion after an E-STOP, including one already latched at entry.
 *  Returns false and sets g_estop_auto.error at the first failure. PB8 is
 *  restored on return, so a wire left fitted asserts E-STOP again. */
bool stepgen_stim_estop_auto(uint32_t presses_per_case);

#endif /* STEPGEN_SELFTEST_H */
