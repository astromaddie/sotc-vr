#pragma once

// The VR cinema's stereo, fitted to each shot (cine, 2026-12-02). Plain maths with no renderer or OpenXR in it, so
// tools/steam_frame/vr_cinema_check.cpp checks it on the host.
//
// The cinema's eyes are the game camera moved h game units to each side along its x, with the picture shifted so
// that what lies C units off lands on the screen in both (native_vr::cinemaEyeMatrix). A point at depth z then sits
// 2 h fx (1/C - 1/z) apart in NDC (right minus left; fx the game projection's x scale), negative in front of the
// screen. The picture spans the cinema screen's width W at its distance D, so at the viewer that's
// atan(0.5 x ndc x W / D).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace native_vr
{
    struct CinemaDepth
    {
        float nearUnits = 0, subjectUnits = 0, farUnits = 0; // game units along the camera's forward
        bool farIsSky = false, valid = false;
        uint32_t samples = 0;
    };
    // Linear depths (the sky, nothing drawn, as +inf; 0 or less: not a sample) and which lie in the picture's middle:
    // the nearest content (2nd percentile: a stray edge doesn't count), the subject (the middle's median) and the
    // furthest (98th percentile, or the sky when more than 2% of the samples are sky).
    inline CinemaDepth cinemaDepthFrom(const float *depths, const uint8_t *central, size_t count)
    {
        CinemaDepth out;
        std::vector<float> all, middle;
        all.reserve(count);
        size_t sky = 0;
        for (size_t i = 0; i < count; ++i)
        {
            const float z = depths[i];
            if (!(z > 0.0f))
                continue;
            if (!std::isfinite(z))
            {
                ++sky;
                continue;
            }
            all.push_back(z);
            if (central && central[i])
                middle.push_back(z);
        }
        out.samples = static_cast<uint32_t>(all.size() + sky);
        if (all.size() < 8)
            return out;
        std::sort(all.begin(), all.end());
        std::sort(middle.begin(), middle.end());
        auto at = [](const std::vector<float> &v, float q) { return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<float>(v.size())))]; };
        out.nearUnits = at(all, 0.02f);
        out.subjectUnits = middle.size() >= 8 ? at(middle, 0.5f) : at(all, 0.5f);
        out.farUnits = at(all, 0.98f);
        out.farIsSky = sky * 50 > out.samples;
        out.valid = true;
        return out;
    }

    struct CinemaLimits
    {
        float screenWidth = 3.6f, screenDistance = 3.0f; // the cinema screen (m)
        float maxHalf = 0.032f;        // half the eye separation at most (game units): the fixed cinema's
        float farConvergence = 3.0f;   // converged no further than this (game units): the fixed cinema's, so wide shots look as before
        float crossedDeg = 0.4f;       // the nearest content at most this far in front of the screen, at the viewer
        float uncrossedDeg = 1.0f;     // the furthest at most this far behind it
    };

    // A point at `depth` (inf: the sky) at the viewer, degrees: positive behind the screen.
    inline float cinemaDisparityDeg(float half, float convergence, float depth, float fx, const CinemaLimits &l)
    {
        const float inverse = std::isfinite(depth) && depth > 0.0f ? 1.0f / depth : 0.0f;
        const float ndc = 2.0f * half * std::fabs(fx) * (1.0f / convergence - inverse);
        return std::atan(0.5f * ndc * l.screenWidth / l.screenDistance) * 57.29578f;
    }

    // The largest half separation, at most h, that keeps a depth range inside the limits at vergence v (1 / C).
    inline float cinemaFit(float h, float v, const CinemaDepth &d, float fx, const CinemaLimits &l)
    {
        const float gain = 0.5f * 2.0f * std::fabs(fx) * l.screenWidth / l.screenDistance; // radians (small) per unit of h (1/C - 1/z)
        const float crossed = 1.0f / d.nearUnits - v;
        const float uncrossed = v - (d.farIsSky ? 0.0f : 1.0f / d.farUnits);
        // atan(g x) <= a  <=>  g x <= tan(a)
        if (crossed > 0.0f)
            h = std::min(h, std::tan(l.crossedDeg / 57.29578f) / (gain * crossed));
        if (uncrossed > 0.0f)
            h = std::min(h, std::tan(l.uncrossedDeg / 57.29578f) / (gain * uncrossed));
        return std::max(h, 0.0f);
    }

    // One shot's target: converged on the subject but never further than farConvergence, the separation cut until the
    // nearest and furthest content stay inside the limits.
    inline bool cinemaTarget(const CinemaDepth &d, float fx, const CinemaLimits &l, float &half, float &convergence)
    {
        if (!d.valid || !(d.nearUnits > 0.0f) || !(d.subjectUnits > 0.0f) || !(d.farUnits > 0.0f) || !std::isfinite(fx) || std::fabs(fx) < 1e-6f)
            return false;
        convergence = std::clamp(std::min(d.subjectUnits, l.farConvergence), 0.01f, 1e5f);
        half = cinemaFit(l.maxHalf, 1.0f / convergence, d, fx, l);
        return std::isfinite(half) && std::isfinite(convergence);
    }

    // The cinema's stereo over time, one step per drawn cinema frame. A new shot starts flat (no separation) until its
    // own depth is read, then snaps to it; within a shot it eases toward the target over about 0.4 s, but never holds
    // more depth than the limits allow for the depth it has now (a dolly in cuts it at once).
    struct CinemaStereo
    {
        uint64_t shot = ~0ull;
        bool measured = false;
        float half = 0.0f, vergence = 1.0f / 3.0f;
        float convergence() const { return vergence > 0.0f ? 1.0f / vergence : 1e5f; }
        void update(uint64_t shotId, const CinemaDepth *d, float fx, const CinemaLimits &l, float seconds)
        {
            float h = 0.0f, c = 0.0f;
            const bool target = d && cinemaTarget(*d, fx, l, h, c);
            if (shotId != shot)
            {
                shot = shotId;
                measured = false;
                half = 0.0f;
                vergence = 1.0f / l.farConvergence;
            }
            if (!target)
                return;
            if (!measured)
            {
                half = h, vergence = 1.0f / c, measured = true;
                return;
            }
            const float a = 1.0f - std::exp(-std::clamp(seconds, 0.0f, 0.2f) / 0.4f);
            half += (h - half) * a;
            vergence += (1.0f / c - vergence) * a;
            half = std::min(half, cinemaFit(half, vergence, *d, fx, l) * 1.0001f);
        }
    };
}
