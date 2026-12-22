"""Grab a screenshot from the Rigol scope and save it as PNG.

    python3 rigol-shot.py [IP]          # capture from the scope (default 192.168.21.142)
    python3 rigol-shot.py --scale -1   # zoom in one step, then capture
    python3 rigol-shot.py --offset 2   # increase displayed delay two steps, then capture
    python3 rigol-shot.py --center      # center the CH3-triggering pulse using pref.conf
    python3 rigol-shot.py --prf 1475   # center for a trxd PRF override
    python3 rigol-shot.py FILE.bmp ...  # convert BMP files saved earlier to PNG

The scope sends an 8-bit palette BMP. It is converted to PNG with only the
standard library (struct + zlib), so no Pillow or ImageMagick is needed.
"""

import argparse
import datetime
import math
import os
import socket
import struct
import sys
import time
import zlib

BMP_LEN = 77878
OUT_DIR = "data"


def bmp_to_png(bmp):
    """Convert an uncompressed 8/24/32-bit BMP (bytes) to PNG (bytes)."""
    if bmp[:2] != b"BM":
        raise ValueError("not a BMP file")
    (off,) = struct.unpack_from("<I", bmp, 10)
    hdr, w, h, _, bpp, comp = struct.unpack_from("<IiiHHI", bmp, 14)
    if comp not in (0, 3) or bpp not in (8, 24, 32):
        raise ValueError(f"unsupported BMP: {bpp} bpp, compression {comp}")
    bottom_up = h > 0
    h = abs(h)
    stride = (w * bpp // 8 + 3) & ~3  # BMP rows are padded to 4 bytes

    if bpp == 8:
        (ncol,) = struct.unpack_from("<I", bmp, 46)
        ncol = ncol or 256
        pal = bmp[14 + hdr : 14 + hdr + 4 * ncol]  # entries are B, G, R, 0
        plte = b"".join(bytes((pal[i + 2], pal[i + 1], pal[i])) for i in range(0, len(pal), 4))
        color_type = 3  # indexed
    else:
        color_type = 2  # RGB

    raw = bytearray()
    for y in range(h):
        r = (h - 1 - y) if bottom_up else y
        row = bmp[off + r * stride : off + r * stride + w * bpp // 8]
        raw.append(0)  # PNG filter type 0 (none) for each row
        if bpp == 8:
            raw += row
        else:
            n = bpp // 8
            for x in range(0, len(row), n):
                raw += bytes((row[x + 2], row[x + 1], row[x]))  # BGR -> RGB

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, color_type, 0, 0, 0))
    if bpp == 8:
        png += chunk(b"PLTE", plte)
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")
    return png


# DS1204B DS_2.jar sends one key byte per virtual front-panel click.
def adjust(ip, scale, offset):
    # A persistent connection can drop subsequent clicks. Reconnect for each.
    for steps, negative, positive in ((scale, 0x08, 0x09), (offset, 0x28, 0x29)):
        for _ in range(abs(steps)):
            with socket.create_connection((ip, 5555), timeout=10) as s:
                s.sendall(bytes([positive if steps > 0 else negative]))
            time.sleep(0.6)


def capture(ip):
    buf = bytearray()
    with socket.create_connection((ip, 5555), timeout=10) as s:
        s.sendall(b"\x00")  # "refresh" = send me the screen
        while len(buf) < BMP_LEN:
            chunk = s.recv(BMP_LEN - len(buf))
            if not chunk:
                break
            buf += chunk
    if len(buf) != BMP_LEN or buf[:2] != b"BM":
        sys.exit(f"Unexpected reply ({len(buf)} bytes): {bytes(buf[:16])!r}")
    return bytes(buf)


# Five columns per glyph, least significant bit at the top. The DS1204B
# draws both readouts in the same 5x7 font, six pixels apart.
GLYPHS = {
    bytes.fromhex(bits): char
    for char, bits in zip(
        "0123456789.-nums",
        (
            "3e5149453e",
            "0000427f40",
            "4261514946",
            "2141454b31",
            "1814127f10",
            "2745454539",
            "3c4a494930",
            "0101790503",
            "3649494936",
            "064949291e",
            "0000606000",
            "0808080808",
            "7c08040478",
            "3c4040207c",
            "7c04780478",
            "4854545424",
        ),
    )
}
SCALES = [m * 10.0**e for e in range(-9, 0) for m in (1, 2, 5)]


def read_horizontal_setting(bmp, *, offset=False):
    """Read seconds/div or the temporary horizontal delay popup."""
    start, header, width, height, _, depth, compression = struct.unpack_from("<IIiiHHI", bmp, 10)
    if (width, abs(height), depth, compression) != (320, 240, 8, 0):
        raise ValueError("expected a 320x240 indexed DS1204B screenshot")
    red = bmp[14 + header + 2 : start : 4]
    x, y = (32, 192) if offset else (38, 5)

    def column(i):
        return sum(
            (red[bmp[start + (239 - j if height > 0 else j) * width + i]] > 140) << bit
            for bit, j in enumerate(range(y, y + 7))
        )

    label = ""
    for left in range(x, x + 12 * 6, 6):
        glyph = bytes(column(i) for i in range(left, left + 5))
        if glyph not in GLYPHS:
            raise ValueError(f"unrecognized scope readout after {label!r} ({glyph.hex()})")
        label += GLYPHS[glyph]
        if label.endswith("s"):
            for suffix, factor in (("ns", 1e-9), ("us", 1e-6), ("ms", 1e-3), ("s", 1)):
                if label.endswith(suffix):
                    return float(label[: -len(suffix)]) * factor
    raise ValueError("incomplete scope readout")


