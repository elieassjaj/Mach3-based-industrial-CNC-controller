#!/usr/bin/env python3
"""Where do the narrow pulses sit? (HV-13 investigation)

For a SHORT libsigrok VCD capture (1-2 s; everything is held in memory) this
lists, per channel, every high pulse narrower than --min-width-ns and
reports

  * how long after the channel's previous edge the glitch rises
    (in analyser samples), and which edge that was (rise / fall);
  * what the OTHER channels did in the same sample (or +/-1 sample):
    e.g. "X+ Y-" = X rose and Y fell at that instant, "none" = nothing.

Counts per pattern are printed, most frequent first. A spike that always
appears right after the channel's own fall with a neighbour rising points at
coupling from simultaneous opposite-direction switching; a spike with "none"
at a random offset points at the wiring or the analyser input.

    python3 Tools/la_glitch_report.py capture.vcd --names X,Y,Z,A,B \\
            [--min-width-ns 200] [--top 12]
"""
import argparse
import collections
import sys

_UNIT = {"s": 1.0, "ms": 1e-3, "us": 1e-6, "ns": 1e-9, "ps": 1e-12}


def load(path):
    scale, ids, names, buf = 1e-9, {}, [], []
    groups = collections.OrderedDict()      # time-tick -> [(ch, level)]
    lvl = {}
    with open(path) as f:
        header = True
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
                elif line.startswith("$enddefinitions"):
                    header = False
                    txt = " ".join(buf)
                    if "$timescale" in txt:
                        q = txt.split("$timescale")[1].split("$end")[0].split()
                        if len(q) == 1:
                            num = "".join(c for c in q[0] if c.isdigit())
                            unit = q[0][len(num):]
                        else:
                            num, unit = q[0], q[1]
                        scale = float(num) * _UNIT[unit]
                continue
            t = None
            for tok in line.split():
                if tok[0] == "#":
                    t = int(tok[1:])
                elif tok[0] in "01" and tok[1:] in ids and t is not None:
                    c, v = ids[tok[1:]], int(tok[0])
                    if c in lvl and lvl[c] != v:
                        groups.setdefault(t, []).append((c, v))
                    lvl[c] = v
    return names, scale, groups


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vcd")
    ap.add_argument("--names", default="")
    ap.add_argument("--min-width-ns", type=float, default=200.0)
    ap.add_argument("--top", type=int, default=12)
    a = ap.parse_args()

    names, scale, groups = load(a.vcd)
    for i, n in enumerate(a.names.split(",") if a.names else []):
        if i < len(names):
            names[i] = n
    nch = len(names)
    minw = a.min_width_ns * 1e-9 / scale        # in timestamp units
    times = list(groups.keys())
    # one step, in timestamp units: smallest non-zero step between groups
    step = min((b - x for x, b in zip(times, times[1:]) if b > x), default=1)

    per = [collections.Counter() for _ in range(nch)]
    last = [None] * nch          # (time, level) of the channel's last edge
    ctx = [None] * nch           # (time, previous edge, others) of the last rise
    rise_t = [None] * nch
    total_pulses = [0] * nch
    glitches = [0] * nch
    for t in times:
        here = groups[t]
        for c, v in here:
            if v == 1:
                rise_t[c] = t
                prev = last[c]
                last[c] = (t, 1)
                # remember what the others did in this very group
                others = tuple(sorted((names[o], "+" if ov else "-")
                                      for o, ov in here if o != c))
                ctx[c] = (t, prev, others)
            else:
                if rise_t[c] is not None:
                    total_pulses[c] += 1
                    w = t - rise_t[c]
                    if w < minw:
                        glitches[c] += 1
                        t0, prev, others = ctx[c]
                        if prev is None:
                            how = "first edge"
                        else:
                            d = round((t0 - prev[0]) / step)
                            how = "%d step%s after own %s" % (
                                d, "" if d == 1 else "s",
                                "rise" if prev[1] == 1 else "fall")
                        o = " ".join("%s%s" % x for x in others) or "none"
                        per[c][(how, o)] += 1
                    rise_t[c] = None
                last[c] = (t, 0)

    print("step (smallest time between edges) = %.1f ns, glitch = high pulse < %.0f ns"
          % (step * scale * 1e9, a.min_width_ns))
    for c in range(nch):
        if total_pulses[c] == 0:
            continue
        print("\n== %s ==  %d pulses, %d narrower than %.0f ns"
              % (names[c], total_pulses[c], glitches[c], a.min_width_ns))
        for (how, o), n in per[c].most_common(a.top):
            print("  %9d  %-30s  others at the same instant: %s" % (n, how, o))


if __name__ == "__main__":
    main()
