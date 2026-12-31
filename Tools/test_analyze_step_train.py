#!/usr/bin/env python3
"""analyze_step_train.py on synthetic sessions."""
import contextlib
import io
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_step_train                               # noqa: E402
from test_analyze_estop import write_sr                 # noqa: E402

# 8 MS/s: a 1 MHz pulse is 4 samples high, 4 low, on D2..D6.
PULSE = bytes([0x7C]) * 4 + bytes(4)
IDLE = bytes(100_000)                                   # 12.5 ms
PULSES = 30_000


def session(moves=4, edit=None):
    data = bytearray(IDLE)
    for n in range(moves):
        run = bytearray(PULSE * PULSES)
        if edit:
            edit(n, run)
        data += run + IDLE
    return bytes(data)


class StepTrainTests(unittest.TestCase):

    def run_on(self, data, chunk):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "c.sr")
            write_sr(path, data, chunk)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = analyze_step_train.main([path, "--pulses", str(PULSES)])
        return rc, out.getvalue()

    def test_every_pulse_counted_whatever_the_piece_size(self):
        for chunk in (1000, 99_991, 240_000, 1 << 22):
            rc, out = self.run_on(session(), chunk)
            self.assertEqual(rc, 0, out)
            self.assertEqual(out.count("%d     " % PULSES), 20, out)

    def test_pieces_around_a_few_periods(self):
        for chunk in (291, 776, 873):
            rc, out = self.run_on(session(), chunk)
            self.assertEqual(rc, 0, out)

    def test_one_missing_pulse(self):
        def drop(n, run):
            if n == 2:
                for i in range(80_000, 80_004):
                    run[i] &= ~(1 << 3) & 0xFF
        rc, out = self.run_on(session(edit=drop), 50_000)
        self.assertEqual(rc, 1)
        self.assertIn("29999", out)
        self.assertEqual(out.count("<-- FAIL"), 1, out)

    def test_one_late_edge(self):
        def stretch(n, run):
            if n == 1:
                run[40_000:40_000] = bytes(3)           # one period 3 long
        rc, out = self.run_on(session(edit=stretch), 50_000)
        self.assertEqual(rc, 1)
        self.assertEqual(out.count("<-- FAIL"), 5, out)

    def test_a_spike_is_dropped_and_reported(self):
        def spike(n, run):
            if n == 0:
                run[8 * 500 + 6] |= 1 << 2
        rc, out = self.run_on(session(edit=spike), 50_000)
        self.assertEqual(rc, 0, out)
        self.assertIn("dropped : D2 1, D3 0", out)

    def test_a_capture_that_starts_late_says_so(self):
        rc, out = self.run_on(session()[len(IDLE) + 40_000:], 50_000)
        self.assertEqual(rc, 1)
        self.assertIn("begins inside a move", out)
        _, out = self.run_on(session(), 50_000)
        self.assertNotIn("begins inside", out)

    def test_a_missing_move(self):
        rc, out = self.run_on(session(moves=3), 50_000)
        self.assertEqual(rc, 1)
        self.assertIn("FAIL", out)


if __name__ == "__main__":
    unittest.main()
