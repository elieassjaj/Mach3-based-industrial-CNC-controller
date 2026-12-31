#!/usr/bin/env python3
"""ESTOP-02: measure every E-STOP press in one logic-analyser capture.

Input: a sigrok/PulseView VCD holding PE2 (the E-STOP input), PD15 (EN) and
the STEP lines, with any number of presses in it - or several such files, for
example one triggered capture per press (ESTOP-03); the verdict at the end
covers them all. A .sr session file (PulseView's own "Save") is read piece by
piece and can be long - use it for many presses in one capture; VCD is loaded
whole. Only the standard library is used.

    python Tools/analyze_estop.py capture.sr [more.vcd ...]
        [--pe2 D0] [--en D1] [--step D2,D3,D4,D5,D6] [--en-active-high]

A press is one EN-disable edge. Presses more than --gap-ms apart are reported
as separate groups. Per
group, worst case over its presses:

    (a) PE2 falling edge -> PD15 at the disabled level
    (b) PE2 falling edge -> last STEP rising edge
    (c) PE2 falling edge -> last STEP falling edge
    (d) shortest last STEP pulse
    (e) STEP rising edges after (a), before the drives are enabled again
    (f) STEP lines left high (no falling edge within 2 us of (a)), each
        named with its time and how long it stayed high

Negative (b) or (c) means the last edge came before the press.
"""
import argparse
import bisect
import glob
import sys

from analyze_la_edges import load_vcd
from sr_capture import load_sr

LIMIT_A = 2e-6          # proposed pass limits, Docs/HARDWARE-VALIDATION.md
LIMIT_SPREAD = 0.5e-6
MOVING_WINDOW = 20e-6   # a STEP rise this close before PE2 means "moving"
FILTER = 200e-9         # PE2 / PD15 excursions shorter than this are noise
STUCK_AFTER = 2e-6      # STEP still high this long after EN is cut
PAIR_WINDOW = 1e-3      # the press is the first PE2 fall this close before EN


def clean(rise, fall):
    """Drop excursions shorter than FILTER from one channel."""
    edges = sorted([(t, 1) for t in rise] + [(t, 0) for t in fall])
    kept = []
    for e in edges:
        if kept and e[0] - kept[-1][0] < FILTER:
            kept.pop()
        else:
            kept.append(e)
    return ([t for t, v in kept if v == 1], [t for t, v in kept if v == 0])


def measure(pe2_fall, disable, enable, steps):
    """One dict per press. steps: list of (rise, fall) lists, one per axis."""
    presses = []
    prev = float("-inf")
    for off in disable:
        i = bisect.bisect_right(enable, off)
        again = enable[i] if i < len(enable) else float("inf")
        # Not simply the first fall since the last cut: a real button bounces,
        # and a bounce of the previous press would be taken for this one.
        j = bisect.bisect_right(pe2_fall, max(prev, off - PAIR_WINDOW))
        prev = off
        if j >= len(pe2_fall) or pe2_fall[j] > off:
            presses.append({"t": off, "paired": False})
            continue
        press = pe2_fall[j]
        p = {"t": off, "paired": True, "a": off - press,
             "b": None, "c": None, "d": None, "e": 0, "e_width": 0.0,
             "axes": 0, "moved": [], "stuck": [], "after": []}
        for axis, (rise, fall) in enumerate(steps):
            k = bisect.bisect_left(rise, off)
            n = bisect.bisect_left(rise, again)
            for r in rise[k:n]:
                p["e"] += 1
                m = bisect.bisect_right(fall, r)
                width = fall[m] - r if m < len(fall) else None
                if width is not None:
                    p["e_width"] = max(p["e_width"], width)
                p["after"].append((axis, r, r - off, width))
            if k == 0 or rise[k - 1] < press - MOVING_WINDOW:
                continue
            last = rise[k - 1]
            p["axes"] += 1
            p["moved"].append(axis)
            b = last - press
            p["b"] = b if p["b"] is None else max(p["b"], b)
            m = bisect.bisect_right(fall, last)
            if m >= len(fall) or fall[m] - off > STUCK_AFTER:
                high = fall[m] - last if m < len(fall) else None
                p["stuck"].append((axis, last, high))
            else:
                c = fall[m] - press
                p["c"] = c if p["c"] is None else max(p["c"], c)
                w = fall[m] - last
                p["d"] = w if p["d"] is None else min(p["d"], w)
        presses.append(p)
    return presses


def groups(presses, gap):
    out = []
    for p in presses:
        if not out or p["t"] - out[-1][-1]["t"] > gap:
            out.append([])
        out[-1].append(p)
    return out


def us(x):
    return "   -   " if x is None else "%.3f us" % (x * 1e6)


