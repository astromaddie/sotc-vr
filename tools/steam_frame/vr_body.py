#!/usr/bin/env python3
"""Wander's height from a run.log's [vr-body] lines (SOTC_VR_BODY=<n>, cam1).

Each measured game frame logs the player's position and the bounds of every draw near him in the levelled game
camera's frame (game units, y up): skinned meshes posed with the frame's palettes (s), the frame's own meshes (d), kept
meshes by their boxes (k). Per frame this takes the draws whose middle is within --radius units of the player across
the floor and at most 2.5 units tall (him, not Agro or the shrine), and gives the union's height, its bottom and top
against the player's position, and the camera's distance and height from him (the camera is the frame's origin).

  vr_body.py run.log [--radius 0.6] [--kinds s]
"""
import math
import sys


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 1
    radius, kinds, path = 0.6, 's', None
    i = 0
    while i < len(args):
        if args[i] == '--radius':
            radius = float(args[i + 1]); i += 2
        elif args[i] == '--kinds':
            kinds = args[i + 1]; i += 2
        else:
            path = args[i]; i += 1
    frames = {}
    for line in open(path, errors='replace'):
        if not line.startswith('[vr-body]'):
            continue
        f = line.split()
        fr = int(f[2])
        e = frames.setdefault(fr, {'player': None, 'draws': []})
        if f[3] == 'player':
            e['player'] = [float(x) for x in f[4:7]]
        elif f[3] == 'draw':
            lo = [float(x) for x in f[f.index('lo') + 1:f.index('lo') + 4]]
            hi = [float(x) for x in f[f.index('hi') + 1:f.index('hi') + 4]]
            e['draws'].append((f[5], int(f[7]), lo, hi))
    rows = []
    for fr in sorted(frames):
        e = frames[fr]
        p = e['player']
        if not p:
            continue
        lo, hi, n = [1e9] * 3, [-1e9] * 3, 0
        for kind, cnt, a, b in e['draws']:
            if kind not in kinds or b[1] - a[1] > 2.5:
                continue
            cx, cz = 0.5 * (a[0] + b[0]) - p[0], 0.5 * (a[2] + b[2]) - p[2]
            if math.hypot(cx, cz) > radius:
                continue
            lo = [min(x, y) for x, y in zip(lo, a)]
            hi = [max(x, y) for x, y in zip(hi, b)]
            n += 1
        if not n:
            continue
        rows.append((fr, hi[1] - lo[1], lo[1] - p[1], hi[1] - p[1], math.hypot(p[0], p[2]), -p[1], n, hi[0] - lo[0], hi[2] - lo[2]))
    if not rows:
        print('no measured frames with draws near the player')
        return 1
    print('frame    height  bottom   top     cam dist  cam above  draws  width  depth   (game units, from the player\'s position)')
    for r in rows:
        print(f'{r[0]:7d}  {r[1]:6.3f}  {r[2]:6.3f}  {r[3]:6.3f}  {r[4]:8.3f}  {r[5]:8.3f}  {r[6]:5d}  {r[7]:5.2f}  {r[8]:5.2f}')
    hs = sorted(r[1] for r in rows)
    print(f'{len(rows)} frames: height median {hs[len(hs) // 2]:.3f}, 90th {hs[int(0.9 * len(hs))]:.3f}, max {hs[-1]:.3f} units')
    return 0


if __name__ == '__main__':
    sys.exit(main())
