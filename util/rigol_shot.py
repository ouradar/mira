"""Grab a screenshot from the Rigol scope and save it as PNG.

    python3 rigol_shot.py [IP]          # capture from the scope (default 192.168.21.142)
    python3 rigol_shot.py FILE.bmp ...  # convert BMP files saved earlier to PNG

The scope sends an 8-bit palette BMP. It is converted to PNG with only the
standard library (struct + zlib), so no Pillow or ImageMagick is needed.
"""

import os, sys, socket, datetime, struct, zlib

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


def capture(ip):
    s = socket.create_connection((ip, 5555), timeout=10)
    s.sendall(b"\x00")  # "refresh" = send me the screen
    buf = bytearray()
    while len(buf) < BMP_LEN:
        chunk = s.recv(BMP_LEN - len(buf))
        if not chunk:
            break
        buf += chunk
    s.close()
    if buf[:2] != b"BM":
        sys.exit(f"Unexpected reply ({len(buf)} bytes): {bytes(buf[:16])!r}")
    return bytes(buf)


if __name__ == "__main__":
    args = sys.argv[1:]
    if args and all(a.lower().endswith(".bmp") for a in args):
        for a in args:
            out = a[:-4] + ".png"
            open(out, "wb").write(bmp_to_png(open(a, "rb").read()))
            print("saved", out)
    else:
        ip = args[0] if args else "192.168.21.142"
        os.makedirs(OUT_DIR, exist_ok=True)
        name = datetime.datetime.now().strftime(f"{OUT_DIR}/scope_%Y%m%d_%H%M%S.png")
        open(name, "wb").write(bmp_to_png(capture(ip)))
        print("saved", name)
