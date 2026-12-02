// Host checks for the VR cinema's stereo fit (native_vr_cinema.h, cine 2026-12-02).
//   c++ -std=c++17 -O1 -I PS2Recomp/ps2xRuntime/include tools/steam_frame/vr_cinema_check.cpp -o /tmp/vr_cinema_check && /tmp/vr_cinema_check
#include "runtime/native_vr_cinema.h"

#include <cstdio>

using namespace native_vr;

static int g_fail = 0;
static void check(bool ok, const char *what)
{
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    g_fail += ok ? 0 : 1;
}
static bool near(float a, float b, float e = 1e-3f) { return std::fabs(a - b) <= e; }

// Where a point at (x, z) lands in a cinema eye's NDC: the camera moved b along x, the picture shifted so the
// convergence distance sits still (the same steps as cinemaEyeMatrix: x_clip = fx (x - b) + shift w, w = z).
static float eyeNdc(float x, float z, float fx, float half, float conv, int side)
{
    const float b = half * (side == 0 ? -1.0f : 1.0f);
    const float shift = b * fx / conv;
    return (fx * (x - b) + shift * z) / z;
}

int main()
{
    const CinemaLimits l;
    const float fx = 1.6f;
    // The formula against the eyes' own projection: a point straight ahead at depth z.
    for (float z : {0.5f, 1.0f, 3.0f, 10.0f, 200.0f})
    {
        const float h = 0.02f, c = 1.5f;
        const float ndc = eyeNdc(0.1f, z, fx, h, c, 1) - eyeNdc(0.1f, z, fx, h, c, 0);
        const float deg = std::atan(0.5f * ndc * l.screenWidth / l.screenDistance) * 57.29578f;
        char what[96];
        std::snprintf(what, sizeof what, "disparity at %.1f units matches the eyes' projection (%.3f deg)", z, deg);
        check(near(deg, cinemaDisparityDeg(h, c, z, fx, l), 1e-4f), what);
    }
    check(near(cinemaDisparityDeg(0.032f, 3.0f, 3.0f, fx, l), 0.0f), "the convergence distance sits on the screen");

    // A close-up: the old fixed stereo puts the face well in front of the screen; the fit converges on it and keeps
    // the nearest and furthest content inside the limits.
    std::vector<float> d;
    std::vector<uint8_t> mid;
    for (int i = 0; i < 1536; ++i)
    {
        const int gx = i % 48, gy = i / 48;
        const bool m = gx > 12 && gx < 36 && gy > 8 && gy < 24;
        d.push_back(m ? 0.8f + 0.002f * (i % 50) : 4.0f + 0.01f * (i % 300));
        mid.push_back(m ? 1 : 0);
    }
    const CinemaDepth close = cinemaDepthFrom(d.data(), mid.data(), d.size());
    float h = 0, c = 0;
    check(close.valid && !close.farIsSky && close.nearUnits < 0.81f && close.subjectUnits < 0.9f && close.farUnits > 6.5f, "a close-up's depth");
    check(cinemaDisparityDeg(0.032f, 3.0f, close.nearUnits, fx, l) < -1.5f, "the fixed stereo puts a close-up well in front");
    check(cinemaTarget(close, fx, l, h, c), "a close-up has a target");
    check(near(c, close.subjectUnits) && h > 0.0f && h <= 0.032f, "converged on the subject, separation cut");
    check(cinemaDisparityDeg(h, c, close.nearUnits, fx, l) >= -0.4001f && cinemaDisparityDeg(h, c, close.farUnits, fx, l) <= 1.0001f,
          "the close-up's nearest and furthest inside the limits");

    // A wide shot with sky: no nearer than the screen, so it stays the fixed stereo (32 mm at 3 units) if that fits.
    std::vector<float> w(1536);
    for (int i = 0; i < 1536; ++i)
        w[i] = i < 600 ? INFINITY : 4.0f + 0.05f * (i % 500);
    const CinemaDepth wide = cinemaDepthFrom(w.data(), nullptr, w.size());
    check(wide.valid && wide.farIsSky, "a wide shot's sky");
    check(cinemaTarget(wide, 1.0f, l, h, c) && near(c, 3.0f) && near(h, 0.032f), "a wide shot keeps the fixed stereo");
    check(cinemaDisparityDeg(h, c, INFINITY, 1.0f, l) <= 1.0001f, "its sky inside the limit");
    // A long lens (big fx) on a far wide shot: the separation comes down so the far content stays inside 1 degree.
    check(cinemaTarget(wide, 6.0f, l, h, c) && near(c, 3.0f) && h < 0.032f && cinemaDisparityDeg(h, c, INFINITY, 6.0f, l) <= 1.0001f,
          "a long lens cuts the separation");

    // Over time: a new shot is flat until its depth is read, then snaps; within a shot it eases; a dolly in cuts at once.
    CinemaStereo st;
    st.update(1, nullptr, fx, l, 0.014f);
    check(st.half == 0.0f, "a new shot is flat until its depth is read");
    st.update(1, &close, fx, l, 0.014f);
    cinemaTarget(close, fx, l, h, c);
    check(near(st.half, h, 1e-5f) && near(st.convergence(), c, 1e-3f), "then it snaps to its target");
    st.update(1, &wide, fx, l, 0.014f);
    std::printf("eased: %.4f units at %.3f (from %.4f at %.3f), sky %.3f deg\n", st.half, st.convergence(), h, c, cinemaDisparityDeg(st.half, st.convergence(), INFINITY, fx, l));
    check(st.convergence() > c && st.convergence() < 3.0f && cinemaDisparityDeg(st.half, st.convergence(), INFINITY, fx, l) <= 1.001f,
          "within a shot it eases toward a new target, inside the limits all the way");
    const float before = st.half;
    CinemaDepth dolly = close;
    dolly.nearUnits = 0.3f;
    st.update(1, &dolly, fx, l, 0.014f);
    check(st.half < before && cinemaDisparityDeg(st.half, st.convergence(), 0.3f, fx, l) >= -0.401f, "a dolly in cuts the separation at once");
    st.update(2, nullptr, fx, l, 0.014f);
    check(st.half == 0.0f, "a cut starts flat");
    st.update(2, &wide, fx, l, 0.014f);
    cinemaTarget(wide, fx, l, h, c);
    check(near(st.half, h, 1e-5f) && near(st.convergence(), 3.0f), "and snaps to the new shot");

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "all passed", g_fail);
    return g_fail ? 1 : 0;
}
