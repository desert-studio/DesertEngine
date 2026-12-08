"""Generates the Desert project's loading screen art (LOADING-SCREEN D13) as source PNGs beside this script.

    python make_loading_art.py

Writes Dunes.png (1920x1080 key art: dunes at golden hour), Logo.png (1024x256, the word DESERT on alpha) and
BarnDusk.png (1920x1080, FIELD_Barn's override: a barn on a field at dusk). The editor imports them as .detex
under Content/UI/Loading/ (Content Browser drop or Import); Game.json and FIELD_Barn.desce reference those keys.
Deterministic: the same bytes every run (seeded noise), so a re-run changes nothing.
"""

import pathlib
import struct
import zlib

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
RNG = np.random.default_rng(1207)


def write_png(path, rgba):
    """rgba: HxWx4 uint8. A plain RGBA8 PNG (zlib only, no imaging library)."""
    height, width, _ = rgba.shape
    raw = b"".join(b"\x00" + rgba[y].tobytes() for y in range(height))

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    path.write_bytes(png)
    print(f"wrote {path.name} {width}x{height}")


def lerp(a, b, t):
    return a + (b - a) * t


def gradient(height, width, stops):
    """Vertical gradient through (t, rgb) stops; returns HxWx3 float in 0..1."""
    t = np.linspace(0.0, 1.0, height)[:, None]
    out = np.zeros((height, 1, 3))
    for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
        mask = (t >= t0) & (t <= t1)
        k = np.clip((t - t0) / max(t1 - t0, 1e-6), 0, 1)
        col = lerp(np.array(c0), np.array(c1), k[..., None])
        out = np.where(mask[..., None], col, out)
    return np.repeat(out, width, axis=1)


def smooth_noise(height, width, cell):
    """Value noise: a coarse random grid, bilinearly upsampled."""
    gh, gw = height // cell + 2, width // cell + 2
    grid = RNG.random((gh, gw))
    ys = np.linspace(0, gh - 2, height)
    xs = np.linspace(0, gw - 2, width)
    y0, x0 = ys.astype(int), xs.astype(int)
    fy, fx = (ys - y0)[:, None], (xs - x0)[None, :]
    fy, fx = fy * fy * (3 - 2 * fy), fx * fx * (3 - 2 * fx)
    a = grid[y0][:, x0]
    b = grid[y0][:, x0 + 1]
    c = grid[y0 + 1][:, x0]
    d = grid[y0 + 1][:, x0 + 1]
    return lerp(lerp(a, b, fx), lerp(c, d, fx), fy)


def to_rgba(rgb):
    rgb = np.clip(rgb, 0.0, 1.0) ** (1 / 2.2)
    alpha = np.ones(rgb.shape[:2] + (1,))
    return (np.concatenate([rgb, alpha], axis=2) * 255 + 0.5).astype(np.uint8)


def dunes(width=1920, height=1080):
    img = gradient(height, width, [(0.0, (0.20, 0.30, 0.55)), (0.45, (0.85, 0.55, 0.30)), (0.62, (0.98, 0.75, 0.45)),
                                   (1.0, (0.98, 0.75, 0.45))])
    y, x = np.mgrid[0:height, 0:width].astype(float)
    # The low sun and its glow.
    sun = np.hypot(x - width * 0.68, y - height * 0.50)
    img += (np.exp(-sun / 160.0) * 0.55)[..., None] * np.array([1.0, 0.75, 0.40])
    img = np.where((sun < 46)[..., None], np.array([1.0, 0.93, 0.78]), img)
    # Dune ridges from far (pale, hazy) to near (saturated, with a lit flank and a shadow flank).
    layers = [(0.58, 0.035, (0.86, 0.58, 0.36), 0.35), (0.66, 0.05, (0.82, 0.50, 0.28), 0.25),
              (0.76, 0.07, (0.76, 0.42, 0.20), 0.12), (0.88, 0.09, (0.66, 0.34, 0.15), 0.0)]
    for i, (base, amp, colour, haze) in enumerate(layers):
        phase = i * 1.7
        u = x / width
        ridge = height * (base - amp * (np.sin(u * (3 + i) * np.pi + phase) * 0.6 +
                                         np.sin(u * (7 + 2 * i) * np.pi + phase * 2) * 0.25 +
                                         np.sin(u * 13 * np.pi + phase * 3) * 0.08))
        slope = np.gradient(ridge, axis=1)
        lit = np.clip(0.5 - slope * 0.25, 0.0, 1.0)
        below = y >= ridge
        shade = lerp(0.55, 1.15, lit)[..., None] * np.array(colour)
        depth = np.clip((y - ridge) / (height * 0.25), 0, 1)[..., None]
        shade = shade * lerp(1.0, 0.8, depth)
        shade = lerp(shade, np.array([0.95, 0.72, 0.50]), haze)
        img = np.where(below[..., None], shade, img)
    # Wind ripples and grain on the sand.
    ripples = np.sin(y * 0.35 + np.sin(x * 0.01) * 6.0) * 0.02
    img += (ripples * (y > height * 0.6))[..., None]
    img += ((smooth_noise(height, width, 6) - 0.5) * 0.04)[..., None]
    return to_rgba(img)


