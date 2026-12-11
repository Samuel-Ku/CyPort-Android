#!/usr/bin/env python3
"""Compare CyPort's five bilinear history taps with an offline QCOM-style phase table.

Pure CPU. No Vulkan driver or game files. The pre-clamp bound is exact over
independent source texels in [0, 1] at each *tested subpixel position*, for a
float16 weight table and nearest phase-center selection. Also report a concrete
post-clamp counterexample. This is not screen-space PSNR, a driver's internal
precision, or a performance measurement.
"""

import argparse
import math
import random
import struct


def cubic(f):
    f2, f3 = f * f, f * f * f
    return (-.5 * f3 + f2 - .5 * f, 1.5 * f3 - 2.5 * f2 + 1,
            -1.5 * f3 + 2 * f2 + .5 * f, .5 * f3 - .5 * f2)


def kernel(fx, fy):
    """Expand the exact five-tap support, not a separable sixteen-tap bicubic."""
    x, y = cubic(fx), cubic(fy)
    weights = [x[i] * y[j] if i in (1, 2) or j in (1, 2) else 0.0
               for j in range(4) for i in range(4)]
    norm = max(sum(weights), 1e-5)
    return tuple(w / norm for w in weights)


def reference(values, fx, fy):
    """Five bilinear samples as in sample_history_catmull_rom; input includes clamp-to-edge duplication."""
    x, y = cubic(fx), cubic(fy)
    sx, sy = x[1] + x[2], y[1] + y[2]
    tx, ty = x[2] / max(sx, 1e-5), y[2] / max(sy, 1e-5)
    mix = lambda a, b, t: a * (1 - t) + b * t
    c0 = mix(values[1], values[2], tx)
    c1 = mix(values[4], values[8], ty)
    c2 = mix(mix(values[5], values[6], tx), mix(values[9], values[10], tx), ty)
    c3 = mix(values[7], values[11], ty)
    c4 = mix(values[13], values[14], tx)
    weights = (sx * y[0], x[0] * sy, sx * sy, x[3] * sy, sx * y[3])
    return max(0.0, sum(a * b for a, b in zip((c0, c1, c2, c3, c4), weights)) /
               max(sum(weights), 1e-5))


def phase_table(phases):
    def half(x):
        return struct.unpack('<e', struct.pack('<e', x))[0]

    return [tuple(map(half, kernel((i + .5) / phases, (j + .5) / phases)))
            for j in range(phases) for i in range(phases)]


def phase_error(phases, samples):
    table = phase_table(phases)
    worst = (0., 0., 0., 0., 0.)
    pre_clamp_bound = 0.
    for j in range(samples + 1):
        fy = j / samples
        qj = min(phases - 1, int(fy * phases))
        for i in range(samples + 1):
            fx = i / samples
            qi = min(phases - 1, int(fx * phases))
            exact, approx = kernel(fx, fy), table[qj * phases + qi]
            delta = [a - e for a, e in zip(approx, exact)]
            for sign in (1, -1):
                # Pick texels independently to attain the linear error for this sign, then apply the same clamp as GLSL.
                values = [float(sign * d > 0) for d in delta]
                pre_clamp_bound = max(pre_clamp_bound, sum(sign * d for d in delta if sign * d > 0))
                a = max(0., sum(x * v for x, v in zip(approx, values)))
                e = reference(values, fx, fy)
                worst = max(worst, (abs(a - e), fx, fy, e, a))
    return pre_clamp_bound, worst


def check_exact():
    rng = random.Random(840)
    for _ in range(4096):
        sx, sy = rng.randrange(1, 6), rng.randrange(1, 6)
        ix, iy = rng.randrange(sx) - 1, rng.randrange(sy) - 1
        image = [rng.random() * 16 for _ in range(sx * sy)]
        values = [image[min(sy - 1, max(0, iy + j)) * sx + min(sx - 1, max(0, ix + i))]
                  for j in range(4) for i in range(4)]
        fx, fy = rng.random(), rng.random()
        expected = reference(values, fx, fy)
        expanded = max(0., sum(w * x for w, x in zip(kernel(fx, fy), values)))
        if not math.isclose(expected, expanded, rel_tol=1e-12, abs_tol=1e-12):
            raise AssertionError((expected, expanded))
    corner = [1.] + [0.] * 15
    # The separable two-pass alternative would see this bright corner, but CyPort's five-tap filter does not.
    assert reference(corner, .5, .5) == 0
    assert cubic(.5)[0] ** 2 == .00390625
    print('Exact expansion: 4096 random HDR/edge witnesses match; full separable cubic is different.')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--samples', type=int, default=256, help='subdivisions per axis in the continuous phase sweep')
    args = p.parse_args()
    if not 16 <= args.samples <= 512:
        p.error('--samples must be 16..512')
    check_exact()
    print('center phases | table bytes | linear bound | witness error | phase x,y | exact, table')
    for phases in (8, 16, 32):
        bound, (error, x, y, e, a) = phase_error(phases, args.samples)
        assert error <= bound + 1e-12
        print(f'{phases:2d}x{phases:<2d} | {phases**2 * 16 * 2:6d} | {bound:.8f} | {error:.8f} | '
              f'{x:.6f},{y:.6f} | {e:.8f},{a:.8f}')


if __name__ == '__main__':
    main()
