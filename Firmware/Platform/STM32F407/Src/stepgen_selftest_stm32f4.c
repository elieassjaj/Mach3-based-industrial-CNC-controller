/**
 * @file    stepgen_selftest_stm32f4.c
 * @brief   On-target hardware validation (see stepgen_selftest.h).
 */
#include "stepgen_selftest.h"
#include "stepgen_hw_map.h"
#include "stepgen_port_stm32f4.h"
#include "stepgen_port.h"
#include "stepgen.h"
#include "safety_input.h"
#include "stm32f4xx_hal.h"

#include <string.h>

static stepgen_hv_result_t s_res[HV_TEST_COUNT];

static void record(stepgen_hv_test_t t, bool pass, uint32_t measured,
                   uint32_t expected)
{
    s_res[t].run      = true;
    s_res[t].pass     = pass;
    s_res[t].measured = measured;
    s_res[t].expected = expected;
}

static void spin_cycles(uint32_t n)
{
    const uint32_t t0 = DWT->CYCCNT;
    while ((DWT->CYCCNT - t0) < n) { __NOP(); }
}

/* ---------------------------------------------------------------------- */
/* HV-00  DMA2 really can write GPIOA->BSRR, and the request mapping is
 *        the one RM0090 Table 44 says it is.
 *
 * This is the test that settles the ADR-004/ADR-005 deviation empirically.
 * RM0090 §2.1 says DMA1's peripheral port is not a bus-matrix master and
 * therefore cannot reach GPIOA at all, which is why this port uses TIM8 +
 * DMA2_Stream1 instead of TIM2 + DMA1_Stream1. If the reading is right,
 * this test passes here and the same test built against DMA1 would fail.
 * ---------------------------------------------------------------------- */
static void hv00_dma_path(void)
{
    /* NDTR counts a CIRCULAR ring, so the difference is only meaningful
     * modulo STEPGEN_RING_TICKS. The window is therefore 250 us, not 1 ms:
     * at the 2 MHz tick 1 ms is 2000 transfers, which wraps the 1024-word
     * ring and reads back as 2000 - 1024 = 976 (a false FAIL, seen on the
     * first board run). 250 us is 500 transfers, comfortably inside the ring. */
    const uint32_t tick_hz = stepgen_port_get_tick_hz();
    const uint32_t expect  = tick_hz / 4000u;     /* transfers in 250 us */

    stepgen_port_start();
    const uint32_t before = stepgen_port_ndtr();
    spin_cycles(STEPGEN_TIM_CLK_HZ / 4000u);
    const uint32_t after  = stepgen_port_ndtr();
    stepgen_port_stop();

    const uint32_t moved = (before >= after)
                         ? (before - after)
                         : (before + STEPGEN_RING_TICKS - after);

    /* 5% tolerance for the spin loop's own granularity. */
    const bool pass = (moved >= expect - expect / 20u)
                   && (moved <= expect + expect / 20u)
                   && (stepgen_port_dma_errors() == 0u);
    record(HV_00_DMA_PATH, pass, moved, expect);
}

/* ---------------------------------------------------------------------- */
/* HV-01  BSRR set bits take priority over reset bits.
 *
 * The self-clearing waveform depends on it: the generator writes
 * set_bits | (all_step_pins << 16) every tick, so if the priority were the
 * other way round no STEP pulse would ever appear. Safe to run: the
 * timebase is stopped and the drives are disabled.
 * ---------------------------------------------------------------------- */
static void hv01_bsrr_priority(void)
{
    const uint32_t mask = STEP_PINS_MASK_GPIOA;

    STEPGEN_GPIO_STEP->BSRR = mask << 16;               /* all low   */
    STEPGEN_GPIO_STEP->BSRR = mask | (mask << 16);      /* set+reset */
    const uint32_t hi = STEPGEN_GPIO_STEP->ODR & mask;

    STEPGEN_GPIO_STEP->BSRR = mask << 16;
    const uint32_t lo = STEPGEN_GPIO_STEP->ODR & mask;

    record(HV_01_BSRR_PRIORITY, (hi == mask) && (lo == 0u), hi, mask);
}

