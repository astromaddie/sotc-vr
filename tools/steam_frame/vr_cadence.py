#!/usr/bin/env python3
"""The VR title's cadence measure (round 8): how evenly the eyes show the game camera's motion.

The steadiness file (SOTC_VR_STEADY) has a "C" line per displayed gameplay frame beside its "S" line:
  C <eye frame> <now s> <period ns> <game frame> <fresh> <game step ms> <game time s>
    <head in the world: pos x y z, forward x y z, up x y z> <game camera in the world: the same nine>
"head in the world" is where the eyes stand in the game's world as they show it: the head's play-space pose taken back
through the levelled game camera. With the head still it moves exactly as the game camera does; a head turn adds to it.

For consecutive display frames: the shown pose's step (angle in degrees, distance in metres) over the display interval,
as a speed. A smoothly moving camera shown evenly has the same speed every display frame. Shown unevenly (60 game frames
on 72 display frames) one display frame in six repeats the last picture and the speed goes 1.2 v, 1.2 v, ..., 0: the
12 Hz beat. Reported, split by head speed (from the S lines) and by how fast the camera moves:
  - the speed's change from one display frame to the next, over the speed (0 when even);
  - the shown pose's distance from the middle of its two neighbours (the judder itself), degrees and millimetres,
    and both as the angle a point 3 m away jumps by;
  - display frames that repeat the last game frame while the camera moves.
Then the game camera at its own rate (one sample per new game frame, over the game's own step): the same evenness, to
tell the game camera's own noise from the cadence.

  vr_cadence.py steady.txt [more.txt ...]
"""
import math
import sys


def basis(f, u):
    # rows: right, up, back (orthonormal from forward and up)
    r = (f[1] * u[2] - f[2] * u[1], f[2] * u[0] - f[0] * u[2], f[0] * u[1] - f[1] * u[0])
    n = math.sqrt(sum(x * x for x in r)) or 1.0
    r = tuple(x / n for x in r)
    up = (r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0])
    return (r, up, (-f[0], -f[1], -f[2]))


def rel_angle(a, b):
    # the angle of the rotation from basis a to basis b, degrees (from its axis part and its trace: exact at small angles)
    m = mul_t(b, a)
    w = (m[2][1] - m[1][2], m[0][2] - m[2][0], m[1][0] - m[0][1])
    sn = 0.5 * math.sqrt(sum(x * x for x in w))
    cs = 0.5 * (m[0][0] + m[1][1] + m[2][2] - 1.0)
    return math.degrees(math.atan2(sn, cs))


def mul_t(a, b):
    # a x b^T for row bases: the relative rotation as rows
    return tuple(tuple(sum(a[i][k] * b[j][k] for k in range(3)) for j in range(3)) for i in range(3))


def dist(p, q):
    return math.sqrt(sum((p[i] - q[i]) ** 2 for i in range(3)))


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p * len(v)))] if v else 0.0


def mean(v):
    return sum(v) / len(v) if v else 0.0


def load(path):
    rows, speed = [], {}
    for line in open(path):
        f = line.split()
        if not f:
            continue
        if f[0] == 'S' and len(f) >= 5:
            speed[int(f[1])] = float(f[4])
        elif f[0] == 'C' and len(f) >= 26:
            v = [float(x) for x in f[8:26]]
            rows.append(dict(i=int(f[1]), t=float(f[2]), g=int(f[4]), fresh=int(f[5]), dt=float(f[6]) / 1e3, gt=float(f[7]),
                             hp=tuple(v[0:3]), hb=basis(v[3:6], v[6:9]), cp=tuple(v[9:12]), cb=basis(v[12:15], v[15:18])))
    for r in rows:
        r['head'] = speed.get(r['i'], 0.0)
    return rows