def pulse_settings(opts):
    # Defaults match config.hpp. Only read the timing fields needed here.
    values = dict(master_clock_rate=125e6, tx_decimation=64, prf=1600, pulse_width=80e-6)
    with open(opts.pref) as prefs:
        for line in prefs:
            key, _, value = line.partition("#")[0].partition("=")
            if key.strip() in values:
                values[key.strip()] = float(value)
    prf = values["prf"] if opts.prf is None else opts.prf
    width = values["pulse_width"] if opts.pulse_width is None else opts.pulse_width
    clock, decimation = values["master_clock_rate"], values["tx_decimation"]
    if not all(math.isfinite(v) and v > 0 for v in (prf, width, clock, decimation)):
        raise ValueError("PRF, pulse width, clock and decimation must be positive and finite")
    rate = clock / decimation
    width = math.floor(width * rate + 0.5) / rate
    if not 0 < width < 1 / prf:
        raise ValueError("rounded pulse must be at least one TX sample and shorter than the PRT")
    # Show the pulse that triggered CH3. Its center is independent of PRF.
    scale = opts.timebase
    if scale is None:
        scale = next((s for s in SCALES if width <= 10 * s + 1e-15), None)
    if scale is None or not any(math.isclose(scale, s) for s in SCALES):
        raise ValueError("choose a 1, 2 or 5 timebase per decade (seconds/div)")
    print(f"{prf:g} Hz, {width*1e6:g} us pulse, targeting {scale*1e6:g} us/div and +{width / 2 * 1e6:g} us")
    return scale, width / 2


def center(ip, scale, target):
    """Use coarse steps for large moves, then verify to half a final click."""

    def index(value):
        for i, s in enumerate(SCALES):
            if math.isclose(value, s):
                return i
        raise ValueError(f"unsupported timebase {value:g} s/div")

    index(read_horizontal_setting(capture(ip)))  # Validate the screen before sending any keys.
    final = index(scale)
    # An offset key makes the numeric delay visible. Include the probe
    # step in the measured position, even if the scope rounded on zoom.
    zoom, clicks = 0, 1
    for _ in range(12):
        adjust(ip, zoom, clicks)
        screen = capture(ip)
        current = index(read_horizontal_setting(screen))
        delay = read_horizontal_setting(screen, offset=True)
        print(f"Scope: {SCALES[current]*1e6:g} us/div, {delay*1e6:+.9g} us")
        error = target - delay
        if current == final and abs(error) <= scale / 50 + 1e-15:
            return screen
        # 25 clicks/div. Use at most about half a division per pass,
        # descending to finer scales as the residual shrinks.
        dest = next((i for i in range(final, len(SCALES)) if abs(error) <= SCALES[i] * 0.52), None)
        if dest is None:
            raise ValueError("delay outside automatic positioning range")
        zoom = dest - current
        clicks = 1 if zoom else round(error * 25 / SCALES[current])
        if not clicks:
            raise ValueError("scope did not reach the requested offset")
    raise ValueError("scope did not converge, check the horizontal controls")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--scale", type=int, default=0, help="signed timebase steps (+ increases seconds per division)"
    )
    parser.add_argument(
        "--offset", type=int, default=0, help="signed horizontal delay steps (+ increases displayed delay)"
    )
    parser.add_argument(
        "--center", action="store_true", help="center on the triggering pulse (CH3 at RF rise)"
    )
    parser.add_argument("--pref", default="pref.conf", help="timing preferences for automatic centering")
    parser.add_argument("--prf", type=float, help="PRF in Hz for pulse duration check, implies --center")
    parser.add_argument("--pulse-width", type=float, help="pulse width in seconds, implies --center")
    parser.add_argument("--timebase", type=float, help="seconds per division, implies --center")
    parser.add_argument("targets", nargs="*")
    opts = parser.parse_args()
    args = opts.targets
    auto = opts.center or any(v is not None for v in (opts.prf, opts.pulse_width, opts.timebase))
    if auto and (opts.scale or opts.offset):
        parser.error("choose automatic centering or relative steps")
    if max(abs(opts.scale), abs(opts.offset)) > 100:
        parser.error("maximum 100 clicks per control")
    if args and all(a.lower().endswith(".bmp") for a in args):
        if auto or opts.scale or opts.offset:
            parser.error("cannot adjust the scope when converting BMPs")
        for a in args:
            out = a[:-4] + ".png"
            open(out, "wb").write(bmp_to_png(open(a, "rb").read()))
            print("saved", out)
    else:
        if len(args) > 1:
            parser.error("expected one IP address or BMP files")
        ip = args[0] if args else "192.168.21.142"
        try:
            if auto:
                screen = center(ip, *pulse_settings(opts))
            else:
                if opts.scale or opts.offset:
                    adjust(ip, opts.scale, opts.offset)
                screen = capture(ip)
        except (OSError, ValueError) as exc:
            sys.exit(f"Rigol: {exc}")
        os.makedirs(OUT_DIR, exist_ok=True)
        name = datetime.datetime.now().strftime(f"{OUT_DIR}/scope_%Y%m%d_%H%M%S.png")
        png = bmp_to_png(screen)
        with open(name, "wb") as out:
            out.write(png)
        print("saved", name)
