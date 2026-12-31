#!/usr/bin/env python3
"""ESTOP-03: E-STOP presses while the host streams motion over a loaded link.

Moves the axes at the device's maximum step rate, floods the link with
traffic the device has to receive and throw away, and waits for you to press
E-STOP. After each press it waits for the release, clears the stop, enables
and starts again. The timing is measured by a logic analyser and
Tools/analyze_estop.py; this script only makes the conditions.

    python Tools/estop03.py                  # 20 presses, 5 axes, 50 Mbit/s
    python Tools/estop03.py --no-load        # the unloaded comparison

The drivers and motors must be disconnected: five STEP lines run at the
ceiling with EN asserted. Ctrl-C stops the motion and disables the drives.
Standard library only; it uses c5p1.py from the same folder.
"""
import argparse
import os
import socket
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import c5p1                                            # noqa: E402

SLICE_US = 4000
ST_SAFE_IDLE, ST_FAULT, ST_ESTOP = 1, 4, 5
INPUT_ESTOP = 1 << 2            # STATUS.inputs bit of PE2
FAULT_STARVED = 1 << 1          # engine fault bit: the queue ran dry
FRAME_OVERHEAD = 28 + 18 + 20   # IP+UDP, Ethernet+FCS, preamble+gap (bytes)


def corrupt_frame():
    """The largest packet the device will still check the CRC of, with a
    wrong CRC: it is received, parsed, counted in rx_dropped and not
    answered, and it uses no sequence number."""
    payload = bytes(8 + 32 * 20)
    pkt = bytearray(c5p1.frame(c5p1.OP_MOTION, 0, payload))
    pkt[-1] ^= 0x01
    return bytes(pkt)


class Load:
    """Send one packet at a steady rate from a background thread;
    corrupt_frame() unless told otherwise."""

    def __init__(self, addr, mbit, packet=None, broadcast=False):
        self.addr = addr
        self.packet = packet or corrupt_frame()
        self.pps = mbit * 1e6 / ((len(self.packet) + FRAME_OVERHEAD) * 8)
        self.sent = 0
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        if broadcast:
            self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self._thread = threading.Thread(target=self._run, daemon=True)

    def _run(self):
        start = time.perf_counter()
        base = 0
        while not self._stop.is_set():
            due = int((time.perf_counter() - start) * self.pps) - base
            if due > 500:           # fell behind (cable, sleep): no catch-up
                base += due - 500
                due = 500
            for _ in range(due):
                try:
                    self._sock.sendto(self.packet, self.addr)
                    self.sent += 1
                except OSError:
                    pass
                base += 1
            time.sleep(0.001)

    def start(self):
        self._thread.start()

    def stop(self):
        self._stop.set()
        if self._thread.is_alive():
            self._thread.join(1)
        self._sock.close()


def max_rate_records(info, axes):
    """One block: `axes` axes at exactly the device's maximum step rate."""
    steps = info["max_step_rate_hz"] * SLICE_US // 1_000_000
    record = [steps * c5p1.STEPS_Q16 if i < axes else 0
              for i in range(c5p1.N_AXES)]
    return [record] * info["max_records"]


def ask(call, *args):
    """A request whose reply may be lost in the load: try a few times. A
    control command repeated after it was acted on is refused but still
    answers with the state, which is what the caller reads."""
    for _ in range(20):
        try:
            return call(*args)
        except c5p1.NoReply:
            pass
    raise c5p1.NoReply()


def wait_released(dev, out, poll_s):
    """Until PE2 is released and the latched stop has been cleared."""
    told = False
    while True:
        st = ask(dev.status)
        if st["state"] != ST_ESTOP:
            return
        if st["inputs"] & INPUT_ESTOP:
            if not told:
                out("  release the button")
                told = True
        else:
            st = ask(dev.control, "clear-estop")
            if st["state"] != ST_ESTOP:
                return
        time.sleep(poll_s)