def analyse(rows, title):
    print(f'### {title}')
    print()
    # display frames: three consecutive eye frames a, b, c (the steps a to b and b to c)
    groups = {}
    disp, fresh = [], 0
    for a, b, c in zip(rows, rows[1:], rows[2:]):
        if b['i'] != a['i'] + 1 or c['i'] != b['i'] + 1 or not (a['t'] < b['t'] < c['t']):
            continue
        dt0, dt1 = b['t'] - a['t'], c['t'] - b['t']
        disp.append(dt1)
        fresh += 1 if c['g'] != b['g'] else 0
        cw = (rel_angle(a['cb'], b['cb']) + rel_angle(b['cb'], c['cb'])) / (dt0 + dt1)
        cv = (dist(a['cp'], b['cp']) + dist(b['cp'], c['cp'])) / (dt0 + dt1)
        cam = max(cw / 20.0, cv / 2.0)  # 20 deg/s or 2 m/s is "1"
        band = 'camera still' if cam < 0.05 else ('camera slow' if cam < 0.5 else 'camera moving')
        head = 'head still' if c['head'] < 5 else ('head fast' if c['head'] > 100 else 'head turning')
        w0, w1 = rel_angle(a['hb'], b['hb']) / dt0, rel_angle(b['hb'], c['hb']) / dt1
        v0, v1 = dist(a['hp'], b['hp']) / dt0, dist(b['hp'], c['hp']) / dt1
        # the judder: b against the middle of a and c = half the change of the per-frame step
        jang = 0.5 * rel_angle(mul_t(c['hb'], b['hb']), mul_t(b['hb'], a['hb']))
        jpos = 0.5 * math.sqrt(sum(((c['hp'][i] - b['hp'][i]) - (b['hp'][i] - a['hp'][i])) ** 2 for i in range(3)))
        g = groups.setdefault((head, band), dict(n=0, w=[], v=[], dw=[], dv=[], jang=[], jpos=[], j3=[], rep=0))
        g['n'] += 1
        g['w'].append(w1)
        g['v'].append(v1)
        if (w1 + w0) > 1.0:
            g['dw'].append(abs(w1 - w0) / ((w1 + w0) / 2))
        if (v1 + v0) > 0.05:
            g['dv'].append(abs(v1 - v0) / ((v1 + v0) / 2))
        g['jang'].append(jang)
        g['jpos'].append(jpos * 1e3)
        g['j3'].append(jang + math.degrees(jpos / 3.0))
        if c['g'] == b['g'] and band != 'camera still':
            g['rep'] += 1
    print('| Head | Camera | Display frames | Shown turn / move (deg/s, m/s) | Speed change frame to frame (turn, move) | '
          'Judder mean / 95th (deg, mm) | As a point 3 m off jumps (deg, mean / 95th / max) | Repeats while moving |')
    print('| --- | --- | --- | --- | --- | --- | --- | --- |')
    for head in ('head still', 'head turning', 'head fast'):
        for band in ('camera still', 'camera slow', 'camera moving'):
            g = groups.get((head, band))
            if not g or g['n'] < 20:
                continue
            print(f"| {head[5:]} | {band[7:]} | {g['n']} | {mean(g['w']):.1f}, {mean(g['v']):.2f} | "
                  f"{mean(g['dw']) * 100:.0f}%, {mean(g['dv']) * 100:.0f}% | "
                  f"{mean(g['jang']):.3f} / {pct(g['jang'], 0.95):.3f}, {mean(g['jpos']):.2f} / {pct(g['jpos'], 0.95):.2f} | "
                  f"{mean(g['j3']):.3f} / {pct(g['j3'], 0.95):.3f} / {max(g['j3']):.3f} | {g['rep']} ({100.0 * g['rep'] / g['n']:.1f}%) |")
    print()
    # the game camera at its own rate: one sample per new game frame, over the game's own step
    games = [r for a, r in zip(rows, rows[1:]) if r['g'] != a['g']]
    gs = []
    for a, b in zip(games, games[1:]):
        if b['g'] != a['g'] + 1 or b['dt'] <= 0:
            gs.append(None)
            continue
        gs.append(dict(dt=b['dt'], w=rel_angle(a['cb'], b['cb']) / b['dt'], v=dist(a['cp'], b['cp']) / b['dt'], rel=mul_t(b['cb'], a['cb']),
                       p=(a['cp'], b['cp'])))
    dw, dv, jang, moving, dts = [], [], [], 0, []
    for s0, s1 in zip(gs, gs[1:]):
        if not s0 or not s1:
            continue
        dts.append(s1['dt'])
        cam = max((s1['w'] + s0['w']) / 2 / 20.0, (s1['v'] + s0['v']) / 2 / 2.0)
        if cam < 0.5:
            continue
        moving += 1
        if s1['w'] + s0['w'] > 1.0:
            dw.append(abs(s1['w'] - s0['w']) / ((s1['w'] + s0['w']) / 2))
        if s1['v'] + s0['v'] > 0.05:
            dv.append(abs(s1['v'] - s0['v']) / ((s1['v'] + s0['v']) / 2))
    if dts:
        hist = {}
        for d in dts:
            k = round(d * 1e3, 1)
            hist[k] = hist.get(k, 0) + 1
        top = sorted(hist.items(), key=lambda kv: -kv[1])[:4]
        print(f'Game frames: {len(dts)}, the step {mean(dts) * 1e3:.2f} ms mean ({", ".join(f"{k} ms x{n}" for k, n in top)}); '
              f'moving {moving}: the camera\'s speed change game frame to game frame {mean(dw) * 100:.0f}% turning, {mean(dv) * 100:.0f}% moving.')
    if disp:
        print(f'Display frames: {len(disp)}, the interval {mean(disp) * 1e3:.2f} ms mean, a new game frame in {100.0 * fresh / len(disp):.1f}% of them.')
    print()


for path in sys.argv[1:]:
    analyse(load(path), path)
