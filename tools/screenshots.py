#!/usr/bin/env python3
"""Capture every Stick Clicker screen as a PNG.

The firmware must be built with the SCREENSHOT_DUMP flag. It then draws each view with
sample data at start-up and prints it over serial, run-length encoded. This script
resets the Stick, reads that output and writes one PNG per view.

    PLATFORMIO_BUILD_FLAGS="-DSCREENSHOT_DUMP" pio run -t upload
    python3 tools/screenshots.py /dev/cu.usbserial-XXXX docs/screens

Needs pyserial. PlatformIO's own Python has it. Flash the normal build again afterwards.
"""
import os
import struct
import sys
import time
import zlib

import serial

SCALE = 2  # each screen pixel becomes SCALE x SCALE pixels in the PNG


def write_png(path, width, height, rgb_rows):
    def chunk(tag, data):
        body = tag + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + row for row in rgb_rows)
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def rgb565_to_rgb(p):
    r, g, b = (p >> 11) & 0x1F, (p >> 5) & 0x3F, p & 0x1F
    return bytes(((r * 527 + 23) >> 6, (g * 259 + 33) >> 6, (b * 527 + 23) >> 6))


def save(name, width, height, pixels, out_dir):
    if len(pixels) != width * height:
        print(f"{name}: expected {width * height} pixels, got {len(pixels)}, skipped")
        return
    rows = []
    for y in range(height):
        row = b"".join(rgb565_to_rgb(p) * SCALE for p in pixels[y * width:(y + 1) * width])
        rows.extend([row] * SCALE)
    path = os.path.join(out_dir, name + ".png")
    write_png(path, width * SCALE, height * SCALE, rows)
    print("wrote", path)


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: screenshots.py SERIAL_PORT OUTPUT_DIR")
    port, out_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)

    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.2
    s.dtr = s.rts = False
    s.open()
    s.rts = True  # pulse the reset line
    time.sleep(0.1)
    s.rts = False

    name, width, height, pixels = None, 0, 0, []
    buf, deadline, count = b"", time.time() + 90, 0
    while time.time() < deadline:
        buf += s.read(8192)
        while b"\n" in buf:
            raw, buf = buf.split(b"\n", 1)
            line = raw.decode("ascii", "replace").strip()
            if line.startswith("[SHOT] begin"):
                _, _, name, w, h = line.split()
                width, height, pixels = int(w), int(h), []
            elif line.startswith("[SHOT] end"):
                save(name, width, height, pixels, out_dir)
                name, count = None, count + 1
            elif line.startswith("[SHOT] done"):
                s.close()
                print(count, "screens captured")
                return
            elif name:
                for token in line.split():
                    run, _, colour = token.partition(":")
                    try:
                        pixels.extend([int(colour, 16)] * int(run, 16))
                    except ValueError:
                        pass  # a log line from another task landed inside the dump
    s.close()
    sys.exit(f"timed out after {count} screens")


if __name__ == "__main__":
    main()
