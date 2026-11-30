#!/usr/bin/env python3
"""The VR title's display-frame ring (round 9): what changes from one display frame to the next, read from vr-ring.txt.

The eye loop keeps a record per display frame (native_vr.h, RingRec) and appends them to SOTC_VR_RING, by default
~/.local/share/SotCFrameVR/vr-ring.txt: xrWaitFrame's display time and period, when the wait returned, the time the
views were located for and the head there, the game frame held and the one the submitted picture shows (with its game
step and the levelled game camera as the eyes show it), the head pose and display time the picture was drawn for, what
xrEndFrame was given, the swapchain images, the release and end times, and whether the frame's GPU work was done by
the next frame's wait (Vulkan).

For each window (a vibration bench segment, or 10 s without the bench) it reports, for every series, its mean, spread
and period-2 part: the series against (-1)^frame, which reads a for a steady +-a alternation and about spread/sqrt(n)
for noise. A period-2 part over four times that noise floor is flagged ALT. Series:
  wait      the interval between the waits' returns (ms)
  dstep     the display time's step off the period (ms); missed frames counted apart
  lead      the display time ahead of the wait's return (ms)
  margin    the submitted display time ahead of xrEndFrame's return (ms)
  release   the submitted display time ahead of the release (ms)
  gstep     the game step of the frame shown (ms), and the shown game time's step against the display's (ms)
  lag       the newest game frame held minus the one shown
  cam       the shown camera's jump off the middle of its neighbours (mm, and deg for its forward)
  head      the submitted head's jump off the middle of its neighbours (mm, deg)
  drawn     the drawn pose against the submitted one (deg) and the drawn display time against the submitted (ms)
and the repeated and skipped game frames, the swapchain image order and the GPU check.

  vr_ring.py vr-ring.txt [--window 10] [--csv out.csv]
"""
import math
import sys


def qdeg(a, b):
    """The angle between two head poses from the quaternions' components: exactly 0 for the same numbers."""
    d = math.sqrt(min(sum((x - y) ** 2 for x, y in zip(a, b)), sum((x + y) ** 2 for x, y in zip(a, b))))
    return math.degrees(4 * math.asin(min(1.0, d / 2)))


def qfwd(q):
    x, y, z, w = q
    # (0, 0, -1) rotated by q
    return (-(2 * (x * z + w * y)), -(2 * (y * z - w * x)), -(1 - 2 * (x * x + y * y)))


class P2:
    def __init__(self):
        self.v = []

    def add(self, val, idx):
        self.v.append((val, idx))

    def stats(self):
        n = len(self.v)
        if n == 0:
            return None
        m = sum(a for a, _ in self.v) / n
        sd = math.sqrt(max(0.0, sum((a - m) ** 2 for a, _ in self.v) / n))
        alt = abs(sum((a - m) * (-1 if i & 1 else 1) for a, i in self.v)) / n
        floor = sd / math.sqrt(n) if n > 1 else 0.0
        return n, m, sd, alt, floor


class P2V:
    """A vector series' jump off the middle of its neighbours: its size, and its period-2 part."""

    def __init__(self):
        self.v = []

    def add(self, e, idx):
        self.v.append((e, idx))

    def stats(self):
        n = len(self.v)
        if n == 0:
            return None
        mags = [math.sqrt(sum(c * c for c in e)) for e, _ in self.v]
        m = sum(mags) / n
        s = [0.0, 0.0, 0.0]
        for e, i in self.v:
            sg = -1 if i & 1 else 1
            for k in range(3):
                s[k] += sg * e[k]
        alt = math.sqrt(sum(c * c for c in s)) / n
        sd = math.sqrt(sum(x * x for x in mags) / n)
        return n, m, sd, alt, sd / math.sqrt(n) if n > 1 else 0.0


def parse(path):
    cols = None
    recs = []
    for line in open(path):
        if line.startswith('#ring'):
            cols = line.split()[2:]
            continue
        if not line.startswith('R '):
            continue
        f = line.split()[1:]
        if len(f) < 50:
            continue
        r = {}
        r['index'] = int(f[0])
        r['seg'] = int(f[1])
        r['scene'] = int(f[2])
        fl = f[3]
        for k, name in enumerate(['submit', 'render', 'focused', 'paced', 'ahead', 'drawn', 'fresh']):
            r[name] = fl[k] == '1'
        it = iter(f[4:])
        nx = lambda: next(it)
        r['tWait'] = int(nx()); r['D'] = int(nx()); r['period'] = int(nx()); r['nowXr'] = int(nx()); r['locFor'] = int(nx())
        r['locQ'] = [float(nx()) for _ in range(4)]; r['locP'] = [float(nx()) for _ in range(3)]
        r['picked'] = int(nx()); r['shownValid'] = nx() == '1'; r['shown'] = int(nx()); r['dtMs'] = float(nx()); r['gameTime'] = float(nx())
        r['cam'] = [float(nx()) for _ in range(6)]
        r['drawnQ'] = [float(nx()) for _ in range(4)]; r['drawnP'] = [float(nx()) for _ in range(3)]
        r['drawnFor'] = int(nx()); r['subD'] = int(nx())
        r['subQ'] = [float(nx()) for _ in range(4)]; r['subP'] = [float(nx()) for _ in range(3)]
        r['img'] = (int(nx()), int(nx()))
        r['tRelease'] = int(nx()); r['tEnd'] = int(nx()); r['nowXrEnd'] = int(nx()); r['fenceMs'] = float(nx()); r['ready'] = int(nx())
        r['drawnXr'] = int(next(it, '1')) == 1
        recs.append(r)
    return recs


