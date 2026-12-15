#!/usr/bin/env python3
"""reprojection_check.py RUN_DIR PREFIX [--method tsr] [--threshold 0.083] — the reprojection vector of a temporal
method against the real motion of the picture, on one step of a walk (design SMEAR-WALK-2, D4).

Reads, all from RUN_DIR (a run of Scenarios/Rendering/SMEAR-WALK.scn, PREFIX e.g. w25):
  PREFIXlit_30.png, PREFIXlit_31.png    frames k-1 and k of the walk without a temporal method
  PREFIXvel_31.pfm                      View mode Velocity of step k (VelocityView.shader: hue = screen direction,
                                        brightness = render px / 16, the PFM divided by the pre-exposure)
  PREFIX<method>_31.png                 the walked frame of the method
  PREFIX<method>truth_31.png            the same pose converged from a fresh history (the reference)
Prints:
  scale  the velocity view's scale to output px/frame, found by search: the scale whose carry of frame k-1 by each
         pixel's own vector lands closest to frame k (the view's brightness is divided by an unknown pre-exposure)
  (a)    pixels whose fastest 3x3 neighbour moves faster than they do by e >= THRESHOLD px/frame: their share, the mean
         excess of the near side vector (the neighbour's) and of the far side (the dilated vector of the opposite
         pixel), and the one-step residual of each against the own vector
  (b)    one step of reprojection simulated on the engine's frames: frame k-1 carried onto frame k by the own, the
         fastest, the fastest-under-threshold and the fastest-over-threshold vector; the residual by class of e and the
         kernel «real k -> carried» per region (forward shift along the flow, sigma along / across)
  (c)    sharp of the walked frame against its reference (mean |Laplacian| ratio) by quartile of e (7x7 mean, columns)
         and of the reprojection mismatch of the low-passed input (rows)
  (d)    the kernel «reference -> walked frame» per region: sigma along / across the flow, the angle of its major axis
         to the flow, the forward shift along the flow
Forward shift: how far content sits ahead of its place along the flow, px (a history carried by a vector longer than
the true one reads positive). The fastest of 3x3 stands in for the closest depth of TSR.DilateVelocity: under a walk
the nearer surface is the faster one. Pixels counted: moving (the velocity view is not black: the sky at infinity
does not move under a walk) and under the view's 16 px ceiling, away from the frame border. The ceiling is read from
the PFM itself: the pre-exposure divides it, so the view's full brightness is the plateau of its brightest value."""
import argparse
import os
import sys

import numpy as np
from PIL import Image
from scipy import ndimage as ndi

VIEW_CEILING = 16.0     # VelocityView.shader: full brightness at 16 render px per frame
SATURATED = 0.97        # a brightness over this share of the ceiling sits at it: its length is unknown
PLATEAU = 16            # this many pixels at the brightest value (within 0.1 %) make it the view's ceiling
KERNEL_RADIUS = 5       # the fitted kernels are (2R+1)^2
KERNEL_SAMPLES = 120000  # pixels per kernel fit (a random subset of the region, seed 1)
REGIONS = 4             # equal column strips of the counted pixels' bounding box, left to right
LOCAL = 7               # the window of the local means of e and of the mismatch in (c)
# The field's threshold, TemporalSuperResolution.cpp kReprojectionFieldAntiAliasPixelSpeed = 0.125 input px, in output
# px at the scenario's input resolution: 0.083 (design SMEAR-WALK-2, Q1). Another input resolution passes its own.
FIELD_THRESHOLD = 0.083


class Refused(Exception):
    pass


def luma(run, name):
    path = os.path.join(run, name + ".png")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    return np.asarray(Image.open(path).convert("L"), dtype=np.float64) / 255.0


def pfm(run, name):
    path = os.path.join(run, name + ".pfm")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    with open(path, "rb") as f:
        kind = f.readline().strip()
        if kind not in (b"PF", b"Pf"):
            raise Refused(f"{path} is not a PFM (header {kind!r})")
        w, h = map(int, f.readline().split())
        scale = float(f.readline())
        a = np.frombuffer(f.read(), dtype="<f4" if scale < 0 else ">f4").reshape(h, w, 3 if kind == b"PF" else 1)
    if a.shape[2] != 3:
        raise Refused(f"{path} is a one-channel PFM; the velocity view is a colour")
    return a[::-1].astype(np.float64)   # PFM rows run bottom to top


