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


def stream_vcd(path, names_arg, expect_hz, binw, tick_hz=None,
               duration=None, guard=5, min_width_ns=0.0):
    """Constant-memory analysis for captures too long to hold every edge in
    RAM (60 s at 1 MHz is ~360 M transitions). Same quantities as the normal
    mode, except: the "long period" test uses the nominal period (needs
    --expect-hz), the median is not computed, and the skew is taken modulo
    one period against channel 0. Edge counting, frequency, period/width
    extremes, missing-pulse count and the per-bin histogram are exact."""
    if not expect_hz:
        sys.exit("--stream needs --expect-hz")
    # One rate for every channel, or a comma list (HV-13: one per channel,
    # 0 = channel not driven).
    rates = expect_hz if isinstance(expect_hz, list) else None
    minw = min_width_ns * 1e-9
    mixed = rates is not None
    scale = 1e-9
    ids, names, buf = {}, [], []
    st = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            buf.append(line)
            if line.startswith("$var"):
                q = line.split()
                ids[q[3]] = len(names)
                names.append(q[4])
            elif line.startswith("$enddefinitions"):
                txt = " ".join(buf)
                if "$timescale" in txt:
                    q = txt.split("$timescale")[1].split("$end")[0].split()
                    if len(q) == 1:
                        num = "".join(ch for ch in q[0] if ch.isdigit())
                        unit = q[0][len(num):]
                    else:
                        num, unit = q[0], q[1]
                    scale = float(num) * _UNIT[unit]
                break
        nch = len(names)
        for i, n in enumerate((names_arg.split(",") if names_arg else [])):
            if i < nch:
                names[i] = n
        if mixed:
            rates = (rates + [0.0] * nch)[:nch]
        else:
            rates = [expect_hz] * nch
        nom = [1.0 / r if r else 1.0 for r in rates]
        # A real miss is a period of 2x nominal. A 1.5x period can occur
        # legitimately on a rate just below the ceiling (HV-13), so the mixed
        # mode flags only > 1.75x.
        gapk = 1.75 if mixed else 1.5
        nominal = nom[0]
        lvl = [None] * nch
        last_rise = [None] * nch
        last_fall = [None] * nch
        first_rise = [None] * nch
        cnt = [0] * nch
        pmin = [1e9] * nch
        pmax = [0.0] * nch
        pmean = [0.0] * nch
        pm2 = [0.0] * nch
        pn = [0] * nch
        longp = [0] * nch
        hmin = [1e9] * nch
        hmax = [0.0] * nch
        lmin = [1e9] * nch
        lmax = [0.0] * nch
        bins = [dict() for _ in range(nch)]
        smin = [1e9] * nch
        smax = [-1e9] * nch
        rawrise = [0] * nch
        glitch = [0] * nch
        pend = [None] * nch
        few = [[] for _ in range(nch)]     # first edges, for near-idle lines

        def edge(c, t, v):
            if len(few[c]) < 6:
                few[c].append((t, v))
            if v == 1:
                lr = last_rise[c]
                if first_rise[c] is None:
                    first_rise[c] = t
                if lr is not None:
                    p = t - lr
                    pn[c] += 1
                    d = p - pmean[c]
                    pmean[c] += d / pn[c]
                    pm2[c] += d * (p - pmean[c])
                    if p < pmin[c]:
                        pmin[c] = p
                    if p > pmax[c]:
                        pmax[c] = p
                    if p > gapk * nom[c]:
                        longp[c] += 1
                lf = last_fall[c]
                if lf is not None:
                    w = t - lf
                    if w < lmin[c]:
                        lmin[c] = w
                    if w > lmax[c]:
                        lmax[c] = w
                last_rise[c] = t
                cnt[c] += 1
                if binw > 0:
                    k = int((t - first_rise[c]) / binw)
                    bins[c][k] = bins[c].get(k, 0) + 1
                if c > 0 and last_rise[0] is not None:
                    d = (t - last_rise[0] + nom[0] / 2) % nom[0] - nom[0] / 2
                    if d < smin[c]:
                        smin[c] = d
                    if d > smax[c]:
                        smax[c] = d
            else:
                lr = last_rise[c]
                if lr is not None:
                    w = t - lr
                    if w < hmin[c]:
                        hmin[c] = w
                    if w > hmax[c]:
                        hmax[c] = w
                last_fall[c] = t

        t = t0 = None
        tlast = 0.0
        for line in f:
            for tok in line.split():
                c0 = tok[0]
                if c0 == "#":
                    t = int(tok[1:]) * scale
                    if t0 is None:
                        t0 = t
                    tlast = t
                elif c0 == "0" or c0 == "1":
                    c = ids.get(tok[1:])
                    if c is None:
                        continue
                    v = 1 if c0 == "1" else 0
                    old = lvl[c]
                    lvl[c] = v
                    if old is None or old == v or t is None:
                        continue
                    if v == 1:
                        rawrise[c] += 1
                    if minw <= 0:
                        edge(c, t, v)
                        continue
                    # Glitch filter: a level that does not last minw is
                    # cancelled together with the transition that reverts it.
                    pe = pend[c]
                    if pe is not None:
                        if t - pe[0] < minw:
                            pend[c] = None
                            glitch[c] += 1
                            continue
                        edge(c, pe[0], pe[1])
                    pend[c] = (t, v)
        for c in range(nch):
            if pend[c] is not None:
                edge(c, pend[c][0], pend[c][1])
    print("capture: %.6f s (streaming mode)" % (tlast - (t0 or 0.0)))
    for c in range(nch):
        print("\n== %s ==" % names[c])
        if cnt[c] < 3:
            # An enable or fault line: the edge times are the result.
            if not few[c]:
                print("  no edges (not connected / idle)")
            else:
                print("  fewer than 3 rising edges (%d)" % cnt[c])
                for t_e, v_e in few[c]:
                    print("  %-19s : %.9f s"
                          % ("rising edge" if v_e else "falling edge", t_e))
            continue
        span = last_rise[c] - first_rise[c]
        freq = (cnt[c] - 1) / span
        sd = (pm2[c] / pn[c]) ** 0.5
        print("  rising edges        : %d" % cnt[c])
        if minw > 0:
            print("  raw rising / glitches removed (< %.0f ns) : %d / %d"
                  % (min_width_ns, rawrise[c], glitch[c]))
        print("  first/last rising   : %.6f s / %.6f s  (train length %.6f s)"
              % (first_rise[c], last_rise[c], span))
        t_end = max(last_rise[c], last_fall[c] or 0.0)
        print("  last edge           : %.9f s (%s)"
              % (t_end, "rising" if t_end == last_rise[c] else "falling"))
        if binw > 0:
            b = bins[c]
            print("  rising edges per %.3g s bin from the first edge: %s"
                  % (binw, ", ".join("%d" % b[k] for k in sorted(b))))
        print("  mean frequency      : %.1f Hz" % freq)
        if rates[c]:
            print("  deviation           : %+.1f Hz (%+.4f %%) vs %.0f Hz"
                  % (freq - rates[c], (freq / rates[c] - 1) * 100, rates[c]))
        if tick_hz and duration and rates[c]:
            q = rates[c] / tick_hz * 4294967296.0
            inc = int(q + 0.5)
            # ADR-018: the leading guard is per axis. A single --guard value
            # applies to every channel, a comma list gives one per channel.
            g_c = guard[c] if isinstance(guard, list) else guard
            exp_n = (inc * (int(tick_hz * duration) - g_c)) >> 32
            ok = cnt[c] == exp_n
            print("  expected count      : %d  (inc %d, D %d ticks, guard %d)"
                  % (exp_n, inc, int(tick_hz * duration), g_c))
            print("  count check         : %s (measured %d, difference %+d)"
                  % ("MATCH" if ok else "MISMATCH", cnt[c], cnt[c] - exp_n))
        print("  period min/mean/max : %s / %s / %s"
              % (ns(pmin[c]), ns(pmean[c]), ns(pmax[c])))
        print("  period stddev       : %s" % ns(sd))
        print("  periods > %.2fx nom. : %d  (missing pulses if > 0)"
              % (gapk, longp[c]))
        if hmax[c] > 0:
            print("  high width min/max  : %s / %s" % (ns(hmin[c]), ns(hmax[c])))
        if lmax[c] > 0:
            print("  low  width min/max  : %s / %s" % (ns(lmin[c]), ns(lmax[c])))
    if nch > 1 and not mixed:
        print("\n== skew of rising edges vs %s (modulo one period) =="
              % names[0])
        for c in range(1, nch):
            if cnt[c] >= 3 and smax[c] > -1e8:
                print("  %-10s min/max: %s / %s"
                      % (names[c], ns(smin[c]), ns(smax[c])))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv")
    ap.add_argument("--names", default="")
    ap.add_argument("--expect-hz", default=None,
                    help="nominal rate in Hz; with --stream a comma list gives "
                         "one rate per channel (0 = not driven)")
    ap.add_argument("--tick-hz", type=float, default=None,
                    help="stepgen tick (2000000); with --duration and --guard "
                         "the exact expected count of each channel is checked")
    ap.add_argument("--duration", type=float, default=None,
                    help="stimulus length in seconds")
    ap.add_argument("--min-width-ns", type=float, default=0.0,
                    help="--stream only: drop any level shorter than this "
                         "(analyser glitch filter); real STEP pulses are "
                         "500 ns, so 200 separates them from spikes")
    ap.add_argument("--guard", default="5",
                    help="leading DIR guard in ticks (ADR-018): the axis' "
                         "guard_ticks from g_stepgen_stim_timing[]; one value "
                         "for all channels or a comma list, one per channel. "
                         "Default 5 = every axis at the 1 MHz ceiling")
    ap.add_argument("--bin", type=float, default=1.0,
                    help="bin width in seconds for the rising-edge histogram "
                         "(0 = off)")
    ap.add_argument("--stream", action="store_true",
                    help="constant-memory mode for very long VCD captures "
                         "(needs --expect-hz)")
    a = ap.parse_args()
    if a.expect_hz is not None:
        parts = [float(x) for x in a.expect_hz.split(",")]
        a.expect_hz = parts if len(parts) > 1 else parts[0]
    gparts = [int(x) for x in str(a.guard).split(",")]
    a.guard = gparts if len(gparts) > 1 else gparts[0]

    if a.stream:
        stream_vcd(a.csv, a.names, a.expect_hz, a.bin, a.tick_hz,
                   a.duration, a.guard, a.min_width_ns)
        return
    if isinstance(a.expect_hz, list):
        sys.exit("a comma list of rates needs --stream")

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