def get_running(dev, out, poll_s):
    """From whatever state the device is in to RUNNING."""
    st = ask(dev.status)
    if st["state"] == ST_ESTOP:
        wait_released(dev, out, poll_s)
        st = ask(dev.status)
    if st["proto_faults"] or st["state"] == ST_FAULT:
        st = ask(dev.control, "clear-fault")
    if st["state"] == ST_SAFE_IDLE:
        st = ask(dev.control, "enable")
    if st["state"] == c5p1.ST_READY:
        st = ask(dev.control, "start")
    if st["state"] != c5p1.ST_RUNNING:
        raise c5p1.Refused("could not get to RUNNING: " + c5p1.show_status(st))
    return st


def stream_until_stopped(dev, records, out):
    """Keep the queue full until something stops the motion. Returns the
    status that showed it, and whether the queue ever ran dry."""
    st = ask(dev.status)
    dev.sync_blocks(st)
    blocks = 0
    starved_before = st["starved"]
    while True:
        try:
            st, _, ok = dev.send_block(records, SLICE_US, max_lost=10)
        except c5p1.NoReply:
            out("  no reply while streaming")
            st, ok = ask(dev.status), False
        if not ok or st["state"] != c5p1.ST_RUNNING:
            return st, st["starved"] > starved_before
        blocks += 1
        if blocks == 2:
            out("  axes moving - capture, then press E-STOP")


def run(dev, args, out, poll_s=0.05):
    info = dev.connect()
    records = max_rate_records(info, args.axes)
    out(f"{args.axes} axes at {info['max_step_rate_hz']} steps/s, "
        f"{args.presses} presses, "
        + ("no extra load" if args.no_load
           else f"load {args.load_mbit:g} Mbit/s"))

    load = None if args.no_load else Load(dev.addr, args.load_mbit)
    good = disturbed = 0
    dropped_before = None
    dev.timeout = args.reply_timeout
    try:
        get_running(dev, out, poll_s)
        dropped_before = ask(dev.status)["rx_dropped"]
        if load:
            load.start()
        while good < args.presses:
            get_running(dev, out, poll_s)
            out(f"press {good + 1} of {args.presses}")
            st, starved = stream_until_stopped(dev, records, out)
            if st["state"] != ST_ESTOP:
                disturbed += 1
                out("  stopped without an E-STOP (not counted): "
                    + c5p1.show_status(st))
                if disturbed > args.presses:
                    raise c5p1.Refused("too many disturbed runs; "
                                       "try a lower --load-mbit")
                continue
            good += 1
            notes = []
            if st["flags"] & 1:
                notes.append("DRIVES STILL ENABLED")
            if starved:
                notes.append("queue ran dry before the press")
            out("  EMERGENCY_STOP" + (": " + ", ".join(notes) if notes else ""))
            wait_released(dev, out, poll_s)
            time.sleep(args.pause)
    except KeyboardInterrupt:
        out("interrupted")
    finally:
        if load:
            load.stop()
        try:
            ask(dev.control, "stop")
            st = ask(dev.control, "disable")
            out(f"presses counted: {good}, runs disturbed: {disturbed}")
            if load and dropped_before is not None:
                got = st["rx_dropped"] - dropped_before
                out(f"load packets sent {load.sent}, received and discarded "
                    f"by the device {got}")
        except (c5p1.NoReply, c5p1.ProtocolError):
            out("no reply on the way out; the device stops by itself")
    return 0 if good == args.presses else 1


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default=c5p1.DEFAULT_ADDR[0])
    ap.add_argument("--port", type=int, default=c5p1.DEFAULT_ADDR[1])
    ap.add_argument("--presses", type=int, default=20)
    ap.add_argument("--axes", type=int, default=5, choices=range(1, 6))
    ap.add_argument("--load-mbit", type=float, default=50.0)
    ap.add_argument("--no-load", action="store_true")
    ap.add_argument("--pause", type=float, default=1.0,
                    help="seconds between a release and the next run")
    ap.add_argument("--reply-timeout", type=float, default=0.05,
                    help="resend a block after this long without a reply; "
                         "keep it well under the device's 0.2 s")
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