/* ---------------------------------------------------------------------- */
/* HV-02  The base tick is exactly the configured frequency.               */
/* ---------------------------------------------------------------------- */
static void hv02_tick_frequency(void)
{
    /* Compare against the tick the engine is CONFIGURED for, not the
     * compile-time default: stepgen_configure_max_rate() may legally have
     * lowered it, and the timer must then agree with that, not with
     * STEPGEN_TICK_HZ. At the default ceiling this is 2 MHz (ARR = 83). */
    const uint32_t expect = stepgen_port_get_tick_hz();
    const uint32_t arr    = STEPGEN_TIM->ARR;
    const uint32_t actual = STEPGEN_TIM_CLK_HZ / (arr + 1u);
    const bool exact = (actual * (arr + 1u) == STEPGEN_TIM_CLK_HZ)
                    && (actual == expect)
                    && (arr == STEPGEN_TIM_ARR_FOR(expect));
    record(HV_02_TICK_FREQUENCY, exact, actual, expect);
}

/* ---------------------------------------------------------------------- */
/* HV-03  The ring really is in SRAM2.
 *
 * SRAM1 and SRAM2 are separate bus-matrix slave ports (RM0090 §2.1), so
 * keeping the ring in SRAM2 while Ethernet uses SRAM1 is what stops the
 * two contending. If the linker fragment is forgotten the ring silently
 * falls back into SRAM1 and that isolation disappears unnoticed.
 * ---------------------------------------------------------------------- */
static void hv03_sram2_placement(void)
{
    const uint32_t addr = (uint32_t)(uintptr_t)stepgen_debug_buffer_base();
    const bool in_sram2 = (addr >= SRAM2_BASE) && (addr < SRAM2_BASE + 0x4000u);
    record(HV_03_SRAM2_PLACEMENT, in_sram2, addr, SRAM2_BASE);
}

/* ---------------------------------------------------------------------- */
/* HV-04  Worst-case ring refill cost.
 *
 * The only legitimate source of a CPU-load figure for this subsystem; the
 * host benchmark is an x86 algorithm proxy and proves nothing here.
 * ---------------------------------------------------------------------- */
static void hv04_refill_cost(void)
{
    stepgen_status_t st;
    stepgen_get_status(&st);

    const uint32_t deadline =
        (uint32_t)(((uint64_t)STEPGEN_TIM_CLK_HZ * STEPGEN_HALF_TICKS)
                   / stepgen_port_get_tick_hz());

    /* Pass only with 2x headroom (Docs/MOTION-ENGINE.md Rule 5). */
    record(HV_04_REFILL_COST,
           (st.fill_cycles_max != 0u) && (st.fill_cycles_max * 2u < deadline),
           st.fill_cycles_max, deadline);
}

/* ---------------------------------------------------------------------- */
/* HV-05  Emergency-stop path duration.                                    */
/* ---------------------------------------------------------------------- */
static void hv05_estop_latency(void)
{
    stepgen_port_start();
    /* Interrupts masked around the measured call: any ISR that lands inside
     * the window (Ethernet, SysTick, EXTI) is counted in DWT->CYCCNT and
     * would be mistaken for the stop path's own cost (first board run read
     * 8716 cycles). The ISR entry latency is a different quantity - HV-18 /
     * ESTOP-0x measure it on a scope. */
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    const uint32_t t0 = DWT->CYCCNT;
    stepgen_port_emergency_stop();
    const uint32_t cycles = DWT->CYCCNT - t0;
    if (primask == 0u) { __enable_irq(); }

    /* Must fit inside one base tick, so no STEP edge can be emitted after
     * the stop begins. */
    const uint32_t budget = STEPGEN_TIM_CLK_HZ / stepgen_port_get_tick_hz();
    record(HV_05_ESTOP_LATENCY, cycles < budget, cycles, budget);
}

