#!/usr/bin/env python3
"""The VR cinema's cadence and stereo from a steadiness file's K lines (SOTC_VR_STEADY, cine 2026-12-02).

    vr_cine.py steady.txt

Each K line is one drawn cinema frame: the eye frame, its time, the game frame, the game camera in the game's world
(place and forward), the projection's x scale, the shot and the stereo it was drawn with. A display frame without a K
line showed the picture before it again. Within a shot, a step (one display frame to the next) is the camera's
travel plus its turn (degrees x 0.05 units per degree); a repeated step is one under a fifth of its neighbours' mean
while those move, a jump one over 1.5 times it. The spread is the steps' coefficient of variation over 12 display frames (median), 0 for an even
motion. Cuts (a new shot) are left out.
"""
import math
import statistics
import sys


def main(path):
    rows = []
    for line in open(path, errors="replace"):
        if not line.startswith("K "):
            continue
        p = line.split()
        try:
            rows.append(dict(i=int(p[1]), t=float(p[2]), gf=int(p[3]), fresh=int(p[4]), dt=float(p[5]),
                             pos=tuple(map(float, p[7:10])), fwd=tuple(map(float, p[10:13])), fx=float(p[13]),
                             shot=int(p[14]), half=float(p[15]), conv=float(p[16])))
        except (IndexError, ValueError):
            pass
    if len(rows) < 3:
        print("no cinema frames")
        return
    # one entry per display frame: a missing eye frame repeats the picture before it
    frames = []
    for a, b in zip(rows, rows[1:]):
        frames.append(a)
        for _ in range(max(0, min(b["i"] - a["i"] - 1, 4))):
            frames.append(dict(a, i=None))
    frames.append(rows[-1])
    steps = []
    for a, b in zip(frames, frames[1:]):
        d = math.dist(a["pos"], b["pos"])
        dot = max(-1.0, min(1.0, sum(x * y for x, y in zip(a["fwd"], b["fwd"]))))
        turn = math.degrees(math.acos(dot))
        # a cut: a new shot with the camera far off (the shot ids alone also count the cinema's own cut calls)
        if a["shot"] != b["shot"] and (d > 3.0 or turn > 20.0):
            steps.append(None)
            continue
        steps.append(d + 0.05 * turn)
    moving = repeated = jumped = 0
    for k in range(1, len(steps) - 1):
        s, l, r = steps[k], steps[k - 1], steps[k + 1]
        if s is None or l is None or r is None:
            continue
        m = 0.5 * (l + r)
        if m < 0.002:
            continue
        moving += 1
        if s < 0.2 * m:
            repeated += 1
        if s > 1.5 * m:
            jumped += 1
    cvs = []
    for k in range(0, len(steps) - 12, 6):
        w = steps[k:k + 12]
        if any(s is None for s in w):
            continue
        mean = statistics.fmean(w)
        if mean < 0.002:
            continue
        cvs.append(statistics.pstdev(w) / mean)
    shots = sorted({r["shot"] for r in rows})
    gaps = sum(1 for f in frames if f["i"] is None)
    same = sum(1 for a, b in zip(rows, rows[1:]) if a["gf"] == b["gf"] and a["shot"] == b["shot"])
    span = rows[-1]["t"] - rows[0]["t"]
    print(f"cinema: {len(rows)} drawn frames over {len(frames)} display frames ({span:.1f} s), {len(shots)} shots, "
          f"{gaps} display frames without a new picture, {same} drawn twice from the same game frame")
    if moving:
        print(f"moving: {repeated} repeated steps of {moving} ({100.0 * repeated / moving:.1f}%), "
              f"{jumped} over 1.5 times their neighbours ({100.0 * jumped / moving:.1f}%), "
              f"step spread median {statistics.median(cvs) if cvs else float('nan'):.3f} over {len(cvs)} windows")
    dts = [r["dt"] for r in rows if r["dt"] > 0]
    if dts:
        long_ = sum(1 for x in dts if x > 1.5 * statistics.median(dts))
        print(f"game step: median {statistics.median(dts):.2f} ms, {long_} of {len(dts)} over 1.5 times it")
    halves = [r["half"] for r in rows]
    print(f"half separation: min {1e3 * min(halves):.1f} mm, median {1e3 * statistics.median(halves):.1f} mm, max {1e3 * max(halves):.1f} mm "
          f"(game units x 1000); flat frames {sum(1 for h in halves if h == 0.0)}")


if __name__ == "__main__":
    main(sys.argv[1])
