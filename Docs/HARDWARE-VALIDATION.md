# CNC5AX-ETH Hardware Validation Plan — Motion Engine (Phase 1)

## 1. Why this document exists

`Docs/MOTION-ENGINE.md` Rule 8 and §30, and `Docs/FIRMWARE-ARCHITECTURE.md`
Rule 10, forbid claiming compliance with the STEP-rate / 3-axis
requirement from code inspection, simulation or theoretical peripheral
capability.

> **Configuration change — read this first (ADR-017).** For the
> `STM32F407xx` firmware variant the per-axis STEP requirement is **1 MHz**
> (not the original 2 MHz) and the base tick is **2 MHz / 500 ns** (TIM8
> ARR = 83, not 41). Every expected value below is written for that
> configuration. Where this document quotes the original 2 MHz / 4 MHz
> values it says so. **Any result recorded in §6 before this change was
> taken at the 4 MHz tick and is marked obsolete there; it is kept as
> history, not as evidence for the current configuration.** The target part
> is the STM32F407VET6 (512 KB flash); the tests are unaffected by that.

This is the procedure that turns those requirements into measurements.
Until a test here has been executed on the real board and its result
written into the table in §6, the corresponding claim **is not made**.

| Kind | Where it runs | What it proves |
|---|---|---|
| **HV-0x** | In firmware, on target | Hardware assumptions the source depends on |
| **HV-1x** | Scope / logic analyser | The externally observable STEP/DIR waveform |
| **HV-2x** | In firmware, on target | Ethernet/PHY configuration (Phase 2) |
| **HV-3x** | Wire + scope | The C5P1 protocol end to end (Phase 3) |
| **HV-4x** | In firmware, on target | Digital-input and E-STOP configuration (Phase 4) |
| **HV-5x** | In firmware + meter/scope | Relay, LEDs and spindle PWM (Phase 5) |

HV-0x is implemented in
`Firmware/Platform/STM32F407/Src/stepgen_selftest_stm32f4.c`
(`stepgen_selftest_run_all()`). The HV-1x stimulus patterns
(`stepgen_stim_*`) are in the same file.

---

## 2. Equipment

| Item | Minimum | Why |
|---|---|---|
| Oscilloscope | ≥ 200 MHz, ≥ 1 GSa/s, 2 ch | A 500 ns pulse needs ≳ 5 samples on each edge (the original 250 ns pulse needed the same instrument) |
| Logic analyser | ≥ 100 MSa/s, 8 ch | 10 ns resolution; enough for ±1 tick on all 10 STEP/DIR lines |
| Probes | 10:1, short ground spring | A ground clip lead fabricates ringing on a 500 ns pulse |
| Ethernet load generator | PC with `iperf3` or similar | HV-15 needs line-rate traffic at the controller |
| SWD probe | ST-LINK or similar | Reading self-test results and DWT counters |

**Probing note.** Probe at the driver-side end of the STEP/DIR track, not
at the MCU pin, and always with a short ground spring. At 1 MHz with
500 ns pulses a standard ground lead adds enough inductance to produce
overshoot that is an artefact of the probe, not of the controller.

---

## 3. Signals under test

From `Docs/PINOUT.md` (post-ADR-005):

| Signal | Pin | Note |
|---|---|---|
| STEP_X..STEP_B | PA8, PA9, PA10, PA11, PA12 | One GPIO port, one DMA stream, one BSRR word per tick |
| DIR_X..DIR_B | PD8..PD12 | CPU-timed writes (ADR-006) |
| EN | PD15 | Polarity is the build option `CNC_EN_ACTIVE_HIGH` (default 0). The default, and the build used for ESTOP-01 and later, is **active LOW: LOW (≈0 V) = drivers enabled, HIGH (≈3.3 V) = disabled**; 1 would make HIGH enable, matching the prototype's `R9` pull-up. Criteria written for a specific polarity say so. |

Because all five STEP pins are in one 32-bit word, a multi-axis tick is a
single bus cycle — there is no cross-port skew to measure, which is one of
ADR-005's stated benefits and is worth confirming rather than assuming
(HV-11).

**Before powering a machine:** `PD15` is active low (default build), so HIGH
is safe. The firmware drives it HIGH before configuring it as an output,
and again on every integrity fault and emergency stop. Confirm the
HIGH-at-reset behaviour on the bench (HV-06b) with the drives disconnected
before trusting it.

---

## 4. Firmware self-tests (HV-0x)

Run `stepgen_selftest_run_all()` after `stepgen_init()`, with the drives
disconnected or unpowered. Read the results array over SWD.

### HV-00 — The STEP DMA path actually works (**load-bearing**)

This test settles ADR-012 empirically.

ADR-002/004/005 route `TIM2_UP → DMA1_Stream1 → GPIOA->BSRR`, and the
`.ioc` is still configured that way. Read against RM0090 Rev 22 that path
cannot work at all: §2.1 does not list the DMA1 *peripheral* bus among the
bus-matrix masters, Figure 33's note says the same, GPIOA is an AHB1
peripheral reachable only through the matrix, and §10.3.16/§10.3.17 put
`DMA_SxPAR` on the peripheral port. The Phase 1 firmware therefore uses
`TIM8_UP → DMA2_Stream1 Ch7` (RM0090 Table 44).

*Method.* Start the timebase, spin 250 µs of CPU cycles, confirm
the stream's `NDTR` fell by the expected number of transfers (modulo the ring).

*Pass.* Advanced by the expected count ±5%, with zero DMA errors.

*Diagnostic value.* The same test built against DMA1_Stream1 should
**fail** — no transfers at all. If it unexpectedly passes on DMA1, the
reading above is wrong and ADR-012 should be withdrawn. Running both is
the cheapest way to close the question for good.

### HV-01 — BSRR set bits take priority over reset bits

Every tick writes `set_bits | (all_step_pins << 16)`. If `BR` won over
`BS`, no STEP pulse would ever appear.

*Method.* Timebase stopped: write `mask | (mask << 16)`, read back `ODR`.
*Pass.* `ODR & mask == mask`, then `0` after a reset-only write.

### HV-02 — Base tick is exactly the configured tick (2 MHz)

*Pass.* `TIM8_CLK / (ARR+1) == 2 000 000` (ARR = 83) with no rounding, and
equal to `stepgen_port_get_tick_hz()` — the tick the engine is *configured*
for, which is `STEPGEN_TICK_HZ` unless `stepgen_configure_max_rate()` has
lowered it. (Originally 4 000 000 with ARR = 41.) A fractional divider would
put a systematic error on every commanded feed rate.

### HV-03 — Ring buffer is in SRAM2

*Pass.* Base address within `0x2001C000 .. 0x2001FFFF`.
*If it fails,* the linker fragment
(`Firmware/Platform/STM32F407/linker/stepgen_sram2.ld`) was not applied
and the Ethernet/motion bus isolation does not exist.

### HV-04 — Worst-case refill cost (**the CPU-load figure**)

The host benchmark (`make bench`) is an x86 algorithm proxy and proves
nothing about the Cortex-M4. This is the only legitimate source.

*Method.* Run HV-12 (5 axes at the 1 MHz ceiling) for ≥ 60 s, read
`stepgen_status_t.fill_cycles_max` (DWT-timed around each refill). From the
debugger, after `call stepgen_stim_max_rate(5, N)`:
`print 'stepgen.c'::g_fill_cycles_max`.

*Deadline.* One ring half = 512 ticks = **256 µs = 43 008 cycles** at
168 MHz (was 128 µs = 21 504 cycles at the 4 MHz tick).
*Pass.* `fill_cycles_max * 2 < 43 008`, i.e. **`fill_cycles_max` <
21 504** — ≤ 50% duty (Rule 5: margin, not the specification boundary).
Record the result at **both** CubeIDE configurations, Debug (`-Og`) and
Release (`-Os`); both must pass.

*Expectation and risk — ESTIMATES, not measurements.* The refill does the
same work per half as before; only the deadline changed. From a Cortex-M4
timing model driven by an execution trace of the real code, calibrated on
the one real data point (model 17 652 vs measured 17 555 cycles, `-Og`,
C loop), the expected figures are: C loop ≈ 17.7 k at `-Og`/`-O2` (≈ 41%
of 43 008) and ≈ 19.7 k at `-Os` (≈ 46%); the single-asm `emit_run`
≈ 9.4–10.5 k at every level (≈ 22–24%). All of these would pass; none is a
claim until measured. If the measured value is outside the estimate by
more than ~10%, the model is wrong and the estimate must not be quoted.
That is RISK-1 in `Docs/PHASE1-STATUS.md`.

*Prior result (obsolete).* At the original 4 MHz tick (deadline 21 504,
criterion < 10 752) the Debug build measured 17 555 cycles at `-Og` and
21 029 at `-O0`: a FAIL of that configuration, kept in §6 as history. It
says nothing about the current configuration except that the cycle count
per refill is a valid calibration point for the estimates above.

### HV-05 — Emergency-stop path duration

*Pass.* Completes in fewer cycles than one base tick (**84 cycles** at
168 MHz / 2 MHz; was 42 at the 4 MHz tick), so no STEP edge can be emitted
after the stop begins.

### HV-06 — EN polarity agrees with the board and with CubeMX

*Method.* Firmware self-check, run first so it sees the boot state.
`measured` bit 0: `PD15` was already an output at the **enabled** level
when `stepgen_init()` took over. bit 1: `PD15` is not at the disabled
level now, in `SAFE_IDLE`. `expected` records the build's
`CNC_EN_ACTIVE_HIGH`.

*Pass.* `measured` = 0.

*Why it matters.* `CNC_EN_ACTIVE_HIGH` controls every write the firmware
makes to `PD15`, but not the level CubeMX's `MX_GPIO_Init()` applies about
two seconds earlier. If the two disagree, the drives are energised through
those two seconds of every boot, while the firmware believes they are off.
Bit 0 is exactly that mismatch. Fix it with PD15's initial output level in
CubeMX, not in code. The tree now sets it High, for `CNC_EN_ACTIVE_HIGH=0`;
the bench confirmation (single-shot on `PD15` across power-up and across a
debugger Reset: no LOW at any point) is recorded in §6 as HV-06b. Confirm the direction on a meter as well: with the
drives connected, `SAFE_IDLE` must leave the motors free to turn by hand.

---

## 5. Waveform tests (HV-1x)

### HV-10 — Single-axis 1 MHz waveform

*Stimulus.* `stepgen_stim_max_rate(1, 10)` (runs at `stepgen_max_rate_hz()`,
1 MHz by default).
*Measure on STEP_X (PA8), 200 ns/div.*

| Quantity | Requirement | Expected |
|---|---|---|
| Period | 1 µs | 1 µs ± timer accuracy |
| Frequency | 1.000 MHz | 1.000 MHz |
| High time | > 100 ns | 500 ns |
| Low time | > 100 ns | 500 ns |
| Rise time | clean, monotonic | load-dependent |
| Overshoot / ringing | must not re-cross the driver's input threshold | — |

Also record a frequency-counter reading over ≥ 10 s. Drift here is a
clock-tree error, not a generator error.

*This is the default profile (every axis at 1 MHz).* Since ADR-018 the width
follows the axis' configured maximum rate; the other widths are HV-60.

### HV-11 — Three axes simultaneously at 1 MHz (**the requirement**)

*Stimulus.* `stepgen_stim_max_rate(3, 60)` — X, Y, Z.

| Quantity | Pass criterion |
|---|---|
| Per-axis frequency | 1.000 MHz ± 0.01% on all three |
| Missing pulses in 60 s | 0 |
| Extra pulses in 60 s | 0 |
| Inter-axis skew | record; expected ~0, since one BSRR write drives all five pins (ADR-005) |
| Edge-to-edge jitter | record — §20 leaves the limit TBD, so this measurement should be what sets it |

*Pulse accounting.* Compare the analyser's edge count against
`stepgen_status_t.pos_output`. They must agree exactly. This is the test
that demonstrates the **minimum guaranteed capability** of §4.2.

*Expected count.* Not `rate × duration` but `floor(inc × (D − g) / 2^32)`
with `D` the queued ticks and `g` the axis' leading guard
(`g_stepgen_stim_timing[a].guard_ticks`, ADR-018): the guard ticks at the
start of motion are reserved idle for the DIR write (ADR-006), once per
start, not per segment. **`g` is 5 at the default profile** (it was the
constant 3 before ADR-018), so at the ceiling over 10 s (D = 20 000 000
ticks) the expected count is `(20 000 000 − 5) / 2` = **9 999 997** (the
figure 9 999 998 in the rows below was measured with the old `g = 3`
build). The host test `test_stepgen` asserts the same rule per axis.
`Tools/analyze_la_edges.py --guard` takes the guard (one value, or a comma
list for a mixed profile).

*Read the debugger state before or after, not during.* `stepgen_stim_*`
now drains its queue and stops the engine before returning to the debugger
(see the stimulus note in HV-10/HV-16 about stale replay); with an older
build the capture contains uncounted pulses from the halted core.

### HV-12 — Five axes simultaneously at 1 MHz

*Stimulus.* `stepgen_stim_max_rate(5, 60)`. Exceeds the requirement.
Record either way; if it passes it may be reported as *measured*, never
as *expected*.

### HV-13 — Mixed incommensurate rates

*Stimulus.* `stepgen_stim_mixed_rates(60)` — with C = `stepgen_max_rate_hz()`
= 1 MHz: 1 000 000 / 999 999 / 500 000 / 333 334 / 166 665 Hz (C, C−1,
C/2, C/3+1, C/6−1), chosen so the relationship between axes is exercised
at every relative phase. (The original set at the 2 MHz ceiling was
2 000 000 / 1 999 999 / 1 000 000 / 666 667 / 333 331 Hz.)