def presses_in(path, args):
    """Every press in one capture, and the STEP channel names."""
    if path.lower().endswith(".sr"):
        names, rise, fall = load_sr(path, args.en, args.step.split(","),
                                    not args.en_active_high)
    else:
        names, rise, fall, _, _ = load_vcd(path)

    def channel(name):
        if name not in names:
            sys.exit("no channel %s in %s (has: %s)"
                     % (name, path, ", ".join(names)))
        i = names.index(name)
        return rise[i], fall[i]

    _, pe2_fall = clean(*channel(args.pe2))
    en_rise, en_fall = clean(*channel(args.en))
    disable, enable = ((en_fall, en_rise) if args.en_active_high
                       else (en_rise, en_fall))
    step_names = args.step.split(",")
    steps = [channel(n) for n in step_names]

    return measure(pe2_fall, disable, enable, steps), step_names


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("vcd", nargs="+")
    ap.add_argument("--pe2", default="D0")
    ap.add_argument("--en", default="D1")
    ap.add_argument("--step", default="D2,D3,D4,D5,D6")
    ap.add_argument("--en-active-high", action="store_true",
                    help="CNC_EN_ACTIVE_HIGH=1 build: disabled is LOW")
    ap.add_argument("--gap-ms", type=float, default=200.0)
    args = ap.parse_args(argv)

    # PowerShell and cmd pass hv*.vcd through unexpanded.
    paths = [p for name in args.vcd for p in (sorted(glob.glob(name)) or [name])]

    ok = True
    worst = []
    total = 0
    step_names = args.step.split(",")
    grouped = []
    for path in paths:
        presses, _ = presses_in(path, args)
        if not presses:
            print("== %s: no EN-disable edge in the capture" % path)
            ok = False
        for g in groups(presses, args.gap_ms * 1e-3):
            grouped.append((path, g))

    for n, (path, g) in enumerate(grouped, 1):
        if len(paths) > 1:
            print("-- %s" % path)
        moving = [p for p in g if p["paired"] and p["axes"]]
        lone = sum(1 for p in g if not p["paired"])
        idle = sum(1 for p in g if p["paired"] and not p["axes"])
        print("== group %d: %d presses in motion ==" % (n, len(moving)))
        if lone:
            print("  EN disabled without a PE2 edge : %d" % lone)
        if idle:
            print("  presses with no STEP running   : %d (not counted)" % idle)
        if not moving:
            ok = False
            continue
        total += len(moving)
        a = [p["a"] for p in moving]
        width = [p["d"] for p in moving if p["d"] is not None]
        after = sum(p["e"] for p in g if p["paired"])
        print("  STEP channels moving (presses) : %s" % ", ".join(
            "%s %d" % (name, sum(1 for p in moving if i in p["moved"]))
            for i, name in enumerate(step_names)
            if any(i in p["moved"] for p in moving)))
        print("  (a) PE2 -> EN disabled min/max : %s / %s"
              % (us(min(a)), us(max(a))))
        for key, label in (("b", "(b) PE2 -> last STEP rise  max"),
                           ("c", "(c) PE2 -> last STEP fall  max")):
            v = [p[key] for p in moving if p[key] is not None]
            print("  %s : %s" % (label, us(max(v) if v else None)))
        print("  (d) last pulse width       min : %s"
              % us(min(width) if width else None))
        print("  (e) STEP rises after EN        : %d%s"
              % (after, " (widest %s)" % us(max(p.get("e_width", 0.0)
                                               for p in g)) if after else ""))
        # One line per rise, with what EN and the other STEP lines did, so a
        # real pulse can be told from a spike picked up by the analyser lead.
        for p in g:
            if not p["paired"]:
                continue
            for axis, when, late, high in p["after"]:
                print("      %s at %.9f s: %s after EN, high %s (PE2 +%s)"
                      % (step_names[axis], when, us(late), us(high),
                         us(p["a"] + late)))
        stuck = [s for p in moving for s in p["stuck"]]
        print("  (f) STEP left high after EN    : %d" % len(stuck))
        for axis, when, high in stuck:
            print("      %s rose at %.9f s, high for %s"
                  % (step_names[axis], when,
                     us(high) if high is not None else "the rest of the file"))
        worst.append(max(a))
        ok = (ok and max(a) <= LIMIT_A and after == 0 and lone == 0
              and not stuck)

    spread = max(worst) - min(worst) if worst else 0.0
    print()
    print("presses in motion, all groups : %d" % total)
    print("worst (a)                     : %s" % us(max(worst) if worst else None))
    print("spread of worst (a)           : %s" % us(spread))
    ok = ok and bool(worst) and spread <= LIMIT_SPREAD
    print("limits (a) <= 2 us, spread <= 0.5 us, (e) = 0, (f) = 0 : %s"
          % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
