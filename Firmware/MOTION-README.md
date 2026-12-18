# Motion Subsystem > Phase 1

This directory is the STM32CubeIDE project. The motion subsystem added in
Phase 1 lives alongside the generated code in:

```text
Core/Inc/cnc_motion_config.h   requirements, pin map, tunables
Motion/                        portable engine - no STM32/HAL/CMSIS
Platform/STM32F407/            TIM8 + DMA2 + GPIO BSRR port, self-tests
Platform/Host/                 simulation port + virtual logic analyser
Tests/                         host verification and benchmark
tools/fetch_cmsis.sh           standalone CMSIS for CI / bare checkouts
```

`Motion/` is pure C with no hardware dependency: that is what lets the
waveform be verified on a host, and what keeps the Phase 2/3 network and
protocol layers independent of the motion engine.

See `../Docs/PHASE1-STATUS.md` for results, assumptions and blockers, and
`../Docs/HARDWARE-VALIDATION.md` for the bring-up procedure. The E-STOP
input that drives `stepgen_emergency_stop()` is Phase 4's — see
`NET-README.md` for the network layer, `SAFETY-README.md` for the inputs
and `IO-README.md` for the relay, LEDs and spindle.

---

## Building

```sh
make test     # host verification (1150 checks)
make bench    # algorithm cost proxy - NOT an STM32 CPU-load figure
make arm      # cross-compile the engine + STM32F407 port for Cortex-M4F
```

`make arm` uses the project's own `Drivers/CMSIS`. In a bare checkout or
CI, run `tools/fetch_cmsis.sh` and then `make arm CMSIS_DIR=.cmsis`.

`make arm` is a compile check of the motion subsystem. The flashable image
is built by STM32CubeIDE.

---

## Integration status: done

The subsystem is wired into the generated project and the full firmware
links (84 KB flash, SRAM1 36.7%, SRAM2 25%).

| Piece | State |
|---|---|
| `.ioc` | `TIM8_UP` → `DMA2_Stream1` Ch7, direct mode, word width, circular, very high priority, `NVIC.DMA2_Stream1_IRQn` preempt 2 (ADR-012) |
| `Core/Src/stm32f4xx_it.c` | `DMA2_Stream1_IRQHandler` calls `stepgen_dma_isr()` from its `USER CODE` block and returns before `HAL_DMA_IRQHandler()` |
| `STM32F407VETX_FLASH.ld` | `RAM` split into SRAM1 112 K + `SRAM2` 16 K, with `.stepgen_ram (NOLOAD)` in SRAM2 |
| `Core/Src/main.c` | `stepgen_init()` in `USER CODE BEGIN 2`, after `MX_TIM8_Init()` |
| Regeneration-safe | Every edit is inside `USER CODE` markers; `Motion/` and `Platform/` sit outside `Core/`, which CubeMX never touches |

Two things to be aware of when rebuilding in CubeIDE:

- **Do not restore `HAL_DMA_IRQHandler(&hdma_tim8_up)`** in the DMA2
  Stream1 vector. The stream is configured at register level, not through
  the HAL handle, so HAL would clear transfer flags and fire callbacks
  behind the engine's back.
- **Do not enable TIM8's global interrupt.** At the 2 MHz tick it would
  fire two million times a second (ADR-004, ADR-017).

---

## Tuning CPU cost to your machine

The refill cost follows the **base tick**, not the commanded speed: at a
2 MHz tick the engine costs the same whether an axis runs at 1 MHz or at
100 Hz. This firmware variant (STM32F407xx branch) is specified at a
**1 MHz per-axis ceiling** (ADR-017; `MOTION_STEP_RATE_MAX_HZ`), already half
the cost of the original 2 MHz design. If this machine's maximum STEP rate
is lower still, say so in `main.c` and get more CPU back:

```c
stepgen_configure_max_rate(500000u);    /* 500 kHz ceiling -> 1 MHz tick */
```

Since ADR-018 each axis can have its own maximum, and that one number also
decides the STEP pulse width and the DIR setup/hold times of the axis (a
slower axis gets a wider pulse and longer setup/hold, a faster one the
opposite, between the documented bounds):

```c
const uint32_t hz[MOTION_AXIS_COUNT] = { 200000u, 200000u, 200000u, 50000u, 50000u };
stepgen_configure_axis_rates(hz);       /* SAFE_IDLE only; tick = 2 x fastest */
stepgen_axis_timing_t t;
stepgen_get_axis_timing(MOTION_AXIS_A, &t);   /* width_ns, guard_ticks, ... */
```

A segment faster than its axis' maximum is rejected. The spread between the
fastest and the slowest axis is limited to about 100 : 1 at the default ring.
The values are host-computed; hardware validation is HV-60 (NOT RUN).