/* ---------------------------------------------------------------------- */
/* HV-06  EN polarity agrees with the board and with CubeMX.               */
/* ---------------------------------------------------------------------- */
/*
 * Two failures, both of which leave the drives energised when the firmware
 * believes they are off:
 *
 *   bit 0  PD15 was already an output at the ENABLED level when
 *          stepgen_init() took over. MX_GPIO_Init() applies CubeMX's
 *          initial level about two seconds earlier, so CNC_EN_ACTIVE_HIGH
 *          and that level disagree (cnc_motion_config.h explains the fix).
 *   bit 1  PD15 is not at the disabled level now, in SAFE_IDLE. This would
 *          mean something other than the engine is driving the pin.
 *
 * `expected` carries CNC_EN_ACTIVE_HIGH, so the result records which
 * polarity the build was tested with.
 */
static void hv06_en_polarity(void)
{
    uint32_t detail = 0u;

    if (stepgen_port_en_enabled_at_boot()) {
        detail |= 1u;
    }

    const bool pin_high = (STEPGEN_GPIO_EN->ODR & EN_PIN_MASK_GPIOD) != 0u;
    if (stepgen_en_enabled_from_pin(pin_high, CNC_EN_ACTIVE_HIGH != 0)) {
        detail |= 2u;
    }

    record(HV_06_EN_POLARITY, detail == 0u, detail,
           (uint32_t)CNC_EN_ACTIVE_HIGH);
}

/* ---------------------------------------------------------------------- */

/* The stimulus functions are only ever `call`ed from a debugger, so nothing
 * references them and --gc-sections would drop them ("No symbol
 * stepgen_stim_max_rate in current context"). stepgen_selftest_run_all()
 * stores their addresses into this volatile global, which the compiler
 * cannot fold away at any optimisation level, so they stay in any image
 * that carries the self-test (CNC_RUN_SELFTEST_AT_BOOT=1). */
volatile uintptr_t g_stepgen_stim_keep[10];

bool stepgen_selftest_run_all(void)
{
    memset(s_res, 0, sizeof(s_res));
    g_stepgen_stim_keep[0] = (uintptr_t)&stepgen_stim_max_rate;
    g_stepgen_stim_keep[1] = (uintptr_t)&stepgen_stim_dir_reversal;
    g_stepgen_stim_keep[2] = (uintptr_t)&stepgen_stim_mixed_rates;
    g_stepgen_stim_keep[3] = (uintptr_t)&stepgen_stim_set_rates;
    g_stepgen_stim_keep[4] = (uintptr_t)&stepgen_stim_dump_timing;
    g_stepgen_stim_keep[5] = (uintptr_t)&stepgen_stim_dir_reversal_axis;
    g_stepgen_stim_keep[6] = (uintptr_t)&stepgen_stim_underrun;
    g_stepgen_stim_keep[7] = (uintptr_t)&stepgen_stim_cpu_fault;
    g_stepgen_stim_keep[8] = (uintptr_t)&stepgen_stim_starve;
    g_stepgen_stim_keep[9] = (uintptr_t)&stepgen_stim_estop_auto;

    /* First, before any test drives the pins: it reads the boot state. */
    hv06_en_polarity();
    hv02_tick_frequency();
    hv01_bsrr_priority();
    hv03_sram2_placement();
    hv00_dma_path();
    hv05_estop_latency();
    hv04_refill_cost();

    bool all = true;
    for (uint32_t i = 0; i < (uint32_t)HV_TEST_COUNT; i++) {
        if (s_res[i].run && !s_res[i].pass) { all = false; }
    }
    return all;
}

const stepgen_hv_result_t *stepgen_selftest_results(void) { return s_res; }

