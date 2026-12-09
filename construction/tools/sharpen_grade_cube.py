"""Generate the 65 cubed RG16F color lookup.

Usage: python sharpen_grade_cube.py path/to/sharpen_grade_cube.bin
Requires NumPy. The build uses the checked-in table.
"""
import sys
from pathlib import Path

import numpy as np


def smoothstep(low, high, value):
    weight = np.clip((value - low) / (high - low), 0, 1)
    return weight * weight * (3 - 2 * weight)


def make_cube(size):
    # Store tone on x, saturation on y, and hue on z, with duplicate endpoints
    # for the hue seam. The coefficients scale chroma about the original luma.
    axis = np.linspace(0, 1, size, dtype="f4")
    tone = np.minimum(axis, .99998)[None, None, :]
    saturation = axis[None, :, None]
    hue = np.linspace(0, 6, size, dtype="f4")[:, None, None]
    channels = [np.clip(np.abs((hue + offset) % 6 - 3) - 1, 0, 1)
                for offset in (0, 4, 2)]
    hue_luma = np.sum([channel * weight for channel, weight
                       in zip(channels, (.2126, .7152, .0722))], axis=0)
    luma = tone / ((1 - tone) * 2.7113187313079834)
    peak = luma / np.maximum(1 - saturation * (1 - hue_luma), 1e-6)
    floor = peak * (1 - saturation)
    red, green, blue = [floor + channel * peak * saturation
                        for channel in channels]

    vibrance = np.minimum(
        .05 * (74. / 150.) * (1 - smoothstep(.4, .85, saturation)),
        floor / np.maximum(luma - floor, 1e-6),
    )
    high = peak + (peak - luma) * vibrance
    low = floor + (floor - luma) * vibrance
    spread = high - low
    saturation = spread / np.maximum(high, 1e-10)
    relative_spread = np.maximum(spread, 1e-8)
    warm = (smoothstep(-.12, .44, (red - green) * (1 + vibrance) / relative_spread)
            * smoothstep(-.07, .12, (green - blue) * (1 + vibrance) / relative_spread))
    mask = (smoothstep(.013, .13, saturation)
            * (1 - smoothstep(.60, .94, saturation))
            * (1 - .84 * warm)
            * (.40 + .60 * smoothstep(.035, .25, saturation)))
    amount = np.minimum(
        1.48 * mask * smoothstep(.002, .050, tone) * (1 - smoothstep(.64, .97, tone)),
        .94 * low / np.maximum(luma - low, 1e-9),
    )
    gain = .6 + 1.1 * smoothstep(.075, .44, tone)
    gain += (1 - gain) * smoothstep(.60, .98, tone)
    chroma = (1 + vibrance) * (1 + amount)
    return np.stack((chroma, np.broadcast_to(gain, chroma.shape)), axis=-1).astype("<f2")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Usage: python sharpen_grade_cube.py <output file>")
    make_cube(65).tofile(Path(sys.argv[1]))

