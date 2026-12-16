#!/usr/bin/env python3
"""Summarise a logic-analyser edge export of the STEP outputs (HV-10..HV-13).

Input: a CSV with the time in the first column (seconds) and one 0/1 column per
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
    a = ap.parse_args()

    times, rows = load(a.csv)
    nch = min(len(r) for r in rows)
    names = a.names.split(",") if a.names else []
    names += ["ch%d" % i for i in range(len(names), nch)]
    rise, fall = edges(times, rows, nch)
    print("capture: %d transitions, %.6f s" % (len(times), times[-1] - times[0]))

    for c in range(nch):
        r, f = rise[c], fall[c]
        print("\n== %s ==" % names[c])
        if len(r) < 3:
            print("  fewer than 3 rising edges (%d)" % len(r))
            continue
        per = [b - x for x, b in zip(r, r[1:])]
        span = r[-1] - r[0]
        freq = (len(r) - 1) / span
        med = statistics.median(per)
        long_n = sum(1 for p in per if p > 1.5 * med)
        print("  rising edges        : %d" % len(r))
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
