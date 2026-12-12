#!/usr/bin/env python3
"""Host MV-calibration mirror test (astra-ember/025).

Mirrors, statement-for-statement, the coordinate math that decides where the
feature shader samples history:

  seam:   f.mv_scale = gameScale / contentSize        (metal_runtime_mtlfx.inl)
  shader: vel = rawMV * mv_scale                       (fsr4_features_tex.comp)
          hx  = tid.x + vel.x * out_w                  (ibid.)
          gather_prep/catmul taps over the history     (ibid.)

rawMV is in content UV units (the game's motionVectorScale is (contentW,
contentH) in CP2077 - see A1 log "mvscale=(853.000,480.000)" and the
from_interpolator comment "stores motion in content UV units"). An object
that moved (+dx, +dy) content pixels from previous to current has, at its
current position, the previous-frame offset (-dx, -dy), i.e. rawMV =
(-dx/contentW, -dy/contentH) under the Apple/AMD current->previous
convention. The shader must land hx on the previous position expressed in
output pixels.

This validates the seam conversion and the gather arithmetic transcription.
It does NOT execute the GPU shader; the device confirmation (slow pan)
remains Ember's step after the 018 build run.

Age-skew section (015-result follow-up): on device the async ring posts frames
2-3 behind, so g.hist is 2-3 frames old while the shader displaces by one frame
of MV -- under-displacement smears. check_age() quantifies that error and shows
scaling the displacement by the history age restores sub-pixel landing.

Exit 0 = all axes land within 1 output pixel in both profiles.
"""
import math
import sys

TOL_PX = 1.0


def catmull(f, k):
    # Verbatim from fsr4_features_tex.comp.
    if k == 0:
        return f * (-0.5 + f * (1.0 - 0.5 * f))
    if k == 1:
        return 1.0 + f * f * (-2.5 + 1.5 * f)
    if k == 2:
        return f * (0.5 + f * (2.0 - 1.5 * f))
    return f * f * (-0.5 + 0.5 * f)


def gather_prep(hx, hy):
    sx, sy = hx + 0.5, hy + 0.5
    tx0, ty0 = math.floor(sx - 0.5), math.floor(sy - 0.5)
    fx, fy = sx - (tx0 + 0.5), sy - (ty0 + 0.5)
    wx = [catmull(fx, j) for j in range(4)]
    wy = [catmull(fy, k) for k in range(4)]
    return (tx0, ty0), wx, wy


def sample_history_linear(hx, hy, out_w, out_h):
    """History texture whose texel (i,j) holds (i, j); Catmull-gather it at
    (hx, hy) with the shader's clamped taps. Returns the recovered position."""
    (tx0, ty0), wx, wy = gather_prep(hx, hy)
    ax = ay = 0.0
    for r in range(4):
        cy = min(max(ty0 - 1 + r, 0), out_h - 1)
        for c in range(4):
            cx = min(max(tx0 - 1 + c, 0), out_w - 1)
            w = wy[r] * wx[c]
            ax += w * cx
            ay += w * cy
    return ax, ay


def check(profile, content_w, content_h, out_w, out_h, dx, dy, game_scale=None, raw_is_ndc=False):
    """dx,dy: object displacement prev->curr in content pixels."""
    if game_scale is None:
        game_scale = (float(content_w), float(content_h))  # CP2077 logs this
    f_scale = (game_scale[0] / content_w, game_scale[1] / content_h)
    # current->previous. UV raw: full width = 1. NDC raw: full width = 2 (the
    # Apple WWDC example stores clip-space deltas, where full width is 2).
    span = 2.0 if raw_is_ndc else 1.0
    raw = (-span * dx / content_w, -span * dy / content_h)
    vel = (raw[0] * f_scale[0], raw[1] * f_scale[1])
    # Interior probe point in output pixels.
    ox, oy = out_w // 2, out_h // 2
    hx, hy = ox + vel[0] * out_w, oy + vel[1] * out_h
    expect_x = ox - dx * (out_w / content_w)
    expect_y = oy - dy * (out_h / content_h)
    got_x, got_y = sample_history_linear(hx, hy, out_w, out_h)
    err_x, err_y = abs(got_x - expect_x), abs(got_y - expect_y)
    ok = err_x <= TOL_PX and err_y <= TOL_PX
    print(f"{profile:>11} d=({dx:+d},{dy:+d}) expect=({expect_x:.1f},{expect_y:.1f}) "
          f"got=({got_x:.2f},{got_y:.2f}) err=({err_x:.3f},{err_y:.3f}) "
          f"{'PASS' if ok else 'FAIL'}")
    return ok


def check_age(profile, content_w, content_h, out_w, out_h, dx, dy, age):
    """Object moves (dx,dy) content px PER FRAME (constant velocity); the history
    texture is `age` frames old. Correct landing: ox - age*dx*scale.
    Returns (unscaled_ok, scaled_ok)."""
    ox, oy = out_w // 2, out_h // 2
    vel = (-dx / content_w, -dy / content_h)  # f_scale == 1 for CP2077 (see check())
    expect_x = ox - age * dx * (out_w / content_w)
    expect_y = oy - age * dy * (out_h / content_h)
    results = []
    for scaled in (False, True):
        k = age if scaled else 1
        hx, hy = ox + vel[0] * k * out_w, oy + vel[1] * k * out_h
        got_x, got_y = sample_history_linear(hx, hy, out_w, out_h)
        err_x, err_y = abs(got_x - expect_x), abs(got_y - expect_y)
        ok = err_x <= TOL_PX and err_y <= TOL_PX
        results.append(ok)
        print(f"{profile:>11} age={age} scaled={scaled} expect=({expect_x:.1f},{expect_y:.1f}) "
              f"got=({got_x:.2f},{got_y:.2f}) err=({err_x:.3f},{err_y:.3f}) {'PASS' if ok else 'FAIL'}")
    return results


def main():
    ok = True
    profiles = [
        "Quality 853x480->1280x720",
        "Perf    960x540->1920x1080",
    ]
    cases = [
        (853, 480, 1280, 720),
        (960, 540, 1920, 1080),
    ]
    moves = [(12, 0), (-12, 0), (0, 9), (0, -9)]  # axes independently, never diagonal
    for (cw, ch, ow, oh), prof in zip(cases, profiles):
        for dx, dy in moves:
            ok &= check(prof, cw, ch, ow, oh, dx, dy)

    # Diagnostic (not asserted): if CP2077's raw MVs were NDC deltas (full
    # width = 2) while motionVectorScale says content size, the seam's
    # f_scale=1.0 makes every displacement land 2x too far. The two FAILs
    # below must show errors equal to the full displacement - proving the
    # test distinguishes UV-raw from NDC-raw, so a device-side 2x error
    # would be attributed to raw format, not to sign or axis flips.
    print("\n-- diagnostic: NDC raw misread as UV, expect FAIL by full displacement --")
    for (cw, ch, ow, oh), prof in zip(cases, profiles):
        check(prof, cw, ch, ow, oh, 12, 0, raw_is_ndc=True)

    # Age-skew (015 device failure): history 2-3 frames old, shader displaces by 1 frame.
    # Unscaled must FAIL by (age-1)*displacement; age-scaled displacement must PASS.
    print("\n-- age-skew: history age>1, unscaled expect FAIL, scaled expect PASS --")
    for (cw, ch, ow, oh), prof in zip(cases, profiles):
        for age in (2, 3):
            _, scaled_ok = check_age(prof, cw, ch, ow, oh, 12, 0, age)
            ok &= scaled_ok

    print("\nVERDICT=" + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