/* ---------------------------------------------------------------------- */
/* Instrument stimulus patterns                                            */
/* ---------------------------------------------------------------------- */

/* The stimulus functions return as soon as the LAST segment is queued, which
 * is up to MOTION_SEGMENT_QUEUE_DEPTH segments (about 16 ms at the 1 MHz
 * variant) before it has played. Called from a debugger, the core is then
 * halted while the DMA keeps replaying the last ring: extra, uncounted
 * pulses on the pins, and an underrun fault on resume. That made the
 * pulse count of a capture unusable (HV-11, 2026-12-17: 10,040,061 edges
 * against 9,983,230 emitted).
 *
 * So: queue a full queue of idle (zero-rate) segments, which forces every
 * real segment into the ring; let the ring flush; then stop the timer, so
 * nothing is left to replay. The pins and the count then match the request
 * exactly, and the target can be resumed without a fault. */
static void finish_stimulus(uint32_t next_seq)
{
    motion_segment_t idle;
    memset(&idle, 0, sizeof(idle));
    idle.duration_ticks = STEPGEN_HALF_TICKS;

    for (uint32_t i = 0; i < MOTION_SEGMENT_QUEUE_DEPTH; ) {
        if (stepgen_queue_free() == 0u) {
            continue;
        }
        idle.seq = next_seq;
        if (stepgen_submit_segment(&idle)) {
            next_seq++;
            i++;
        }
    }
    /* Every real segment has now been taken from the queue, but the last one
     * may still be filling (up to two rings) and the ring leads playback by
     * another ring. Wait in half-ring units of the CURRENT tick - a fixed
     * 5 ms stopped a 400 kHz-tick run mid-motion (HV-60b). Half the queue
     * depth is well past that and well inside the idle still queued, so no
     * starvation can occur here. */
    const uint32_t half_cycles = (uint32_t)(
        ((uint64_t)STEPGEN_HALF_TICKS * STEPGEN_TIM_CLK_HZ)
        / stepgen_port_get_tick_hz());
    for (uint32_t i = 0; i < MOTION_SEGMENT_QUEUE_DEPTH / 2u; i++) {
        spin_cycles(half_cycles);
    }
    stepgen_stop();
}

/* finish_stimulus() leaves the engine READY (drives enabled, timer stopped),
 * so a second stimulus in the same debug session starts from READY rather
 * than SAFE_IDLE. */
static bool begin_stimulus(void)
{
    stepgen_status_t st;
    stepgen_get_status(&st);
    if (st.state == STEPGEN_STATE_SAFE_IDLE && !stepgen_enable_drives()) {
        return false;
    }
    return stepgen_start();
}

static bool queue_constant(const double hz[MOTION_AXIS_COUNT], uint32_t seconds)
{
    motion_segment_t seg;
    const uint32_t tick_hz = stepgen_port_get_tick_hz();
    uint64_t remaining = (uint64_t)tick_hz * seconds;

    memset(&seg, 0, sizeof(seg));
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        seg.rate[a] = stepgen_rate_from_hz(hz[a]);
    }
    if (!begin_stimulus()) {
        return false;
    }
    /* Keep the queue fed for the whole capture. The engine runs from DMA
     * throughout; this loop only supplies it. */
    while (remaining > 0u) {
        if (stepgen_queue_free() == 0u) {
            continue;
        }
        const uint32_t d = (remaining > STEPGEN_HALF_TICKS)
                         ? STEPGEN_HALF_TICKS : (uint32_t)remaining;
        seg.duration_ticks = d;
        if (stepgen_submit_segment(&seg)) {
            seg.seq++;
            remaining -= d;
        }
    }
    finish_stimulus(seg.seq);
    return true;
}

/* Every stimulus runs each axis at ITS OWN configured maximum (ADR-018), so
 * the same call is a valid stimulus for any profile; with the default
 * profile that is the ceiling for all five axes, as before. */

