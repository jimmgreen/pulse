"""Compare matched frames from --glass-clip and --glass-clip-reversed."""
import argparse
import re
from pathlib import Path

import numpy as np
from PIL import Image


def viewports(path):
    return re.findall(r"viewport scale=([\d.]+) nav=([\d.]+) top=([\d.]+) bottom=([\d.]+) width=(\d+)", path.read_text(encoding="utf-8-sig"))


def check(forward, reverse):
    cases = viewports(forward.with_suffix(".log"))
    assert cases == viewports(reverse.with_suffix(".log")) and len(cases) == 2
    errors = 0
    for factor, nav, top, bottom, width in cases:
        scale, nav, top, bottom = map(float, (factor, nav, top, bottom))
        pct, width = round(100 * scale), int(width)
        inset_x, inset_y = int(6 * scale + .5), int(5 * scale + .5)
        left, above, right, below = nav + inset_x, top + inset_y, width - inset_x, bottom - inset_y
        radius = 12 * scale
        for a, b in ((0, 360), (93, 220), (220, 93), (360, 0)):
            def frame(folder, offset):
                with Image.open(folder / f"store-{pct}-{offset}.png") as image:
                    return np.array(image.convert("RGB"), dtype=np.int16)
            first, second = frame(forward, a), frame(reverse, b)
            assert first.shape == second.shape and first.shape[1] == width
            yy, xx = np.ogrid[:first.shape[0], :width]
            x, y = xx + .5, yy + .5
            dist = np.hypot(x - np.clip(x, left + radius, right - radius),
                            y - np.clip(y, above + radius, below - radius))
            # Pixel centers beyond the antialias fringe cannot be touched by scrolling.
            outside = (dist > radius + .71) & (x >= nav) & (y >= top) & (y < bottom)
            changed = np.abs(first - second).max(axis=2) > 2
            leak = int((changed & outside).sum())
            inside = int((changed & (dist < radius - 1)).sum())
            print(f"DPI={pct}% scroll={a}/{b} outside={leak} inside={inside}")
            errors += int(leak != 0 or inside < 1000)
    return bool(errors)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("forward", type=Path)
    parser.add_argument("reverse", type=Path)
    args = parser.parse_args()
    raise SystemExit(check(args.forward, args.reverse))