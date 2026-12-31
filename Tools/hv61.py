#!/usr/bin/env python3
"""HV-61: does every step survive direction changes and long runs?

Part 1 streams all five axes back and forth, reversing on every 4 ms slice
(about 5,000 reversals in 20 s), then moves a known distance and compares the
controller's position with what was commanded.

Part 2 (--wait-minutes 19) moves, waits with the engine still RUNNING, moves
again in the same direction and checks that the axes moved. Older firmware
stopped moving an axis after 18 minutes.

    python Tools/hv61.py
    python Tools/hv61.py --wait-minutes 19

The drivers and motors must be disconnected. Standard library only; it uses
c5p1.py, estop03.py and hv36.py from the same folder.
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import c5p1                                            # noqa: E402
import estop03                                         # noqa: E402
import hv36                                            # noqa: E402
from estop03 import ask                                # noqa: E402

# Steps per 4 ms slice for X..B: 5 to 25 kHz. An instant reversal is not
# something a planner asks for; at these rates the firmware can still repay
# what the DIR change holds back (at most 8 steps).
STEPS = (20, 40, 60, 80, 100)


def records(sign_of_slice):
    """One block of 32 records; sign_of_slice(i) is the direction of record i."""
    return [[sign_of_slice(i) * s * c5p1.STEPS_Q16 for s in STEPS]
            for i in range(32)]


def check(dev, before, expected, what, out):
    """Compare the position change with @p expected, one step allowed."""
    st = ask(dev.status)
    moved = [a - b for a, b in zip(st["pos"], before["pos"])]
    error = [m - e for m, e in zip(moved, expected)]
    ok = (all(abs(e) <= 1 for e in error) and not st["faults"]
          and st["underruns"] == before["underruns"]
          and st["starved"] == before["starved"])
    out(f"{what}: {'OK' if ok else 'FAIL'}  error per axis {error} steps"
        + ("" if ok else "  " + c5p1.show_status(st)))
    return ok


def run(dev, args, out):
    dev.connect()
    dev.timeout = args.reply_timeout
    ok = True
    try:
        before = estop03.get_running(dev, out, 0.05)
        slices = args.blocks * 32
        out(f"{slices - 1} reversals on each of 5 axes "
            f"({slices * estop03.SLICE_US / 1e6:.0f} s)...")
        # Back and forth; an even number of slices ends where it began.
        hv36.move(dev, records(lambda i: -1 if i & 1 else 1), slices)
        ok = check(dev, before, [0] * 5, "back and forth", out)

        before = estop03.get_running(dev, out, 0.05)
        hv36.move(dev, records(lambda i: 1), 64)
        ahead = [64 * s for s in STEPS]
        ok = check(dev, before, ahead, "then a move ahead", out) and ok

        if args.wait_minutes:
            out(f"waiting {args.wait_minutes:g} minutes, engine RUNNING...")
            time.sleep(args.wait_minutes * 60)
            before = ask(dev.status)
            if before["state"] != c5p1.ST_RUNNING:
                raise c5p1.Refused("the engine stopped while waiting: "
                                   + c5p1.show_status(before))
            hv36.move(dev, records(lambda i: 1), 64)
            ok = check(dev, before, ahead, "same direction after the wait",
                       out) and ok
    except KeyboardInterrupt:
        out("interrupted")
        ok = False
    finally:
        try:
            ask(dev.control, "stop")
            ask(dev.control, "disable")
        except (c5p1.NoReply, c5p1.ProtocolError):
            out("no reply on the way out; the device stops by itself")
    out("HV-61: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default=c5p1.DEFAULT_ADDR[0])
    ap.add_argument("--port", type=int, default=c5p1.DEFAULT_ADDR[1])
    ap.add_argument("--blocks", type=int, default=156,
                    help="blocks of 32 reversing slices")
    ap.add_argument("--wait-minutes", type=float, default=0.0)
    ap.add_argument("--reply-timeout", type=float, default=0.05)
    return ap


def main(argv=None, out=print):
    args = build_parser().parse_args(argv)
    dev = c5p1.Device((args.host, args.port))
    try:
        return run(dev, args, out)
    except c5p1.Refused as e:
        out(f"refused: {e}")
        return 1
    except c5p1.NoReply:
        out("no reply from the device - check the link and that it is running")
        return 2
    finally:
        dev.close()


if __name__ == "__main__":
    sys.exit(main())