| Configured max | Base tick | Relative refill cost |
|---|---|---|
| 2 MHz (original design, `-DMOTION_STEP_RATE_MAX_HZ=2000000u`) | 4 MHz | 2.00 |
| **1 MHz (this variant)** | 2 MHz | 1.00 |
| 500 kHz | 1 MHz | 0.50 |
| 250 kHz | 500 kHz | 0.25 |

Only exact integer dividers of the 168 MHz timer clock are accepted, so no
feed rate picks up a systematic divider error. Call it while the engine is
in `SAFE_IDLE`, before `stepgen_enable_drives()`.

---

## Using the engine

```c
#include "stepgen.h"

stepgen_init();            /* -> SAFE_IDLE, drives disabled   */
stepgen_enable_drives();   /* -> READY                        */
stepgen_start();           /* -> RUNNING                      */

motion_segment_t seg = {0};
seg.duration_ticks      = 2000;                            /* 1 ms @ 2 MHz */
seg.rate[MOTION_AXIS_X] = stepgen_rate_from_hz(1000000.0); /* 1 MHz, + dir */
seg.rate[MOTION_AXIS_Y] = stepgen_rate_from_hz(-500000.0); /* 500 kHz, -   */
stepgen_submit_segment(&seg);
```

Keep the queue fed: `stepgen_queue_free()` is the backpressure input for
the protocol layer. A refused push is normal flow control, not an error —
it also happens while the engine is waiting for a pending DIR reversal to
be written.

`stepgen_emergency_stop()` is interrupt-safe and does register writes
only, so the PE2 E-STOP handler calls it directly — it does, as of Phase 4
(`Safety/`), from inside `EXTI2_IRQHandler` at NVIC priority 0.

Fault recovery is never automatic (ADR-010): `stepgen_clear_fault()` for a
`FAULT`, and `stepgen_clear_emergency_stop()` for an E-stop — the former
cannot clear the latter, and neither can clear an E-stop whose input is
still asserted. That last interlock is a predicate the safety subsystem
registers with `stepgen_set_estop_gate()`; with nothing registered there is
no physical interlock at all, which is what the on-target test HV-40
checks.

---

## CubeIDE project settings: already in `.cproject`

Nothing to do. The project's own folders are registered in **both** the
Debug and Release configurations:

| Setting | Value |
|---|---|
| Include paths | `../Motion/Inc`, `../Net/Inc`, `../Safety/Inc`, `../IO/Inc`, `../Platform/STM32F407/Inc` |
| Source folders | `Motion`, `Net`, `Safety`, `IO`, `Platform/STM32F407` |

`Platform/Host` is deliberately **not** a source folder: it holds the
simulation ports, and compiling them for the target would collide with the
STM32 ports symbol for symbol.

The `.ioc` carries none of this — CubeMX does not manage source folders —
so a CubeMX regeneration cannot remove it either. What it can do is rewrite
`Core/`; see below.

`STEPGEN_BUFFERS_SECTION` no longer has to be set by hand either. It
defaults to `.stepgen_ram` in `stepgen.c` whenever `STM32F407xx` is
defined, because both build configurations link
`STM32F407VETX_FLASH.ld`, which is the file that defines that section — so
the section name is a fact about this project, not a build-time choice.

That default exists because forgetting the symbol did **not** fail the
build: the ring fell back into SRAM1 next to the Ethernet buffers, the
ADR-012 bus isolation quietly disappeared, and only HV-03 would have caught
it, at runtime, on hardware. A `-D` on the command line still overrides it
(the `Makefile` passes one), and a host build defines nothing, so the unit
tests place the ring normally.

Confirm it landed correctly after any build:

```sh
arm-none-eabi-nm -S CNC5AX-ETH.elf | grep g_step_buf
# 2001c000 00001000 b g_step_buf     <- SRAM2 base, correct
```

---

## Before running this on a machine

- Confirm the DIR sign convention per axis (`dir_invert`), which §25
  forbids assuming.
- Confirm the EN polarity. `CNC_EN_ACTIVE_HIGH` in `cnc_motion_config.h`
  (`0` active low, the default; `1` active high; active low is the case on every common
  StepStick driver) controls every write to `PD15`. If you change it, also
  change the EN pull resistor on the board and PD15's initial output level
  in CubeMX. HV-06 reports a mismatch.
- Confirm ADR-005's pin move to PA8..PA12 matches the actual board; if
  `PC9` is routed to the X driver, that is a hardware change.
- Run `stepgen_selftest_run_all()` with the drives disconnected and check
  every result. HV-00 is the one that verifies the DMA path really works.
- Work through `../Docs/HARDWARE-VALIDATION.md` with the drives
  disconnected first.