*Pass.* Each axis's edge count matches `floor(inc × (D − g) / 2^32)` exactly
(`inc` = `stepgen_rate_from_hz(rate)`, `g` = the axis' guard, 5 ticks at the default profile, see HV-11);
no pulse narrower than 200 ns.

### HV-14 — DIR setup and hold (**ADR-006's margins**)

*Stimulus.* `stepgen_stim_dir_reversal(30)` — Y reverses every two ring
periods at the 1 MHz ceiling, which is ADR-006's stated operating regime.
A ring period is now 512 µs, so a reversal can take up to 512 µs to reach
the pins (ADR-017).

*Measure* STEP_Y (PA9) and DIR_Y (PD9), 10 ns resolution or better.

> **Amended by ADR-018 (2026-12-18).** The first run of this test (results
> table) was on the build with the fixed `g = 3`. It showed that ADR-006's
> hold argument was wrong by one tick (hold = `L`, not `T + L`) and that `L`
> is ≈ 1.6 µs, not 502 ns. The firmware now derives `g` and a trailing quiet
> window per axis; the table below is the **new** expectation. Re-run this
> test on the ADR-018 build and read the timing from
> `g_stepgen_stim_timing[1]` (Y) after `call stepgen_stim_dump_timing()`.
> Hold is judged from the **falling** edge of the last pulse.

| Quantity | Requirement | Expected on the ADR-018 build, default profile |
|---|---|---|
| DIR hold (last STEP **falling** edge → DIR change) | ≥ 200 ns; requested 1 000 ns | **≥ 1 000 ns at any `L`** (3 quiet ticks before the boundary: `c·T`, `c` = 2); ≈ 2 625 ns at `L` ≈ 1.6 µs (+500 ns the other parity) |
| DIR setup (DIR change → first STEP rising edge) | ≥ 200 ns; requested 1 000 ns | **≥ 1 000 ns at `L` ≤ 2 µs**; `(g+1)·T − L` = 6 × 500 − 1 625 = **1 375 ns** at the measured `L` (+500 ns the other parity) |
| Spurious STEP during a DIR change | none | none |

Judge with `Tools/analyze_dir_reversal.py capture.vcd --step D0 --dir D1
--req-setup-ns 1000 --req-hold-ns 1000 --width-ns 500`, which prints MET /
NOT MET after taking one analyser sample off each minimum.

*Method.* Capture ≥ 1000 reversals; report the **minimum** observed setup
and hold, not the average.

*What this specifically validates.* ADR-006's latency budget `L` contains
two line items the ADR itself flags as external estimates (Cortex-M4
exception entry ≈ 12 cycles, AHB1 GPIO write ≈ 2 cycles) and one proposed
numeric reading of a qualitative rule (a ≈300 ns WCET ceiling for
priority-0/1 handlers). This test measures the outcome those estimates
feed. Record the **minimum setup**: since ADR-018 the pass criterion is the
requested time (1 000 ns here), and `L` follows from `L = (g+1)·T − setup`.
An `L` above the 2 µs budget (`STEPGEN_DIR_LATENCY_NS`) means the leading
guard must be lengthened.

The host suite already asserts the same properties on the reconstructed
waveform and measures 25000 ns hold / 1500 ns setup (12500 / 750 ns at the
original tick). HV-14 confirms it on
silicon, where the GPIOD write is a real CPU store subject to real
interrupt latency — which the host simulation cannot model.

### HV-60 — Per-axis timing profiles (**ADR-018**)

*Why.* Since ADR-018 the STEP width and the DIR setup/hold times follow each
axis' configured maximum rate. The only widths and guards measured so far are
the 1 MHz default's old values (HV-10..HV-14). Every other profile is
host-computed and **NOT RUN**.

*Stimulus (all from the debugger, engine in SAFE_IDLE or READY).*

```text
call stepgen_stim_set_rates(X, Y, Z, A, B)      -> true; fills g_stepgen_stim_timing[]
print g_stepgen_stim_timing                     -> width_ns, guard_ticks, trail_ticks, ...
call stepgen_stim_max_rate(5, 10)               -> every axis at ITS OWN maximum
call stepgen_stim_dir_reversal_axis(axis, 10)   -> one axis reversing at its maximum
```

Record `g_stepgen_stim_timing[]` (it carries the expected numbers) and
`g_fill_cycles_max` for each profile. One lead per capture, or separate
grounds (see the HV-13 cross-talk note).

| ID | Profile `X, Y, Z, A, B` (Hz) | Tick | Expected per axis (host-computed) |
|---|---|---|---|
| HV-60a | 1 M × 5 (default) | 2 MHz | width 500 ns, `g` 5, `q` 3, setup ≥ 1 µs, hold ≥ 1 µs |
| HV-60b | 200 k × 5 | 400 kHz | width 2.5 µs, `g` 2, `q` 3, setup ≥ 5.5 µs, hold ≥ 5 µs; STEP period 5 µs at the maximum |
| HV-60c | 200 k, 200 k, 200 k, 50 k, 50 k | 400 kHz | X, Y, Z as 60b; A, B width **10 µs**, `g` 8, `q` 12, setup ≥ 20.5 µs, hold ≥ 20 µs |
| HV-60d | 1 M, 1 M, 500 k, 100 k, 40 k | 2 MHz | 40 kHz axis: width 12.5 µs, `g` 53, `q` 75, setup ≥ 25 µs; check the spread fits |
| HV-60e | 1 M, 1 M, 1 M, 1 M, 5 k | — | `stepgen_stim_set_rates` returns **false** (windows do not fit), tick and timing unchanged |
| HV-60f | 1 M, 500 k × 4 | 2 MHz | refill worst case: four 2-tick axes; 10 s count and `g_fill_cycles_max` (`--guard 5,7,7,7,7`; 9,999,997 and 4 × 4,999,998) |

*Measure and pass, per axis of 60a–60d.*

1. STEP high width equals `width_ns` ± one analyser sample; no pulse narrower
   (glitch filter `--min-width-ns` as in HV-13).
2. STEP period at the maximum equals `1/f`; low time ≥ width.
3. Pulse count over 10 s equals `floor(inc × (D − g) / 2^32)` with that axis'
   `g` (`analyze_la_edges.py --stream --tick-hz T --duration 10 --guard g0,g1,…
   --expect-hz f0,f1,…`).
4. `stepgen_stim_dir_reversal_axis(axis, 10)`: minimum DIR setup ≥
   `setup_req_ns`, minimum hold from the falling edge ≥ `hold_req_ns`, no DIR
   glitch (`analyze_dir_reversal.py --req-setup-ns --req-hold-ns --width-ns`).
   At least one fast axis **and** one slow axis in 60c.
5. `g_underruns` 0, state READY, `faults` 0 after each run; `pos_output` equals
   the analyser count.
6. `g_fill_cycles_max` per profile. 60c and 60d are the first runs of the
   widening pass: this is its HV-04 figure (criterion < 50 % of the half-ring
   deadline, which is **larger** at 400 kHz: 1.28 ms = 215 040 cycles).

*HV-60a, reversal part, first run* (2026-12-27, as reported; `-Os`, ADR-018
build before the half-boundary fix, 24 MS/s, 8 s capture, axis Y):
`g_stepgen_stim_timing[1]` as expected (width 500 ns, `g` 5, `q` 3, setup/hold
requested 1000 ns). 7,731 DIR transitions, no DIR glitch. Setup minimum
1,333 ns (DIR falls) / 1,792 ns (DIR rises). Width 458 to 542 ns, within one
sample (the script's `NOT MET` was a rounding error in the script, fixed).
`g_underruns` 0, state READY, `faults` 0, `pos_planned` = `pos_output` =
-4627, `g_fill_cycles_max` 9,018. **Defect:** hold from the falling edge was
257.0 to 257.7 µs, not about 2.6 µs, because every reversal slipped by a whole
ring half and about a quarter of the commanded steps were not emitted
(reproduced on the host). Not passed; fixed in firmware, **re-run needed**.
After the fix expect hold about 2.6 / 3.1 µs and a maximum STEP period of a
few µs.

*HV-60a, reversal part, second run* (2026-12-27, as reported; build with the
half-boundary fix, `55ef46c`; optimisation level not restated, `-Os` asked
for; same wiring and command): 7,885,406 STEP pulses, 7,731 DIR transitions,
no DIR glitch (gaps 1,024,000 to 1,024,083 ns). **Setup** minimum 1,833 ns
(mean 1,866). **Hold** from the falling edge 2,625 to 2,667 ns (from the
rising edge 3,125 to 3,167 ns). Width 458 to 542 ns. Longest STEP period
5,042 ns. About 1,020 pulses per 1,024-pulse direction segment, the 4 silent
steps the host model gives. All three script checks `MET`. `g_underruns` 0,
state READY, `faults` 0, `pos_planned` = `pos_output` = -1,
`g_fill_cycles_max` 9,186 (21.4 % of 43,008). **Reversal part passed.** The
8 s capture does not cover the whole 10 s stimulus, so the pulse count was not
checked here (part two).

*HV-60a, part two, pulse count* (2026-12-27, as reported; same firmware,
`stepgen_stim_max_rate(5, 10)`, 16 MS/s, 12.5 s capture, PA8 to PA12,
`analyze_la_edges.py --stream --guard 5`): **9,999,997 rising edges on each of
X, Y, Z, A, B, `MATCH`**, no period longer than 1.5 × nominal, 999,958 edges in
every full 1 s bin (-42 ppm, analyser against MCU clock), high and low widths
437.5 to 562.5 ns (500 ns ± one sample), skew against X at most one sample.
`pos_planned` = `pos_output` = 9,999,997 on all five axes, `g_underruns` 0,
state READY, `faults` 0, `g_fill_cycles_max` **10,241** (23.8 % of 43,008; the
5-axis HV-12 figure on the previous build was 9,700; the cause of the
difference is not established). **HV-60a passed** (no Ethernet or input load).

*HV-60b, reversal part, first run* (2026-12-27, as reported; 200 kHz on all
axes, 16 MS/s): `g_stepgen_stim_timing[1]` as expected (width 2,500 ns, `g` 2,
`q` 3, requested 5,000 / 5,000, guaranteed 5,500 / 5,000 ns). 1,954 DIR
transitions, gaps 5,120,188 to 5,120,250 ns. Setup minimum 5,813 ns (DIR
falls) / 8,313 ns (rises); hold from the falling edge 6,625 / 9,125 ns;
longest STEP period 17,563 ns: all as computed. `g_underruns` 0, READY,
`faults` 0, `g_fill_cycles_max` 9,185. **Two defects, both at the end of the
run, so not passed:** (1) the stimulus helper waited a fixed 5 ms before
stopping, too short at this tick, and stopped mid-motion: 268 of the 1,996,012
pulses the host model gives were never played, and `pos_output` -722 differs
from `pos_planned` -978; (2) stopping mid-motion left STEP high for 54 µs (the
one width outlier, 54,188 ns, necessarily the last pulse), because disabling
the DMA stream raised the ring interrupt before the pins were forced low. Both
fixed, **re-run needed**. `pos_output` after a stop in motion is still only
accurate to a ring half (`Docs/PROTOCOL.md` §11).

*HV-60b, reversal part, second run* (2026-12-27, as reported; `e74bcb2`,
16 MS/s, 13 s capture covering the whole stimulus): **1,996,012 STEP pulses,
exactly the host model's count**, `pos_output` = `pos_planned` = -978, 1,954
DIR transitions (gaps 5,120,188 to 5,120,250 ns). Setup minimum 5,813 ns,
hold from the falling edge 6,625 ns, width 2,438 to 2,563 ns (2,500 ns ± one
sample), longest STEP period 17,563 ns; all three script checks `MET`.
`g_underruns` 0, READY, `faults` 0, `g_fill_cycles_max` 9,174. **Reversal part
passed**; both stop-path defects are gone in this run.

*HV-60b, count part* (2026-12-27, as reported; same firmware,
`stepgen_stim_max_rate(5, 10)`, 16 MS/s, 12.5 s, PA8 to PA12): **1,999,999
rising edges on each of X, Y, Z, A, B, `MATCH`**, `pos_output` = `pos_planned`
= 1,999,999 on all five, periods 4,938 to 5,063 ns, none above 1.5 × nominal,
widths 2,438 to 2,563 ns, -43.5 ppm against the analyser clock, `g_underruns`
0, READY, `faults` 0, `g_fill_cycles_max` 10,231 (4.8 % of the 215,040-cycle
half-ring at this tick). **HV-60b passed** (no Ethernet or input load).

*HV-60c, slow-axis reversal* (2026-12-28, as reported; X, Y, Z 200 kHz, A, B
50 kHz, axis A reversing, 16 MS/s): `g_stepgen_stim_timing[3]` as expected
(width 4 ticks = 10,000 ns, `g` 8, `q` 12, requested 20,000 / 20,000,
guaranteed 20,500 / 20,000 ns). **495,340 STEP pulses, exactly the host
model's count**, `pos_output` = `pos_planned` = -978, 1,954 DIR transitions, no
glitch. Setup minimum 28,313 ns, hold from the falling edge 21,625 ns, width
9,938 to 10,063 ns, longest STEP period 70,063 ns; all three script checks
`MET`. `g_underruns` 0, READY, `faults` 0, `g_fill_cycles_max` **20,847**
(9.7 % of 215,040). First hardware run of the wide-pulse pass: it roughly
doubles the refill cost (10,231 without it). That matters at the 2 MHz tick
of HV-60d, where the half-ring is only 43,008 cycles.

*HV-60c, fast-axis reversal* (2026-12-28, as reported; same profile, axis Y
reversing): **1,996,012 STEP pulses, the host model's count**, `pos_output` =
`pos_planned` = -978, 1,954 DIR transitions; setup minimum 5,813 ns, hold from
the falling edge 6,625 ns, width 2,438 to 2,563 ns, longest STEP period
17,563 ns, all `MET`; `g_underruns` 0, READY, `faults` 0,
`g_fill_cycles_max` 20,692.

*HV-60c, count part* (2026-12-28, as reported; same profile,
`stepgen_stim_max_rate(5, 10)`, 16 MS/s, 12.5 s, PA8 to PA12,
`analyze_la_edges.py --stream --guard 2,2,2,8,8`): `pos_output` =
`pos_planned` = 1,999,999 (X, Y, Z) and 499,999 (A, B), `g_underruns` 0,
READY, `faults` 0, `g_fill_cycles_max` 22,586 (10.5 % of 215,040). Analyser,
raw: X, Y, Z 1,999,999 and A 499,999, `MATCH`; B 500,000, one extra edge, a
single-sample (62.5 ns) high on B while it was low. With
`--min-width-ns 200` exactly that one is removed and **all five `MATCH`**;
widths 2,438 to 2,563 ns (X, Y, Z) and 9,938 to 10,063 ns (A, B), nothing
missing. The firmware writes the pins once per 2.5 µs tick and cannot make a
62.5 ns pulse; analyser-lead cross-talk as in HV-13 is the likely cause, not
proved (no single-lead capture of B). **HV-60c passed** (no Ethernet or input
load).

*HV-60d, count part, first run* (2026-12-29, as reported; X, Y 1 MHz, Z
500 kHz, A 100 kHz, B 40 kHz, 16 MS/s, 12.5 s, `--min-width-ns 200`):
`pos_output` = `pos_planned` = 9,999,997 / 9,999,997 / 4,999,998 / 999,998 /
399,998, the host model's counts; `g_underruns` 0, READY, `faults` 0. Analyser:
Z, A, B `MATCH`; X and Y 9,999,996, one short, because the capture started on
the first pulse (first edges of Z, A, B fall exactly 2, 18 and 48 µs after it,
as the guards predict, so the first X/Y pulse was the initial level, not an
edge). Z had 24,755 spikes under 200 ns removed (analyser cross-talk as in
HV-13, not proved). Widths within one sample of 500 ns / 1 / 5 / 12.5 µs.
**Not passed: `g_fill_cycles_max` 29,913, 69.6 % of the 43,008-cycle half**
(criterion < 50 %). The widening pass searched every ring word once per wide
axis; it now computes the pulse ticks from the DDA phase (same output,
bit for bit, in a host comparison). **Re-run needed.**

*HV-60d, count part, second run* (2026-12-29, as reported; `ba00575`, same
profile and capture settings): `pos_output` = `pos_planned` = the model's
counts, `g_underruns` 0, READY, `faults` 0. Analyser: **all five `MATCH`**;
spikes under 200 ns removed on Z (24,814), A (226), B (28,406), none on X, Y.
**Not passed: `g_fill_cycles_max` 22,037, 51.2 %** (limit 50 %). An
instruction count per refill on a Cortex-M4 model then showed this profile is
not the worst: with four 500 kHz axes beside a 1 MHz one the same firmware
runs 23,131 instructions against 14,922 here (about 80 % of the half,
estimated). The per-pulse loop was rewritten: 12,309 instructions for this
profile, 15,002 for the four-500 kHz one (all 1 MHz: 7,615). Estimates from
these: about 18,000 and about 22,000 cycles. **HV-60d re-run and HV-60f
needed.**

*HV-60d, count part, third run* (2026-12-29, as reported; `26e92f7`, same
profile and capture settings): positions equal the model's counts,
`g_underruns` 0, READY, `faults` 0, **`g_fill_cycles_max` 19,498 (45.3 %)**.
Analyser: all five `MATCH`; spikes under 200 ns removed on Z (24,843), A (181),
B (23,346). **HV-60d count part passed** (no Ethernet or input load). The
reversal part has not been run.

*HV-60, extra low-rate run* (2026-12-29, as reported; `26e92f7`;
`stepgen_stim_set_rates(200000, 50000, 10000, 1000, 100)`, tick 400 kHz,
`stepgen_stim_max_rate(5, 10)`, `--guard 2,8,40,80,80`): `pos_output` =
`pos_planned` = 1,999,999 / 499,999 / 99,998 / 9,999 / 999, `g_underruns` 0,
READY, `faults` 0, `g_fill_cycles_max` 18,280 (of 215,040). Analyser: **all
five `MATCH`**, no spike removed; high widths within one sample of 2.5 / 10 /
50 / 100 / 100 µs (A and B at the 100 µs cap), periods 5 µs / 20 µs / 100 µs /
1 ms / 10 ms. **Passed** (no Ethernet or input load).

*HV-60d, reversal part* (2026-12-29, as reported; `26e92f7`, X, Y 1 MHz, Z
500 kHz, A 100 kHz, B 40 kHz; `stepgen_stim_dir_reversal_axis(4, 10)`, B =
PA12 / PD12, 16 MS/s): 375,015 pulses and `pos_output` = `pos_planned` = -1 (B),
as the host model; 9,766 DIR transitions, `g_underruns` 0, READY, `faults` 0,
`g_fill_cycles_max` 11,482. Setup 25,375 ns minimum (requested 25,000), 50,375
maximum, hold from the falling edge 31,063 to 51,125 ns, width 12,438 to
12,563 ns, longest STEP period 89,063 ns, all `MET`. The maximum setup is about
5 µs above the model's 45.4 µs; the script counts one more setup than hold
sample, so it is probably the first DIR write before any STEP (not checked in
the capture). **HV-60d passed** (no Ethernet or input load).

*HV-60f* (2026-12-29, as reported; `26e92f7`; `stepgen_stim_set_rates(1000000,
500000, 500000, 500000, 500000)`, `stepgen_stim_max_rate(5, 10)`, 16 MS/s,
12.5 s): `pos_output` = `pos_planned` = 9,999,997 and 4 x 4,999,998,
`g_underruns` 0, READY, `faults` 0, **`g_fill_cycles_max` 20,475 (47.6 %)**.
Analyser: all five `MATCH`, no spike removed; high widths 438 to 563 ns (X) and
938 to 1,063 ns (the others). **HV-60f passed** (no Ethernet or input load; the
margin under the 50 % limit is 1,029 cycles).

*HV-60e* (2026-12-29, as reported; `26e92f7`):
`stepgen_stim_set_rates(1000000, 1000000, 1000000, 1000000, 5000)` returned
`false`; `g_stepgen_stim_timing[4]` still the default (`max_rate_hz`
1,000,000, `width_ticks` 1, `width_ns` 500, `guard_ticks` 5, `trail_ticks` 3,
setup and hold 1,000 ns). **HV-60e passed.**

*Not covered, on purpose.* Behaviour under Ethernet or input load (HV-15,
HV-43: `L` may exceed the 2 µs budget there), and any real driver's response.

### HV-15 — Timing isolation from Ethernet (**the isolation requirement**)

Run **after** Phase 2 brings up the link; the stimulus exists now so the
baseline can be captured immediately.

1. 60 s of HV-11 with the Ethernet cable unplugged. Record jitter, pulse
   count, `fill_cycles_max`.
2. Repeat with the link up and idle.
3. Repeat under a unicast flood at line rate plus broadcast traffic.
4. Repeat with the flood aimed at the controller's own UDP port.

| Quantity | Pass criterion |
|---|---|
| Missing or extra STEP pulses | 0 in every condition |
| STEP period | unchanged within measurement resolution |
| Added edge jitter | record; must be attributable to bus contention, not CPU scheduling |
| `underruns` | 0 |
| `starved_ticks` | 0 |

*What a failure means.* Any missing or duplicated pulse under load makes
the isolation claim false. Once a ring half is committed the waveform is
produced by the timer and DMA alone, so Ethernet can only affect it
through (a) AHB bus contention — which SRAM2 placement addresses, since
Ethernet uses SRAM1 and the two are separate bus-matrix slaves — or
(b) delaying a refill past its deadline, which hard-faults rather than
corrupting motion.

*Also check DIR under load.* Unlike STEP, the DIR write **is** CPU-timed,
so it is the part of the design genuinely exposed to interrupt latency.
Re-run HV-14 during condition 4 and confirm the minimum setup margin has
not collapsed.

### HV-16 — Underrun behaviour is safe

*Method.* Stall the refill deliberately (a breakpoint in
`DMA2_Stream1_IRQHandler`, or an artificially long higher-priority ISR)
while running at the 1 MHz ceiling.

*Pass.* Within one ring half (**256 µs**; 128 µs originally) the engine
enters `FAULT` with
`STEPGEN_FAULT_BUFFER_UNDERRUN`, STEP goes low, and `EN` deasserts.
**No stale replay of the previous half may reach the pins.**

This is a safety test: a stale replay is uncommanded machine motion.

> **Observed on the board (2026-12-16, as reported), during HV-10:** with the
> CPU halted by the debugger, STEP kept running for minutes — circular DMA
> replays the last ring contents with no CPU involved. On resume the refill
> ISR saw the missed half-transfers, the engine went to `FAULT`, and STEP
> stopped. So the detection works, but it can only act when the CPU runs
> again: **while the CPU is stalled for any reason (debugger halt, a hung
> ISR, a hard fault) stale STEP words keep reaching the pins**, and the
> "no stale replay may reach the pins" criterion above cannot be met by
> software during the stall itself. This is an architectural property of
> DMA-driven STEP, not a bug of one build; whether it needs a hardware
> mitigation (an independent watchdog that stops TIM8/EN, or a driver-side
> timeout) is an owner decision. No watchdog exists in the firmware today.

*Repeatable form.* `call stepgen_stim_underrun(10)` (self-test build, default
profile): all five axes at 1 MHz, after 100 ms the refill interrupt is held
off for 10 ms with `BASEPRI`, then released. Capture `PA8` and `PD15`
(`analyze_la_edges.py --stream --names STEP,EN --expect-hz 1000000,0`).

*Expected.* STEP runs about 110 ms (100 ms plus the stall: the replay), then
stops; `PD15` goes to the disabled level (HIGH, `CNC_EN_ACTIVE_HIGH=0`) within
microseconds of the last edge and no STEP edge follows. `g_state` FAULT,
`faults` 1 (`BUFFER_UNDERRUN`), `g_underruns` 1. The STEP count on the wire
exceeds `pos_output` by about the pulses replayed: after this fault the
position is lost and the machine must be homed again.

*HV-16 run* (2026-12-29, as reported; `6b37406`, `stepgen_stim_underrun(10)`,
16 MS/s): 109,485 STEP pulses on `PA8`, train 109.489 ms (110 ms less the
0.512 ms of idle halves the start pre-fills); `PD15` rose to disabled 63 ns
(one sample) after the last STEP edge, no edge after it. `g_state` FAULT,
`faults` 1, `g_underruns` 1, `pos_output` 99,325, `pos_planned` 99,837 (all
axes), `g_fill_cycles_max` 10,027. The wire carries 10,160 pulses more than
`pos_output`: 10 ms of replay plus the not yet committed words.
**Detection and shutdown passed. The "no stale replay" criterion is not met**:
the ring replayed for the whole stall, as the note above says. Result
**PARTIAL** until the owner decides on a hardware mitigation.

*HV-16b — CPU fault while moving.* The fault handlers and `Error_Handler` only
looped, so the DMA would have replayed STEP for ever with the software E-STOP
dead. They now call `stepgen_port_emergency_stop()` and
`io_port_emergency_off()` first. `call stepgen_stim_cpu_fault()` runs all axes
for 100 ms and executes an undefined instruction; capture and command as
above. *Pass:* STEP stops at about 99.5 ms, `PD15` goes HIGH with it, no edge
after. The call never returns; reset.

*HV-16b, first run* (2026-12-29, as reported; `120df81`): **not passed.** STEP
ran on at 1 MHz to the end of the capture (5.9 s) and `PD15` never left the
enabled level; positions frozen at 99,325 / 99,837, `faults` 0, state still
RUNNING (the handlers do not change it). So `stepgen_port_emergency_stop()`
had not run. Where the CPU was is not yet known. One candidate, not verified:
the debugger halts the core on entry to the fault (vector catch), before the
handler's first instruction. Resume after the pause and read the CPU state.

*HV-16b, second run* (2026-12-29, as reported; same firmware). GDB reported
`SIGTRAP` at the first line of `HardFault_Handler`: the debugger did halt the
core on fault entry, confirming the candidate above; STEP replayed while it was
halted. On Resume the handler ran: STEP stopped after a 6.435 s train and
`PD15` rose to disabled 0.6 µs after the last edge, no edge in the following
23 s. `$pc` in the handler's loop, `TIM8->CR1` 0x80 (`CEN` 0). **The handler's
shutdown is confirmed. The time from fault to stop was not measured**, because
the debugger held the core. To measure it, clear `DEMCR.VC_HARDERR` before the
call (`set *(unsigned int *)0xE000EDFC &= ~0x400`); expected train about
99.5 ms.

### HV-17 — Command-stream pause holds position with drives live

The counterpart to HV-16, and the one that is easy to get backwards.

*Method.* Run at the 1 MHz ceiling, then stop feeding segments.

*Pass.* STEP stops, `STEPGEN_FAULT_SEGMENT_STARVED` is reported, and
**`EN` stays enabled** (`PD15` LOW with `CNC_EN_ACTIVE_HIGH=0`) — per ADR-010's owner-confirmed decision, so a paused
link never de-energises a stepper and lets an axis drift or drop under
load. Verify with a meter on PD15, and mechanically by confirming the
axis still resists being turned by hand.

*Repeatable form.* `call stepgen_stim_starve()` (self-test build, default
profile): 100 ms at 1 MHz on all axes, then nothing is fed. Capture as HV-16.
*Expected.* STEP runs about 116 ms (100 ms plus the 64 queued segments) and
stops; `PD15` shows only the enabling edge; `g_state` stays RUNNING, `faults` 2
(`SEGMENT_STARVED`), `g_underruns` 0; `pos_output` = `pos_planned` = the STEP
count on the wire. The call returns after the queue has run dry. Do not Resume
before the capture has ended: the core is halted then, only idle words replay,
and a Resume would report an underrun and disable the drives. Reset afterwards.

*HV-17, first attempt* (2026-12-30, as reported; `2fe398e`): **not a valid
run.** The function returned with motion still in the ring, the debugger held
the core and the DMA replayed STEP for 2.78 s until Resume, which raised the
underrun (`faults` 1, state FAULT, `PD15` disabled with the last edge). The
procedure was wrong, not the engine; the stimulus now waits before returning.

*HV-17, second run* (2026-12-30, as reported; `ed6c484`, 12.5 s capture):
116,221 STEP pulses in 116.225 ms, then none; `pos_output` = `pos_planned` =
116,221 on all axes, the host model's count. `PD15` has only its enabling edge:
the drives stayed enabled. When read, `faults` 3, state FAULT, `g_underruns` 1:
the expected readout was `faults` 2, state RUNNING, `g_underruns` 0. Bit 1 is
`SEGMENT_STARVED`; bit 0 is an underrun. An underrun disables `PD15`, which did
not happen inside the capture, so it came after the capture ended, most likely
when the core ran again after the call's halt (not confirmed). The capture
meets the criteria, the variable readout is not clean: **PARTIAL**, one re-run
to read the state before the core runs again. No motor connected, so the
holding torque was not checked.

*HV-17, third run, readout* (2026-12-30, as reported; same firmware, no
capture): after the call, read with `p` and no Resume: state RUNNING, `faults`
2, `g_underruns` 0, `pos_output` 116,221. The clean readout the second run
lacked, which also supports the cause given there. With the second run's
capture, **HV-17 passed**.

### HV-18 — E-STOP (**the one that matters**)

The PE2 EXTI handler exists as of Phase 4 (M3), so this is now runnable.

*Method.* Run HV-12's five-axis 1 MHz stimulus and flood the Ethernet link
at the same time. Trigger the scope on the falling edge of `PE2` and
capture `PE2`, one STEP pin and `EN` (`PD15`).

*Measure.* `PE2` falling edge → last STEP edge, and `PE2` falling edge →
`EN` low.

*Pass.* Both intervals are bounded and repeatable over ≥ 100 presses, with
no dependence on whether the link is loaded or how many axes are moving —
that independence is the actual claim of `Docs/FIRMWARE-ARCHITECTURE.md`
§8, and it is what the NVIC table in ADR-004 exists to deliver. Record the
worst case; do not average.

*Also check, in the same session:* the machine does **not** restart when
the button is released (ADR-010: recovery is explicit), and a clear issued
while the button is still down is refused (ADR-015 decision 4).

HV-18 is closed in three bench steps, each recorded in §6:

| Step | Covers |
|---|---|
| ESTOP-01 | EN cut, latch, refused clear, explicit clear. Idle, no motion. |
| ESTOP-02 | Last STEP edge after the PE2 falling edge, with 1–5 axes at 1 MHz. Debugger-driven. |
| ESTOP-03 | The same with the Ethernet link loaded and motion started by the host. |

HV-18 itself stays PARTIAL until ESTOP-02 and ESTOP-03 pass and the worst
case has been recorded over ≥ 100 presses.

### ESTOP-01 — EN cut, latch, explicit clear (result: PASS, 2026-11-11)

Bench: driver sockets empty, no motor, nothing on the relay. PE2 held low
with a jumper to GND. Build `97df451` with `CNC_EN_ACTIVE_HIGH=0`, so the
expected `PD15` levels are: `SAFE_IDLE` ≈ 3.3 V, `READY` ≈ 0 V,
`EMERGENCY_STOP` ≈ 3.3 V.

| Step | Observed (as reported) |
|---|---|
| A baseline | `SAFE_IDLE` |
| B `stepgen_enable_drives()` | `true`, `READY`, RUN LED blinking, `PD15` ≈ 0 V |
| C press, 10 trials | worst Δt₁ (PE2↓ → `PD15` to the disabled level) **1.55 µs** |
| D clear with button down | `false`, stays `EMERGENCY_STOP` |
| E release, wait | stays `EMERGENCY_STOP`, ERR LED on, EN not re-enabled |
| F clear after release | `true`, `SAFE_IDLE`, EN still disabled |

Reading the number. 1.55 µs is about 260 CPU cycles, i.e. 6 base ticks of
the original 250 ns tick (3 ticks of the current 500 ns tick; the
measurement itself is in time and does not depend on the tick). It is the
whole chain: input synchroniser, NVIC entry, the call
chain in `safety_estop_isr`, and the `PD15` write, which is the fourth
register write in `stepgen_port_emergency_stop()`. HV-05's "42 cycles" (84 at the current tick)
times only the register writes, so the two figures are not in conflict.
At 1 MHz per axis (1 µs period) 1.55 µs is up to two further STEP
pulses per axis (three at the original 2 MHz), which is why ESTOP-02 measures the STEP lines directly.

Not reported for this run, to be added if available: the per-trial values,
the scope capture of the worst trial, the PE2 fall time, and `g_state` /
LED state at step C.

### ESTOP-02 — STEP cut while moving

*Polarity.* Written for `CNC_EN_ACTIVE_HIGH=0`: the disabled level on
`PD15` is HIGH.

*Preconditions.*
1. Driver sockets empty, no motor, nothing on the relay.
2. EN at boot: HV-06b passed on `41c4888` (`PD15` HIGH in every state),
   so this build is the one to test. A build older than `1aedb1d` enables
   the drives for about two seconds at every boot and must not be used.
3. The stimulus functions are not called by firmware, so the linker may
   have discarded them (`--gc-sections`). In the Debugger Console run
   `info address stepgen_stim_max_rate`. If it reports no symbol, turn off
   "Discard unused sections" for the Debug configuration's MCU GCC Linker,
   or add `-Wl,--undefined=stepgen_stim_max_rate` and the same for
   `stepgen_stim_mixed_rates` to its other flags, then rebuild. Record
   which one was used.

*Method.* Logic analyser (≥ 100 MSa/s) on `PE2`, `PD15` and `PA8..PA12`
(STEP X..B); trigger on the falling edge of `PE2`, 20 µs window, 20 %
pre-trigger. With a two-channel scope instead, use `PE2` plus one STEP line
and repeat with a different STEP line per axis. Per trial:

1. Debugger Reset, Resume, wait for boot. `'stepgen.c'::g_state` = 1.
2. Arm the analyser. In the Debugger Console run one stimulus, with a
   window long enough to press the button inside it (30 s):
   `call stepgen_stim_max_rate(1, 30)`, `(3, 30)`, `(5, 30)`, or
   `call stepgen_stim_mixed_rates(30)`.
3. Connect the PE2 jumper to GND while the STEP lines are running.
4. Suspend and read `'stepgen.c'::g_state` (expect 5),
   `'stepgen.c'::g_core.faults` and `'stepgen.c'::g_underruns` (both 0).
   If the state is 4 or an underrun is counted, `EN` dropped for another
   reason: discard the trial.
5. Always Reset afterwards. The stimulus keeps retrying its submit loop
   once the state is `EMERGENCY_STOP`, so the console call never returns;
   do not Resume out of it.

*Measure per trial.* From the PE2 50 % falling crossing: (a) to `PD15`
reaching the disabled level; (b) to the last STEP rising edge on any axis;
(c) to the last STEP falling edge (the forced low); (d) the width of the
last pulse (a pulse cut short); (e) STEP rising edges after (a).

*Trials.* ≥ 20 per stimulus, ≥ 30 for 5 axes. Record the worst case for
each of (a)–(d), not the mean.

*Proposed pass (the repo fixes no numeric bound for E-STOP latency, so
these are proposals, to be confirmed or replaced):*
- (e) = 0 in every trial. The code drops the timer and forces STEP low
  before it writes `PD15`, so no STEP rising edge may follow the EN edge.
- Worst (a) ≤ 2 µs for every stimulus, the bar ESTOP-01 used.
- Worst (a) across 1, 3, 5 axes and mixed rates differs by ≤ 0.5 µs. This
  is the "independent of how many axes are moving" claim.
- Every trial ends in `EMERGENCY_STOP` with no fault bits.

*Limits.* No Ethernet load. The debugger-called stimulus occupies the main
loop, so it does not exercise lwIP. The link-loaded half is ESTOP-03.

*ESTOP-02, first round* (2026-12-30, as reported; `ed6c484`,
`stepgen_stim_max_rate(5, 30)`, three presses; times read from PulseView
screenshots, about one sample; 16 MS/s for presses 1 and 2, 24 MS/s for 3, not
the 100 MS/s asked for):

| Press | (a) PE2↓ to `PD15` disabled | last STEP edge after PE2↓ | last pulse | (e) rises after (a) |
|---|---|---|---|---|
| 1 | 0.69 µs | 0.56 µs | full | 0 |
| 2 | 0.75 µs | 0.73 µs | **cut to about 60 ns** | 0 |
| 3 | 0.71 µs | 0.30 µs | full | 0 |

All five axes stop together. One readout was sent: `EMERGENCY_STOP`, `faults`
0, `g_underruns` 0, after a `call` that returned `false`, so it cannot be tied
to one of the presses (a call that starts motion does not return). The three
presses meet the proposed limits; **ESTOP-02 is not complete** (3 of the 20 or
more trials per stimulus, one stimulus of four).

*ESTOP-02, automatic form* (self-test build). **Removed after the pass**, at
the owner's request, so that nothing in the firmware reuses the relay pin:
`stepgen_stim_estop_auto()` is in the history up to `c2d4a87`, should it be
needed again. `Tools/analyze_estop.py` stays and also measures manual presses. The board presses its own
E-STOP: one wire from the `RELAY` test point (`PB8`) to `PE2`. `PB8` is also
`TIM4_CH3`; for the test it is open drain and the timer pulls it low in
hardware 1.5 to 3 ms after motion starts, at a random moment, and it is put
back as the relay output on return. Same preconditions as above, **nothing on
the relay output, drivers disconnected: this restarts motion after an
E-STOP.**

1. Wire `PB8`-`PE2` with the board unpowered. Analyser: `D0` `PE2`, `D1`
   `PD15`, `D2`..`D6` `PA8`..`PA12`; 16 MS/s, 15 s, no trigger.
2. Reset, Resume, wait for boot, Suspend. The relay-off level of `PB8` holds
   `PE2` low, so the engine is in `EMERGENCY_STOP` (ERR LED on): expected.
3. Start the capture, then `call stepgen_stim_estop_auto(30)`: 30 presses
   each for 1, 3 and 5 axes at maximum and for mixed rates, about 8 s. Expect
   `true`, then `p g_estop_auto`: `presses = 120`, `error = 0`. A non-zero
   `error` is named by `stepgen_estop_auto_err_t` (2: the wire is missing).
4. Export VCD and run `python Tools/analyze_estop.py estop.vcd`.
5. Power off and remove the wire. With it left in, E-STOP stays asserted, and
   switching the relay on would drive `PB8` high against the E-STOP button.

Each press also checks that the latch cannot be cleared while `PE2` is low,
that releasing it does not leave `EMERGENCY_STOP`, and that no fault bit or
underrun is recorded. Not covered: a real button or its wiring, and Ethernet
load (ESTOP-03).

*ESTOP-02, first automatic run* (2026-12-30, as reported; `d8f3965`):
`stepgen_stim_estop_auto(30)` returned `false` with `presses` 28, `error` 3
(`BAD_STOP`), case 0 (one axis): the 29th press did not leave a clean
`EMERGENCY_STOP`. Read afterwards, before reflashing: `faults` 2
(`SEGMENT_STARVED`), `g_underruns` 0. Review found that the stop could be undone or
dirtied by the code it interrupted (`Docs/FIRMWARE-ARCHITECTURE.md`, E-STOP
state), including a cut-through refill raising exactly that bit from the flushed
queue; reproduced on the host and fixed, **re-run on the board still open**.
The three manual presses above were taken on the engine with that defect.

*ESTOP-02, second automatic run* (2026-12-30, as reported; `131015a`):
`true`, `presses` 120, `error` 0. The capture holds 77 of the presses (it was
started late: none of the 1-axis case, 17 of 30 with 3 axes, then 30 and 30):
(a) 0.688 to 0.813 µs, (e) 0. **One press left a STEP line high for about
54 ms**, until the next start (`(c)` = 54,245.625 µs; the script of that build
still printed PASS, and did not name the line). Read from the code: a DMA
transfer accepted before `stepgen_port_emergency_stop()` disabled the stream
can land after its STEP-low write. Fixed by waiting for the stream to stop and
writing low again, as `stop_ring()` already does; the script now reports such a
line and fails. **Not yet confirmed on the board**; HV-05 has to be read again,
because the stop path got longer (51 cycles before, budget 84).

*ESTOP-02, third automatic run* (2026-12-30, as reported; `49dfe74`, all 120
presses captured, 30 each for 1, 3 and 5 axes at 1 MHz and mixed rates):
(a) 0.750 to 0.875 µs, spread of the worst case 0.063 µs, (b) ≤ 0.750 µs,
(c) ≤ 0.813 µs, shortest last pulse 0.062 µs, **no line left high**. Open:
(e) 12 rises after the EN edge (0, 2, 6, 4 per case), at most 0.188 µs wide.
Whether they are pulses on the pins or analyser-lead cross-talk (HV-13) is not
established. HV-05 on this build: 70 cycles, budget 84.

*The 12 rises, listed* (same capture, script at `c2d4a87`): every one starts
0 or 62 ns after the EN edge. In the 3- and 5-axis cases, where all moving axes
run at one rate and phase, only some of them show it (D2+D4; D2+D4+D5 twice).
One DMA write to `BSRR` would raise all of them together, so the reading is
coupling from the EN lead into neighbouring analyser leads (as in HV-13), not
steps on the pins. **Not proved**: needs a capture with the EN lead kept apart.

*ESTOP-02, fourth automatic run, result: PASS* (2026-12-30, as reported;
EN and PE2 analyser leads moved away from the STEP leads; `presses` 120,
`error` 0): 30 presses each for 1, 3 and 5 axes at 1 MHz and mixed rates.
(a) 0.750 to 0.813 µs, spread of the worst case below one sample, (b) ≤
0.750 µs, (c) ≤ 0.813 µs, shortest last pulse 0.062 µs, **(e) 0, (f) 0**. The
rises of the previous capture are gone with the leads apart, which supports
the lead-coupling reading (not a scope measurement). The two defects this test
found have not recurred: 360 automatic presses without an error since the
first fix, 240 without a line left high since the second. Judged against the
proposed limits above, at 16 MS/s (62.5 ns). Not covered: the real button and
its wiring, Ethernet load (ESTOP-03).

### ESTOP-03 — STEP cut under Ethernet load

Needs HV-25, HV-30 and HV-33 passed first. **Drivers and motors
disconnected.**

*Conditions.* `python Tools/estop03.py --reply-timeout 0.01` streams motion on all five axes at the
device's maximum step rate, floods the link with full-size packets that have a
wrong CRC (50 Mbit/s by default: each is received, checksummed, counted in
`rx_dropped` and dropped), and after every press waits for the release, clears
the stop and starts again. `--no-load` gives the unloaded comparison.

*Capture.* `D0` = `PE2`, `D1` = `PD15`, `D2`..`D6` = `PA8`..`PA12`, without
a trigger (on the bench a trigger on `D1` fired at once). One long capture for
all the presses: 8 MS/s, 1 G samples (125 s), saved as a PulseView session
(`.sr`, not VCD). Start it when the script says the axes are moving, press
about every 5 s, and stop after the last one. Then:

    python Tools/analyze_estop.py capture.sr

Single short captures (`.sr` or `.vcd`) can be given together with it, and all
count towards one verdict.

*Pass.* At least 20 presses in motion with the load on: the limits the script
checks (as ESTOP-02), the load received by the device (the script's last
line), and the worst `PE2`-to-`EN` time within 0.5 µs of ESTOP-02's 0.813 µs.

*Result* (2026-12-31, as reported): **PASS**. 2 single captures (`.vcd`) and
one long `.sr` capture with 18 presses, judged together: 20 presses in motion,
worst `PE2`-to-`EN` 0.875 µs, spread 0.375 µs, no STEP rise after `EN`, no
line left high. No run was disturbed. The script sent 474,445 load packets and
the device counted 353,511 as received and discarded; where the other quarter
went was not examined.

---

## 5b. Network tests (HV-2x) — Phase 2 / M12

Run by `net_selftest_run_all()`
(`Firmware/Platform/STM32F407/Src/net_selftest_stm32f4.c`), which
`main()` calls at boot when `CNC_RUN_SELFTEST_AT_BOOT` is set. Results are
in `net_selftest_results()`, readable over SWD.

HV-20..HV-24 need only power and the PHY module. **HV-25 needs a cable to
the Mach3 PC** and is excluded from the overall verdict for that reason —
at boot, auto-negotiation has had a few milliseconds and the link being
down there means nothing.

### HV-20 — PHY reset pulse (**ADR-013**)

> **Not meaningful on the prototype.** The LAN8720 module does not bring
> `nRST` to its header, so `PB0` reaches nothing there. The self-check reads
> `PB0` back, so it **passes without measuring anything**. Run HV-20 on the
> final PCB, **probing `nRST` itself, not `PB0`**, and add a check that the
> release comes ≥ 25 ms after power-up (`tpurstd`). See
> `Docs/PROTOTYPE-BOARD.md` §5 and §6.1.

*Method.* Firmware self-check, plus a scope on `PB0` for the definitive
measurement.

*Pass.* `net_port_phy_reset_done()` is true, `PB0` reads back HIGH, and
the measured assertion is at least 150 µs in CPU cycles (168 cycles/µs →
≥ 25,200). The scope capture should show a single clean low pulse of
≥ 150 µs before any MDIO activity.

*Why both.* The self-check catches the two failures that are otherwise
invisible: a regeneration dropping the `USER CODE` call, and a delay loop
that is silently too short. It cannot catch a wrong `SystemCoreClock`
that is wrong in the *same* direction as the cycle-count conversion — the
scope can.

*Also test the case the status quo never covered.* Trigger a warm MCU
reset (SWD reset, not a power cycle) and confirm the link still comes up.
Before ADR-013 the PHY was only ever reset by its own internal power-on
circuit, so a warm reset left it in whatever state it was in.

### HV-21 — Ethernet and lwIP buffers are in SRAM1 (**ADR-012**)

*Method.* Firmware self-check.

*Pass.* `DMARxDscrTab`, `DMATxDscrTab` and the `RX_POOL` pool all lie
inside `0x20000000`–`0x2001C000`. On failure, `measured` holds the
offending address.

*Why it matters.* This is the other half of HV-03. SRAM2 is the STEP
ring's own bus-matrix slave port; an Ethernet buffer there puts back the
contention ADR-012 removed. CCM RAM is worse — RM0090 §2.1: not on the
bus matrix, reachable only by the CPU, so no DMA master including the
Ethernet MAC's own can touch it, and a descriptor there is not slow but
non-functional.

*Static result already available.* The Phase 2 verification build places
`DMATxDscrTab` at `0x20000438`, `DMARxDscrTab` at `0x200004D8` and
`memp_memory_RX_POOL_base` at `0x20000580` — all SRAM1.

### HV-22 — Ethernet interrupts below the STEP-DMA vector (**ADR-012**)

*Method.* Firmware self-check, read from the NVIC itself rather than from
the `.ioc` — the `.ioc` is what a regeneration rewrites.

*Pass.* `priority(ETH_IRQn) > priority(DMA2_Stream1_IRQn)` and
`priority(ETH_WKUP_IRQn) > priority(DMA2_Stream1_IRQn)`; expected 5, 5, 2.
`measured` packs them as `0xEEWWSS`.

*Why it matters.* This is the NVIC half of "Ethernet must not affect STEP
timing". If Ethernet could preempt the STEP-DMA vector, a burst of packets
would delay a ring refill or an ADR-006 DIR write, and the only evidence
would be jitter on a scope. HV-15 is the empirical counterpart.

### HV-23 — MAC address is ADR-011's (**not the vendor placeholder**)

*Method.* Firmware self-check, reading `MACA0HR`/`MACA0LR` — the register
the MAC actually sources frames with, not the C literal.

*Pass.* `02:00:05:10:00:01`. `measured` holds the first three octets;
`0x0080E1` means the CubeMX placeholder came back, which is a real
vendor's OUI and must not go on a wire.

### HV-24 — Static IP active, DHCP inactive

*Method.* Firmware self-check, then `ping 192.168.5.10` from the PC.

*Pass.* The interface carries `192.168.5.10/255.255.255.0`, and with
`LWIP_DHCP` compiled in, no DHCP state is attached to the netif.

*Why it exists.* This exact regression already happened: the static
configuration was written into CubeMX-generated regions and a later
regeneration restored `dhcp_start()` (see `Docs/ETHERNET.md` §15). There
is no DHCP server on this link, so the symptom is an unreachable
controller with no build-time warning.

### HV-25 — Link comes up at 100 Mbit full duplex

*Method.* Cable to the PC, then read `net_link_get()` after a second or
two. Informational; excluded from the verdict.

*Pass.* `link_up`, `NET_SPEED_100M`, `full_duplex`. Pull the cable and
confirm `down_count` increments and the speed reverts to
`NET_SPEED_NONE`; re-insert and confirm `up_count` increments.

*Also worth watching.* `phy_addr` records what the driver's scan found.
The LAN8720A strap allows 0 or 1 and this repository's sources disagree
about which the module uses, so this is the first time the actual value is
known — record it here when it is.

---

## 5c. Protocol tests (HV-3x) — Phase 3 / M13-M14

These need the board, a PC on `192.168.5.100`, and `Tools/c5p1.py`. No
Mach3 and no plugin: the point of Phase 3 is that the firmware's protocol
is testable on its own.

On Windows, run the tool as `python c5p1.py ...` from the `Tools`
directory; the `./c5p1.py` form below is the same command. Each run is its
own session and re-synchronises `seq` and `block_seq` with the device at
connect, so commands can be run one after another. `python c5p1.py shell`
keeps one session open and also reads a script from standard input. Run
`python test_c5p1.py` once on the test PC first: it needs no board.

### HV-30 — The device answers on the wire

*Method.* `./c5p1.py info`

*Pass.* An `INFO` packet comes back with `proto_version` 1, `axis_count` 5,
`tick_hz` 2000000, and the MAC and IP matching `net_config.h`. This is the
first proof that a C5P1 packet survives a real Ethernet round trip — the
host suite establishes the format, not the transport.

*Also confirm the device stays silent until spoken to.* Run
`./c5p1.py watch` in one terminal before ever sending a packet: nothing
should arrive. A device that transmits unprompted has lost its endpoint
learning.

### HV-31 — Corrupt packets draw no reply

*Method.* `./c5p1.py raw --corrupt crc`, then `--corrupt magic`,
`--corrupt version`, `--corrupt length`, `--corrupt opcode`.

*Pass.* The tool reports that the device stayed silent in every case, and
the following status shows `rx_dropped` incremented once per attempt while
`rx_accepted` is unchanged. The tool exits non-zero if the device replies,
which it must not: with a failed CRC the sequence number is untrustworthy
too.

### HV-32 — Status cadence and comm timeout

*Method.* `./c5p1.py watch`, then stop the tool mid-program.

*Pass.* Status arrives at ~50 Hz (20 ms). After the tool stops, with motion
active, `proto_faults` shows `COMM_TIMEOUT` within ~200 ms and `state`
becomes `READY`. Confirm with a meter on `PD15` that **`EN` stays
asserted** — ADR-010 requires a broken link to hold position with the
drives live, not to drop them.

*This is the test that proves the network cannot cause an E-stop.* `state`
must never be `EMERGENCY_STOP` as a result of a dead link.

### HV-33 — A real move, end to end

*Method.* Drives disconnected first. `./c5p1.py enable`, `./c5p1.py start`,
then `./c5p1.py move --axis X --steps 2000 --seconds 2`, with a scope or
counter on `PA8`.

*Pass.* 2000 pulses ±1 at ~1 kHz (Docs/PROTOCOL.md §5.3: never more than
commanded, at most one step behind), `pos_output[0]` in the final status
agrees, and `queue_free` visibly dips and recovers during the stream.

### HV-34 — Backpressure under a real burst

*Method.* Stream faster than the machine consumes — a long `move` with a
short `--seconds` — and watch `queue_free`.

*Pass.* The device refuses blocks with `reject = queue full` rather than
dropping them, the tool's retry loop re-sends the **same** `block_seq`, and
no motion is lost or duplicated: the final `pos_output` equals the
commanded total to within one step.

### HV-35 — A lost block stops the machine

*Method.* This one needs a deliberate gap:
`./c5p1.py move --axis X --steps 4000 --seconds 1 --gap-after 1` skips one
`block_seq` after the first block. A firewall rule dropping one datagram
also works.

*Pass.* `proto_faults` shows `SEQ_GAP`, motion stops, `EN` stays asserted,
and **no further motion is executed until `CONTROL:CLEAR_FAULT`** — sending
the missing block afterwards must not clear it by itself. A second
`./c5p1.py move` is refused with the fault named; after `./c5p1.py
clear-fault` (accepted, state stays `READY`, `EN` still asserted) and
`./c5p1.py start`, a new move runs from a fresh `block_seq` baseline.

### HV-36 — Motion timing is unaffected by protocol traffic

The protocol-layer counterpart to HV-15, and the reason both exist.

*Method.* **Drivers and motors disconnected.** `python Tools/hv36.py` streams
the motion from the host (HV-11's debugger stimulus cannot run alongside a
stream) - all five axes, 4,000,000 pulses each at 1 MHz - four times: with a
quiet link, under a flood of the controller's own UDP port, of another port,
and of the broadcast address (90 Mbit/s requested; the script reports what it
reached). It checks each move's position, `underruns` and `starved_ticks`.

*Capture.* `D2`..`D6` = `PA8`..`PA12`, 16 MS/s, 500 M samples (31 s), no
trigger, saved as `.sr`; start it, then run the script. Then
`python Tools/analyze_step_train.py hv36.sr` counts every pulse of every move
and gives the shortest and longest period and high time.

The first move after a reset comes up short (3 steps on each axis here): its
DIR level is not yet known, so the core writes it behind a 5-tick guard and
the steps falling in that time are never emitted (ADR-018, item 6). Run the
script once before capturing.

With the cable in, the same run covers conditions 2 to 4 of HV-15, not the
unplugged one, and not `fill_cycles_max`.

*Pass.* Every pulse present in every move, and period and high time under
load indistinguishable (within one sample) from the quiet move. Decoding a 32-record block is bounded work at NVIC priority 5,
strictly below the STEP-DMA vector at 2 (ADR-012), so this should hold —
but "should" is the word HV tests exist to replace.

---

## 5d. Digital input tests (HV-4x) — Phase 4 / M3

Run by `safety_selftest_run_all()`
(`Firmware/Platform/STM32F407/Src/safety_selftest_stm32f4.c`), which
`main()` calls at boot when `CNC_RUN_SELFTEST_AT_BOOT` is set. Results are
in `safety_selftest_results()`, readable over SWD.

None of these asserts an E-STOP. Firing one at every boot to see whether it
works would leave the controller in a latched `EMERGENCY_STOP` that an
operator then has to clear, every boot. They check the conditions that make
the E-STOP path work; **HV-18 checks the path itself**, on a scope, and
neither substitutes for the other.

### HV-40 — The E-STOP release interlock is registered

*Method.* `stepgen_has_estop_gate()` and `safety_input_present()`.

*Pass.* Both true.

*Why it matters.* ADR-010 says `EMERGENCY_STOP` clears only once `PE2` has
been released, and ADR-015 implements that as a predicate the motion engine
holds. With nothing registered, the engine has no way to see `PE2` and a
clear succeeds on the state machine alone — correct for the host test
suite, wrong on a machine. This test is what tells the two apart.

### HV-41 — EXTI and NVIC configuration

*Method.* Read back `EXTI->IMR/RTSR/FTSR`, `SYSCFG->EXTICR[]`,
`GPIOE->MODER/PUPDR` and the NVIC priorities.

*Pass.* Lines 0–14 unmasked with both edges; every one selected onto port
E; `PE0`–`PE14` inputs with no internal pull (external pull-ups are fitted,
`Docs/PINOUT.md`); `EXTI2` at priority 0, the other five vectors at 1, and
the STEP-DMA vector numerically above both (ADR-004).

*Why it matters.* A line silently routed to the wrong port is a dead input,
and one of the fifteen is the E-STOP. A priority inversion against the
STEP-DMA refill would be invisible until it mattered.

### HV-42 — All inputs read idle at rest

*Method.* One `GPIOE->IDR` read with the machine's switches in their rest
position.

*Pass.* All fifteen read HIGH.

*Why it matters.* A line stuck LOW is a wiring or pull-up fault, and if it
is `PE2` the controller will refuse to leave `EMERGENCY_STOP`. Better to be
told that by a numbered test than to debug it as "the machine will not
start".

*Caveat.* This test assumes nothing is holding a switch. On a machine
parked on a limit it will fail correctly; note the reason and re-run.

### HV-43 — Input ISR cost

*Method.* DWT cycle count across `safety_input_on_edge()`, worst of 16,
with `PE2` idle.

*Pass.* Recorded, not thresholded — the firmware's 2000-cycle bound is a
sanity limit, not a budget.

*Why it matters.* These vectors sit above the STEP ring refill (ADR-004),
so their cost comes out of the refill's 256 µs deadline (128 µs at the
original tick) every time an input
moves. HV-04 holds the other half of that budget. This figure deliberately
**excludes** the stop itself (HV-05) and NVIC entry latency (neither), so
it is not an E-STOP latency number and must not be quoted as one.

### HV-44 — Chatter does not reach the motion engine

*Method.* Wire a real (ideally worn) mechanical switch to a non-E-STOP
input. Operate it 50 times while HV-11's three-axis 1 MHz stimulus runs.

*Pass.* STEP timing on the scope is unchanged; the reported input state
changes exactly 50 times, not once per bounce; `safety_input_get_status()`
reports the edges that were suppressed rather than pretending the contact
was clean.

### HV-45 — Debounce and release windows, measured (**replaces the defaults**)

*Method.* Capture the raw `PE0`–`PE14` lines on a logic analyser while
operating each switch the machine actually has, including the E-STOP
button, ≥ 20 times each. Measure the longest bounce burst on assertion and
on release.

*Pass.* `SAFETY_DEBOUNCE_MS` and `SAFETY_ESTOP_RELEASE_MS` exceed the
measured worst case with margin, and are then **set from this measurement**
in `Firmware/Core/Inc/cnc_safety_config.h`.

*Why it matters.* Those two constants are currently documented defaults,
not measurements (ADR-015). Until this test runs, Rule 9 forbids describing
them as validated.

---

## 5e. Output tests (HV-5x) — Phase 5 / M9 + M10

HV-50..HV-53 are run by `io_selftest_run_all()`
(`Firmware/Platform/STM32F407/Src/io_selftest_stm32f4.c`) at boot when
`CNC_RUN_SELFTEST_AT_BOOT` is set. Results are in `io_selftest_results()`.

**None of them closes the relay or turns the spindle.** A boot-time test
that span a tool to prove it could is a test nobody dares enable on a
machine. HV-54 and HV-55 do exercise the outputs, on a bench, deliberately,
with nothing dangerous wired to the relay.

### HV-50 — Outputs are safe at boot

*Method.* Read `PB8`'s output level, the relay's logical state, and whether
the PWM generator is running.

*Pass.* Relay de-energised, `PB8` at its inactive level, generator stopped
(not merely at 0 % duty), `STATUS.outputs` zero.

*Why it matters.* `Docs/PINOUT.md` requires `PB8` LOW at boot so the relay
defaults off, and §32 requires nothing to energise before a known-safe
state. This is that requirement, read back from the pin.

### HV-51 — Spindle PWM configuration (**ADR-016**)

*Method.* Read `TIM3->PSC`, `ARR`, `CR1`, `CCMR1`, `CCER` and `GPIOB`'s
mode and alternate-function bits for `PB4`.

*Pass.* `(PSC+1)×(ARR+1)` divides 84 MHz to exactly 10 000 Hz; `ARPE` and
`OC1PE` both set; `CC1E` set; `PB4` in alternate-function mode on AF2.
`measured` carries the computed frequency in Hz, so a failure says what the
spindle is actually running at.

*Why it matters.* The preload bits are what keep a duty change from landing
mid-pulse and handing a VFD a short or stretched pulse. The AF check
catches the `PB4`/`NJTRST` trap: re-enabling JTAG silently takes the pin.

### HV-52 — The E-STOP kill is registered

*Method.* `io_present()` and `safety_has_estop_action()`.

*Pass.* Both true.

*Why it matters.* Without the registration an E-STOP stops the axes and
leaves the relay closed and the spindle turning until the superloop next
runs `io_poll()`. On a machine whose relay is the spindle contactor, that
is the difference between a safe stop and a dangerous one.

### HV-53 — The interlock holds a request made at boot

*Method.* At boot the engine is in `SAFE_IDLE`. Request the relay and 50 %
duty, run one `io_poll()`, then restore.

*Pass.* Both requests accepted, neither applied: generator stopped, relay
off.

*Why it matters.* This is the safe half of ADR-016's interlock. The other
half is HV-55.

### HV-54 — Spindle waveform (**scope**)

*Method.* Scope on `PB4`, drives disconnected. Bring the machine to
`READY`, then command 0, 1, 10, 250, 500, 750, 999 and 1000 per mille with
`Tools/c5p1.py` (or from `main.c`). Measure frequency and duty at each.

*Pass.* 10.000 kHz ± the crystal's tolerance at every duty; measured duty
within one count (0.012 %) of commanded; **1000 per mille is a constant
high with no notch**, and 0 leaves the pin low with the generator stopped.

*Why it matters.* The 1000-per-mille case is where a plausible
implementation gets it wrong: `CCR = ARR` looks right and leaves one
inactive count per period — a 12 ns notch every 100 µs that a VFD input is
entitled to read as an edge. Only `CCR = ARR+1` is genuinely 100 %. The
host suite catches this in simulation; confirm it on the pin.

### HV-55 — Outputs come on, and drop (**meter + scope**)

**Wire nothing dangerous to the relay for this.** A meter or a test lamp.

*Method.*
1. From `SAFE_IDLE`, request the relay. Confirm it does **not** close.
2. Enable the drives (`READY`). Confirm it closes now, with no glitch on
   the way.
3. With relay closed and spindle at 50 %, press E-STOP. Capture `PE2`,
   `PB8` and `PB4` together.
4. Release E-STOP, clear it, re-enable. Confirm **nothing comes back on
   its own**.
5. Force a `COMM_TIMEOUT` (unplug the cable mid-program). Confirm the relay
   and spindle drop while the drives stay enabled (`PD15` LOW with
`CNC_EN_ACTIVE_HIGH=0`), and that neither comes back after `clear-fault`.
Before 2026-12-31 they did **not** drop here: a comm timeout leaves the engine
`READY`, which the interlock permits. Flash a build that includes that fix.
6. At rest (no move running), relay and spindle on: pull the cable, then
   repeat by killing the host tool instead of pulling the cable. Both must
   drop each time, with `COMM_TIMEOUT` latched. Use `c5p1.py shell` for the
   steps that combine outputs with control or motion commands: a single
   `outputs` run holds the link only until it is ended.

*Pass.* Step 6 drops both within about 200 ms. Step 3's `PE2`→relay-open and `PE2`→spindle-low intervals are
bounded and comparable to HV-18's — they happen in the same interrupt.
Step 4 shows no output returning without a fresh request. Step 5 is
ADR-016 decision 2 made visible: drives held, work stopped.

*Also confirm here:* `CNC_LED_ACTIVE_HIGH`. The run LED should be lit in
`RUNNING`, blinking in `READY`, dark in `SAFE_IDLE`; the error LED solid in
`EMERGENCY_STOP` and blinking in `FAULT`. If they are inverted, flip that
one constant in `cnc_io_config.h` — it is an assumption, not a measurement
(ADR-016).

---

### HV-61 — No step lost at reversals or in a long run (**ADR-020**)

**Drivers and motors disconnected.**

1. `python Tools/hv61.py`: all five axes reverse on every 4 ms slice (4,991
   reversals each, 5 to 25 kHz), then move ahead by a known distance.
2. `python Tools/hv61.py --wait-minutes 19`: the same, then 19 minutes with the
   engine `RUNNING`, then a move in the same direction.

*Pass.* Each position within one step of the commanded one, no underrun, no
starvation, and the axes move after the wait. The position is the firmware's
own count (`pos_output`, matched against an analyser in HV-33 and HV-36);
`Tools/analyze_dir_reversal.py` on a capture of part 1 checks DIR setup and
hold at the same time.

## 6. Results table

**ADR-020 changed the step core after HV-04, HV-14, HV-36 and HV-60 were run.**
Their rows describe the previous core; they are to be repeated, together with
HV-61. Step counts in the older rows that fall a few short of the commanded
number are the loss ADR-020 removes.

`NOT RUN` is the correct entry until hardware exists. It must not be
replaced by an expectation.

**Build change (ADR-018, 2026-12-18).** The HV-10..HV-14 rows below were
measured on builds **before** ADR-018 (fixed one-tick pulse, fixed `g = 3`,
no trailing window). The emission loop is bit-identical, so what they
measured stays valid for that build, but the default profile now has `g = 5`
(expected counts `(D − 5)/2`) and a trailing quiet window; the re-runs are
listed after HV-14. Nothing here is carried over to the new values.

**Configuration change (ADR-017).** Rows below were first written for the
2 MHz ceiling / 4 MHz tick. Results taken **before** the move to the 1 MHz
ceiling / 2 MHz tick (TIM8 ARR 41 → 83) describe a configuration that no
longer exists; they are kept as history, labelled **OBSOLETE**, and the
test they belong to is **NOT RUN** on the current configuration until
repeated. Results that are static (the linked map) or do not depend on the
tick (EN-cut timing, `PD15` level at reset) are kept and say so.

| Test | Result | Measured | Date | Notes |
|---|---|---|---|---|
| HV-00 STEP DMA path | **PASS** (self-test) | NDTR advanced **500** in 250 µs (expected 500), 0 DMA errors | 2026-12-16 (as reported) | Board, build `6310b43`, 2 MHz tick. Settles ADR-012 empirically for DMA2/TIM8. Value read from `s_res` over SWD, not stored as a capture. (A first run at `9702c90` read 976 — a test bug: 2000 transfers/ms wrap the 1024-word ring.) |
| HV-01 BSRR priority | **PASS** (self-test) | `ODR` set = reset-pass mask (7936 = 0x1F00) | 2026-12-16 (as reported) | Board, build `6310b43`. |
| HV-02 Tick frequency | **PASS** (self-test) | 2 000 000 Hz, ARR = 83 | 2026-12-16 (as reported) | Computed from the timer clock constant and ARR; does not independently measure the real clock — HV-10 on a scope does. |
| HV-03 SRAM2 placement | **PASS** (self-test, on target) | ring at `0x2001C000` (536 985 600) | 2026-12-16 (as reported) | Runtime confirmation on the board; supersedes the static-map-only result. |
| HV-04 Refill cost | **PASS** (Debug `-Og` and Release `-Os`) | `fill_cycles_max` **9 539** at `-Og` (22.2 % of 43 008); **9 337** at `-Os` (21.7 %); criterion < 21 504 | 2026-12-16 (as reported) | Build `860cf9f`, 5 axes at 1 MHz, `call stepgen_stim_max_rate(5, 60)` returned true, 2 MHz tick, single-asm `emit_run`. Read with `print 'stepgen.c'::g_fill_cycles_max`. After the `-Os` run: `g_underruns` = 0, `g_state` = `RUNNING`. Underruns/state were not read after the `-Og` run. Later runs on `90a5bbb` (2026-12-17, as reported): **9,206** with 3 axes for 60 s and **9,700** with 5 axes for 10 s (22.6 % of 43,008), both with `g_underruns` 0, state READY, `faults` 0; the optimisation level was not stated for these. Both figures sit inside the 9.4–10.5 k estimate (and show the asm loop is level-independent). Measured with the engine idle of Ethernet/inputs load: the figure does not include the cost of higher-priority ISRs — that is HV-15/HV-43. |
| HV-04 Refill cost — **OBSOLETE** (4 MHz tick) | **FAIL** (provisional, Debug builds only) — *obsolete: different configuration* | `fill_cycles_max` **17 555** cycles (81.6 % of 21 504) at -Og, 5 axes at 2 MHz, 60 s; **21 029** (97.8 %) at -O0, 30 s | 2026-11-12 (as reported) | Taken at the original 2 MHz ceiling / 4 MHz tick; criterion was ≤ 10 752 (50 %). No underrun while the stimulus was being fed. Kept as history and as the calibration point for the current estimates; it is not evidence about the current configuration. |
| HV-05 E-STOP path | **PASS** (self-test) | **70** cycles (budget < 84) on `49dfe74`, after the stop gained its DMA wait; 51 before, interrupts masked during the measurement | 2026-12-30 (as reported) | Register-write cost of `stepgen_port_emergency_stop()` only. A first run at `9702c90` read 8716 because an ISR landed inside the window. Not an E-STOP latency figure (that is HV-18). |
| HV-06 EN polarity | **PASS** (self-test) | `measured` = 0 | 2026-12-16 (as reported) | `PD15` was never at the enabled level at boot (default `CNC_EN_ACTIVE_HIGH`=0). |
| HV-10 1 axis @ 1 MHz | **PASS** (as reported) | STEP_X (PA8): 1 MHz; high 490–500 ns, low 490–500 ns; no ringing or overshoot of note with a 20 cm jumper lead as probe ground | 2026-12-16 | Build `8e64c7e`, `call stepgen_stim_max_rate(1, 10)`, driver removed. Not reported: instrument, counter gate time/resolution, capture. **Observation (not part of HV-10):** after the `call` returned the CPU stayed halted by the debugger and PA8 kept toggling at 1 MHz for minutes — the DMA replays the last ring while no refill runs. On resume the engine entered `FAULT` and STEP stopped. See HV-16. |
| HV-11 3 axes @ 1 MHz | **PASS** (as reported; 60 s) | Logic analyser, libsigrok, 16 MS/s, 62.5 s capture, PA8–PA10 together, `stepgen_stim_max_rate(3, 60)` on build `90a5bbb`, analysed with `Tools/analyze_la_edges.py --stream`: **59,999,998 rising edges on each of X, Y, Z**, equal to `pos_planned` = `pos_output` = 59,999,998 and to the expected `(120,000,000 − 3)/2`; **no missing pulse** (largest period 1062.5 ns, none > 1.5× nominal); 60 one-second bins of 999,957/999,958 edges with no drift; frequency 999,957.7 Hz = **−42.3 Hz (−42 ppm)** against the analyser time base, inside ±0.01 % (±100 Hz); duty 50 % ± one sample; X/Y/Z edges coincide within one sample. After the run: `g_underruns` 0, `g_state` READY, `g_core.faults` 0, `g_fill_cycles_max` **9,206** (21.4 % of the 43,008-cycle half-ring deadline, three axes at the ceiling, no Ethernet load). | 2026-12-17 | Earlier runs on `15f3af7` and `90a5bbb` with `stepgen_stim_max_rate(3, 10)`: −43 ppm in both, 10,040,061 edges before the stimulus fix and 9,999,998 after (history in the git log). **Not shown:** the −42/−43 ppm is analyser clock against MCU clock and cannot be split between the two crystals; neither was calibrated (the analyser used for the 60 s run may differ from the earlier one, model not stated). Jitter and inter-axis skew are **not resolved** by a 62.5 ns sample (period 937.5–1062.5 ns and skew ±62.5 ns are one-sample quantisation), so no §20 jitter limit follows from this capture. No motors, no Ethernet traffic; not a claim about motion under load (HV-15). PD15 capture: no edges in the run; noise from the unshielded STEP jumper wires reported on it, stable with the jumpers off (not captured). |
| HV-12 5 axes @ 1 MHz | **PASS** (as reported; 10 s) | Logic analyser, libsigrok, 16 MS/s, 12.5 s capture, PA8–PA12 together, `stepgen_stim_max_rate(5, 10)` on build `90a5bbb`: **9,999,998 rising edges on each of X, Y, Z, A, B**, equal to `pos_planned` (axis 0 and axis 4) = `pos_output` (axis 4) = 9,999,998 and to the expected `(20,000,000 − 3)/2`; **no missing pulse** (largest period 1062.5 ns on all five); ten 1-second bins of 999,958 on every axis; frequency 999,958.0 Hz = **−42.0 Hz (−42 ppm)** against the analyser time base; duty 50 % ± one sample; Y/Z/A/B edges within one sample (±62.5 ns) of X. After the run: `g_underruns` 0, `g_state` READY, `g_core.faults` 0, `g_fill_cycles_max` **9,700** (22.6 % of the 43,008-cycle half-ring deadline; 8,271 before the call, from the boot self-test with the engine idle). | 2026-12-17 | Exceeds the requirement (§4.2 asks for three axes); recorded as measured, not as expected. Same limits as HV-11: the −42 ppm is analyser clock against MCU clock, neither calibrated; jitter and skew are not resolved by a 62.5 ns sample; no motors, no Ethernet traffic, so this says nothing about motion under load (HV-15); 10 s, not 60 s; optimisation level of the build not stated. Refill cost over the three runs on the board: 9,206 (3 axes, 60 s), 9,700 (5 axes, 10 s) and 9,539/9,337 (HV-04) — about 22 % of the deadline with no Ethernet or input load. |
| HV-13 Mixed rates | **PASS** (as reported; 60 s counts after removing analyser-lead cross-talk, pulse widths per axis at 2 s) | `stepgen_stim_mixed_rates(60)`, logic analyser (libsigrok, 16 MS/s, 62.5 s) on PA8–PA12, build `de124bb` tools, `--stream` analysis. **Firmware accounting matches exactly on all five axes:** `pos_planned` = `pos_output` = 59,999,998 / 59,999,938 / 29,999,999 / 20,000,039 / 9,999,899 = `floor(inc·(D−3)/2^32)`; `g_underruns` 0, `g_state` READY, `faults` 0, `g_fill_cycles_max` 9,334. **Pins:** X (1 MHz) and Y (999,999 Hz) match exactly (59,999,998 and 59,999,938 edges; Y shows the expected rare 1.5 µs period, 1562.5 ns). **Z, A, B do not:** 30,240,404 (+240,405), 20,303,911 (+303,872), 10,962,768 (+962,869) rising edges against 29,999,999 / 20,000,039 / 9,999,899, with a minimum high width of **62.5 ns** (one sample) and a minimum period of **500 ns** on each. | 2026-12-17 | The firmware cannot produce either: the STEP path writes `BSRR` at 2 MHz, so a real pulse is ≥ 500 ns wide and two real pulses on one axis are ≥ 1 µs apart. So the extra edges are electrical, not extra steps, and are present only on the axes that are mostly idle while X and Y toggle at 1 MHz (in HV-11/HV-12 every line switched together and any coupling coincided with real edges). **Cause not established** (cross-talk in the analyser leads/jumpers, ground bounce, or a real spike at the MCU pins are all possible; the analyser cannot tell them apart). The criterion "no pulse narrower than 200 ns" is therefore **not demonstrated and not passed**: if the spikes exist at the pin, that is a finding for the drivers' input filtering. **Isolation test (2026-12-17, as reported):** `stepgen_stim_max_rate(2, 10)`, same wiring, all five channels captured: X and Y 9,999,998 edges each (= `pos_output`, no missing pulse, −42 ppm), **Z, A and B: zero edges**; `g_underruns` 0, READY, `faults` 0, `g_fill_cycles_max` 9,562. So two lines toggling at 1 MHz do not couple a visible edge onto a static line through this wiring; the spikes of the mixed run therefore occur only on lines that are themselves pulsing (a victim switching while its neighbours switch in the other direction at the same tick is one candidate, not shown). **Pattern run (2026-12-17, as reported):** `stepgen_stim_mixed_rates(2)`, 3 s capture, `Tools/la_glitch_report.py` (glitch = high pulse < 200 ns). Firmware: `pos_planned` = `pos_output` = 1,999,998 / 1,999,996 / 999,999 / 666,667 / 333,329 (= the formula for D = 4,000,000), 0 underruns, READY, `g_fill_cycles_max` 9,700. Pins: X 1,999,998 and Y 1,999,996 pulses, none narrow. Z 1,004,250 pulses of which 4,251 narrow; A 676,694 of which 10,027; B 371,844 of which 38,515. **Pulses minus narrow pulses = 999,999 / 666,667 / 333,329, i.e. exactly `pos_output` on all three slow axes.** Every narrow pulse in the listed patterns starts at a tick boundary together with edges on other STEP pins, mostly three or four of them switching at once (e.g. Z: A+ B+ X+ Y+ and A+ B− X− Y−; B: X+ Y+ Z+; A: B+ X+ Y+ Z+), and almost never with one or two (Z: `X− Y−` 11 times, `X−` 5 times in 4,251); none was listed with no other pin switching. Reading, not proved: simultaneous-switching coupling onto a pin that is low, growing with the number of pins switching in the same tick (consistent with the two-line isolation test above showing none, and with HV-11/HV-12, where all lines switched together). The step offsets (8, 16, 24 … steps = whole ticks) only say that it happens at tick boundaries, where all the switching happens. Whether it exists at the MCU pin or only at the analyser leads is **not known**; the STEP pins are `GPIO_SPEED_FREQ_VERY_HIGH` (`gpio.c`, `OSPEEDR`), a candidate for a slower edge if the spike is real. **Lead-removal run (2026-12-17, as reported):** the X and Y jumper leads disconnected, only Z, A, B on the analyser, 24 MS/s (41.6 ns step), `stepgen_stim_mixed_rates` (the counts correspond to the 2 s case; the duration and the `pos_output` readback were not reported for this run). Z: 999,999 pulses, **0 narrower than 200 ns** (previous run, X/Y connected: 4,251). A: 672,477 pulses, 5,810 narrow (was 10,027); pulses minus narrow = 666,667. B: 345,959 pulses, 12,630 narrow (was 38,515); pulses minus narrow = 333,329. The real-pulse counts again equal the formula values 999,999 / 666,667 / 333,329. The remaining narrow pulses start together with the rising edges of the other connected leads (A: B+ Z+; B: A+ Z+); falling-edge coincidences are rare (B: A− Z− about 70 of 12,630). Reading, not proved: the narrow pulses are cross-talk between the analyser's own jumper leads (rising neighbours inducing a positive spike on a lead that is low): removing the X/Y leads removed Z's spikes completely although the X/Y pins still switch on the board, which on-board coupling at the MCU would not do. The sample rate also changed (16 → 24 MS/s) and the X/Y pins are now unloaded, so this is suggestive, not a controlled A/B. **One lead at a time (2026-12-17, as reported):** Z, then A, then B, each with its own STEP lead and its own ground jumper to the analyser (24 MS/s), `stepgen_stim_mixed_rates` (2 s case), `Tools/la_glitch_report.py`: **Z 999,999 pulses, A 666,667, B 333,329, 0 narrower than 200 ns on each**, equal to the formula values and to `pos_output` of the earlier runs; the smallest time between two edges on each single lead was 458.3 ns (11 samples), so no pulse or gap was shorter than that. X and Y were already exact with no narrow pulse in the five-channel 2 s run. So the narrow pulses seen with several leads on the analyser were **cross-talk between the bundled analyser leads, not signals on the STEP pins**: with a lead on its own, while all five STEP pins keep switching on the board, they vanish. (Reasoned from the capture, the pin was not probed with a scope. A `GPIO_SPEED_FREQ_VERY_HIGH` change is **not** indicated by this evidence.) **Measurement note:** do not bundle several unshielded STEP jumpers with one common ground; give each lead its own ground or capture one lead at a time (up to 10 % false pulses on the slowest axis otherwise). **60 s, five axes, re-analysed with `--min-width-ns 200` (2026-12-17, as reported):** 24 MS/s, `stepgen_stim_mixed_rates(60)`, `commen.vcd`, five leads bundled. After removing pulses shorter than 200 ns (X 0, Y 0, Z 133,096, A 330,973, B 1,032,777 removed) the pin counts are **X 59,999,998, Y 59,999,938, Z 29,999,999, A 20,000,039, B 9,999,899, all `MATCH`** with `floor(inc·(D−3)/2^32)` and with `pos_output`; no period longer than 1.75× nominal on any axis (so no missing pulse); remaining pulses are 458.3–541.7 ns wide; frequencies −42 ppm of each rate (X 999,958.1 / Y 999,957.1 / Z 499,979.0 / A 333,320.0 / B 166,658.0 Hz); `g_fill_cycles_max` 9,334 (earlier readback of this run). The removed pulses are the cross-talk shown by the single-lead runs; their rate here (Z about 2.2 k/s, A 5.5 k/s, B 17 k/s) matches the 2 s multi-lead run, but this 60 s capture itself is **not** evidence of their absence: the evidence that they are not on the pins is the single-lead 2 s runs. A 60 s single-lead capture was not made. Optional: (2) scope Z or B at the pin with a short ground spring during the mixed stimulus; (3) re-analyse with `--min-width-ns 200` to get the real-pulse count (the filter reports how many spikes it removed; a clean count after filtering is not a pass of the width criterion). |
| HV-14 DIR setup/hold | **PASS against the 200 ns requirement; ADR-006 prediction NOT confirmed** (as reported) | `stepgen_stim_dir_reversal(10)`, logic analyser 24 MS/s (±41.7 ns), STEP_Y (PA9) and DIR_Y (PD9) on separate leads each with its own ground, `Tools/analyze_dir_reversal.py`: 4,029 DIR transitions, 4,118,785 STEP pulses. **Setup (DIR → next STEP rising edge): minimum 375.0 ns when DIR falls (mean 381.3, max 416.7), 875.0 ns when DIR rises (mean 881.8, max 916.7).** **Hold (last STEP falling edge → DIR): minimum 1,083.3 ns when DIR rises, 1,583.3 ns when DIR falls** (from the last STEP rising edge: 1,583.3 / 2,083.3 ns). Shortest time between two DIR transitions 1,024,000 ns (no DIR glitch); STEP high width 458.3–541.7 ns; no STEP pulse < 200 ns. `g_underruns` 0, READY, `faults` 0, `g_fill_cycles_max` 9,083 (21.1 %). | 2026-12-18 | **Requirement met, prediction not.** Setup ≥ 375 ns and hold ≥ 1,083 ns are above the 200 ns requirement (setup by +175 ns, +133 ns after one sample of resolution). ADR-006 predicted setup 1,498 ns and hold ≈ 1,002 ns at worst-case `L` = 502 ns. The measured numbers fit `setup = (g+1)T − L` (+ one tick when the DDA phase puts the first pulse one tick later) with **`L` ≈ 1,625 ns** from both directions independently (2,000 − 375 and 2,500 − 875), and the hold figures agree with it (1,625 − 500 = 1,125 and 1,625). That is about 3.2× the budget; with `g` = 2 the setup would be negative, so `g` = 3 is necessary here, not generous. Not measured: the cause. From the code the path from the vector to the `GPIOD->BSRR` store is `stepgen_dma_isr` → function pointer → `stepgen_on_boundary` → `stepgen_port_cycle_count()` → `stepgen_core_take_dir_write()` (a 38-instruction function, run per axis) → `stepgen_port_write_dir()`, far more than the 15–20 instructions in ADR-006's item 3, with cold flash fetches at 168 MHz; the build optimisation level was not stated. **No Ethernet or input interrupts were running.** ADR-006 item 2 allows a ≈ 300 ns priority-0/1 pre-emption; with the present `L` that would take the setup to ≈ 75 ns, below 200 ns, so this must be re-measured under load (HV-15, HV-43) and the margin restored before it is relied on (options: shorten the path to the DIR write, raise `g` to 4, or the DMA DIR path of ADR-006). Side observation: `pos_output`/`pos_planned` of Y ended at −4,883 after 4,883 forward/reverse pairs, i.e. −1 step per pair; the host model gives −200 for 200 pairs at the ceiling, and a rate scan (0.1…1.0 × ceiling) gives between −1 and +0.5 steps per pair: DDA phase carried across reversals plus the 3 guard ticks, bounded by one step per reversal, reproduced on the host, not a hardware discrepancy. |
| HV-14 re-run on the ADR-018 build | **PASS** (as reported) | See HV-60a, second reversal run: setup ≥ 1,833 ns, hold ≥ 2,625 ns from the falling edge, no DIR glitch, 0 underruns | 2026-12-27 | Axis Y only, no Ethernet or input load. The first run found the half-boundary defect |
| HV-60a..f Per-axis timing profiles (ADR-018) | **60a PASS** (reversal and 10 s count, as reported); **60b PASS** (reversal and count, as reported); **60c PASS** (both reversals and count, as reported; one filtered analyser spike on B); **60d PASS** (count and reversal, refill 45.3 %, as reported); extra low-rate run (200 kHz to 100 Hz) PASS; **60f PASS** (worst-case refill 47.6 %, as reported); **60e PASS** (rejected, default timing kept, as reported) | — | — | 60a default, 60b 200 kHz, 60c 200/50 kHz mixed, 60d wide spread, 60e rejection, 60f refill worst case. Only the 1 MHz default's old values have ever been measured |
| HV-15 Ethernet isolation | **PARTIAL** (as reported) | Conditions 2–4 (link idle, flood, broadcast, own port): covered by the HV-36 run, no pulse missing, period unchanged | 2026-12-31 (as reported) | Not run: cable unplugged, `fill_cycles_max`, 60 s per condition (4 s here) |
| HV-16 Underrun safety | **PARTIAL** (as reported) | Fault and shutdown after a 10 ms stall: EN off 63 ns after the last STEP edge; STEP replayed during the stall (architectural). HV-16b: fault handler stops STEP and EN (after debugger resume); fault-to-stop time not measured | 2026-12-29 | Owner decision on a hardware watchdog is open |
| HV-17 Pause holds with EN live | **PASS** (as reported) | STEP stops after the queued segments (116,221 pulses, equal to `pos_output`), `faults` 2 (`SEGMENT_STARVED`), state RUNNING, `PD15` stays enabled | 2026-12-30 | No motor: holding torque not checked |
| HV-18 E-STOP response | **PASS** (as reported) | 140 presses in motion (ESTOP-02 120 unloaded, ESTOP-03 20 loaded): worst `PE2`↓ to `PD15` disabled 0.875 µs (0.813 unloaded); idle cut, latch and explicit clear (ESTOP-01) | 2026-12-31 | Logic analyser, not a scope. 120 of the presses used a wire from `PB8`, not the button. Prototype without drivers or motors. **The one that matters** |
| ESTOP-01 EN cut, latch, explicit clear | **PASS** | worst PE2↓→PD15 disable Δt₁ = **1.55 µs** over 10 trials (1.40 µs max of first 5, 1.55 µs max of last 5) | 2026-11-11 (as reported) | Bench, drivers/motors/relay absent, no motion. HEAD `97df451`, `CNC_EN_ACTIVE_HIGH=0`. Steps A–F all as expected. Not reported: per-trial values, scope photo, PE2 fall time. *Taken on a build at the original 4 MHz tick. The quantity measured (an EN-cut time in µs / a pin level at reset) does not depend on the tick, so the result is kept, but it was not repeated on the current configuration.* |
| HV-06b PD15 stays disabled from reset | **PASS** (as reported) | `PD15` stayed HIGH in reset, boot, idle and `EMERGENCY_STOP`; never LOW | 2026-11-12 | Build `41c4888` (`CNC_EN_ACTIVE_HIGH=0` default; `PD15.PinState=GPIO_PIN_SET` in `.ioc` and `gpio.c`), reflashed. Not reported: instrument, capture, or the HV-06 self-test readout (`CNC_RUN_SELFTEST_AT_BOOT` defaults to 0, so the self-test does not run unless enabled). The 'no LOW at power-up' claim rests on the report, not on a stored capture. *Taken on a build at the original 4 MHz tick. The quantity measured (an EN-cut time in µs / a pin level at reset) does not depend on the tick, so the result is kept, but it was not repeated on the current configuration.* |
| ESTOP-02 STEP cut in motion | **PASS** (as reported) | 120 automatic presses, 1/3/5 axes at 1 MHz and mixed: PE2↓ to `PD15` disabled ≤ 0.813 µs, no STEP rise after it, no line left high | 2026-12-30 | Proposed limits. Self-pressed via `PB8`, not the button. No Ethernet load |
| ESTOP-03 STEP cut under Ethernet load | **PASS** (as reported) | 20 presses in motion, 5 axes at 1 MHz, link loaded: `PE2`↓ to `PD15` disabled ≤ 0.875 µs (spread 0.375 µs), no STEP rise after it, no line left high | 2026-12-31 (as reported) | Real button, host-driven (`Tools/estop03.py`), 8 MS/s (125 ns), no drivers. Load received: 137,993 of 196,625 (2 presses), 215,518 of 277,820 (18); the rest not accounted for |
| HV-20 PHY reset pulse | **PASS** (self-test) | Assert 25,265 cycles (≥ 25,200 = 150 µs) | 2026-12-30 (as reported) | **Not meaningful on the prototype**: the module does not bring out `nRST` |
| HV-21 Buffers in SRAM1 | **PASS** (self-test) | No buffer outside SRAM1 (`measured` 0) | 2026-12-30 (as reported) | On target; earlier static check 2026-09-17 |
| HV-22 ETH IRQ priority | **PASS** (self-test) | `0x050502`: ETH 5, ETH_WKUP 5, STEP DMA 2 | 2026-12-30 (as reported) | |
| HV-23 MAC address | **PASS** (self-test) | `measured` `0x020005` (first three octets) | 2026-12-30 (as reported) | |
| HV-24 Static IP / no DHCP | **PASS** (self-test) | Netif 192.168.5.10, no DHCP | 2026-12-30 (as reported) | `ping` 4/4 from 192.168.5.100 (2026-12-31) |
| HV-25 Link 100M full duplex | **PASS** (as reported) | Link up, 100M full duplex; cable pulled and re-inserted: `up_count` 2, `down_count` 1, `phy_addr` 1 | 2026-12-31 (as reported) | Speed while unplugged not read |
| HV-30 Device answers on the wire | **PASS** (as reported) | `c5p1.py info`: protocol 1, 5 axes, tick 2,000,000 Hz, MAC `02:00:05:10:00:01`, 192.168.5.10:55010 | 2026-12-31 (as reported) | Silence before the first packet not checked |
| HV-31 Corrupt packets draw no reply | **PASS** (as reported) | crc, magic, version, length, opcode: no reply; `rx_dropped` +1 each (1 to 5), `rx_rejected` 0, `SAFE_IDLE`, no fault | 2026-12-31 (as reported) | `rx_accepted` rises by 2 per run: the tool's own HELLO and status request |
| HV-32 Status cadence / comm timeout | **PASS** (as reported) | 151 status lines in 3 s. Cable pulled during a 1,000 steps/s move: `READY`, `COMM_TIMEOUT` latched, engine faults 0, X = 5,829 of 20,000, `PD15` 0 V (EN kept) | 2026-12-31 (as reported) | The 200 ms stop time was not measured on the pins |
| HV-33 A real move, end to end | **PASS** (as reported) | `move` 2,000 steps over 2 s: 1,999 pulses on `PA8` (limit 2,000 ±1), 1,000.0 Hz, no missing pulse, high 437.5 to 562.5 ns. Debugger: X `pos_output` = `pos_planned` = 1,999, other axes 0, faults 0, underruns 0, `RUNNING` | 2026-12-31 (as reported) | `queue_free` dip and recovery not watched (HV-34 exercises the queue) |
| HV-34 Backpressure under a burst | **PASS** (as reported) | `move` 20,000 steps over 2 s: queue down to 3 of 64 free, back to 64; 162 blocks refused and re-sent; X `pos_output` 21,999 = 1,999 + 20,000, `last_block_seq` 34, faults 0, `QUEUE_FULL` flag only | 2026-12-31 (as reported) | Position from the device; pulses not counted on the pin in this run |
| HV-35 A lost block stops the machine | **PASS** (as reported) | `--gap-after 1`: block 37 refused `sequence gap`, `SEQ_GAP` latched, queue discarded, motion stopped (X +5 steps of 4,000), `READY`, drives flag kept. Second `move` refused by the tool, position unchanged. `clear-fault`, `start`, `move` 2,000: exactly +2,000 (22,004 to 24,004), block numbering restarted The missing block (19) sent straight to the device while latched: `wrong state`, `last_block_seq` 18 and position unchanged, `SEQ_GAP` kept | 2026-12-31 (as reported) | EN read from the status flag; `PD15` not metered in this test (0 V in HV-32, same controlled stop) |
| HV-36 Timing unaffected by protocol traffic | **PASS** (as reported) | 4 moves × 5 axes: every one of 4,000,000 pulses present per axis and move; period 0.9375–1.0625 µs, high 0.4375–0.5625 µs, the same quiet and under all three floods; no `underruns`, no `starved_ticks` | 2026-12-31 (as reported) | Logic analyser 16 MS/s (±62.5 ns), 90 Mbit/s. Of the own-port flood the device counted 31,817 of 67,730 packets. Run without reset after an earlier one: the first move after reset is 3 steps short (ADR-018 item 6) |
| HV-61 Reversals and long runs (ADR-020) | NOT RUN | — | — | `Tools/hv61.py` |
| HV-40 E-STOP interlock registered | **PASS** (self-test) | Gate registered | 2026-12-30 (as reported) | |
| HV-41 EXTI / NVIC configuration | **PASS** (self-test) | `measured` 0 (no mismatch) | 2026-12-30 (as reported) | |
| HV-42 Inputs idle at rest | **PASS** (self-test) | `0x7FFF` | 2026-12-30 (as reported) | No switches connected on the prototype |
| HV-43 Input ISR cost | **PASS** (self-test) | 66 cycles (sanity limit 2,000) | 2026-12-30 (as reported) | Not an E-STOP latency figure |
| HV-44 Chatter isolation | NOT RUN | — | — | Needs a real switch |
| HV-45 Debounce windows measured | NOT RUN | — | — | **Replaces ADR-015's defaults** |
| HV-50 Outputs safe at boot | **PASS** (self-test) | Relay off, PWM stopped | 2026-12-30 (as reported) | Software readback, pin not probed |
| HV-51 Spindle PWM configuration | **PASS** (self-test) | 10,000 Hz | 2026-12-30 (as reported) | Register readback; waveform is HV-54 |
| HV-52 E-STOP output kill registered | **PASS** (self-test) | Kill registered | 2026-12-30 (as reported) | |
| HV-53 Interlock holds at boot | **PASS** (self-test) | Requests accepted, neither applied | 2026-12-30 (as reported) | |
| HV-54 Spindle waveform | **PASS** (as reported) | `PB4`, 24 MS/s: 9,999.6 Hz; high time 0.96 to 1.04 µs at 10‰, 24.96 to 25.04 µs at 250‰, 50.00 to 50.04 µs at 500‰, 75.00 to 75.04 µs at 750‰, 99.88 to 99.92 µs at 999‰; 1000‰ constant high (3.3 V, no edges), 0‰ constant low; 1‰ 83 to 125 ns | 2026-12-31 (as reported) | Resolution 41.7 ns, not one timer count. 1‰: only the first recorded pulse 208 ns (sample 500,000, cause not established). A first 500‰ capture stopped at 7.8 ms; the repeat was clean |
| HV-55 Outputs come on and drop | **PASS** (as reported) | Steps 1 to 7: nothing on in `SAFE_IDLE`; relay closed once, no glitch; E-STOP: `PE2`↓ to `PD15` disabled 0.75 µs, to relay open 1.25 µs, last `PB4` edge 1.25 µs after `PE2`↓, no later pulse (4 MHz capture, was 57.0 / 30.75 µs before the fix); after `clear-estop` and `enable`, relay and spindle stayed off. Cable pulled during a move: both dropped, `READY`, `COMM_TIMEOUT`, drives flag kept (X = 7,359 of 20,000); both stayed off after `clear-fault`. Cable pulled at rest: both dropped at once, `COMM_TIMEOUT`, stayed off after `clear-fault`. Shell window closed with the cable in: both dropped at once, `COMM_TIMEOUT`, drives kept. LEDs as specified (`CNC_LED_ACTIVE_HIGH` = 1) | 2026-12-31 (as reported) | One E-STOP press; drop time on a lost link seen as immediate, not measured; `PD15` not metered in steps 5 to 7; `FAULT` blink not seen; no real relay load |

---

## 7. What the host test suite already establishes

`cd Firmware && make test` — 16667 motion checks, 151 input/E-STOP checks,
1160 output/spindle checks, 130 network checks and 416 protocol checks,
all passing at the time of writing. `make test-2mhz` runs the same suites
rebuilt at the original 2 MHz ceiling (all passing), so the tests are
shown to follow the configured ceiling rather than a hard-coded number.
`make test-arm` runs the real `stepgen_core.c` on a Cortex-M4 model
(qemu-arm) and compares the single-asm `emit_run` against the C loop, bit
for bit — a statement about equivalence, not about timing on silicon. The motion suite reconstructs the pin
waveform from the BSRR word stream and the CPU-timed DIR writes, then
measures it in nanoseconds, so it checks the same properties HV-1x will.

The network suite (`make test-net`) is narrower on purpose. It establishes
that the link state machine counts transitions correctly and never reports
a speed on a down link, and that the configuration constants still hold
the values the documents fix and still satisfy ADR-011/012/013's
invariants. It establishes **nothing** about the PHY, the MAC, the reset
pulse or the wire — those are HV-20..HV-25, and they need the board.

The input suite (`make test-safety`) drives the safety core against the
real motion engine too, on a host simulation of EXTI, so "the E-STOP fires"
is checked by asking the engine what state it reached and "the machine will
not restart" by actually being refused a clear. It establishes the filter's
timing in milliseconds and the polarity normalisation the protocol depends
on. It establishes **nothing** about EXTI, the NVIC, or how long any of it
takes on silicon — those are HV-40..HV-45 and HV-18.

The output suite (`make test-safety`'s companion, `make test-io`) drives
the output manager against the real motion engine **and** the real input
manager, so "the relay drops on E-STOP" is checked by actually asserting
PE2 and looking at the pin, not by calling a kill function and trusting
that something would have called it. It establishes the interlock in every
engine state and the per-mille→compare arithmetic across its whole range —
that arithmetic is where it caught a real off-by-one that would have made
100 % duty unreachable. It establishes **nothing** about GPIOB, TIM3 or
what a VFD makes of the waveform: those are HV-50..HV-55.

The protocol suite (`make test-proto`) drives the session against the real
motion engine on its simulation port, so backpressure, abort and the
sequence rules are exercised against the real queue rather than a mock, and
a motion packet's step count is checked by counting emitted pulses. It
establishes nothing about UDP, lwIP or the wire — that is HV-30..HV-36.

| Property | Host result |
|---|---|
| Ceiling rate (1 MHz) on one axis, exact step count | pass |
| 5 axes at the ceiling simultaneously, all exact | pass |
| Every tick is all-five-high or all-five-low (one BSRR word) | pass |
| Pulse exactly one tick (500 ns) wide at the default profile, never wider | pass |
| At least one low tick between pulses | pass |
| Long-run rate accuracy across mixed rates | pass (exact, 2 M ticks = 1 s) |
| DIR hold ≥ requested, from the falling edge, at `L` = 0 (ADR-018, four profiles, ~1,100 reversals each) | pass |
| DIR setup ≥ requested at `L` = 2 µs budget (same runs) | pass |
| All 200 reversals in a long run honour the guard | pass |
| Timing rule table (1 MHz … 10 kHz, mixed 200/50 kHz), bounds, monotonicity sweep, refusals | pass |
| Wide pulses (4 ticks) exact in width and count across ring halves; slow axis below its maximum keeps its width | pass |
| Segment above an axis' configured maximum is rejected; reconfiguration is atomic and SAFE_IDLE-only | pass |
| The new tests fail when the trailing window or the widening is removed (mutation check) | pass |
| No STEP on the tick the DIR line changes | pass |
| Reversals faster than a ring period stall, never drop | pass (0 violations) |
| Max-rate lever scales the tick, waveform stays exact | pass |
| Starvation holds position with drives enabled | pass |
| Missed refill deadline faults and drops the drives | pass |
| E-STOP latches; a fault-clear cannot clear it | pass |
| State transitions are gated | pass |

**What it cannot establish, and why hardware testing is still required:**
it uses an idealised DMA with no bus contention, no interrupt latency, no
flash wait states, no Ethernet traffic and no electrical loading. Every
timing figure above is exact by construction in simulation; on silicon
they are subject to all of those. The host suite proves the *algorithm* is
right. HV-0x and HV-1x prove the *machine* is right.
