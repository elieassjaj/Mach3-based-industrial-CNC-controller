#!/usr/bin/env python3
"""HV-36 (and HV-15 with the cable in): is STEP timing touched by traffic?

Runs the same move - every axis at the device's maximum rate for a fixed
number of pulses - once with a quiet link and once under each kind of flood,
and checks the device's own counters. A logic analyser captures all the moves
in one go; Tools/analyze_step_train.py counts and measures the pulses.

    python Tools/hv36.py                 # 4 moves of 4 s on 5 axes

The drivers and motors must be disconnected: the moves start at full rate,
with no ramp. Ctrl-C stops the motion and disables the drives. Standard
library only; it uses c5p1.py and estop03.py from the same folder.
"""
import argparse
import os
import socket
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import c5p1                                            # noqa: E402
import estop03                                         # noqa: E402
from estop03 import ask                                # noqa: E402

OTHER_PORT = 9                  # nothing listens here on the controller


def conditions(args):
    """(name, Load or None) for each move, built as they are needed."""
    host = args.host
    broadcast = args.broadcast or host.rsplit(".", 1)[0] + ".255"
    big = bytes(1472)           # the largest datagram that is not fragmented
    yield "quiet link", None
    yield "flood of its own port", estop03.Load((host, args.port),
                                                args.load_mbit)
    yield "flood of another port", estop03.Load((host, OTHER_PORT),
                                                args.load_mbit, packet=big)
    yield "broadcast flood", estop03.Load((broadcast, OTHER_PORT),
                                          args.load_mbit, packet=big,
                                          broadcast=True)


def move(dev, records, n_slices):
    """Stream n_slices records and the end-of-program block; wait until the
    queue has been played out. Returns the final status."""
    chunk = len(records)
    dev.sync_blocks(ask(dev.status))
    left = n_slices
    while left > 0:
        st, block, ok = dev.send_block(records[:min(chunk, left)],
                                       estop03.SLICE_US, max_lost=20)
        if not ok:
            raise c5p1.Refused(f"block {block} refused: "
                               + c5p1.show_status(st))
        left -= chunk
    st, block, ok = dev.send_block([[0] * c5p1.N_AXES], estop03.SLICE_US,
                                   flags=c5p1.MOTION_FLAG_END_OF_PROGRAM,
                                   max_lost=20)
    if not ok:
        raise c5p1.Refused("end-of-program block refused: "
                           + c5p1.show_status(st))
    deadline = time.monotonic() + 5
    while st["queue_free"] != st["queue_depth"]:
        if time.monotonic() > deadline:
            raise c5p1.Refused("the queue did not drain: "
                               + c5p1.show_status(st))
        time.sleep(0.02)
        st = ask(dev.status)
    time.sleep(0.1)
    return ask(dev.status)


def run(dev, args, out):
    info = dev.connect()
    records = estop03.max_rate_records(info, args.axes)
    n_slices = max(1, round(args.seconds * 1e6 / estop03.SLICE_US))
    pulses = n_slices * (info["max_step_rate_hz"] * estop03.SLICE_US
                         // 1_000_000)
    out(f"{args.axes} axes, {pulses} pulses each per move at "
        f"{info['max_step_rate_hz']} steps/s")
    dev.timeout = args.reply_timeout
    bad = 0
    moves = 0
    load = None
    try:
        for name, load in conditions(args):
            before = estop03.get_running(dev, out, 0.05)
            if load:
                load.start()
                time.sleep(0.2)
            out(f"move {moves + 1}: {name}")
            started = time.monotonic()
            st = move(dev, records, n_slices)
            took = time.monotonic() - started
            notes = []
            if load:
                load.stop()
                mbit = (load.sent * (len(load.packet)
                                     + estop03.FRAME_OVERHEAD) * 8
                        / (took + 0.2) / 1e6)
                notes.append(f"load sent {load.sent} packets, "
                             f"{mbit:.0f} Mbit/s")
                load = None
            moves += 1
            moved = [a - b for a, b in zip(st["pos"], before["pos"])]
            expected = [pulses if i < args.axes else 0
                        for i in range(c5p1.N_AXES)]
            problems = []
            if moved != expected:
                problems.append(f"pos moved {moved}")
            for key in ("underruns", "starved"):
                if st[key] != before[key]:
                    problems.append(f"{key} +{st[key] - before[key]}")
            # QUEUE_FULL is latched too, and is only backpressure.
            if st["state"] != c5p1.ST_RUNNING or st["faults"] \
                    or st["proto_faults"] & c5p1.PF_STREAM_HALT:
                problems.append(c5p1.show_status(st))
            dropped = st["rx_dropped"] - before["rx_dropped"]
            if dropped:
                notes.append(f"device discarded {dropped}")
            bad += bool(problems)
            out("  " + ("OK" if not problems else "FAIL: "
                        + "; ".join(problems))
                + ("  (" + ", ".join(notes) + ")" if notes else ""))
            time.sleep(args.pause)
    except KeyboardInterrupt:
        out("interrupted")
    finally:
        if load:
            load.stop()
        try:
            ask(dev.control, "stop")
            ask(dev.control, "disable")
        except (c5p1.NoReply, c5p1.ProtocolError):
            out("no reply on the way out; the device stops by itself")
    out(f"moves completed: {moves}, moves with a problem: {bad}")
    return 0 if moves == 4 and not bad else 1


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default=c5p1.DEFAULT_ADDR[0])
    ap.add_argument("--port", type=int, default=c5p1.DEFAULT_ADDR[1])
    ap.add_argument("--axes", type=int, default=5, choices=range(1, 6))
    ap.add_argument("--seconds", type=float, default=4.0, help="per move")
    ap.add_argument("--load-mbit", type=float, default=90.0)
    ap.add_argument("--broadcast", help="default: the host's /24 broadcast")
    ap.add_argument("--pause", type=float, default=1.0,
                    help="seconds of idle between moves")
    ap.add_argument("--reply-timeout", type=float, default=0.01)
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