def decode_velocity(v):
    """The view's (x, y) per pixel in view units (render px before the pre-exposure) and its brightness."""
    mx, mn = v.max(2), v.min(2)
    r, g, b = v[..., 0], v[..., 1], v[..., 2]
    c = np.maximum(mx - mn, 1e-9)
    hue = np.where(mx == r, ((g - b) / c) % 6, np.where(mx == g, (b - r) / c + 2, (r - g) / c + 4)) / 6.0
    ang = (hue - 0.5) * 2.0 * np.pi       # VelocityView.shader: hue = atan(y, x) / 2pi + 0.5
    length = mx * VIEW_CEILING
    return np.cos(ang) * length, -np.sin(ang) * length, mx


def fastest_3x3(vx, vy):
    """The 3x3 neighbour with the largest speed: its vector and the offset to it."""
    speed = np.hypot(vx, vy)
    best, dx, dy = speed.copy(), vx.copy(), vy.copy()
    ox, oy = np.zeros(vx.shape, int), np.zeros(vx.shape, int)
    for sy in (-1, 0, 1):
        for sx in (-1, 0, 1):
            s = np.roll(speed, (sy, sx), (0, 1))       # the neighbour at (y - sy, x - sx)
            m = s > best
            best = np.where(m, s, best)
            dx = np.where(m, np.roll(vx, (sy, sx), (0, 1)), dx)
            dy = np.where(m, np.roll(vy, (sy, sx), (0, 1)), dy)
            ox, oy = np.where(m, -sx, ox), np.where(m, -sy, oy)
    return dx, dy, ox, oy


def carry(src, ux, uy, order):
    h, w = src.shape
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    return ndi.map_coordinates(src, [yy - uy, xx - ux], order=order, mode="nearest")


def find_scale(a0, b0, vx, vy, mask):
    """The scale of the view to output px/frame: the best carry of frame k-1 onto frame k by the own vector."""
    def res(k, sign=1.0):
        return np.abs(carry(a0, vx * k, vy * k * sign, 1) - b0)[mask].mean()
    coarse = np.geomspace(0.25, 128.0, 46)
    r = [res(k) for k in coarse]
    i = int(np.argmin(r))
    if i in (0, len(coarse) - 1):
        raise Refused(f"the carry k-1 -> k has no best scale inside {coarse[0]}..{coarse[-1]} (best at {coarse[i]}): "
                      "the frames do not move by the velocity view")
    fine = np.linspace(coarse[i - 1], coarse[i + 1], 41)
    rf = [res(k) for k in fine]
    k = float(fine[int(np.argmin(rf))])
    still, best, mirrored = res(0.0), min(rf), res(k, -1.0)
    if mirrored <= best:
        raise Refused(f"the velocity view's vertical axis reads mirrored (residual x100 {mirrored * 100:.2f} mirrored "
                      f"against {best * 100:.2f}): VelocityView.shader's convention changed")
    return k, still, best


def laplacian(a):
    o = np.zeros_like(a)
    o[1:-1, 1:-1] = np.abs(4 * a[1:-1, 1:-1] - a[:-2, 1:-1] - a[2:, 1:-1] - a[1:-1, :-2] - a[1:-1, 2:])
    return o


def regions(mask):
    ys, xs = np.nonzero(mask)
    edges = np.linspace(xs.min(), xs.max() + 1, REGIONS + 1).astype(int)
    out = []
    for j in range(REGIONS):
        sel = np.zeros_like(mask)
        sel[:, edges[j]:edges[j + 1]] = True
        out.append((f"x {edges[j]}-{edges[j + 1]}", mask & sel))
    return out


def fit_kernel(src, dst, sel):
    """The kernel k with dst(x) = sum_g k(g) src(x + g) over the pixels of sel (ridge least squares)."""
    R = KERNEL_RADIUS
    ys, xs = np.nonzero(sel)
    if len(ys) > KERNEL_SAMPLES:
        i = np.random.default_rng(1).choice(len(ys), KERNEL_SAMPLES, replace=False)
        ys, xs = ys[i], xs[i]
    A = np.stack([src[ys + j, xs + i] for j in range(-R, R + 1) for i in range(-R, R + 1)], 1)
    b = dst[ys, xs]
    A0, b0 = A - A.mean(0), b - b.mean()
    reg = 1e-4 * len(ys) * A0.var() * np.eye(A.shape[1])
    return np.linalg.solve(A0.T @ A0 + reg, A0.T @ b0).reshape(2 * R + 1, 2 * R + 1)