def windows(recs, span):
    if any(r['seg'] >= 0 for r in recs):
        out, cur, key = [], [], None
        for r in recs:
            k = r['seg']
            if k != key and cur:
                out.append((key, cur))
                cur = []
            key = k
            cur.append(r)
        if cur:
            out.append((key, cur))
        return [('segment %d' % k, w) for k, w in out]
    out, cur, t0 = [], [], None
    for r in recs:
        t = r['tWait'] * 1e-9 if r['tWait'] else None
        if t is None:
            continue
        if t0 is None:
            t0 = t
        if t - t0 >= span and cur:
            out.append(('%.0f s' % (cur[0]['tWait'] * 1e-9 - recs[0]['tWait'] * 1e-9), cur))
            cur, t0 = [], t
        cur.append(r)
    if cur:
        out.append(('%.0f s' % (cur[0]['tWait'] * 1e-9 - recs[0]['tWait'] * 1e-9), cur))
    return out


def analyse(w):
    S = {k: P2() for k in ('wait', 'dstep', 'lead', 'margin', 'release', 'gstep', 'gtime', 'lag', 'drawnDeg', 'drawnMs', 'fence')}
    V = {k: P2V() for k in ('cam', 'camTurn', 'head', 'headTurn')}
    c = dict(n=len(w), play=0, missed=0, repeats=0, skips=0, ready=0, readyN=0, imgBad=0, mism=0, cuts=0)
    for i, r in enumerate(w):
        p = w[i - 1] if i > 0 and w[i - 1]['index'] + 1 == r['index'] else None
        n = w[i + 1] if i + 1 < len(w) and w[i + 1]['index'] == r['index'] + 1 else None
        idx = r['index']
        if r['ready'] >= 0:
            c['readyN'] += 1
            c['ready'] += r['ready']
        xr = r['submit'] and r['nowXr'] != 0  # a real frame: its display times are XR time
        off = r['nowXr'] - r['tWait'] if xr and r['tWait'] else None  # XR time minus the steady clock
        if p and r['tWait'] and p['tWait']:
            if r['period'] and r['tWait'] - p['tWait'] < 1.5 * r['period']:  # (stalls apart)
                S['wait'].add((r['tWait'] - p['tWait']) * 1e-6, idx)
            if r['D'] and p['D'] and r['period']:
                if r['D'] - p['D'] > 1.5 * r['period']:
                    c['missed'] += 1
                else:
                    S['dstep'].add((r['D'] - p['D'] - r['period']) * 1e-6, idx)
        if xr and r['D']:
            S['lead'].add((r['D'] - r['nowXr']) * 1e-6, idx)
        if xr and r['subD'] and r['nowXrEnd']:
            S['margin'].add((r['subD'] - r['nowXrEnd']) * 1e-6, idx)
        if r['subD'] and off is not None and r['tRelease']:
            S['release'].add((r['subD'] - (r['tRelease'] + off)) * 1e-6, idx)
        if r['fenceMs'] > 0:
            S['fence'].add(r['fenceMs'], idx)
        if p and p['img'] != (0, 0) and r['img'] != (0, 0):
            if r['img'][0] == p['img'][0]:
                c['imgBad'] += 1
        if r['scene'] != 0 or not r['drawn'] or not r['shownValid']:
            continue
        c['play'] += 1
        S['gstep'].add(r['dtMs'], idx)
        S['lag'].add(r['picked'] - r['shown'], idx)
        d = qdeg(r['drawnQ'], r['subQ'])
        S['drawnDeg'].add(d, idx)
        # times on one clock only (a forced run's own-clock frames are on the steady clock)
        ms = (r['subD'] - r['drawnFor']) * 1e-6 if r['subD'] and r['drawnFor'] and r['drawnXr'] == r['submit'] else 0.0
        if r['drawnXr'] == r['submit']:
            S['drawnMs'].add(ms, idx)
        c['mism'] += d > 0.01 or abs(ms) > 0.5
        pv = p and p['scene'] == 0 and p['drawn'] and p['shownValid']
        if pv:
            if r['shown'] == p['shown']:
                c['repeats'] += 1
            elif r['shown'] > p['shown'] + 1:
                c['skips'] += 1
            if r['subD'] and p['subD'] and r['submit'] == p['submit']:
                S['gtime'].add(((r['gameTime'] - p['gameTime']) - (r['subD'] - p['subD']) * 1e-9) * 1e3, idx)
        if not (pv and n and n['scene'] == 0 and n['drawn'] and n['shownValid']):
            continue
        e = [(r['cam'][k] - 0.5 * (p['cam'][k] + n['cam'][k])) * 1e3 for k in range(3)]
        t = [math.degrees(r['cam'][3 + k] - 0.5 * (p['cam'][3 + k] + n['cam'][3 + k])) for k in range(3)]
        if math.sqrt(sum(x * x for x in e)) > 200 or math.sqrt(sum(x * x for x in t)) > 5:
            c['cuts'] += 1  # a camera cut, not a jump
            continue
        V['cam'].add(e, idx)
        V['camTurn'].add(t, idx)
        V['head'].add([(r['subP'][k] - 0.5 * (p['subP'][k] + n['subP'][k])) * 1e3 for k in range(3)], idx)
        f0, f1, f2 = qfwd(p['subQ']), qfwd(r['subQ']), qfwd(n['subQ'])
        V['headTurn'].add([math.degrees(f1[k] - 0.5 * (f0[k] + f2[k])) for k in range(3)], idx)
    return S, V, c


