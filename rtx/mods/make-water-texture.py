#!/usr/bin/env python3
"""Make th2003-water/textures/th_water_albedo.dds: a 64x64 tileable blue-grey noise.

The river's Remix material (th2003-water/mod.usda) uses it as the diffuse layer under the mirror-like
water surface. It matches the game's own water texture after the tuning in TESTED.md (half
desaturated, x1.3): mean RGB about (98, 108, 113), spread about 9 per channel. It is generated, so no
game data is in the repo. Needs Pillow:  python3 rtx/mods/make-water-texture.py
"""
import math
import os
import random

from PIL import Image

SIZE = 64
MEAN = (98, 108, 113)
SPREAD = 9.0
SEED = 2003


def tileable_noise(size, seed):
    """Sum of value-noise octaves on wrapping grids, so the texture tiles."""
    rnd = random.Random(seed)
    out = [[0.0] * size for _ in range(size)]
    for cells, weight in ((4, 1.0), (8, 0.6), (16, 0.35), (32, 0.2)):
        grid = [[rnd.uniform(-1, 1) for _ in range(cells)] for _ in range(cells)]
        step = size / cells
        for y in range(size):
            for x in range(size):
                gx, gy = x / step, y / step
                x0, y0 = int(gx) % cells, int(gy) % cells
                x1, y1 = (x0 + 1) % cells, (y0 + 1) % cells
                fx, fy = gx - int(gx), gy - int(gy)
                fx, fy = fx * fx * (3 - 2 * fx), fy * fy * (3 - 2 * fy)
                top = grid[y0][x0] * (1 - fx) + grid[y0][x1] * fx
                bot = grid[y1][x0] * (1 - fx) + grid[y1][x1] * fx
                out[y][x] += weight * (top * (1 - fy) + bot * fy)
    flat = [v for row in out for v in row]
    mean = sum(flat) / len(flat)
    sd = math.sqrt(sum((v - mean) ** 2 for v in flat) / len(flat))
    return [[(v - mean) / sd for v in row] for row in out]


def main():
    n = tileable_noise(SIZE, SEED)
    fine = tileable_noise(SIZE, SEED + 1)
    img = Image.new("RGBA", (SIZE, SIZE))
    for y in range(SIZE):
        for x in range(SIZE):
            v = 0.8 * n[y][x] + 0.6 * fine[y][x]
            img.putpixel((x, y), tuple(max(0, min(255, round(m + SPREAD * v))) for m in MEAN) + (255,))
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "th2003-water", "textures", "th_water_albedo.dds")
    img.save(path, format="DDS")
    print("wrote", path)


if __name__ == "__main__":
    main()
