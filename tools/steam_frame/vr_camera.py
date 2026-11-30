#!/usr/bin/env python3
"""The game camera as the eyes show it, display frame by display frame (cam1 round), from vr-ring.txt.

Reads the ring log's shown camera (the levelled camera the eyes stand at, after the calmer camera when that's on) and,
from cam1 on, the game's own levelled camera and the frame's cut (0 none, 1 glided, 2 faded), for gameplay display
frames that follow another gameplay frame. For each of the two cameras:
  step   its travel from one display frame to the next (game units; a unit is a metre at world_scale 1)
  turn   its heading change from one display frame to the next (degrees)
  jerk   the travel's and the turn's change from one display frame to the next (the swing the wearer sees)
with mean, 95th, 99th and max, and the display frames that jump over 0.2 units or 5 degrees. A faded cut's own frame
is under black, so it's counted apart. Then how far the shown camera sits from the game's (the smoothing's lag), as a
distance and as time at the camera's speed.

  vr_camera.py vr-ring.txt [--from S] [--to S] [--list]
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vr_ring import parse  # noqa: E402


def ang(a, b):
    # atan2(|a x b|, a . b): exact for small angles (acos of the logged 5-digit vectors reads 0.2 degrees of noise)
    c = (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])
    return math.degrees(math.atan2(math.sqrt(sum(x * x for x in c)), sum(x * y for x, y in zip(a, b))))


def dist(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def pct(v, q):
    if not v:
        return 0.0
    s = sorted(v)
    return s[min(len(s) - 1, int(q * len(s)))]


def stats(name, v, unit, d=3):
    if not v:
        return f'   {name:10s} -'
    return f'   {name:10s} mean {sum(v) / len(v):.{d}f}  95th {pct(v, 0.95):.{d}f}  99th {pct(v, 0.99):.{d}f}  max {max(v):.{d}f}{unit}'


def extras(paths):
    """index -> (raw position, raw forward, cut) from the cam1 columns after drawnXr."""
    out = {}
    for p in paths:
        for line in open(p):
            if not line.startswith('R '):
                continue
            f = line.split()[1:]
            if len(f) >= 58:
                out[int(f[0])] = ([float(x) for x in f[51:54]], [float(x) for x in f[54:57]], int(f[57]))
    return out


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 1
    t_from, t_to, listing, paths = None, None, False, []
    i = 0
    while i < len(args):
        if args[i] == '--from':
            t_from = float(args[i + 1]); i += 2
        elif args[i] == '--to':
            t_to = float(args[i + 1]); i += 2
        elif args[i] == '--list':
            listing = True; i += 1
        else:
            paths.append(args[i]); i += 1
    recs = []
    for p in paths:
        recs += parse(p)
    if not recs:
        print('no records')
        return 1
    ex = extras(paths)
    t0 = next((r['tWait'] for r in recs if r['tWait']), 0)
    play = []
    for r in recs:
        t = (r['tWait'] - t0) * 1e-9 if r['tWait'] else 0.0
        ok = r['scene'] == 0 and r['drawn'] and r['shownValid'] and (t_from is None or t >= t_from) and (t_to is None or t <= t_to)
        play.append((t, r) if ok else None)
    cuts = {1: [], 2: []}
    for e in play:
        if e and e[1]['index'] in ex and ex[e[1]['index']][2]:
            cuts[ex[e[1]['index']][2]].append(e)
    print(f'gameplay display frames {sum(1 for e in play if e)}; the calmer camera\'s cuts: glided {len(cuts[1])}, faded {len(cuts[2])}'
          + ('' if ex else ' (no cam1 columns: the shown camera is the game\'s)'))
    for series in (('shown', 'game') if ex else ('shown',)):
        step, turn, jstep, jturn, jumps, hidden = [], [], [], [], [], []
        prev = None
        for e in play:
            if e is None:
                prev = None
                continue
            t, r = e
            if series == 'shown':
                pos, fwd = r['cam'][:3], r['cam'][3:]
            else:
                if r['index'] not in ex:
                    prev = None
                    continue
                pos, fwd = ex[r['index']][:2]
            cut = ex.get(r['index'], (0, 0, 0))[2]
            if prev and prev[0] + 1 == r['index']:
                s, a = dist(pos, prev[1]), ang(fwd, prev[2])
                if series == 'shown' and cut == 2:
                    hidden.append((t, s, a))  # under the fade's black
                else:
                    step.append(s)
                    turn.append(a)
                    if prev[3] is not None:
                        jstep.append(abs(s - prev[3][0]))
                        jturn.append(abs(a - prev[3][1]))
                    if s > 0.2 or a > 5.0:
                        jumps.append((t, s, a, r['index'], r['shown'], prev[4]))
                prev = (r['index'], pos, fwd, (s, a), r['shown'])
            else:
                prev = (r['index'], pos, fwd, None, r['shown'])
        print(f'== {series} camera: {len(jumps)} display frames jump over 0.2 units or 5 degrees' + (f', {len(hidden)} under a fade' if hidden else ''))
        print(stats('step', step, ' units', 4))
        print(stats('turn', turn, ' deg', 3))
        print(stats('step jerk', jstep, ' units', 4))
        print(stats('turn jerk', jturn, ' deg', 3))
        if listing:
            for t, s, a, idx, gf, pgf in jumps:
                print(f'     {t:7.2f} s  display frame {idx}  game frame {pgf} -> {gf}  travel {s:.3f}  turn {a:.2f}')
            for t, s, a in hidden:
                print(f'     {t:7.2f} s  under the fade: travel {s:.3f}  turn {a:.2f}')
    if ex:
        # how far behind the shown camera runs: its distance from the game's, and that as time at the game camera's speed
        off, offA, lagT, lagTY = [], [], [], []
        prev = None
        for e in play:
            if e is None or e[1]['index'] not in ex:
                prev = None
                continue
            t, r = e
            rp, rf, cut = ex[r['index']]
            d, a = dist(r['cam'][:3], rp), ang(r['cam'][3:], rf)
            off.append(d)
            offA.append(a)
            if prev and prev[0] + 1 == r['index'] and r['shown'] != prev[3]:
                dt = (r['tWait'] - prev[4]) * 1e-9
                v, w = dist(rp, prev[1]) / dt if dt > 0 else 0, ang(rf, prev[2]) / dt if dt > 0 else 0
                if v > 1.0 and d < 1.0:
                    lagT.append(d / v * 1e3)
                if w > 20.0 and a < 10.0:
                    lagTY.append(a / w * 1e3)
            prev = (r['index'], rp, rf, r['shown'], r['tWait'])
        print('== the shown camera against the game\'s')
        print(stats('offset', off, ' units', 4))
        print(stats('turned', offA, ' deg', 3))
        print(stats('lag (move)', lagT, ' ms (moving over 1 unit/s)', 1))
        print(stats('lag (turn)', lagTY, ' ms (turning over 20 deg/s)', 1))
    return 0


if __name__ == '__main__':
    sys.exit(main())