stepgen_axis_timing_t g_stepgen_stim_timing[MOTION_AXIS_COUNT];

void stepgen_stim_dump_timing(void)
{
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        (void)stepgen_get_axis_timing(a, &g_stepgen_stim_timing[a]);
    }
}

bool stepgen_stim_set_rates(uint32_t x, uint32_t y, uint32_t z,
                            uint32_t a, uint32_t b)
{
    stepgen_status_t st;
    stepgen_get_status(&st);
    /* A previous stimulus leaves the engine READY; reconfiguring needs
     * SAFE_IDLE. */
    if (st.state == STEPGEN_STATE_READY && !stepgen_disable_drives()) {
        return false;
    }
    const uint32_t hz[MOTION_AXIS_COUNT] = { x, y, z, a, b };
    const bool ok = stepgen_configure_axis_rates(hz);
    stepgen_stim_dump_timing();
    return ok;
}

bool stepgen_stim_max_rate(uint32_t n_axes, uint32_t seconds)
{
    double hz[MOTION_AXIS_COUNT] = {0};
    if (n_axes == 0u || n_axes > MOTION_AXIS_COUNT) {
        return false;
    }
    for (uint32_t a = 0; a < n_axes; a++) {
        hz[a] = (double)stepgen_axis_max_rate_hz(a);
    }
    return queue_constant(hz, seconds);
}

bool stepgen_stim_dir_reversal_axis(uint32_t axis, uint32_t seconds)
{
    if (axis >= MOTION_AXIS_COUNT) {
        return false;
    }
    motion_segment_t fwd, rev;
    const uint32_t tick_hz = stepgen_port_get_tick_hz();
    uint64_t remaining = (uint64_t)tick_hz * seconds;

    memset(&fwd, 0, sizeof(fwd));
    memset(&rev, 0, sizeof(rev));
    const double a_max = (double)stepgen_axis_max_rate_hz(axis);
    fwd.rate[axis] =  stepgen_rate_from_hz(a_max);
    rev.rate[axis] = -stepgen_rate_from_hz(a_max);
    /* Slower than one ring period, which is ADR-006's operating regime. */
    fwd.duration_ticks = 2u * STEPGEN_RING_TICKS;
    rev.duration_ticks = 2u * STEPGEN_RING_TICKS;

    if (!begin_stimulus()) {
        return false;
    }
    uint32_t seq = 0;
    while (remaining > 0u) {
        if (stepgen_queue_free() < 2u) {
            continue;
        }
        fwd.seq = seq++;
        rev.seq = seq++;
        if (stepgen_submit_segment(&fwd) && stepgen_submit_segment(&rev)) {
            const uint64_t used = 4u * (uint64_t)STEPGEN_RING_TICKS;
            remaining = (remaining > used) ? (remaining - used) : 0u;
        }
    }
    finish_stimulus(seq);
    return true;
}

bool stepgen_stim_dir_reversal(uint32_t seconds)
{
    return stepgen_stim_dir_reversal_axis(MOTION_AXIS_Y, seconds);
}

static void mixed_rates(double hz[MOTION_AXIS_COUNT])
{
    /* Deliberately incommensurate, so the relationship between axes is
     * exercised at every relative phase rather than only when they happen
     * to step together. */
    /* Relative to each axis' own maximum M (default profile, M = 1 MHz:
     * 1,000,000 / 999,999 / 500,000 / 333,334 / 166,665). */
    static const double num[MOTION_AXIS_COUNT]  = { 1.0, 1.0, 0.5, 1.0 / 3.0, 1.0 / 6.0 };
    static const double offs[MOTION_AXIS_COUNT] = { 0.0, -1.0, 0.0, 1.0, -1.0 };
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        const uint32_t m = stepgen_axis_max_rate_hz(a);
        hz[a] = (double)(uint32_t)((double)m * num[a]) + offs[a];
        if (hz[a] > (double)m) { hz[a] = (double)m; }
    }
}

