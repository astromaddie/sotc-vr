#!/usr/bin/env python3
"""The VR title's steadiness measure (SOTC_VR_STEADY) as a table.

Each line of the file is one displayed gameplay frame:
  S <eye frame> <game frame> <fresh> <head deg/s> <points>  L mean p95 max  R mean p95 max  L-stale mean p95 max  R-stale ...
"stale" is the same picture drawn with the last eye frame's matrices: what a picture made earlier and shown without
reprojection would be off by. Split by head speed (still under 5 deg/s, turning, fast over 100) and by whether a new
game frame came that display frame.

  vr_steady.py steady.txt
"""
import sys


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p * len(v)))] if v else 0.0


rows = []
for line in open(sys.argv[1]):
    f = line.split()
    if len(f) < 18 or f[0] != 'S' or int(f[5]) == 0:
        continue
    rows.append((int(f[3]), float(f[4]), [float(x) for x in f[6:18]]))

groups = {}
for fresh, speed, v in rows:
    band = 'still' if speed < 5 else ('fast' if speed > 100 else 'turning')
    for key in ((band, 'all'), (band, 'fresh' if fresh else 'repeated')):
        groups.setdefault(key, []).append(v)

print('| Head | Game frame | Eye frames | Error mean / 95th / max (deg) | Stale picture mean / 95th / max (deg) |')
print('| --- | --- | --- | --- | --- |')
for band in ('still', 'turning', 'fast'):
    for kind in ('all', 'fresh', 'repeated'):
        g = groups.get((band, kind))
        if not g:
            continue
        err = [x for v in g for x in (v[0], v[3])]
        errmax = [x for v in g for x in (v[2], v[5])]
        st = [x for v in g for x in (v[6], v[9])]
        stmax = [x for v in g for x in (v[8], v[11])]
        print(f'| {band} | {kind} | {len(g)} | {sum(err) / len(err):.3f} / {pct(err, 0.95):.3f} / {max(errmax):.3f} | '
              f'{sum(st) / len(st):.3f} / {pct(st, 0.95):.3f} / {max(stmax):.3f} |')