def barn_dusk(width=1920, height=1080):
    img = gradient(height, width, [(0.0, (0.10, 0.10, 0.28)), (0.40, (0.45, 0.25, 0.40)), (0.62, (0.95, 0.50, 0.28)),
                                   (1.0, (0.95, 0.50, 0.28))])
    y, x = np.mgrid[0:height, 0:width].astype(float)
    horizon = height * 0.66 + np.sin(x / width * 2.5 * np.pi) * 12
    field = (y >= horizon)[..., None]
    rows = (np.sin(x * 0.02 + (y - horizon) * 0.004 * (x - width / 2) * 0.01) * 0.5 + 0.5)
    ground = lerp(np.array([0.10, 0.12, 0.05]), np.array([0.22, 0.20, 0.08]), rows[..., None] * 0.6)
    ground = ground * lerp(0.7, 1.0, np.clip((y - horizon) / (height * 0.3), 0, 1))[..., None]
    img = np.where(field, ground, img)
    # The barn: a dark body with a gable roof, a door, and one warm lit window.
    bx0, bx1, by1 = width * 0.30, width * 0.52, height * 0.70
    by0 = height * 0.44
    roof_peak = height * 0.32
    centre = (bx0 + bx1) / 2
    roof = (y >= roof_peak + np.abs(x - centre) * (by0 - roof_peak) / ((bx1 - bx0) / 2 + 30)) & (y < by0) & \
           (np.abs(x - centre) <= (bx1 - bx0) / 2 + 30)
    body = (x >= bx0) & (x <= bx1) & (y >= by0) & (y <= by1)
    img = np.where((roof | body)[..., None], np.array([0.16, 0.06, 0.05]), img)
    door = (np.abs(x - centre) <= width * 0.035) & (y >= height * 0.56) & (y <= by1)
    img = np.where(door[..., None], np.array([0.09, 0.03, 0.03]), img)
    window = (np.abs(x - centre) <= width * 0.015) & (np.abs(y - height * 0.40) <= height * 0.022)
    img = np.where(window[..., None], np.array([1.0, 0.70, 0.30]), img)
    glow = np.hypot(x - centre, y - height * 0.40)
    img += (np.exp(-glow / 60.0) * 0.25)[..., None] * np.array([1.0, 0.6, 0.25])
    img += ((smooth_noise(height, width, 5) - 0.5) * 0.03)[..., None]
    return to_rgba(img)


# A 5x7 bitmap of the letters the logo needs.
GLYPHS = {
    "D": ["1110.", "1..1.", "1...1", "1...1", "1...1", "1..1.", "1110."],
    "E": ["11111", "1....", "1....", "1111.", "1....", "1....", "11111"],
    "S": [".1111", "1....", "1....", ".111.", "....1", "....1", "1111."],
    "R": ["1111.", "1...1", "1...1", "1111.", "1.1..", "1..1.", "1...1"],
    "T": ["11111", "..1..", "..1..", "..1..", "..1..", "..1..", "..1.."],
}


def logo(width=1024, height=256, word="DESERT"):
    cell = 26
    gap = cell
    text_w = len(word) * 5 * cell + (len(word) - 1) * gap
    ox, oy = (width - text_w) // 2, (height - 7 * cell) // 2
    alpha = np.zeros((height, width))
    for i, letter in enumerate(word):
        for row, bits in enumerate(GLYPHS[letter]):
            for col, bit in enumerate(bits):
                if bit == "1":
                    x0 = ox + i * (5 * cell + gap) + col * cell
                    y0 = oy + row * cell
                    alpha[y0:y0 + cell, x0:x0 + cell] = 1.0
    # A soft dark outline so the light word reads over bright sand.
    pad = np.pad(alpha, 6)
    halo = np.zeros_like(alpha)
    for dy in range(-6, 7, 3):
        for dx in range(-6, 7, 3):
            halo = np.maximum(halo, pad[6 + dy:6 + dy + height, 6 + dx:6 + dx + width])
    t = np.linspace(0, 1, height)[:, None]
    fill = lerp(np.array([1.0, 0.95, 0.85]), np.array([0.96, 0.74, 0.42]), t[..., None])
    rgb = np.where(alpha[..., None] > 0, fill, np.array([0.12, 0.07, 0.04]))
    a = np.maximum(alpha, halo * 0.55)
    out = np.concatenate([rgb, a[..., None]], axis=2)
    return (np.clip(out, 0, 1) * 255 + 0.5).astype(np.uint8)


if __name__ == "__main__":
    write_png(HERE / "Dunes.png", dunes())
    write_png(HERE / "Logo.png", logo())
    write_png(HERE / "BarnDusk.png", barn_dusk())