def fmt(st, unit, digits=2):
    if not st:
        return '-'
    n, m, sd, alt, floor = st
    flag = ' ALT' if n > 20 and alt > 4 * floor and alt > 1e-9 else ''
    return f'{m:.{digits}f} sd {sd:.{digits}f} p2 {alt:.{digits}f}{unit}{flag}'


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 1
    span = 10.0
    csv = None
    paths = []
    i = 0
    while i < len(args):
        if args[i] == '--window':
            span = float(args[i + 1]); i += 2
        elif args[i] == '--csv':
            csv = args[i + 1]; i += 2
        else:
            paths.append(args[i]); i += 1
    recs = []
    for p in paths:
        recs += parse(p)
    if not recs:
        print('no records')
        return 1
    rows = []
    for name, w in windows(recs, span):
        S, V, c = analyse(w)
        gpu = f'{100.0 * c["ready"] / c["readyN"]:.1f}%' if c['readyN'] else 'unknown'
        print(f'== {name}: {c["n"]} display frames, gameplay {c["play"]}, missed {c["missed"]}, repeats {c["repeats"]}, skips {c["skips"]}, '
              f'camera cuts {c["cuts"]}, the same swapchain image twice running {c["imgBad"]}, drawn vs submitted off {c["mism"]}, '
              f'GPU done by the next wait {gpu}')
        for k, u, d in (('wait', ' ms', 2), ('dstep', ' ms', 3), ('lead', ' ms', 2), ('margin', ' ms', 2), ('release', ' ms', 2), ('fence', ' ms', 2),
                        ('gstep', ' ms', 2), ('gtime', ' ms', 2), ('lag', '', 2), ('drawnDeg', ' deg', 3), ('drawnMs', ' ms', 2)):
            print(f'   {k:9s} {fmt(S[k].stats(), u, d)}')
        for k, u, d in (('cam', ' mm', 2), ('camTurn', ' deg', 3), ('head', ' mm', 2), ('headTurn', ' deg', 3)):
            print(f'   {k:9s} {fmt(V[k].stats(), u, d)}')
        st = V['cam'].stats()
        if st:
            print(f'   a point 3 m off jumps {math.degrees(math.atan(st[1] / 3000.0)):.3f} deg on average from the camera\'s travel, '
                  f'its period-2 part {math.degrees(math.atan(st[3] / 3000.0)):.3f} deg')
        rows.append((name, S, V, c))
    if csv:
        with open(csv, 'w') as fo:
            keys = ['wait', 'dstep', 'lead', 'margin', 'release', 'fence', 'gstep', 'gtime', 'lag', 'drawnDeg', 'drawnMs']
            vk = ['cam', 'camTurn', 'head', 'headTurn']
            fo.write('window,frames,gameplay,missed,repeats,skips,' + ','.join(f'{k}_mean,{k}_sd,{k}_p2' for k in keys + vk) + '\n')
            for name, S, V, c in rows:
                vals = []
                for k in keys:
                    st = S[k].stats()
                    vals += [st[1], st[2], st[3]] if st else ['', '', '']
                for k in vk:
                    st = V[k].stats()
                    vals += [st[1], st[2], st[3]] if st else ['', '', '']
                fo.write(f'{name},{c["n"]},{c["play"]},{c["missed"]},{c["repeats"]},{c["skips"]},' + ','.join(str(v) for v in vals) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
