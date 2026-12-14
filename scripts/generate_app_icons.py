#!/usr/bin/env python3
"""Build the Szpont application icon theme with Python's standard library."""

import math
from pathlib import Path
import struct
import zlib


SIZES = (24, 32, 48, 64, 128)
THEME = Path(__file__).resolve().parents[1] / "userland/skeleton/usr/share/icons/Szpont"

# Outlines use the same coordinates and stroke width on a 32-unit grid.
ART = {
    "system-file-manager": ("114E4A", "2DD4BF", [
        [(7, 11), (7, 9), (13, 9), (15, 11), (25, 11), (25, 23), (7, 23), (7, 11)],
        [(7, 14), (25, 14)],
    ]),
    "utilities-terminal": ("0E292E", "1CA89A", [
        [(6, 9), (26, 9), (26, 23), (6, 23), (6, 9)],
        [(10, 13), (13, 16), (10, 19)], [(16, 19), (21, 19)],
    ]),
    "image-viewer": ("135542", "34D399", [
        [(6, 8), (26, 8), (26, 24), (6, 24), (6, 8)],
        [(7, 22), (13, 16), (17, 20), (20, 17), (25, 22)], [(20, 13), (21, 13)],
    ]),
    "utilities-system-monitor": ("0D4B59", "22D3EE", [
        [(6, 8), (26, 8), (26, 24), (6, 24), (6, 8)],
        [(8, 17), (12, 17), (14, 12), (17, 20), (20, 15), (24, 15)],
    ]),
    "text-editor": ("144743", "4FE9CA", [
        [(10, 6), (19, 6), (23, 10), (23, 26), (10, 26), (10, 6)],
        [(19, 6), (19, 10), (23, 10)], [(13, 14), (20, 14)],
        [(13, 18), (20, 18)], [(13, 22), (18, 22)],
    ]),
    "preferences-system": ("1B3A40", "4EB3A8", [
        [(8, 10), (24, 10)], [(8, 16), (24, 16)], [(8, 22), (24, 22)],
        [(13, 8), (13, 12)], [(20, 14), (20, 18)], [(15, 20), (15, 24)],
    ]),
    "accessories-calculator": ("124D49", "26C4B0", [
        [(9, 6), (23, 6), (23, 26), (9, 26), (9, 6)],
        [(10, 12), (22, 12)], [(13, 17), (14, 17)], [(18, 17), (19, 17)],
        [(13, 22), (14, 22)], [(18, 22), (19, 22)],
    ]),
    "dialog-information": ("0F4C54", "2CD6C4", [
        [(16, 6), (22, 8), (26, 13), (26, 19), (22, 24), (16, 26),
         (10, 24), (6, 19), (6, 13), (10, 8), (16, 6)],
        [(16, 15), (16, 21)], [(16, 11), (16, 11.4)],
    ]),
    "applications-games": ("14573E", "34D399", [
        [(7, 12), (10, 10), (22, 10), (25, 12), (27, 21), (24, 24), (20, 20),
         (12, 20), (8, 24), (5, 21), (7, 12)],
        [(9, 15), (15, 15)], [(12, 12), (12, 18)], [(21, 14), (21.5, 14)], [(23, 17), (23.5, 17)],
    ]),
    "szpont": ("0A4A3E", "22E568", [
        [(7, 22), (16, 19), (23, 11), (25, 7), (19, 10), (13, 16), (7, 22)],
        [(9, 26), (18, 23), (24, 17)],
    ]),
}

ALIASES = {
    "szponter": "system-file-manager", "szponterm": "utilities-terminal",
    "szpontview": "image-viewer", "szpontmon": "utilities-system-monitor",
    "szpontsettings": "preferences-system", "szpontedit": "text-editor",
    "szpontcalc": "accessories-calculator", "fastfetch": "dialog-information",
    "makaljer": "image-viewer", "nano": "text-editor", "donut": "applications-games",
    "szpontdetected": "preferences-system", "top": "utilities-system-monitor",
}


def rgb(value):
    return tuple(bytes.fromhex(value))


def png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))


def icon(size, dark, light, paths):
    dark, light = rgb(dark), rgb(light)
    step = 32 / size
    segments = [(a, b) for path in paths for a, b in zip(path, path[1:])]
    rows = bytearray()
    for row in range(size):
        rows.append(0)
        y = (row + 0.5) * step
        shade = 1 - y / 32
        fill = tuple(round(a + (b - a) * shade) for a, b in zip(dark, light))
        for column in range(size):
            x = (column + 0.5) * step
            edge = math.hypot(max(abs(x - 16) - 8.5, 0), max(abs(y - 16) - 8.5, 0))
            alpha = min(1, max(0, (6 - edge) / step + 0.5))
            ink = 0
            if alpha:
                for (ax, ay), (bx, by) in segments:
                    dx, dy = bx - ax, by - ay
                    projection = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy)
                    t = min(1, max(0, projection))
                    distance = math.hypot(x - ax - t * dx, y - ay - t * dy)
                    ink = max(ink, min(1, max(0, (0.95 - distance) / step + 0.5)))
            rows.extend(round(c + (255 - c) * ink) for c in fill)
            rows.append(round(alpha * 255))
    header = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", header) +
            png_chunk(b"IDAT", zlib.compress(rows, level=9)) + png_chunk(b"IEND", b""))


def main():
    directories = [f"{size}x{size}/apps" for size in SIZES]
    metadata = [
        "[Icon Theme]", "Name=Szpont", "Comment=Szpont Experience application icons",
        "Inherits=hicolor", "Directories=" + ",".join(directories), "",
    ]
    for size, name in zip(SIZES, directories):
        directory = THEME / name
        directory.mkdir(parents=True, exist_ok=True)
        metadata.extend([f"[{name}]", f"Size={size}", "Context=Applications", "Type=Fixed", ""])
        icons = {name: icon(size, *art) for name, art in ART.items()}
        for name, target in ALIASES.items():
            icons[name] = icons[target]
        for name, data in icons.items():
            (directory / f"{name}.png").write_bytes(data)
    (THEME / "index.theme").write_text("\n".join(metadata), encoding="utf-8")


if __name__ == "__main__":
    main()
