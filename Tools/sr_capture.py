"""Read a PulseView/sigrok session file (.sr) for Tools/analyze_estop.py.

A long capture with five STEP lines at 1 MHz is billions of edges, far more
than fits in memory, and as VCD it is many gigabytes of text. The .sr file is
a zip of raw samples, one byte each, so it can be read a piece at a time and
searched with bytes.translate()/find() at C speed. Edges are extracted only
near what an E-STOP analysis looks at: every change of EN, and every moment a
STEP line is high while the drives are disabled. Standard library only.
"""
import configparser
import re
import zipfile

_HZ = {"Hz": 1.0, "kHz": 1e3, "MHz": 1e6, "GHz": 1e9}


def _metadata(z):
    ini = configparser.ConfigParser()
    ini.read_string(z.read("metadata").decode())
    dev = ini["device 1"]
    number, unit = re.match(r"\s*([\d.]+)\s*(\w*)", dev["samplerate"]).groups()
    rate = float(number) * _HZ[unit or "Hz"]
    if int(dev.get("unitsize", "1")) != 1:
        raise ValueError("more than 8 channels: not supported")
    bits = {value: int(key[5:]) - 1 for key, value in dev.items()
            if re.fullmatch(r"probe\d+", key)}
    return rate, bits, dev.get("capturefile", "logic-1")


def _chunks(z, base):
    parts = []
    for name in z.namelist():
        m = re.fullmatch(re.escape(base) + r"(?:-(\d+))?", name)
        if m:
            parts.append((int(m.group(1) or 0), name))
    for _, name in sorted(parts):
        yield z.read(name)


def _hits(data, pattern, lo, hi):
    i = data.find(pattern, lo)
    while 0 <= i < hi:
        yield i
        i = data.find(pattern, i + 1)


def _despike(bits, held, levels=(0, 1)):
    """Remove 0/1 runs shorter than held samples, at C speed. levels says
    which runs, and in which order."""
    for k in range(1, held):
        for level in levels:
            other = bytes([1 - level])
            spike = other + bytes([level]) * k + other
            for _ in range(2):          # neighbours share their end samples
                bits = bits.replace(spike, other * (k + 2))
    return bits


def _both(a, b):
    """Byte-wise AND of two equally long 0/1 strings."""
    n = int.from_bytes(a, "little") & int.from_bytes(b, "little")
    return n.to_bytes(len(a), "little")


def load_sr(path, en, steps, en_disabled_high=True, window_s=1e-3,
            min_en_s=200e-9):
    """Like load_vcd(): names, rise, fall - times in seconds - but only the
    edges within window_s of something worth looking at.

    en is the EN channel name, steps the STEP channel names. An EN level held
    for less than min_en_s is noise: it is not a reason to look."""
    with zipfile.ZipFile(path) as z:
        rate, bits, base = _metadata(z)
        names = sorted(bits, key=bits.get)
        rise = [[] for _ in names]
        fall = [[] for _ in names]
        missing = [n for n in [en] + steps if n not in bits]
        if missing:
            return names, rise, fall        # the caller names what is missing

        en_mask = 1 << bits[en]
        step_mask = 0
        for name in steps:
            step_mask |= 1 << bits[name]
        disabled = bytes(1 if bool(b & en_mask) == en_disabled_high else 0
                         for b in range(256))
        stepping = bytes(1 if b & step_mask else 0 for b in range(256))
        masks = [(i, 1 << bits[n]) for i, n in enumerate(names)]

        pad = max(2, int(window_s * rate))
        held = max(1, -int(-min_en_s * rate // 1))      # samples, rounded up
        data = b""
        start = 0               # sample number of data[0]
        done = 1                # samples before this are already extracted

        def extract(lo, hi):
            prev = data[lo - 1]
            for i in range(lo, hi):
                value = data[i]
                if value != prev:
                    changed = value ^ prev
                    t = (start + i) / rate
                    for c, mask in masks:
                        if changed & mask:
                            (rise if value & mask else fall)[c].append(t)
                    prev = value

        def process(last):
            nonlocal done
            # Hits within pad of the end wait for the next piece, so that
            # their window is complete - except in the last piece.
            limit = len(data) if last else len(data) - pad
            if limit <= 0:
                return
            lo = max(0, done - start - pad)
            off = _despike(data.translate(disabled), held)
            hits = []
            for pattern in (b"\x00\x01", b"\x01\x00"):
                hits.extend(_hits(off, pattern, lo, limit))
            flags = _both(off, data.translate(stepping))
            i = flags.find(1, lo)
            while 0 <= i < limit:
                hits.append(i)
                i = flags.find(1, i + pad // 2)     # one per half window
            for h in sorted(hits):
                a = max(h - pad, done - start, 1)
                b = min(h + pad, len(data))
                if b > a:
                    extract(a, b)
                    done = start + b

        for piece in _chunks(z, base):
            data += piece
            process(False)
            if len(data) > 3 * pad:
                drop = len(data) - 3 * pad
                data = data[drop:]
                start += drop
        process(True)
    return names, rise, fall
