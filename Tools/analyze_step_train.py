#!/usr/bin/env python3
"""Count and measure every STEP pulse of every move in a .sr capture.

    python Tools/analyze_step_train.py capture.sr --pulses 4000000

A move is a run of pulses on one channel with no gap longer than 10 ms. For
each channel and move: the number of pulses, the shortest and longest period
and high time. The session file is read piece by piece, so it can hold
hundreds of millions of samples. Standard library only.

Levels held for less than 200 ns are dropped before counting and reported:
the step engine cannot produce one (its tick is 500 ns), so they are analyser
noise.
"""
import argparse
import os
import sys
import zipfile
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sr_capture import _chunks, _despike, _metadata    # noqa: E402

GAP_S = 0.01
SPIKE_S = 200e-9
RISE = b"\x00\x01"


class Move:
    def __init__(self):
        self.pulses = 0
        self.periods = Counter()        # samples -> how many
        self.highs = Counter()


class Channel:
    """Pulse accounting for one line, fed with pieces of 0/1 samples."""

    def __init__(self, rate):
        self.gap = int(GAP_S * rate)
        self.held = max(1, -int(-SPIKE_S * rate // 1))
        self.context = b""          # already counted, kept for the filter
        self.pending = b""          # not yet far enough from the end
        self.carry = b"\x00"        # from the last rising edge onwards
        self.spikes = 0
        self.moves = []
        self.open = None
        self.first_high = None      # sample number of the first high seen
        self.seen = 0

    def feed(self, bits, last=False):
        if self.first_high is None:
            at = bits.find(1)
            if at >= 0:
                self.first_high = self.seen + at
        self.seen += len(bits)
        buf = self.context + self.pending + bits
        # Short highs first: a spike next to a real edge must not be merged
        # into the pulse by filling the gap between them.
        clean = _despike(_despike(buf, self.held, (1,)), self.held, (0,))
        end = len(buf) if last else max(len(self.context),
                                        len(buf) - 2 * self.held)
        start = len(self.context)
        piece = clean[start:end]
        # Rising edges that the filter removed, in the part counted now.
        overlap = max(0, start - 1)
        self.spikes += (buf[overlap:end].count(RISE)
                        - clean[overlap:end].count(RISE))
        self.context = buf[max(0, end - 2 * self.held):end]
        self.pending = buf[end:]
        self._count(piece, last)

    def _count(self, piece, last):
        data = self.carry + piece
        if not last:
            cut = data.rfind(RISE)
            if cut < 0:
                high_at = data.rfind(1)
                if len(data) - high_at > 2 * self.gap:
                    # Idle: keep just enough of it to still read as a gap.
                    data = data[:high_at + 2 * self.gap]
                self.carry = data
                return
            self.carry = data[cut + 1:]
            data = data[:cut + 1]
        else:
            self.carry = b""
        periods = data.replace(RISE, b"\x00|\x01").split(b"|")
        if periods and periods[0][:1] == b"\x00":
            del periods[0]                           # idle before the first
        if not periods:
            return
        if max(map(len, periods)) <= self.gap and not (last and periods):
            move = self.open = self.open or Move()
            for period, n in Counter(periods).items():
                move.pulses += n
                move.periods[len(period)] += n
                move.highs[_high(period)] += n
            return
        for i, period in enumerate(periods):
            move = self.open = self.open or Move()
            move.pulses += 1
            move.highs[_high(period)] += 1
            if len(period) > self.gap or (last and i == len(periods) - 1):
                self.moves.append(move)             # its last pulse
                self.open = None
            else:
                move.periods[len(period)] += 1

    def finish(self):
        self.feed(b"", last=True)
        if self.open:
            self.moves.append(self.open)
            self.open = None


def _high(period):
    low_at = period.find(0)
    return len(period) if low_at < 0 else low_at


def analyse(path, step_names):
    """Sample rate and one finished Channel per name."""
    with zipfile.ZipFile(path) as z:
        rate, bits, base = _metadata(z)
        for name in step_names:
            if name not in bits:
                sys.exit("no channel %s in %s (has: %s)"
                         % (name, path, ", ".join(sorted(bits))))
        tables = [bytes(1 if b >> bits[n] & 1 else 0 for b in range(256))
                  for n in step_names]
        channels = [Channel(rate) for _ in step_names]
        for chunk in _chunks(z, base):
            for table, channel in zip(tables, channels):
                channel.feed(chunk.translate(table))
        for channel in channels:
            channel.finish()
    return rate, channels


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("sr")
    ap.add_argument("--step", default="D2,D3,D4,D5,D6")
    ap.add_argument("--pulses", type=int, default=4_000_000,
                    help="expected per channel and move (hv36.py prints it)")
    ap.add_argument("--moves", type=int, default=4)
    ap.add_argument("--rate", type=float, default=1e6, help="STEP rate, Hz")
    args = ap.parse_args(argv)

    names = args.step.split(",")
    rate, channels = analyse(args.sr, names)
    sample_us = 1e6 / rate
    period = rate / args.rate
    high = 500e-9 * rate
    ok = True
    print("sample %.4f us; expected %d moves of %d pulses, period %.3f us"
          % (sample_us, args.moves, args.pulses, 1e6 / args.rate))
    print("move ch   pulses       period min/max us   high min/max us")
    for n in range(max(len(c.moves) for c in channels)):
        for name, channel in zip(names, channels):
            if n >= len(channel.moves):
                print("%4d %-3s missing" % (n + 1, name))
                ok = False
                continue
            m = channel.moves[n]
            lo, hi = (min(m.periods), max(m.periods)) if m.periods else (0, 0)
            good = (m.pulses == args.pulses
                    and abs(lo - period) <= 1 and abs(hi - period) <= 1
                    and abs(min(m.highs) - high) <= 1
                    and abs(max(m.highs) - high) <= 1)
            ok = ok and good
            print("%4d %-3s %-10d   %.4f / %.4f     %.4f / %.4f  %s"
                  % (n + 1, name, m.pulses, lo * sample_us, hi * sample_us,
                     min(m.highs) * sample_us, max(m.highs) * sample_us,
                     "" if good else "<-- FAIL"))
    ok = ok and all(len(c.moves) == args.moves for c in channels)
    if any(c.first_high is not None and c.first_high < c.gap
           for c in channels):
        print("the capture begins inside a move: start it before the script")
    print("levels under 200 ns dropped : "
          + ", ".join("%s %d" % (n, c.spikes)
                      for n, c in zip(names, channels)))
    print("every pulse present, period and width within 1 sample : %s"
          % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
