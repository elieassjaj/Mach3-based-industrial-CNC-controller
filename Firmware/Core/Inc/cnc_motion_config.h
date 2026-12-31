/**
 * @file    cnc_motion_config.h
 * @brief   CNC5AX-ETH motion subsystem compile-time configuration.
 *
 * Values are tagged:
 *   FIXED    - mandated by Docs/MOTION-ENGINE.md or Docs/PINOUT.md
 *   ADR      - set by a frozen Architecture Decision Record
 *   OPEN     - an ADR deliberately left this open; the value here is a
 *              documented default, not a decision
 *   DEVIATES - differs from a frozen ADR; see the note and ADR-012
 */
#ifndef CNC_MOTION_CONFIG_H
#define CNC_MOTION_CONFIG_H

/* ---------------------------------------------------------------- axes -- */
#define MOTION_AXIS_COUNT           5u                  /* FIXED            */

#define MOTION_AXIS_X               0u
#define MOTION_AXIS_Y               1u
#define MOTION_AXIS_Z               2u
#define MOTION_AXIS_A               3u
#define MOTION_AXIS_B               4u

/* --------------------------------------------------- STEP/DIR limits ---- */
/* DEVIATES §4.2 (variant): Docs/MOTION-ENGINE.md §4.2 fixes the per-axis STEP
 * ceiling at 2 MHz. This firmware variant (STM32F407xx branch, STM32F407VET6
 * target) is specified at 1 MHz per axis - an owner decision recorded in
 * ADR-017. The reason is the STEP-DMA refill budget: HV-04 measured a Debug
 * refill of 17,555 cycles (81.6% of the 21,504-cycle half-ring deadline at
 * the 4 MHz tick) against a criterion of 50%, so the tick is halved and the
 * deadline doubles to 43,008 cycles. The tick is derived from this
 * value (tick = 2 x ceiling), so this is the ONE number that sets the
 * timebase. Override with -DMOTION_STEP_RATE_MAX_HZ=2000000u (see
 * `make test-2mhz`) to rebuild the host suite at the original ceiling; the
 * firmware image must not be built that way without revisiting ADR-017.   */
#ifndef MOTION_STEP_RATE_MAX_HZ
#define MOTION_STEP_RATE_MAX_HZ     1000000u            /* DEVIATES §4.2    */
#endif
#define MOTION_STEP_WIDTH_MIN_NS    100u                /* FIXED §5         */
#define MOTION_DIR_SETUP_MIN_NS     200u                /* FIXED §7         */
#define MOTION_DIR_HOLD_MIN_NS      200u                /* FIXED §7         */

/* ------------------------------------------------------------ timebase -- */
/* ADR-004 rule, ADR-017 value: each STEP period is built from a SET tick and
 * a RESET tick, so the tick must be twice the ceiling. At the 1 MHz ceiling
 * that is a 2 MHz tick / 500 ns, which also yields a 500 ns pulse, 400 ns
 * above the §5 minimum. (ADR-004 as written chose 4 MHz / 250 ns for the
 * original 2 MHz ceiling.) ADR-018: the tick follows the FASTEST configured
 * axis; a slower axis is wider than one tick (see the timing rule below).  */
#define STEPGEN_TICK_HZ             (2u * MOTION_STEP_RATE_MAX_HZ)

#define STEPGEN_TICK_PS             (1000000000000ull / STEPGEN_TICK_HZ)

/* DEVIATES from ADR-004's TIM2 (84 MHz, ARR=20; 4 MHz tick).
 *
 * ADR-004/ADR-005 route TIM2_UP -> DMA1_Stream1 -> GPIOA->BSRR. That cannot
 * work on this MCU: RM0090 Rev 22 §2.1 lists the STM32F405xx/07xx bus-matrix
 * masters as Cortex I/D/S-bus, DMA1 *memory* bus, DMA2 memory bus, DMA2
 * *peripheral* bus, Ethernet DMA and USB OTG HS DMA - the DMA1 *peripheral*
 * bus is not among them, and Figure 33's note says so explicitly. GPIOA is
 * an AHB1 peripheral, i.e. a bus-matrix slave, and §10.3.16/§10.3.17 put the
 * DMA_SxPAR side of a memory-to-peripheral transfer on the peripheral port.
 * DMA1 therefore cannot address GPIOA->BSRR at all.
 *
 * Only DMA2 can, and RM0090 Table 44 gives DMA2 timer requests for TIM1 and
 * TIM8 only. TIM8 is used here (TIM1 left free, TIM3 is the spindle PWM).
 * TIM8 is on APB2: 168 MHz timer clock, ARR = 83 -> exactly 2 MHz (ADR-017;
 * ARR = 41 -> 4 MHz at the original 2 MHz ceiling).
 *
 * See ADR-012. This needs an owner decision, not a silent substitution.    */
