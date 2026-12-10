#!/usr/bin/env python3
"""Generates Alchemy's brand icons (SVG, 256x256 PNG, and multi-size Windows ICO)
using only the Python standard library so icons are 100% deterministic."""

from pathlib import Path
import math
import struct
import zlib


SVG_CONTENT = """<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 256 256" width="256" height="256">
  <defs>
    <linearGradient id="bg" x1="0%" y1="0%" x2="100%" y2="100%">
      <stop offset="0%" stop-color="#6e7dff"/>
      <stop offset="52%" stop-color="#8779ff"/>
      <stop offset="100%" stop-color="#a86eff"/>
    </linearGradient>
    <linearGradient id="shine" x1="0%" y1="0%" x2="0%" y2="100%">
      <stop offset="0%" stop-color="#ffffff" stop-opacity="0.22"/>
      <stop offset="55%" stop-color="#ffffff" stop-opacity="0.0"/>
    </linearGradient>
  </defs>
  <rect x="12" y="12" width="232" height="232" rx="56" fill="url(#bg)"/>
  <rect x="12" y="12" width="232" height="232" rx="56" fill="url(#shine)"/>
  <rect x="15" y="15" width="226" height="226" rx="53" fill="none" stroke="#ffffff" stroke-opacity="0.22" stroke-width="3"/>
  <path d="M128 56 L186 196 L158 196 L146 164 L110 164 L98 196 L70 196 Z M128 96 L117 140 L139 140 Z" fill="#ffffff"/>
</svg>
"""


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def point_in_poly(x: float, y: float, poly: list[tuple[float, float]]) -> bool:
    inside = False
    n = len(poly)
    for i in range(n):
        x1, y1 = poly[i]
        x2, y2 = poly[(i + 1) % n]
        if (y1 > y) != (y2 > y):
            x_int = x1 + (y - y1) * (x2 - x1) / (y2 - y1)
            if x < x_int:
                inside = not inside
    return inside


def rounded_rect_sdf(x: float, y: float, left: float, top: float, size: float, radius: float) -> float:
    cx = left + size * 0.5
    cy = top + size * 0.5
    hx = size * 0.5 - radius
    hy = size * 0.5 - radius
    dx = abs(x - cx) - hx
    dy = abs(y - cy) - hy
    out = math.hypot(max(dx, 0.0), max(dy, 0.0))
    inn = min(max(dx, dy), 0.0)
    return out + inn - radius


OUTER_A = [
    (128.0, 56.0),
    (186.0, 196.0),
    (158.0, 196.0),
    (146.0, 164.0),
    (110.0, 164.0),
    (98.0, 196.0),
    (70.0, 196.0),
]
INNER_A = [
    (128.0, 96.0),
    (117.0, 140.0),
    (139.0, 140.0),
]


def sample_pixel(px: float, py: float) -> tuple[float, float, float, float]:
    # Work in 256x256 design space.
    d = rounded_rect_sdf(px, py, 12.0, 12.0, 232.0, 56.0)
    if d >= 1.0:
        return (0.0, 0.0, 0.0, 0.0)
    bg_alpha = max(0.0, min(1.0, 0.5 - d))

    t = max(0.0, min(1.0, ((px - 12.0) + (py - 12.0)) / 464.0))
    if t < 0.52:
        u = t / 0.52
        r = lerp(0x6E, 0x87, u)
        g = lerp(0x7D, 0x79, u)
        b = lerp(0xFF, 0xFF, u)
    else:
        u = (t - 0.52) / 0.48
        r = lerp(0x87, 0xA8, u)
        g = lerp(0x79, 0x6E, u)
        b = lerp(0xFF, 0xFF, u)

    # Subtle top sheen.
    ty = max(0.0, min(1.0, (py - 12.0) / 130.0))
    shine = max(0.0, 0.22 * (1.0 - ty))
    r = lerp(r, 255.0, shine)
    g = lerp(g, 255.0, shine)
    b = lerp(b, 255.0, shine)

    # Crisp inner border highlight.
    if -4.0 <= d <= -0.8:
        ring = 0.22 * (1.0 - abs(d + 2.4) / 1.6)
        r = lerp(r, 255.0, max(0.0, ring))
        g = lerp(g, 255.0, max(0.0, ring))
        b = lerp(b, 255.0, max(0.0, ring))

    # Geometric white 'A'.
    if point_in_poly(px, py, OUTER_A) and not point_in_poly(px, py, INNER_A):
        r, g, b = 255.0, 255.0, 255.0

    return (r, g, b, bg_alpha * 255.0)


def render_rgba(size: int) -> bytes:
    samples = 4 if size <= 64 else 2
    scale = 256.0 / size
    out = bytearray(size * size * 4)
    idx = 0
    inv = 1.0 / (samples * samples)
    for y in range(size):
        for x in range(size):
            ar = ag = ab = aa = 0.0
            for sy in range(samples):
                py = (y + (sy + 0.5) / samples) * scale
                for sx in range(samples):
                    px = (x + (sx + 0.5) / samples) * scale
                    r, g, b, a = sample_pixel(px, py)
                    wa = a / 255.0
                    ar += r * wa
                    ag += g * wa
                    ab += b * wa
                    aa += a
            aa *= inv
            if aa > 0.5:
                wa = (aa / 255.0)
                r = min(255, max(0, int(round((ar * inv) / wa))))
                g = min(255, max(0, int(round((ag * inv) / wa))))
                b = min(255, max(0, int(round((ab * inv) / wa))))
                a = min(255, max(0, int(round(aa))))
            else:
                r = g = b = a = 0
            out[idx] = r
            out[idx + 1] = g
            out[idx + 2] = b
            out[idx + 3] = a
            idx += 4
    return bytes(out)


def encode_png(size: int, rgba: bytes) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    stride = size * 4
    for y in range(size):
        raw.append(0)
        raw.extend(rgba[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
        + chunk(b"IEND", b"")
    )


def encode_ico(pngs: list[tuple[int, bytes]]) -> bytes:
    header = struct.pack("<HHH", 0, 1, len(pngs))
    entries = bytearray()
    payload = bytearray()
    offset = 6 + 16 * len(pngs)
    for size, data in pngs:
        dim = 0 if size >= 256 else size
        entries.extend(struct.pack("<BBBBHHII", dim, dim, 0, 0, 1, 32, len(data), offset))
        payload.extend(data)
        offset += len(data)
    return header + bytes(entries) + bytes(payload)


def main() -> None:
    repo = Path(__file__).resolve().parent.parent
    out_dir = repo / "packaging" / "icons"
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "alchemy.svg").write_text(SVG_CONTENT, encoding="utf-8", newline="\n")

    sizes = [16, 32, 48, 64, 128, 256]
    pngs: list[tuple[int, bytes]] = []
    for sz in sizes:
        png = encode_png(sz, render_rgba(sz))
        pngs.append((sz, png))
        if sz == 256:
            (out_dir / "alchemy.png").write_bytes(png)
    (out_dir / "alchemy.ico").write_bytes(encode_ico(pngs))
    print(f"Wrote icons to {out_dir}")


if __name__ == "__main__":
    main()