bool stepgen_stim_mixed_rates(uint32_t seconds)
{
    double hz[MOTION_AXIS_COUNT];
    mixed_rates(hz);
    return queue_constant(hz, seconds);
}

/* Every axis at its maximum, fed for 100 ms; returns still running. */
static bool run_at_max_100ms(void)
{
    motion_segment_t seg;
    memset(&seg, 0, sizeof(seg));
    for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
        seg.rate[a] = stepgen_rate_from_hz((double)stepgen_axis_max_rate_hz(a));
    }
    seg.duration_ticks = STEPGEN_HALF_TICKS;
    if (!begin_stimulus()) {
        return false;
    }

    const uint32_t cycles = 100u * (STEPGEN_TIM_CLK_HZ / 1000u);
    const uint32_t t0 = DWT->CYCCNT;
    while ((DWT->CYCCNT - t0) < cycles) {
        if (stepgen_queue_free() != 0u && stepgen_submit_segment(&seg)) {
            seg.seq++;
        }
    }
    return true;
}

bool stepgen_stim_underrun(uint32_t stall_ms)
{
    /* BASEPRI at the refill interrupt's own priority holds it (and everything
     * less urgent) off; E-STOP and the inputs stay live. A priority of 0
     * cannot be masked this way. */
    const uint32_t prio = NVIC_GetPriority(STEPGEN_DMA_IRQn);
    if (stall_ms == 0u || stall_ms > 1000u || prio == 0u) {
        return false;
    }
    if (!run_at_max_100ms()) {
        return false;
    }

    const uint32_t ms_cycles = STEPGEN_TIM_CLK_HZ / 1000u;
    const uint32_t basepri = __get_BASEPRI();
    __set_BASEPRI(prio << (8u - __NVIC_PRIO_BITS));
    __ISB();
    spin_cycles(stall_ms * ms_cycles);
    __set_BASEPRI(basepri);
    __ISB();                /* the pending interrupt is taken here */
    return true;
}

bool stepgen_stim_cpu_fault(void)
{
    if (!run_at_max_100ms()) {
        return false;
    }
    __builtin_trap();               /* does not return */
}

bool stepgen_stim_starve(void)
{
    if (!run_at_max_100ms()) {
        return false;
    }
    /* Stop feeding (ADR-010), but do not return yet: the debugger halts the
     * core when the call returns, and with motion still in the ring the DMA
     * would replay it and turn the run into an underrun. The queue holds
     * about 16 ms; after this wait the ring carries idle words only. */
    spin_cycles(200u * (STEPGEN_TIM_CLK_HZ / 1000u));
    return true;
}

/* ---------------------------------------------------------------------- */
/* ESTOP-02 without a hand on the button                                   */
/*                                                                         */
/* A wire from PB8 to PE2 lets the board press its own E-STOP. PB8 is the  */
/* relay output (a bare test point on the prototype, nothing fitted) and   */
/* also TIM4_CH3: for the length of this test it becomes open drain and    */
/* the timer pulls it low in hardware at a random moment, so the edge is   */
/* not tied to any point in the code, unlike a pin write. Its settings are */
/* put back on return. After each stop this releases PE2, clears the latch */
/* and starts motion again - bench use only, drivers disconnected.         */
/* ---------------------------------------------------------------------- */
#define PRESS_PIN          8u                    /* PB8, AF2 = TIM4_CH3   */
#define PRESS_TIM_HZ       21000000u             /* 84 MHz APB1 timer / 4 */
#define PRESS_OCM_SHIFT    4u                    /* CCMR2.OC3M            */
#define PRESS_MIN_TICKS    (PRESS_TIM_HZ / 1000u * 3u / 2u)    /* 1.5 ms  */
#define PRESS_SPAN_TICKS   (PRESS_TIM_HZ / 1000u * 3u / 2u)    /* + 1.5   */

