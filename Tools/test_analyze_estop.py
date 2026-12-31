#!/usr/bin/env python3
"""analyze_estop.py: a .sr session and the same signals as VCD must agree."""
import contextlib
import io
import os
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_estop                                    # noqa: E402
from sr_capture import load_sr                          # noqa: E402

RATE = 8_000_000
PE2, EN, STEPS = 1 << 0, 1 << 1, 0b1111100


def signals(presses, spike_at=None, stuck_at=None, bounce=False,
            en_noise=False):
    """Samples: five STEP lines toggling at 1 MHz until each press cuts them
    0.75 us after PE2 falls, then a quiet disabled stretch."""
    out = bytearray()
    for n in range(presses):
        run = bytearray((PE2 | (STEPS if (i // 4) % 2 == 0 else 0))
                        for i in range(40_003 + 11 * n))
        cut = len(run)
        run += bytes([run[-1] & ~PE2 & 0xFF]) * 6          # PE2 down, 0.75 us
        run += bytes([EN]) * 60_000                        # disabled, quiet
        if n == spike_at:
            run[cut + 30_000] |= 1 << 2                    # one STEP rise
        if n == stuck_at:
            for i in range(cut + 6, cut + 500):
                run[i] |= 1 << 3
        if bounce:          # contacts open and close again after the press
            for i in range(cut + 400, cut + 2_000, 100):
                for k in range(i, i + 40):
                    run[k] |= PE2
        if en_noise:        # one-sample spikes on EN while moving
            for i in range(1_000, cut - 1_000, 500):
                run[i] |= EN
        run += bytes([PE2 | EN]) * 20_000                  # released
        out += run
    out += bytes([PE2]) * 5_000                            # enabled again
    return bytes(out)


def write_sr(path, data, chunk):
    meta = ("[global]\nsigrok version=0.5.2\n\n[device 1]\n"
            "capturefile=logic-1\ntotal probes=8\nsamplerate=8 MHz\n"
            + "".join(f"probe{i + 1}=D{i}\n" for i in range(8))
            + "unitsize=1\n")
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("version", "2")
        z.writestr("metadata", meta)
        for n, i in enumerate(range(0, len(data), chunk), 1):
            z.writestr(f"logic-1-{n}", data[i:i + chunk])


def write_vcd(path, data):
    lines = ["$timescale 1 ns $end"]
    lines += [f"$var wire 1 {chr(33 + i)} D{i} $end" for i in range(8)]
    lines.append("$enddefinitions $end")
    prev = None
    for i, v in enumerate(data):
        if v != prev:
            changed = 0xFF if prev is None else v ^ prev
            lines.append(f"#{i * 125} " + " ".join(
                f"{(v >> b) & 1}{chr(33 + b)}"
                for b in range(8) if changed >> b & 1))
            prev = v
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def report(path):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        rc = analyze_estop.main([path])
    return rc, out.getvalue()


class SessionFileTests(unittest.TestCase):

    def check(self, data, chunk, verdict):
        with tempfile.TemporaryDirectory() as d:
            write_sr(os.path.join(d, "c.sr"), data, chunk)
            write_vcd(os.path.join(d, "c.vcd"), data)
            sr = report(os.path.join(d, "c.sr"))
            vcd = report(os.path.join(d, "c.vcd"))
        self.assertEqual(sr, vcd)
        self.assertIn(verdict, sr[1])
        return sr[1]

    def test_clean_presses(self):
        out = self.check(signals(4), 1 << 22, ": PASS")
        self.assertIn("presses in motion, all groups : 4", out)
        self.assertIn("0.750 us", out)

    def test_button_bounce_does_not_pair_with_the_next_press(self):
        out = self.check(signals(3, bounce=True), 30_000, ": PASS")
        self.assertIn("presses in motion, all groups : 3", out)
        self.assertIn("0.750 us", out)

    def test_noise_on_en_is_not_looked_at(self):
        data = signals(2, en_noise=True)
        out = self.check(data, 30_000, ": PASS")
        self.assertIn("presses in motion, all groups : 2", out)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "c.sr")
            write_sr(path, data, 30_000)
            _, rise, _ = load_sr(path, "D1", ["D2", "D3", "D4", "D5", "D6"])
        # The two cuts and the noise inside their windows, not every spike.
        self.assertLess(len(rise[1]), 80)            # 150 in the whole file

    def test_pieces_smaller_than_the_window(self):
        for chunk in (997, 8_000, 40_003, 40_009, 100_000):
            out = self.check(signals(3), chunk, ": PASS")
            self.assertIn("presses in motion, all groups : 3", out)

    def test_a_step_pulse_long_after_the_cut_is_found(self):
        self.check(signals(3, spike_at=1), 30_000, ": FAIL")

    def test_a_line_left_high_is_found(self):
        out = self.check(signals(2, stuck_at=1), 30_000, ": FAIL")
        self.assertIn("left high", out)


if __name__ == "__main__":
    unittest.main()