#ifndef STEPGEN_TIMER_CLK_HZ
#define STEPGEN_TIMER_CLK_HZ        168000000u   /* APB2TimFreq from the .ioc */
#endif

/* The tick must be an exact divisor of the timer clock (otherwise the real
 * tick differs from the one the DDA arithmetic assumes), and TIM8 is a
 * 16-bit timer so ARR + 1 = clock / tick must fit. Checked here so a bad
 * ceiling fails the build instead of producing a drifting STEP rate.       */
_Static_assert(STEPGEN_TIMER_CLK_HZ % STEPGEN_TICK_HZ == 0u,
               "STEPGEN_TICK_HZ must divide the timer clock exactly");
_Static_assert(STEPGEN_TIMER_CLK_HZ / STEPGEN_TICK_HZ >= 2u &&
               STEPGEN_TIMER_CLK_HZ / STEPGEN_TICK_HZ <= 65536u,
               "TIM8 ARR + 1 must be in 2..65536");

/* ----------------------------------------- STEP/DIR timing rule (ADR-018) */
/* The STEP pulse width and the DIR setup/hold times are NOT fixed numbers of
 * ticks. They are derived, per axis, from the axis' configured maximum step
 * rate f (stepgen_configure_axis_rates()), by one rule:
 *
 *      P      = 1 / f                       shortest step period
 *      width  = P / 2                       50 % duty at the axis maximum
 *      setup  = hold = P                    one full period
 *
 * each clamped to the bounds below. A slower axis therefore gets a wider
 * pulse and longer setup/hold; a faster one a narrower pulse and shorter
 * setup/hold, down to one tick and the FIXED minimums.
 *
 * MIN bounds are the FIXED requirements above (the width minimum is in
 * practice one tick, 500 ns at the 1 MHz ceiling, which is also the only
 * width measured on hardware so far - HV-10..HV-13). MAX bounds are
 * ADR-018 owner decisions: nothing in the earlier documents bounds these
 * from above, and a value is only HARDWARE-VALIDATED once its HV test has
 * been run and reported (Docs/HARDWARE-VALIDATION.md).                    */
#define MOTION_STEP_WIDTH_MAX_NS    100000u             /* ADR-018          */
#define MOTION_DIR_SETUP_MAX_NS     200000u             /* ADR-018          */
#define MOTION_DIR_HOLD_MAX_NS      200000u             /* ADR-018          */

/* Worst-case software latency L from the half-boundary IRQ to the GPIOD
 * write landing on the pins. ADR-006 budgeted 502 ns; HV-14 measured
 * about 1.6 us (setup 375 ns = 4 x 500 ns - L, no load, no Ethernet). 2 us
 * keeps a margin over the measurement. It is a budget, not a measurement
 * under load: HV-15 / HV-43 must re-check it. It only ever lengthens the
 * leading guard, so too large a value costs reversal latency, never
 * setup margin.                                                            */
#ifndef STEPGEN_DIR_LATENCY_NS
#define STEPGEN_DIR_LATENCY_NS      2000u
#endif

/* -------------------------------------------------------- STEP DMA ring - */
/* OPEN (ADR-008): the STEP-DMA refill buffer depth N is explicitly left to
 * be tuned after real interrupt-latency measurement. 1024 ticks is the
 * default used here:
 * (figures for the 2 MHz tick / 500 ns, ADR-017; at the original 4 MHz tick
 * every time below halves and the ISR rate doubles)
 *   ring      = 1024 ticks = 512 us
 *   half      =  512 ticks = 256 us refill deadline (43,008 CPU cycles)
 *   ISR rate  = 3.9 kHz
 *   RAM       = 4 KB
 *   reversal latency (ADR-006) = [N/2, N] x 500 ns = [256, 512] us
 * Tracked in Docs/PHASE1-STATUS.md; HV-05 and HV-14 inform the final value. */
#ifndef STEPGEN_RING_TICKS
#define STEPGEN_RING_TICKS          1024u
#endif
#define STEPGEN_HALF_TICKS          (STEPGEN_RING_TICKS / 2u)

