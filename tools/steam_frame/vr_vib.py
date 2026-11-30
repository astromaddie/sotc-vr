#!/usr/bin/env python3
"""The picture measure (round 10): does the eye picture alternate from frame to frame?

    vr_vib.py DUMPDIR [--window K]

Reads vib-K.raw / vib-K.txt (SOTC_VR_VIB_MEASURE in a forced run, the head still): a centred luma crop of the left
eye image for consecutive display frames. Each consecutive pair is phase-correlated (sub-pixel peak), giving the
picture's shift from one display frame to the next. A picture that jumps between two places reads as shifts of +a, -a,
+a, ... The period-2 part is the least-squares fit of those shifts, after the smooth motion is taken out, against
+-1 by the shown game frame's parity (and by the display frame's). It's reported as the jump between the two places,
in eye pixels and degrees; noise reads about its spread over the square root of the count.

The P lines (each game frame's static draws in the world through that frame's camera) say whether the draws and the
camera disagree on alternate frames: a static mesh should stay put.
"""
import argparse
import glob
import math
import os
import sys

import numpy as np


def shift(a, b):
    """b's displacement from a (pixels, x right, y up as GL reads it bottom-up), by phase correlation."""
    win = np.outer(np.hanning(a.shape[0]), np.hanning(a.shape[1]))
    A = np.fft.fft2((a - a.mean()) * win)
    B = np.fft.fft2((b - b.mean()) * win)
    R = B * np.conj(A)
    R /= np.abs(R) + 1e-9
    r = np.real(np.fft.ifft2(R))
    iy, ix = np.unravel_index(np.argmax(r), r.shape)
    h, w = r.shape

    def sub(c, m, n):
        # parabolic peak along one axis
        lo, hi = m(c - 1), m(c + 1)
        mid = m(c)
        den = lo - 2 * mid + hi
        return 0.0 if abs(den) < 1e-12 else 0.5 * (lo - hi) / den

    dx = ix + sub(ix, lambda k: r[iy, k % w], w)
    dy = iy + sub(iy, lambda k: r[k % h, ix], h)
    if dx > w / 2:
        dx -= w
    if dy > h / 2:
        dy -= h
    return dx, dy, float(r.max())


