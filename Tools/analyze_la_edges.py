#!/usr/bin/env python3
"""Summarise a logic-analyser edge export of the STEP outputs (HV-10..HV-13).

Input: a .vcd file (sigrok/PulseView "Value Change Dump") or a CSV with the time in the first column (seconds) and one 0/1 column per
channel, one row per transition (the Saleae "Export data" CSV format; a header
row is optional). Only the standard library is used.

    python3 Tools/analyze_la_edges.py capture.csv [--names X,Y,Z,A,B]
                                      [--expect-hz 1000000]

Per channel it prints: rising-edge count, mean frequency over the capture,
period min/max/stddev, high/low width min/max, the number of periods longer
than 1.5x the median (a missing pulse shows up as one period of ~2x), and
the edge-to-edge skew against the first channel.

It measures against the ANALYSER's time base. It cannot prove better than the
combined crystal error of the analyser and the MCU (tens of ppm each).
"""
import argparse
import csv
import statistics
import sys


def load(path):
    times, rows = [], []
    with open(path, newline="") as f:
        for rec in csv.reader(f):
            if not rec:
                continue
            try:
                t = float(rec[0])
                vals = [int(float(x)) for x in rec[1:]]
            except ValueError:
                continue  # header or comment line
            times.append(t)
            rows.append(vals)
    if not rows:
        sys.exit("no data rows found")
    return times, rows


_UNIT = {"s": 1.0, "ms": 1e-3, "us": 1e-6, "ns": 1e-9, "ps": 1e-12}


def load_vcd(path):
    """Value Change Dump (sigrok/PulseView export). Returns names, rise, fall,
    first/last timestamp. Streams the file; only edge times are kept."""
    scale = 1e-9
    ids, names = {}, []
    rise, fall, state = [], [], {}
    t = t0 = None
    tlast = 0.0
    header = True
    buf = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if header:
                buf.append(line)
                if line.startswith("$var"):
                    q = line.split()
                    ids[q[3]] = len(names)
                    names.append(q[4])
                    rise.append([])
                    fall.append([])
                elif line.startswith("$enddefinitions"):
                    header = False
                    txt = " ".join(buf)
                    if "$timescale" in txt:
                        q = txt.split("$timescale")[1].split("$end")[0].split()
                        if len(q) == 1:  # e.g. "1us"
                            num = "".join(ch for ch in q[0] if ch.isdigit())
                            unit = q[0][len(num):]
                        else:
                            num, unit = q[0], q[1]
                        scale = float(num) * _UNIT[unit]
                continue
            # libsigrok writes "#<time>  <v><id> <v><id> ..." on one line.
            for tok in line.split():
                if tok[0] == "#":
                    t = int(tok[1:]) * scale
                    if t0 is None:
                        t0 = t
                    tlast = t
                elif tok[0] in "01" and tok[1:] in ids:
                    c = ids[tok[1:]]
                    v = int(tok[0])
                    if c in state and t is not None:
                        if state[c] == 0 and v == 1:
                            rise[c].append(t)
                        elif state[c] == 1 and v == 0:
                            fall[c].append(t)
                    state[c] = v
    return names, rise, fall, (t0 or 0.0), tlast


def edges(times, rows, nch):
    rise = [[] for _ in range(nch)]
    fall = [[] for _ in range(nch)]
    prev = rows[0]
    for t, cur in zip(times[1:], rows[1:]):
        for c in range(nch):
            if prev[c] == 0 and cur[c] == 1:
                rise[c].append(t)
            elif prev[c] == 1 and cur[c] == 0:
                fall[c].append(t)
        prev = cur
    return rise, fall


def ns(x):
    return "%.1f ns" % (x * 1e9)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv")
    ap.add_argument("--names", default="")
    ap.add_argument("--expect-hz", type=float, default=None)
    ap.add_argument("--bin", type=float, default=1.0,
                    help="bin width in seconds for the rising-edge histogram "
                         "(0 = off)")
    a = ap.parse_args()

    if a.csv.lower().endswith(".vcd"):
        vnames, rise, fall, t0, t1 = load_vcd(a.csv)
        nch = len(vnames)
        names = a.names.split(",") if a.names else []
        names += vnames[len(names):]
        print("capture: %.6f s" % (t1 - t0))
    else:
        times, rows = load(a.csv)
        nch = min(len(r) for r in rows)
        names = a.names.split(",") if a.names else []
        names += ["ch%d" % i for i in range(len(names), nch)]
        rise, fall = edges(times, rows, nch)
        print("capture: %d transitions, %.6f s"
              % (len(times), times[-1] - times[0]))

    for c in range(nch):
        r, f = rise[c], fall[c]
        print("\n== %s ==" % names[c])
        if len(r) < 3:
            if len(r) or len(f):
                print("  fewer than 3 rising edges (%d)" % len(r))
            else:
                print("  no edges (not connected / idle)")
            continue
        per = [b - x for x, b in zip(r, r[1:])]
        span = r[-1] - r[0]
        freq = (len(r) - 1) / span
        med = statistics.median(per)
        long_n = sum(1 for p in per if p > 1.5 * med)
        print("  rising edges        : %d" % len(r))
        print("  first/last rising   : %.6f s / %.6f s  (train length %.6f s)"
              % (r[0], r[-1], r[-1] - r[0]))
        if a.bin > 0:
            bins = {}
            for t in r:
                k = int((t - r[0]) / a.bin)
                bins[k] = bins.get(k, 0) + 1
            print("  rising edges per %.3g s bin from the first edge: %s"
                  % (a.bin, ", ".join("%d" % bins[k] for k in sorted(bins))))
        print("  mean frequency      : %.1f Hz" % freq)
        if a.expect_hz:
            print("  deviation           : %+.1f Hz (%+.4f %%)"
                  % (freq - a.expect_hz, (freq / a.expect_hz - 1) * 100))
        print("  period min/med/max  : %s / %s / %s"
              % (ns(min(per)), ns(med), ns(max(per))))
        print("  period stddev       : %s" % ns(statistics.pstdev(per)))
        print("  periods > 1.5x med  : %d  (missing pulses if > 0)" % long_n)
        # pair each rise with the next fall for the high width
        hi, j = [], 0
        for t in r:
            while j < len(f) and f[j] < t:
                j += 1
            if j < len(f):
                hi.append(f[j] - t)
        if hi:
            print("  high width min/max  : %s / %s" % (ns(min(hi)), ns(max(hi))))
        lo, j = [], 0
        for t in f:
            while j < len(r) and r[j] < t:
                j += 1
            if j < len(r):
                lo.append(r[j] - t)
        if lo:
            print("  low  width min/max  : %s / %s" % (ns(min(lo)), ns(max(lo))))

    if nch > 1 and len(rise[0]) > 2:
        print("\n== skew of rising edges vs %s ==" % names[0])
        ref = rise[0]
        for c in range(1, nch):
            if len(rise[c]) < 3:
                continue
            d, k = [], 0
            o = rise[c]
            for t in ref:
                while k + 1 < len(o) and abs(o[k + 1] - t) < abs(o[k] - t):
                    k += 1
                d.append(o[k] - t)
            print("  %-10s min/max: %s / %s" % (names[c], ns(min(d)), ns(max(d))))


if __name__ == "__main__":
    main()
