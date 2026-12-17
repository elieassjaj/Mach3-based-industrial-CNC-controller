#!/usr/bin/env python3
"""DIR setup / hold from a logic-analyser capture (HV-14, ADR-006).

Input: a libsigrok/PulseView VCD with the STEP and the DIR line of ONE axis
(Y: STEP = PA9, DIR = PD9). Streams the file, so a long capture is fine.

    python3 Tools/analyze_dir_reversal.py capture.vcd --step D0 --dir D1

For every DIR transition it computes
  hold_fall : DIR change - the last STEP falling edge before it
  hold_rise : DIR change - the last STEP rising edge before it
  setup     : first STEP rising edge after it - DIR change
and prints the minimum, mean and maximum over all reversals (the minimum is
what the criterion is about), separately for DIR rising and falling, plus
the shortest time between two DIR transitions (a DIR glitch shows up there)
and the narrowest STEP pulse.

The result is only as good as the analyser sample: at 24 MS/s one sample is
41.7 ns, so every figure is +/- one sample. That is enough to test the
>= 200 ns requirement; it cannot confirm ADR-006's 1 498 ns prediction to
better than that.
"""
import argparse
import sys

_UNIT = {"s": 1.0, "ms": 1e-3, "us": 1e-6, "ns": 1e-9, "ps": 1e-12}


class Stat:
    def __init__(self):
        self.n, self.lo, self.hi, self.sum = 0, 1e30, -1e30, 0.0

    def add(self, v):
        self.n += 1
        self.sum += v
        if v < self.lo:
            self.lo = v
        if v > self.hi:
            self.hi = v

    def text(self):
        if not self.n:
            return "no data"
        return "min %9.1f ns   mean %9.1f ns   max %9.1f ns   (n=%d)" % (
            self.lo * 1e9, self.sum / self.n * 1e9, self.hi * 1e9, self.n)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vcd")
    ap.add_argument("--step", default="D0", help="VCD name of the STEP line")
    ap.add_argument("--dir", default="D1", help="VCD name of the DIR line")
    a = ap.parse_args()

    ids, scale, buf = {}, 1e-9, []
    with open(a.vcd) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            buf.append(line)
            if line.startswith("$var"):
                q = line.split()
                ids[q[4]] = q[3]
            elif line.startswith("$enddefinitions"):
                txt = " ".join(buf)
                if "$timescale" in txt:
                    q = txt.split("$timescale")[1].split("$end")[0].split()
                    if len(q) == 1:
                        num = "".join(c for c in q[0] if c.isdigit())
                        unit = q[0][len(num):]
                    else:
                        num, unit = q[0], q[1]
                    scale = float(num) * _UNIT[unit]
                break
        if a.step not in ids or a.dir not in ids:
            sys.exit("channel names not found; the file has: %s"
                     % ", ".join(sorted(ids)))
        sid, did = ids[a.step], ids[a.dir]

        st = {"hold_f": {1: Stat(), 0: Stat()}, "hold_r": {1: Stat(), 0: Stat()},
              "setup": {1: Stat(), 0: Stat()}}
        dir_gap, step_hi, step_per = Stat(), Stat(), Stat()
        n_step = n_dir = 0
        slvl = dlvl = None
        last_rise = last_fall = last_dir = None
        pending = []            # (t_dir, new_level) waiting for a STEP rise
        t = None
        for line in f:
            for tok in line.split():
                c0 = tok[0]
                if c0 == "#":
                    t = int(tok[1:]) * scale
                    continue
                if c0 not in "01" or t is None:
                    continue
                v = 1 if c0 == "1" else 0
                if tok[1:] == sid:
                    old, slvl = slvl, v
                    if old is None or old == v:
                        continue
                    if v == 1:
                        n_step += 1
                        for td, lv in pending:
                            st["setup"][lv].add(t - td)
                        pending = []
                        if last_rise is not None:
                            step_per.add(t - last_rise)
                        last_rise = t
                    else:
                        if last_rise is not None:
                            step_hi.add(t - last_rise)
                        last_fall = t
                elif tok[1:] == did:
                    old, dlvl = dlvl, v
                    if old is None or old == v:
                        continue
                    n_dir += 1
                    if last_dir is not None:
                        dir_gap.add(t - last_dir)
                    last_dir = t
                    if last_fall is not None:
                        st["hold_f"][v].add(t - last_fall)
                    if last_rise is not None:
                        st["hold_r"][v].add(t - last_rise)
                    pending.append((t, v))

    print("STEP edges (rising): %d    DIR transitions: %d" % (n_step, n_dir))
    for key, title in (("hold_f", "hold, last STEP FALLING edge -> DIR"),
                       ("hold_r", "hold, last STEP RISING edge  -> DIR"),
                       ("setup", "setup, DIR -> next STEP RISING edge")):
        print("\n%s" % title)
        for lv, nm in ((1, "DIR rises"), (0, "DIR falls")):
            print("  %-10s %s" % (nm, st[key][lv].text()))
    print("\nshortest time between two DIR transitions : %s"
          % dir_gap.text())
    print("STEP high width                           : %s" % step_hi.text())
    print("STEP rising-to-rising period              : %s" % step_per.text())
    print("\nA DIR gap below 200 ns, or a STEP pulse below 200 ns, is a "
          "glitch, not a reversal.")


if __name__ == "__main__":
    main()