def period2(d, sign):
    """The fit of d (n x 2) against sign (n) after a running mean is taken out: (a, noise) per axis."""
    n = len(d)
    if n < 8 or not np.any(sign):
        return None
    k = 5
    smooth = np.array([d[max(0, i - k):i + k + 1].mean(axis=0) for i in range(n)])
    r = d - smooth
    s = sign.astype(float)
    m = s != 0
    a = (r[m] * s[m, None]).sum(axis=0) / (s[m] ** 2).sum()
    res = r[m] - a * s[m, None]
    noise = res.std(axis=0) / math.sqrt(max(1, m.sum()))
    return a, noise


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--window", type=int, default=None)
    args = ap.parse_args()
    ks = [args.window] if args.window is not None else sorted(
        int(os.path.basename(p)[4:-4]) for p in glob.glob(os.path.join(args.dir, "vib-*.txt")))
    if not ks:
        sys.exit("no vib-*.txt in " + args.dir)
    for k in ks:
        meta = open(os.path.join(args.dir, f"vib-{k}.txt")).read().split("\n")
        head = meta[0].split()
        crop, frames = int(head[2]), int(head[4])
        F = [l.split() for l in meta if l.startswith("F ")]
        P = [l.split() for l in meta if l.startswith("P ")]
        raw = np.fromfile(os.path.join(args.dir, f"vib-{k}.raw"), dtype=np.uint8)
        n = min(frames, raw.size // (crop * crop), len(F))
        img = raw[: n * crop * crop].reshape(n, crop, crop).astype(np.float64)
        game = np.array([int(f[4]) for f in F[:n]])
        disp = np.array([int(f[2]) for f in F[:n]])
        dpp = float(F[0][9]) if len(F[0]) > 9 else 0.0
        what = F[0][7]
        d, peak = [], []
        for i in range(n - 1):
            dx, dy, p = shift(img[i], img[i + 1])
            d.append((dx, dy))
            peak.append(p)
        d = np.array(d)
        same = (game[1:] == game[:-1]).sum()
        print(f"window {k} ({what}, crop {crop}, {n} frames, {same} pairs with the same game frame shown, "
              f"{dpp * 60:.2f} arcmin per eye pixel at the centre)")
        print("  first shifts (dx dy eye px): " + " ".join(f"{a:+.2f},{b:+.2f}" for a, b in d[:12]))
        print(f"  shift mean {d[:, 0].mean():+.3f}, {d[:, 1].mean():+.3f}; spread {d[:, 0].std():.3f}, {d[:, 1].std():.3f}; "
              f"correlation peak {np.median(peak):.3f}")
        sg = ((-1.0) ** game[1:] - (-1.0) ** game[:-1]) / 2.0  # +-1 when the shown game frame's parity changes, 0 for a repeat
        sd = ((-1.0) ** disp[1:] - (-1.0) ** disp[:-1]) / 2.0
        for name, s in (("game frame", sg), ("display frame", sd)):
            r = period2(d, s)
            if r is None:
                continue
            a, noise = r
            j = math.hypot(*a)  # a is the shift from one place to the other
            print(f"  period-2 by {name}: jump {a[0]:+.3f}, {a[1]:+.3f} eye px (|{j:.3f}| px, {j * dpp:.3f} deg), "
                  f"noise {noise[0]:.3f}, {noise[1]:.3f}")
        if P:
            by = {}
            for p in P:
                by.setdefault(p[2], []).append((int(p[1]), float(p[3]), float(p[4]), float(p[5])))
            jumps = []
            for mesh, v in by.items():
                v.sort()
                if len(v) < 16:
                    continue
                g = np.array([x[0] for x in v])
                xyz = np.array([x[1:] for x in v])
                dd = np.diff(xyz, axis=0)
                s = np.where(np.diff(g) == 1, ((-1.0) ** g[1:] - (-1.0) ** g[:-1]) / 2.0, 0.0)
                r = period2(dd, s)
                if r is None:
                    continue
                jumps.append((np.linalg.norm(r[0]), mesh, r[0], np.linalg.norm(xyz[-1] - xyz[0])))
            jumps.sort(reverse=True)
            print(f"  static draws through the frame's camera: {len(jumps)} meshes tracked; period-2 jump of a mesh's centre (m): "
                  + ", ".join(f"{j:.4f}" for j, *_ in jumps[:6]))
            if jumps:
                med = float(np.median([j for j, *_ in jumps]))
                print(f"  median {med:.5f} m")
            # vib3: which game frame's wide inverse the draws were made with. Each frame's draws are mapped back with the
            # inverse handed over L frames before; the right pairing leaves a static mesh's game clip still.
            C = {}
            for l in meta:
                t = l.split()
                if t and t[0] == "C" and len(t) >= 35 and t[2] == "1":
                    W = np.array([float(x) for x in t[19:35]]).reshape(4, 4).T
                    C[int(t[1])] = W[np.ix_([0, 1, 3], [0, 1, 3])]
            if len(C) > 16:
                g3 = {}
                for p in P:
                    w = float(p[8])
                    g3.setdefault(p[2], {})[int(p[1])] = np.array([float(p[6]) * w, float(p[7]) * w, w])
                out = []
                for L in (0, 1):
                    sc = []
                    for v in g3.values():
                        pts = [(C[f - L] @ np.linalg.solve(C[f], v[f])) for f in sorted(v) if f in C and f - L in C]
                        if len(pts) >= 16:
                            pts = np.array([q[:2] / q[2] for q in pts])
                            sc.append(np.abs(np.diff(pts, axis=0)).mean())
                    if sc:
                        out.append(f"{L} frame{'s' if L != 1 else ''} before {np.median(sc):.6f}")
                print("  static draws' step in game clip mapped back with the wide inverse of: " + ", ".join(out))


if __name__ == "__main__":
    main()