def kernel_shape(k, flow):
    """Peak, sigma along / across the flow, the major axis' angle to the flow (deg), the forward shift (px)."""
    R = KERNEL_RADIUS
    gy, gx = np.mgrid[-R:R + 1, -R:R + 1]
    kp = np.clip(k - 0.004, 0.0, None)
    kp /= kp.sum()
    cx, cy = (kp * gx).sum(), (kp * gy).sum()
    C = np.array([[(kp * (gx - cx) ** 2).sum(), (kp * (gx - cx) * (gy - cy)).sum()],
                  [(kp * (gx - cx) * (gy - cy)).sum(), (kp * (gy - cy) ** 2).sum()]])
    ev, evec = np.linalg.eigh(C)
    across = np.array([-flow[1], flow[0]])
    angle = np.degrees(np.arccos(min(1.0, abs(float(evec[:, 1] @ flow)))))
    # dst(x) = src(x - d) puts the kernel's centroid at -d: content d ahead of its place reads +d
    ahead = -(cx * flow[0] + cy * flow[1])
    return k.max(), np.sqrt(float(flow @ C @ flow)), np.sqrt(float(across @ C @ across)), angle, ahead


def flow_of(vx, vy, sel):
    f = np.array([vx[sel].mean(), vy[sel].mean()])
    n = np.linalg.norm(f)
    if n == 0.0:
        raise Refused("a region does not move: the walk's flow has no direction there")
    return f / n


