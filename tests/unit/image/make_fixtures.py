#!/usr/bin/env python3
"""Writes the de_image test fixtures (DENG-936) into tests/unit/image/data/.

Deterministic: running it again gives the same bytes. The PNGs are built here with zlib; the
JPEG fixtures start from tests/fuzz/import/corpus/image/photo.jpg (a small baseline JPEG).

    python3 tests/unit/image/make_fixtures.py
"""
import os
import struct
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
ROOT = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
PHOTO = os.path.join(ROOT, "tests", "fuzz", "import", "corpus", "image", "photo.jpg")


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def exif_app1(orientation, big):
    """An APP1 Exif segment whose IFD0 holds one Orientation entry (DENG-948)."""
    e = ">" if big else "<"
    tiff = (b"MM" if big else b"II") + struct.pack(e + "HI", 42, 8)
    tiff += struct.pack(e + "H", 1) + struct.pack(e + "HHI", 0x0112, 3, 1)
    tiff += struct.pack(e + "HH", orientation, 0) + struct.pack(e + "I", 0)
    body = b"Exif\0\0" + tiff
    return b"\xff\xe1" + struct.pack(">H", 2 + len(body)) + body


def png(width, height, color_type, bit_depth, rows):
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, 0)
    raw = b"".join(b"\x00" + r for r in rows)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))


# 4x3 RGBA, texel (x, y) = (x * 60, y * 100, 200, 255 - x * 50 - y * 20); the C test recomputes it.
def tiny_rgba():
    rows = []
    for y in range(3):
        rows.append(bytes(v for x in range(4) for v in (x * 60, y * 100, 200, 255 - x * 50 - y * 20)))
    return png(4, 3, 6, 8, rows)


# 2x2 RGB, opaque.
def tiny_rgb():
    rows = [bytes([255, 0, 0, 0, 255, 0]), bytes([0, 0, 255, 255, 255, 255])]
    return png(2, 2, 2, 8, rows)


# 2x2 16-bit grey: 0x1234, 0xABCD, 0x0000, 0xFFFF.
def gray16():
    rows = [struct.pack(">HH", 0x1234, 0xABCD), struct.pack(">HH", 0x0000, 0xFFFF)]
    return png(2, 2, 0, 16, rows)


def write(name, data):
    with open(os.path.join(DATA, name), "wb") as f:
        f.write(data)


def jpeg_sof_offset(j):
    at = 2
    while at + 4 <= len(j):
        assert j[at] == 0xFF
        marker = j[at + 1]
        length = struct.unpack(">H", j[at + 2:at + 4])[0]
        if marker in (0xC0, 0xC1, 0xC2):
            return at
        at += 2 + length
    raise SystemExit("photo.jpg has no SOF")


def main():
    os.makedirs(DATA, exist_ok=True)
    rgba = tiny_rgba()
    write("tiny_rgba.png", rgba)
    write("tiny_rgb.png", tiny_rgb())
    write("gray16.png", gray16())

    # Cut inside the IDAT data.
    write("truncated.png", rgba[: len(rgba) - 20])

    # IDAT bytes damaged, CRC fixed up, so only zlib can notice.
    idat_at = rgba.index(b"IDAT")
    length = struct.unpack(">I", rgba[idat_at - 4:idat_at])[0]
    body = bytearray(rgba[idat_at + 4:idat_at + 4 + length])
    for i in range(2, len(body) - 4):
        body[i] ^= 0x5A
    write("corrupt_idat.png", rgba[:idat_at - 4] + chunk(b"IDAT", bytes(body))
          + rgba[idat_at + 8 + length:])

    # A valid header for a 100000 x 100000 image, and a tiny IDAT.
    huge = struct.pack(">IIBBBBB", 100000, 100000, 8, 6, 0, 0, 0)
    write("huge_ihdr.png", b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", huge)
          + chunk(b"IDAT", zlib.compress(b"\x00" * 64)) + chunk(b"IEND", b""))

    # A chunk length far past the end of the file (DENG-106).
    ihdr_end = 8 + 25
    bad = rgba[:ihdr_end] + struct.pack(">I", 0x7FFFFFF0) + b"IDAT" + b"\x00" * 16
    write("bad_chunk_length.png", bad)

    with open(PHOTO, "rb") as f:
        photo = f.read()
    write("tiny.jpg", photo)
    write("truncated.jpg", photo[: len(photo) // 2])
    sof = jpeg_sof_offset(photo)
    j = bytearray(photo)
    j[sof + 5:sof + 9] = struct.pack(">HH", 65000, 65000)  # height, width
    write("huge_sof.jpg", bytes(j))

    # DENG-948: the same photo with an EXIF orientation after SOI (both byte orders). The C test
    # builds the other orientations the same way, in memory.
    write("tiny_exif6_be.jpg", photo[:2] + exif_app1(6, True) + photo[2:])
    write("tiny_exif8_le.jpg", photo[:2] + exif_app1(8, False) + photo[2:])
    write("exif_bad_tag.jpg", photo[:2] + exif_app1(9, True) + photo[2:])

    write("not_an_image.bin", b"GIF89a" + b"\x00" * 26)


if __name__ == "__main__":
    main()