/* Motion command queue. ADR-008 targets >=128 ms of buffered motion; the
 * byte size depends on the Phase 3 protocol, so this is a slot count.      */
#ifndef MOTION_SEGMENT_QUEUE_DEPTH
#define MOTION_SEGMENT_QUEUE_DEPTH  64u
#endif

/* ------------------------------------------------- pin map (PINOUT.md) -- */
/* ADR-005: all five STEP pins on GPIOA, sequential, one DMA stream, one
 * 32-bit BSRR write per tick, zero cross-axis skew.                        */
#define STEP_X_PIN                  8u        /* PA8  */
#define STEP_Y_PIN                  9u        /* PA9  */
#define STEP_Z_PIN                  10u       /* PA10 */
#define STEP_A_PIN                  11u       /* PA11 */
#define STEP_B_PIN                  12u       /* PA12 */
#define STEP_PINS_MASK_GPIOA        0x1F00u   /* PA8..PA12 */

#define DIR_X_PIN                   8u        /* PD8  */
#define DIR_Y_PIN                   9u        /* PD9  */
#define DIR_Z_PIN                   10u       /* PD10 */
#define DIR_A_PIN                   11u       /* PD11 */
#define DIR_B_PIN                   12u       /* PD12 */
#define DIR_PINS_MASK_GPIOD         0x1F00u   /* PD8..PD12 */

#define EN_PIN                      15u       /* PD15 */
#define EN_PIN_MASK_GPIOD           0x8000u

/* Drive-enable polarity on PD15.
 *
 *   1  ACTIVE HIGH: PD15 HIGH = drives enabled.
 *   0  ACTIVE LOW:  PD15 LOW (0 V) = drives enabled. The default. Every
 *      common StepStick driver works this way (A4988 ENABLE, DRV8825 nENBL,
 *      TMC220x ENN) - see Docs/PROTOTYPE-BOARD.md section 3.1 - and the
 *      owner's drivers are active low.
 *
 * SETTLED by the owner for the prototype: active low. Every
 * write the firmware makes to PD15 goes through this one switch
 * (stepgen_en_pin_level() in stepgen_port.h), so changing it here changes
 * the boot level, the enable, the disable and the emergency stop together.
 * It can also be set from the build: -DCNC_EN_ACTIVE_HIGH=0.
 *
 * TWO THINGS OUTSIDE THIS FILE MUST AGREE WITH IT. The firmware cannot
 * set either of them:
 *
 *  1. The board's pull resistor on EN must hold the DISABLED level while
 *     the MCU is in reset: a pull-up for active low, a pull-down for
 *     active high. The prototype has R9 = 10k pull-up, which is right for
 *     active low only.
 *  2. The initial output level of PD15 in CubeMX (Pinout > PD15 > "GPIO
 *     output level"). MX_GPIO_Init() applies it roughly two seconds before
 *     stepgen_init() takes over, because MX_LWIP_Init() runs in between and
 *     waits on the PHY. It is High (CNC5AX-ETH.ioc PD15.PinState and
 *     gpio.c), which is right for active low only. A build with 1 here
 *     must set it back to Low, or the drives are ENABLED for those two
 *     seconds. HV-06 reports exactly that mismatch on the first boot.      */
#ifndef CNC_EN_ACTIVE_HIGH
#define CNC_EN_ACTIVE_HIGH          0
#endif
#if (CNC_EN_ACTIVE_HIGH != 0) && (CNC_EN_ACTIVE_HIGH != 1)
#error "CNC_EN_ACTIVE_HIGH must be 0 (active low) or 1 (active high)"
#endif

/* ------------------------------------------------------- bring-up ------ */
/* Run the on-target hardware self-tests (HV-00..HV-06) once at boot.
 * Off by default; turn it on during hardware bring-up. Safe either way -
 * the drives stay disabled and the timebase is stopped between tests. */
#ifndef CNC_RUN_SELFTEST_AT_BOOT
#define CNC_RUN_SELFTEST_AT_BOOT    0
#endif

/* STEP polarity is FIXED active-high (§4.1) and is not configurable.
 * DIR is active-high at the pin (§6), but the mapping from "positive axis
 * motion" to DIR level is machine configuration that §25 forbids assuming,
 * so it is a per-axis runtime parameter defaulting to positive => HIGH.    */

#endif /* CNC_MOTION_CONFIG_H */