def check(run, prefix, method, threshold):
    a0, b0 = luma(run, prefix + "lit_30"), luma(run, prefix + "lit_31")
    walked, truth = luma(run, f"{prefix}{method}_31"), luma(run, f"{prefix}{method}truth_31")
    vx, vy, bright = decode_velocity(pfm(run, prefix + "vel_31"))
    shapes = {a0.shape, b0.shape, walked.shape, truth.shape, bright.shape}
    if len(shapes) != 1:
        raise Refused(f"the frames differ in size: {sorted(shapes)}")
    H, W = b0.shape
    m = KERNEL_RADIUS + 2
    mask = np.zeros((H, W), bool)
    mask[m:H - m, m:W - m] = True
    ceiling = bright.max()
    clipped = int((bright >= ceiling * 0.999).sum()) >= PLATEAU
    mask &= bright > 0.0
    if clipped:
        mask &= bright < SATURATED * ceiling
    if mask.sum() < KERNEL_SAMPLES // 10:
        raise Refused(f"{mask.sum()} moving pixels under the view's ceiling: the run has no walk at {prefix}")

    scale, still, best = find_scale(a0, b0, vx, vy, mask)
    vx, vy = vx * scale, vy * scale
    held = (f"under the view's ceiling {ceiling:.4g} (its plateau of {int((bright >= ceiling * 0.999).sum())} pixels "
            "left out)" if clipped else "no pixel at the view's ceiling")
    print(f"{run} {prefix}: {mask.mean() * 100:.1f}% of the frame counted (moving, {held})")
    print(f"scale: view x {scale:.3f} = output px/frame (carry k-1 -> k residual x100 {best * 100:.2f}, "
          f"{still * 100:.2f} unmoved); own speed mean {np.hypot(vx, vy)[mask].mean():.2f} px/frame")

    dx, dy, ox, oy = fastest_3x3(vx, vy)
    e = np.hypot(dx - vx, dy - vy)
    yy, xx = np.mgrid[0:H, 0:W]
    fy, fx = np.clip(yy - oy, 0, H - 1), np.clip(xx - ox, 0, W - 1)
    far_x, far_y = dx[fy, fx], dy[fy, fx]
    e_far = np.hypot(far_x - vx, far_y - vy)
    over = mask & (e >= threshold)
    under = mask & ~over
    print(f"(a) e >= {threshold} px/frame (behind a faster neighbour): {over.sum() / mask.sum() * 100:.1f}% of the "
          f"counted pixels")
    if over.any():
        print(f"    near side (the neighbour's vector): mean excess {e[over].mean():.2f} px/frame")
        print(f"    far side (the dilated vector of the opposite pixel): >= {threshold} off in "
              f"{(e_far[over] >= threshold).mean() * 100:.1f}%, >= 0.25 off in {(e_far[over] >= 0.25).mean() * 100:.1f}%,"
              f" mean excess {e_far[over].mean():.2f} px/frame (own vector: 0)")
        for name, (ux, uy) in (("own", (vx, vy)), ("near side", (dx, dy)), ("far side", (far_x, far_y))):
            r = np.abs(carry(a0, ux, uy, 3) - b0)
            print(f"    one-step residual x100 on them, {name:9s}: {r[over].mean() * 100:.2f}")

    print(f"(b) one step: frame k-1 carried onto frame k (residual x100 all | e < {threshold} | {threshold}-0.25 | "
          ">= 0.25 ; per region kernel real k -> carried: peak, forward shift px, sigma along/across px)")
    mid = over & (e < 0.25)
    high = mask & (e >= 0.25)
    regs = regions(mask)
    transfers = (("own", vx, vy), ("fastest 3x3", dx, dy),
                 (f"fastest where e<{threshold}", np.where(over, vx, dx), np.where(over, vy, dy)),
                 (f"fastest where e>={threshold}", np.where(over, dx, vx), np.where(over, dy, vy)))
    for name, ux, uy in transfers:
        carried = carry(a0, ux, uy, 3)
        r = np.abs(carried - b0)
        cells = [r[s].mean() * 100 if s.any() else float("nan") for s in (mask, under, mid, high)]
        line = f"    {name:24s} {cells[0]:5.2f} | {cells[1]:5.2f} | {cells[2]:5.2f} | {cells[3]:5.2f} ;"
        for _, sel in regs:
            peak, along, across, _, ahead = kernel_shape(fit_kernel(b0, carried, sel), flow_of(vx, vy, sel))
            line += f"  {peak:.2f} {ahead:+.2f} {along:.2f}/{across:.2f}"
        print(line)

    lap_w, lap_t = laplacian(walked), laplacian(truth)
    low = lambda a: ndi.uniform_filter(a, 3)
    mismatch = ndi.uniform_filter(np.abs(carry(low(a0), vx, vy, 1) - low(b0)), LOCAL)
    e_local = ndi.uniform_filter(e, LOCAL)
    mq, eq = np.percentile(mismatch[mask], [25, 50, 75]), np.percentile(e_local[mask], [25, 50, 75])
    mc, ec = np.digitize(mismatch, mq), np.digitize(e_local, eq)
    ratio = lambda s: lap_w[s].mean() / lap_t[s].mean() if s.any() else float("nan")
    print(f"(c) sharp {method}_31 / {method}truth_31 (mean |Laplacian|) on the counted pixels: {ratio(mask):.3f}")
    print(f"    columns: quartile of e ({LOCAL}x{LOCAL} mean, bounds {np.round(eq, 3)} px/frame); rows: quartile of "
          f"the input's reprojection mismatch (bounds x100 {np.round(mq * 100, 2)}); cell: sharp [share %]")
    for i in range(4):
        row = mask & (mc == i)
        cells = "  ".join(f"{ratio(row & (ec == j)):.3f} [{(row & (ec == j)).sum() / mask.sum() * 100:4.1f}]"
                          for j in range(4))
        print(f"    {cells}  | row {ratio(row):.3f}")
    print("    col  " + "  ".join(f"{ratio(mask & (ec == j)):.3f}" for j in range(4)))

    print(f"(d) kernel {method}truth_31 -> {method}_31 per region: peak, sigma along/across the flow px, major axis "
          "to the flow deg, forward shift px")
    for name, sel in regs:
        peak, along, across, angle, ahead = kernel_shape(fit_kernel(truth, walked, sel), flow_of(vx, vy, sel))
        print(f"    {name:12s} peak {peak:.2f}  sigma {along:.2f}/{across:.2f}  axis {angle:3.0f}  shift {ahead:+.2f}")


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    p.add_argument("run")
    p.add_argument("prefix")
    p.add_argument("--method", default="tsr", help="the temporal method's frame infix (tsr, taa, dlss)")
    p.add_argument("--threshold", type=float, default=FIELD_THRESHOLD,
                   help="the reprojection field's threshold in output px/frame")
    a = p.parse_args(argv)
    if not os.path.isdir(a.run):
        print(f"reprojection_check: {a.run} is not a directory")
        return 2
    try:
        check(a.run, a.prefix, a.method, a.threshold)
    except Refused as e:
        print(f"reprojection_check: {e}")
        return 2
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