volatile stepgen_estop_auto_t g_estop_auto;

/* PB8 as the output layer left it. */
static struct { uint32_t moder, otyper, pupdr, afr; } s_press_saved;

static void press_release(void)
{
    TIM4->CR1   = 0u;
    TIM4->CCMR2 = 5u << PRESS_OCM_SHIFT;         /* force active: pin Hi-Z */
}

static void press_init(void)
{
    const uint32_t two  = 3u << (2u * PRESS_PIN);
    const uint32_t four = 0xFu << (4u * (PRESS_PIN - 8u));

    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOBEN;
    RCC->APB1ENR |= RCC_APB1ENR_TIM4EN;
    (void)RCC->APB1ENR;

    s_press_saved.moder  = GPIOB->MODER  & two;
    s_press_saved.otyper = GPIOB->OTYPER & (1u << PRESS_PIN);
    s_press_saved.pupdr  = GPIOB->PUPDR  & two;
    s_press_saved.afr    = GPIOB->AFR[1] & four;

    press_release();
    TIM4->PSC  = 3u;
    TIM4->ARR  = 0xFFFFu;
    TIM4->EGR  = TIM_EGR_UG;                     /* load the prescaler    */
    TIM4->CCER = TIM_CCER_CC3E;

    /* Timer first, pin second, so the pin is never seen low by accident.
     * The pull-up only matters if the board's PE2 pull-up is missing. */
    GPIOB->OTYPER |= 1u << PRESS_PIN;
    GPIOB->PUPDR   = (GPIOB->PUPDR & ~two) | (1u << (2u * PRESS_PIN));
    GPIOB->AFR[1]  = (GPIOB->AFR[1] & ~four)
                   | (2u << (4u * (PRESS_PIN - 8u)));
    GPIOB->MODER   = (GPIOB->MODER & ~two) | (2u << (2u * PRESS_PIN));
}

static void press_deinit(void)
{
    const uint32_t two  = 3u << (2u * PRESS_PIN);
    const uint32_t four = 0xFu << (4u * (PRESS_PIN - 8u));

    press_release();
    /* Mode first: as an output it drives the relay-off level (LOW) again. */
    GPIOB->MODER  = (GPIOB->MODER & ~two) | s_press_saved.moder;
    GPIOB->OTYPER = (GPIOB->OTYPER & ~(1u << PRESS_PIN)) | s_press_saved.otyper;
    GPIOB->PUPDR  = (GPIOB->PUPDR & ~two) | s_press_saved.pupdr;
    GPIOB->AFR[1] = (GPIOB->AFR[1] & ~four) | s_press_saved.afr;
}

static void press_after(uint32_t timer_ticks)
{
    TIM4->CNT   = 0u;
    TIM4->CCR3  = timer_ticks;
    TIM4->CCMR2 = 2u << PRESS_OCM_SHIFT;         /* low on compare match  */
    TIM4->CR1   = TIM_CR1_OPM | TIM_CR1_CEN;
}

/* The main loop's job while this call has it stopped. */
static bool wait_estop_released(void)
{
    const uint32_t limit = 500u * (STEPGEN_TIM_CLK_HZ / 1000u);
    const uint32_t t0 = DWT->CYCCNT;
    do {
        safety_input_poll(HAL_GetTick());
        if ((DWT->CYCCNT - t0) > limit) {
            return false;
        }
    } while (!safety_estop_released());
    return true;
}

/* One press: start, feed, wait for the stop, release, clear. */
static stepgen_estop_auto_err_t estop_trial(motion_segment_t seg,
                                            uint32_t delay_ticks)
{
    const uint32_t cycles_per_ms = STEPGEN_TIM_CLK_HZ / 1000u;
    stepgen_status_t st;

    if (!begin_stimulus()) {
        return ESTOP_AUTO_NO_START;
    }
    press_after(delay_ticks);

    uint32_t t0 = DWT->CYCCNT;
    do {
        if (stepgen_queue_free() != 0u && stepgen_submit_segment(&seg)) {
            seg.seq++;
        }
        stepgen_get_status(&st);
        if ((DWT->CYCCNT - t0) > 20u * cycles_per_ms) {
            stepgen_emergency_stop();            /* no wire: stop anyway  */
            press_release();
            (void)stepgen_clear_emergency_stop();
            return ESTOP_AUTO_NO_PRESS;
        }
    } while (st.state == STEPGEN_STATE_RUNNING);

    if (st.state != STEPGEN_STATE_EMERGENCY_STOP
        || st.faults != 0u || st.underruns != 0u) {
        return ESTOP_AUTO_BAD_STOP;
    }
    if (stepgen_clear_emergency_stop()) {
        return ESTOP_AUTO_CLEARED_WHILE_PRESSED;
    }

    press_release();
    if (!wait_estop_released()) {
        return ESTOP_AUTO_NOT_RELEASED;
    }

    spin_cycles(5u * cycles_per_ms);
    stepgen_get_status(&st);
    if (st.state != STEPGEN_STATE_EMERGENCY_STOP) {
        return ESTOP_AUTO_LEFT_BY_ITSELF;
    }
    return stepgen_clear_emergency_stop() ? ESTOP_AUTO_OK
                                          : ESTOP_AUTO_CLEAR_REFUSED;
}

bool stepgen_stim_estop_auto(uint32_t presses_per_case)
{
    static const uint32_t axes[4] = { 1u, 3u, 5u, 0u };   /* 0 = mixed */
    uint32_t rnd = DWT->CYCCNT | 1u;

    memset((void *)&g_estop_auto, 0, sizeof(g_estop_auto));
    press_init();

    /* With the wire fitted, PB8's relay-off level has been holding PE2 low,
     * so the engine boots into EMERGENCY_STOP. Releasing the pin ends that. */
    stepgen_status_t st;
    if (!wait_estop_released()) {
        g_estop_auto.error = ESTOP_AUTO_NOT_RELEASED;
    } else {
        stepgen_get_status(&st);
        if (st.state == STEPGEN_STATE_EMERGENCY_STOP
            && !stepgen_clear_emergency_stop()) {
            g_estop_auto.error = ESTOP_AUTO_CLEAR_REFUSED;
        }
    }

    for (uint32_t k = 0; k < 4u && g_estop_auto.error == ESTOP_AUTO_OK; k++) {
        double hz[MOTION_AXIS_COUNT] = {0};
        if (axes[k] == 0u) {
            mixed_rates(hz);
        }
        for (uint32_t a = 0; a < axes[k]; a++) {
            hz[a] = (double)stepgen_axis_max_rate_hz(a);
        }
        motion_segment_t seg;
        memset(&seg, 0, sizeof(seg));
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            seg.rate[a] = stepgen_rate_from_hz(hz[a]);
        }
        seg.duration_ticks = STEPGEN_HALF_TICKS;

        g_estop_auto.test_case = k;
        for (uint32_t i = 0; i < presses_per_case; i++) {
            rnd ^= rnd << 13;                     /* xorshift32 */
            rnd ^= rnd >> 17;
            rnd ^= rnd << 5;
            g_estop_auto.error = (uint32_t)estop_trial(
                seg, PRESS_MIN_TICKS + rnd % PRESS_SPAN_TICKS);
            if (g_estop_auto.error != ESTOP_AUTO_OK) {
                break;
            }
            g_estop_auto.presses++;
        }
        /* A gap the analysis script uses to tell the cases apart. */
        spin_cycles(300u * (STEPGEN_TIM_CLK_HZ / 1000u));
    }

    press_deinit();
    return g_estop_auto.error == ESTOP_AUTO_OK;
}
