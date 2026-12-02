// The Steam Frame VR title's OpenXR side (runtime/native_vr.h): the session on the native renderer's own GL context
// (XR_KHR_opengl_enable, the GLX binding: the renderer's hidden GLFW window is a GLX context on Zink), the eye
// swapchains, the frame loop's waits, the head's pose, recentring, the controllers as the game's pad, the focus
// pause and the eye maths. The GL backend's render thread drives it (native_renderer_gl.cpp, vrLoop) and draws the
// eyes itself from the newest recorded frame. docs/VR_ARCHITECTURE.md has the whole design.

#include "runtime/native_vr.h"

#if defined(PS2X_VR)

#define XR_NO_PROTOTYPES 1
#include <openxr/openxr.h>
#include <openxr/openxr_platform_defines.h>
#if defined(PS2X_VK)
#include <GL/glcorearb.h>
#define VKGL_NO_MACROS
#include "native_vkgl.h" // SOTC_VK=1: the session on the Vulkan renderer's device (XR_KHR_vulkan_enable2)
#endif

#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace native_vr
{
    namespace
    {
        constexpr double kPi = 3.14159265358979323846;
        double nowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        double threadS()
        {
            timespec t{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
            return t.tv_sec + t.tv_nsec * 1e-9;
        }
        const char *env(const char *key)
        {
            const char *v = std::getenv(key);
            return (v && *v) ? v : nullptr;
        }
        float envF(const char *key, float fallback)
        {
            const char *v = env(key);
            return v ? static_cast<float>(std::atof(v)) : fallback;
        }
        bool envB(const char *key, bool fallback)
        {
            const char *v = env(key);
            return v ? (std::atoi(v) != 0 || std::strcmp(v, "true") == 0 || std::strcmp(v, "on") == 0) : fallback;
        }

        // ---- small maths (column-major 4x4, row-major 3x3) ----
        void quatRotate(const float q[4], const float v[3], float out[3])
        {
            // v' = q v q*
            const float x = q[0], y = q[1], z = q[2], w = q[3];
            const float tx = 2.0f * (y * v[2] - z * v[1]), ty = 2.0f * (z * v[0] - x * v[2]), tz = 2.0f * (x * v[1] - y * v[0]);
            out[0] = v[0] + w * tx + (y * tz - z * ty);
            out[1] = v[1] + w * ty + (z * tx - x * tz);
            out[2] = v[2] + w * tz + (x * ty - y * tx);
        }
        void quatMul(const float a[4], const float b[4], float out[4])
        {
            const float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
            const float y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
            const float z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
            const float w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
            out[0] = x, out[1] = y, out[2] = z, out[3] = w;
        }
        void quatYaw(float yaw, float q[4]) { q[0] = 0, q[1] = std::sin(yaw * 0.5f), q[2] = 0, q[3] = std::cos(yaw * 0.5f); }
        float yawOf(const float q[4])
        {
            // the forward (-z) projected onto the floor
            const float f[3] = {0, 0, -1};
            float d[3];
            quatRotate(q, f, d);
            return std::atan2(-d[0], -d[2]);
        }
        float pitchOf(const float q[4])
        {
            const float f[3] = {0, 0, -1};
            float d[3];
            quatRotate(q, f, d);
            return std::asin(std::clamp(d[1], -1.0f, 1.0f));
        }
        bool invert4(const float m[16], float out[16])
        {
            float inv[16];
            inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
            inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
            inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
            inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
            inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
            inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
            inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
            inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
            inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
            inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
            inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
            inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
            inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
            inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
            inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
            inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
            double det = static_cast<double>(m[0]) * inv[0] + static_cast<double>(m[1]) * inv[4] + static_cast<double>(m[2]) * inv[8] + static_cast<double>(m[3]) * inv[12];
            if (!(std::fabs(det) > 1e-30))
                return false;
            const float r = static_cast<float>(1.0 / det);
            for (int i = 0; i < 16; ++i)
                out[i] = inv[i] * r;
            return true;
        }
        bool invert3(const float m[9], float out[9])
        {
            const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
            const double A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
            const double det = a * A + b * B + c * C;
            if (!(std::fabs(det) > 1e-30))
                return false;
            const double r = 1.0 / det;
            out[0] = static_cast<float>(A * r), out[1] = static_cast<float>(-(b * i - c * h) * r), out[2] = static_cast<float>((b * f - c * e) * r);
            out[3] = static_cast<float>(B * r), out[4] = static_cast<float>((a * i - c * g) * r), out[5] = static_cast<float>(-(a * f - c * d) * r);
            out[6] = static_cast<float>(C * r), out[7] = static_cast<float>(-(a * h - b * g) * r), out[8] = static_cast<float>((a * e - b * d) * r);
            return true;
        }
        void mul4(const float a[16], const float b[16], float out[16])
        {
            float r[16];
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k)
                {
                    float s = 0.0f;
                    for (int j = 0; j < 4; ++j)
                        s += a[j * 4 + k] * b[c * 4 + j];
                    r[c * 4 + k] = s;
                }
            std::memcpy(out, r, sizeof(r));
        }
        // The eye's projection from its fov (the four angles): x_c = (2 x + (r + l) d) / (r - l) with d = -z, w = d.
        void fovProjection(const float fov[4], float P[16])
        {
            const float l = std::tan(fov[0]), r = std::tan(fov[1]), u = std::tan(fov[2]), d = std::tan(fov[3]);
            std::memset(P, 0, sizeof(float) * 16);
            P[0] = 2.0f / (r - l);
            P[8] = (r + l) / (r - l);
            P[5] = 2.0f / (u - d);
            P[9] = (u + d) / (u - d);
            P[11] = -1.0f; // w = -z
            P[10] = -1.0f; // z row = w row (the backend takes depth from w)
        }
    }

    // ---------------------------------------------------------------- settings
    const Settings &settings()
    {
        static const Settings s = []
        {
            Settings v;
            v.worldScale = std::clamp(envF("SOTC_VR_WORLD_SCALE", 1.0f), 0.1f, 10.0f);
            v.headTranslation = std::clamp(envF("SOTC_VR_HEAD_TRANSLATION", 1.0f), 0.0f, 2.0f);
            v.levelPitch = envB("SOTC_VR_LEVEL_PITCH", true);
            v.hudDistance = std::clamp(envF("SOTC_VR_HUD_DISTANCE", 1.5f), 0.5f, 10.0f);
            v.hudFovDeg = std::clamp(envF("SOTC_VR_HUD_FOV", 50.0f), 20.0f, 100.0f);
            v.cinemaDistance = std::clamp(envF("SOTC_VR_CINEMA_DISTANCE", 3.0f), 1.0f, 20.0f);
            v.cinemaWidth = std::clamp(envF("SOTC_VR_CINEMA_WIDTH", 3.6f), 0.5f, 30.0f);
            if (const char *c = env("SOTC_VR_CUTSCENES"))
                v.cinema = std::strcmp(c, "immersive") != 0;
            v.cinemaAdapt = envB("SOTC_VR_CINEMA_ADAPT", true);
            v.cinemaHalf = std::clamp(envF("SOTC_VR_CINEMA_SEPARATION", 0.032f), 0.0f, 0.2f);
            v.cinemaCrossed = std::clamp(envF("SOTC_VR_CINEMA_CROSSED", 0.4f), 0.0f, 5.0f);
            v.cinemaUncrossed = std::clamp(envF("SOTC_VR_CINEMA_UNCROSSED", 1.0f), 0.0f, 5.0f);
            v.cinemaBarRows = std::clamp(envF("SOTC_VR_CINEMA_BAR_ROWS", 0.15f), 0.0f, 0.4f);
            v.cineDump = std::max(0, std::atoi(env("SOTC_VR_CINE_DUMP") ? env("SOTC_VR_CINE_DUMP") : "0"));
            v.cineAB = envB("SOTC_VR_CINE_AB", false);
            v.eyeSize = static_cast<uint32_t>(std::max(0, std::atoi(env("SOTC_VR_EYE_SIZE") ? env("SOTC_VR_EYE_SIZE") : "0")));
            v.hudScale = std::clamp(envF("SOTC_VR_HUD_SCALE", 2.0f), 1.0f, 4.0f);
            v.forceRender = envB("SOTC_VR_FORCE_RENDER", false);
            v.headPath = v.forceRender && envB("SOTC_VR_HEAD_PATH", false);
            v.diagYaw = envF("SOTC_VR_DIAG_YAW", 0.0f);
            v.diagPitch = envF("SOTC_VR_DIAG_PITCH", 0.0f);
            v.forceHz = std::clamp(envF("SOTC_VR_FORCE_HZ", 72.0f), 0.0f, 144.0f);
            v.dumpEvery = std::max(0, std::atoi(env("SOTC_VR_DUMP_EVERY") ? env("SOTC_VR_DUMP_EVERY") : "0"));
            v.dumpDir = env("SOTC_VR_DUMP_DIR");
            v.steady = env("SOTC_VR_STEADY");
            if (const char *e = env("SOTC_VR_EYE"))
                v.eyeMode = std::strcmp(e, "identity") == 0 ? EyeMode::Identity : EyeMode::Gameplay;
            v.runSeconds = envF("SOTC_RUN_SECONDS", 0.0f);
            if (const char *c = env("SOTC_VR_CULL"))
                v.cullHead = std::strcmp(c, "game") != 0;
            v.cullMarginDeg = std::clamp(envF("SOTC_VR_CULL_MARGIN", 15.0f), 0.0f, 40.0f);
            v.foveation = std::clamp(std::atoi(env("SOTC_VR_FOVEATION") ? env("SOTC_VR_FOVEATION") : "0"), 0, 3);
            v.gazeFoveation = envB("SOTC_VR_GAZE_FOVEATION", true);
            if (const char *e = env("SOTC_VR_FOVEATION_EYES"))
                v.foveationEyes = std::strcmp(e, "left") == 0 ? 1 : std::strcmp(e, "right") == 0 ? 2 : 3;
            v.sameEyes = v.forceRender && envB("SOTC_VR_SAME_EYES", false);
            v.pace = envB("SOTC_VR_PACE", true);
            if (const char *c = env("SOTC_VR_CAMERA"))
                v.calmCamera = std::strcmp(c, "game") != 0 && std::strcmp(c, "0") != 0;
            v.cutGlide = std::clamp(envF("SOTC_VR_CUT_GLIDE", 0.25f), 0.0f, 2.0f);
            v.cutFade = std::clamp(envF("SOTC_VR_CUT_FADE", 0.25f), 0.0f, 2.0f);
            v.camMinHz = std::clamp(envF("SOTC_VR_CAMERA_MIN_HZ", 4.0f), 0.1f, 1000.0f);
            v.camBeta = std::clamp(envF("SOTC_VR_CAMERA_BETA", 3.0f), 0.0f, 1000.0f);
            v.camBetaYaw = std::clamp(envF("SOTC_VR_CAMERA_BETA_YAW", 0.15f), 0.0f, 1000.0f);
            v.bodyEvery = std::max(0, std::atoi(env("SOTC_VR_BODY") ? env("SOTC_VR_BODY") : "0"));
            if (const char *c = env("SOTC_VR_CAMERA_OFFSET"))
                std::sscanf(c, "%f,%f,%f,%f", &v.camOffset[0], &v.camOffset[1], &v.camOffset[2], &v.camOffset[3]);
            if (const char *c = env("SOTC_VR_VIEW"))
                v.nearView = std::strcmp(c, "camera") != 0 && std::strcmp(c, "0") != 0;
            v.nearDistance = std::clamp(envF("SOTC_VR_NEAR_DISTANCE", 2.0f), 0.5f, 8.0f);
            v.eyeHeight = std::clamp(envF("SOTC_VR_EYE_HEIGHT", 0.0f), 0.0f, 2.5f);
            v.rideGround = std::clamp(envF("SOTC_VR_RIDE_GROUND", 1.9f), 0.0f, 5.0f);
            v.rideBack = std::clamp(envF("SOTC_VR_RIDE_BACK", 1.2f), 0.0f, 5.0f);
            v.anchorHz = std::clamp(envF("SOTC_VR_NEAR_HZ", 3.0f), 0.1f, 1000.0f);
            v.anchorBeta = std::clamp(envF("SOTC_VR_NEAR_BETA", 1.0f), 0.0f, 1000.0f);
            v.floorHz = std::clamp(envF("SOTC_VR_NEAR_FLOOR_HZ", 1.2f), 0.1f, 1000.0f);
            return v;
        }();
        return s;
    }

    // ---------------------------------------------------------------- the live world scale (int1, render thread)
    namespace
    {
        struct LiveScale
        {
            float s = 1.0f;
            float off[3] = {0, 0, 0}; // metres in the play space: where the shown camera now sits
            double showUntil = -1;
        };
        // near1: the scale and the near view's distance as the game thread reads them (it places the view each frame),
        // the distance's label, and the wearer's eye height (render thread: set at a recentre)
        std::atomic<float> g_scaleNow{1.0f}, g_nearD{2.0f}, g_eyeH{1.6f};
        double g_nearShowUntil = -1, g_scaleShownAt = -1, g_nearShownAt = -1;
        LiveScale &scaleState()
        {
            static LiveScale l = []
            {
                LiveScale v;
                v.s = settings().worldScale;
                g_scaleNow.store(v.s, std::memory_order_relaxed);
                g_nearD.store(settings().nearDistance, std::memory_order_relaxed);
                return v;
            }();
            return l;
        }
        // To s1 about the play-space point `pivot` (the eyes' middle): the game point there stays there.
        void setScale(float s1, const float pivot[3], double now, const char *why)
        {
            LiveScale &l = scaleState();
            if (s1 == l.s)
                return;
            // near1: the near view places itself for the scale every frame (the floor stays under the wearer, Wander D
            // metres off), so its offset stays 0; the camera view keeps the game point between the eyes where it was
            if (!settings().nearView)
                for (int i = 0; i < 3; ++i)
                    l.off[i] = pivot[i] - s1 * (pivot[i] - l.off[i]) / l.s;
            l.s = s1;
            g_scaleNow.store(s1, std::memory_order_relaxed);
            l.showUntil = now + 1.0;
            g_scaleShownAt = now;
            // (in hundredths: printf follows the thread's rounding mode, and the game's threads run with truncation)
            const long c = std::lround(s1 * 100.0f);
            std::fprintf(stderr, "[vr-scale] %ld.%02ld (%s, about %.3f %.3f %.3f, offset %.3f %.3f %.3f)\n", c / 100, c % 100, why, pivot[0], pivot[1], pivot[2], l.off[0], l.off[1],
                         l.off[2]);
        }
        // A step of 0.1 up or down, onto the tenths, kept in 1 to 4.
        float scaleStep(float s, int dir)
        {
            const float t = s * 10.0f;
            const float n = dir > 0 ? std::floor(t + 1e-3f) + 1.0f : std::ceil(t - 1e-3f) - 1.0f;
            return std::clamp(n / 10.0f, 1.0f, 4.0f);
        }
        // near1: the near view's distance, 0.25 m a step onto the quarters, kept in 0.5 to 8 m
        void setNearDistance(float d1, double now, const char *why)
        {
            d1 = std::clamp(d1, 0.5f, 8.0f);
            g_nearShowUntil = now + 1.0;
            g_nearShownAt = now;
            if (d1 == g_nearD.load(std::memory_order_relaxed))
                return;
            g_nearD.store(d1, std::memory_order_relaxed);
            const long c = std::lround(d1 * 100.0f); // (in hundredths, as the scale's)
            std::fprintf(stderr, "[vr-near] %ld.%02ld (%s)\n", c / 100, c % 100, why);
        }
        float nearStep(float d, int dir)
        {
            const float t = d * 4.0f;
            const float n = dir > 0 ? std::floor(t + 1e-3f) + 1.0f : std::ceil(t - 1e-3f) - 1.0f;
            return std::clamp(n / 4.0f, 0.5f, 8.0f);
        }
    }

    float nearDistance() { return g_nearD.load(std::memory_order_relaxed); }
    float eyeHeight() { return g_eyeH.load(std::memory_order_relaxed); }
    bool nearOn()
    {
        static const bool on = enabled() && settings().nearView;
        return on;
    }

    float liveScale(float offset[3])
    {
        const LiveScale &l = scaleState();
        if (offset)
            std::memcpy(offset, l.off, sizeof(l.off));
        return l.s;
    }

    bool scaleLabel(double now, char out[8])
    {
        const LiveScale &l = scaleState();
        if (now < g_nearShowUntil && (g_nearShownAt >= g_scaleShownAt || !(now < l.showUntil)))
        {
            // near1: the distance ("2.0 m", "2.25 m")
            const long c = std::lround(g_nearD.load(std::memory_order_relaxed) * 100.0f);
            if (c % 10 == 0)
                std::snprintf(out, 8, "%ld.%ld m", c / 100, c / 10 % 10);
            else
                std::snprintf(out, 8, "%ld.%02ld m", c / 100, c % 100);
            return true;
        }
        if (!(now < l.showUntil))
            return false;
        const long c = std::lround(l.s * 100.0f); // (in hundredths, as the log)
        if (c % 10 == 0)
            std::snprintf(out, 8, "%ld.%ldx", c / 100, c / 10 % 10);
        else
            std::snprintf(out, 8, "%ld.%02ldx", c / 100, c % 100);
        return true;
    }

    bool enabled()
    {
        static const bool on = []
        {
            const char *v = env("SOTC_VR");
            return v && std::atoi(v) != 0;
        }();
        return on;
    }

    bool testRun()
    {
        const Settings &s = settings();
        return s.forceRender || s.headPath || s.diagYaw != 0.0f || s.diagPitch != 0.0f || env("SOTC_VR_DIAG_YAW_LIST") || env("PS2X_INPUT_SCRIPT") ||
               env("SOTC_RUN_SECONDS");
    }

    // ---------------------------------------------------------------- the frame's camera (game thread)
    namespace
    {
        std::mutex g_camMutex;
        FrameCamera g_cam;
    }
    void noteFrameCamera(const float clip[16], const float view[16], float bars, uint64_t gameFrame, const float *wideInv, float dt, const float *wideT)
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        for (int i = 0; i < 3; ++i)
            g_cam.wideT[i] = wideInv && wideT ? wideT[i] : 0.0f;
        std::memcpy(g_cam.clip, clip, sizeof(g_cam.clip));
        std::memcpy(g_cam.view, view, sizeof(g_cam.view));
        g_cam.bars = bars;
        g_cam.gameFrame = gameFrame;
        g_cam.valid = true;
        g_cam.wide = wideInv != nullptr;
        if (wideInv)
            std::memcpy(g_cam.wideInv, wideInv, sizeof(g_cam.wideInv));
        g_cam.dt = dt;
        g_cam.gameTime += dt > 0.0f && dt < 1.0f ? dt : 0.0f;
    }

    // ---------------------------------------------------------------- the game's pace (round 8)
    namespace
    {
        void (*g_vblankPost)(void *, uint64_t) = nullptr;
        void *g_vblankPostArg = nullptr;
        std::atomic<uint64_t> g_lastDisplayVBlankNs{0}; // the host time of the newest display VBlank posted
        std::atomic<uint64_t> g_displayPeriodNs{0};     // the eye loop's frame interval, smoothed
        std::atomic<int> g_slowDue{0};                  // 60 Hz turns of the VBlank thread owed
        double g_next60 = -1.0;                          // (EE thread) the next 60 Hz tick's time, s
        std::atomic<uint64_t> g_paceVBlanks{0}, g_paceStandby{0}, g_paceSlowDone{0}, g_paceSlowSkipped{0};
        uint64_t steadyNs()
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }
    }
    bool paceOn()
    {
        static const bool on = enabled() && settings().pace;
        return on;
    }
    void setVBlankPoster(void (*post)(void *, uint64_t), void *arg)
    {
        g_vblankPostArg = arg;
        g_vblankPost = post;
    }
    bool displayDrivesVBlank()
    {
        const uint64_t last = g_lastDisplayVBlankNs.load(std::memory_order_relaxed);
        const uint64_t period = g_displayPeriodNs.load(std::memory_order_relaxed);
        // Only while the display runs faster than the game's own 60 Hz (the 60 Hz work takes one turn at most).
        const bool drives = last != 0 && period > 0 && period < 16000000u && steadyNs() < last + 50000000u;
        if (drives)
            g_paceStandby.fetch_add(1, std::memory_order_relaxed);
        return drives;
    }
    void noteVBlank(bool display, uint64_t hostNs)
    {
        // One 60 Hz grid for every guest VBlank, the display's and the 60 Hz one alike: each owes the 60 Hz work of every
        // tick due by then (a display VBlank: by half a display period after it, so each tick is done at the display
        // VBlank nearest it). After a long display frame several are owed; the VBlank thread pays two a turn until
        // they're done, so the count keeps 60 a second over any stretch.
        if (display)
            g_paceVBlanks.fetch_add(1, std::memory_order_relaxed);
        const double t = static_cast<double>(hostNs) * 1e-9;
        const double half = display ? 0.5 * static_cast<double>(g_displayPeriodNs.load(std::memory_order_relaxed)) * 1e-9 : 0.0;
        if (g_next60 < 0.0 || g_next60 < t - 1.0 || g_next60 > t + 0.1)
            g_next60 = std::ceil((t - half) * 60.0) / 60.0; // start, or a gap over a second (a hold): from here
        int due = g_slowDue.load(std::memory_order_relaxed);
        while (g_next60 < t + half)
        {
            due = std::min(90, due + 1);
            g_next60 += 1.0 / 60.0;
        }
        g_slowDue.store(due, std::memory_order_relaxed);
    }
    int takeSlowTicks()
    {
        // at most 2 in one turn: the turn's own and one more (a turn with more owed carries the rest to the next)
        const int d = g_slowDue.load(std::memory_order_relaxed);
        const int take = std::min(d, 2);
        g_slowDue.store(d - take, std::memory_order_relaxed);
        if (take)
            g_paceSlowDone.fetch_add(static_cast<uint64_t>(take), std::memory_order_relaxed);
        else
            g_paceSlowSkipped.fetch_add(1, std::memory_order_relaxed);
        return take;
    }
    void giveBackSlowTick() { g_slowDue.fetch_add(1, std::memory_order_relaxed), g_paceSlowDone.fetch_sub(1, std::memory_order_relaxed); }

    // ---------------------------------------------------------------- the culling view (render thread -> game thread)
    namespace
    {
        std::mutex g_cullMutex;
        float g_cullQuat[4] = {0, 0, 0, 1};
        float g_cullTan[4] = {0, 0, 0, 0};
        bool g_cullValid = false;
        std::atomic<uint64_t> g_gameFrames{0}, g_gameWide{0}, g_gameCpuUs{0};
    }
    bool cullView(float quat[4], float tanSide[4])
    {
        const Settings &s = settings();
        if (!s.cullHead || s.eyeMode != EyeMode::Gameplay)
            return false;
        if (env("SOTC_VR_CULL_AB"))
        {
            // A/B in one forced run: through the diag list once with the game's culling, once with the head's, in turn.
            const char *list = env("SOTC_VR_DIAG_YAW_LIST");
            long items = 1;
            for (const char *p = list; p && *p && *p != ':'; ++p)
                items += *p == ',' ? 1 : 0;
            double into = 0;
            const long turn = diagTurn(nowS(), into);
            if (turn < 0 || (turn / items) % 2 == 0)
                return false;
        }
        std::lock_guard<std::mutex> lock(g_cullMutex);
        if (!g_cullValid)
            return false;
        std::memcpy(quat, g_cullQuat, sizeof(g_cullQuat));
        for (int i = 0; i < 4; ++i)
            tanSide[i] = g_cullTan[i];
        return true;
    }
    void noteGameFrame(double cpuMs, bool wide)
    {
        g_gameFrames.fetch_add(1, std::memory_order_relaxed);
        g_gameWide.fetch_add(wide ? 1u : 0u, std::memory_order_relaxed);
        g_gameCpuUs.fetch_add(static_cast<uint64_t>(std::max(0.0, cpuMs) * 1e3), std::memory_order_relaxed);
    }
    FrameCamera takeFrameCamera()
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        return g_cam;
    }

    // ---------------------------------------------------------------- the eye maths
    namespace
    {
        // cam1: the world's vertical axis, -1 not yet locked; else axis * 2 + (1: it points down in the picture when level)
        std::atomic<int> g_upAxis{-1};
        // The world (game sense) from the canonical camera frame: w = V3^-1 (sign x c - t)
        bool camToWorld(const FrameCamera &cam, const Intrinsics &in, const float c[3], bool point, float out[3])
        {
            float V3[9], Vi[9];
            for (int r = 0; r < 3; ++r)
                for (int k = 0; k < 3; ++k)
                    V3[r * 3 + k] = cam.view[k * 4 + r];
            if (!invert3(V3, Vi))
                return false;
            float q[3];
            for (int r = 0; r < 3; ++r)
                q[r] = in.sign[r] * c[r] - (point ? cam.view[12 + r] : 0.0f);
            for (int r = 0; r < 3; ++r)
                out[r] = Vi[r * 3] * q[0] + Vi[r * 3 + 1] * q[1] + Vi[r * 3 + 2] * q[2];
            return true;
        }
        void shownShift(const FrameCamera &cam, Intrinsics &in);
    }
    Intrinsics intrinsics(const FrameCamera &cam)
    {
        Intrinsics in;
        if (!cam.valid)
            return in;
        float vinv[16], P[16];
        if (!invert4(cam.view, vinv))
            return in;
        mul4(cam.clip, vinv, P); // the projection the clip matrix was made with
        auto at = [&](int r, int c) { return P[c * 4 + r]; };
        // x, y, w rows over camera space (no translation column for a perspective camera)
        const float L[9] = {at(0, 0), at(0, 1), at(0, 2), at(1, 0), at(1, 1), at(1, 2), at(3, 0), at(3, 1), at(3, 2)};
        const float scale = std::max({std::fabs(L[0]), std::fabs(L[4]), std::fabs(L[8]), 1e-6f});
        const float trans = std::max({std::fabs(at(0, 3)), std::fabs(at(1, 3)), std::fabs(at(3, 3))});
        // The camera's own sense: x right where clip x grows, y up where clip y grows, forward where w grows.
        const float sx = L[0] >= 0 ? 1.0f : -1.0f, sy = L[4] >= 0 ? 1.0f : -1.0f, sz = L[8] >= 0 ? -1.0f : 1.0f;
        float LS[9] = {L[0] * sx, L[1] * sy, L[2] * sz, L[3] * sx, L[4] * sy, L[5] * sz, L[6] * sx, L[7] * sy, L[8] * sz};
        float inv[9];
        if (!invert3(LS, inv))
            return in;
        std::memcpy(in.inv, inv, sizeof(inv));
        std::memcpy(in.fwd, LS, sizeof(LS));
        in.sign[0] = sx, in.sign[1] = sy, in.sign[2] = sz;
        // In the canonical sense (x right, y up, z back, depth d = -z): x_c = fx x + cx d
        in.fx = LS[0];
        in.cx = -LS[2];
        in.fy = LS[4];
        in.cy = -LS[5];
        // World up in camera space: the view matrix's column of the world axis that's most vertical in the picture.
        // cam1: locked (axis and sign) once one is seen within 18 degrees of level; before, a camera looking steeply up
        // or down could pick another axis and turn the world 90 degrees round the wearer.
        float best = -1.0f;
        float up[3] = {0, 1, 0};
        const int locked = g_upAxis.load(std::memory_order_relaxed);
        int bestAxis = -1;
        float bestSign = 1.0f;
        for (int axis = 0; axis < 3; ++axis)
        {
            const float c[3] = {cam.view[axis * 4 + 0] * sx, cam.view[axis * 4 + 1] * sy, cam.view[axis * 4 + 2] * sz};
            const float n = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
            if (n < 1e-6f)
                continue;
            if (locked >= 0 ? axis == locked / 2 : std::fabs(c[1] / n) > best)
            {
                best = std::fabs(c[1] / n);
                const float s = locked >= 0 ? ((locked & 1) ? -1.0f : 1.0f) : (c[1] >= 0 ? 1.0f : -1.0f);
                bestAxis = axis, bestSign = s;
                up[0] = s * c[0] / n, up[1] = s * c[1] / n, up[2] = s * c[2] / n;
            }
        }
        if (locked < 0 && bestAxis >= 0 && best > 0.95f)
        {
            int want = -1;
            if (g_upAxis.compare_exchange_strong(want, bestAxis * 2 + (bestSign < 0 ? 1 : 0)))
                std::fprintf(stderr, "[vr] the world's up: axis %d%s (locked)\n", bestAxis, bestSign < 0 ? " down" : "");
        }
        static int logged = 0;
        if (logged < 1 || (trans > 1e-3f * scale && logged < 3))
        {
            ++logged;
            std::fprintf(stderr, "[vr] game camera: fx %.4f fy %.4f cx %.4f cy %.4f (fov %.1f x %.1f deg), w row %.3f %.3f %.3f, translation %.5f (of %.3f), "
                                 "world up in camera %.3f %.3f %.3f\n",
                         in.fx, in.fy, in.cx, in.cy, 2.0 * std::atan(1.0 / std::fabs(in.fx)) * 180.0 / kPi, 2.0 * std::atan(1.0 / std::fabs(in.fy)) * 180.0 / kPi,
                         LS[6], LS[7], LS[8], trans, scale, up[0], up[1], up[2]);
        }
        // The levelled frame: up, and the heading laid flat. cam1: h = (u . up) f - (f . up) u with f = (0, 0, -1) and
        // u = (0, 1, 0) the camera's forward and up: the heading at any pitch (the forward laid flat alone has none
        // looking straight up or down), the same as the forward laid flat when there's no roll.
        const float fu = -up[2];
        float fl[3] = {0.0f, up[2], -up[1]};
        float n = std::sqrt(fl[0] * fl[0] + fl[1] * fl[1] + fl[2] * fl[2]);
        if (n < 1e-3f || !settings().levelPitch)
        {
            const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
            std::memcpy(in.level, id, sizeof(id));
        }
        else
        {
            fl[0] /= n, fl[1] /= n, fl[2] /= n;
            // right = forward x up
            const float r[3] = {fl[1] * up[2] - fl[2] * up[1], fl[2] * up[0] - fl[0] * up[2], fl[0] * up[1] - fl[1] * up[0]};
            const float b[3] = {-fl[0], -fl[1], -fl[2]};
            const float lv[9] = {r[0], r[1], r[2], up[0], up[1], up[2], b[0], b[1], b[2]};
            std::memcpy(in.level, lv, sizeof(lv));
        }
        in.pitchDeg = static_cast<float>(std::asin(std::clamp(fu, -1.0f, 1.0f)) * 180.0 / kPi);
        in.rollDeg = static_cast<float>(std::atan2(up[0], up[1]) * 180.0 / kPi);
        if (cam.wide)
        {
            // The frame's draws came through the head's wide camera: their clip x, y and w rows go back to the game
            // camera's through wideInv's x, y, w block (its z column is 0 for a perspective camera: clip z never feeds
            // x, y or w), so canonical camera space = inv x Q x (clip x, y, w) of a wide draw.
            const int idx[3] = {0, 1, 3};
            float Q[9], iq[9];
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    Q[r * 3 + c] = cam.wideInv[idx[c] * 4 + idx[r]];
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    iq[r * 3 + c] = inv[r * 3] * Q[c] + inv[r * 3 + 1] * Q[3 + c] + inv[r * 3 + 2] * Q[6 + c];
            std::memcpy(in.inv, iq, sizeof(iq));
            std::memcpy(in.wideT, cam.wideT, sizeof(in.wideT)); // near1: the culling camera stood at the shown camera
        }
        in.scale = cam.smoothed ? cam.viewScale : 0.0f;
        in.ok = true;
        if (cam.smoothed)
            shownShift(cam, in); // cam1: the eyes stand at the calmer camera
        return in;
    }


    bool levelledPose(const FrameCamera &cam, CamPose &out)
    {
        FrameCamera c = cam;
        c.smoothed = false;
        const Intrinsics in = intrinsics(c);
        if (!in.ok)
            return false;
        const float zero[3] = {0, 0, 0}, f[3] = {-in.level[6], -in.level[7], -in.level[8]}; // the levelled forward (-back) in camera space
        if (!camToWorld(cam, in, zero, true, out.pos) || !camToWorld(cam, in, f, false, out.fwd))
            return false;
        const float n = std::sqrt(out.fwd[0] * out.fwd[0] + out.fwd[1] * out.fwd[1] + out.fwd[2] * out.fwd[2]);
        if (n < 1e-6f)
            return false;
        for (float &v : out.fwd)
            v /= n;
        return true;
    }

    namespace
    {
    void shownShift(const FrameCamera &cam, Intrinsics &in)
    {
        // cam1: the eyes stand at the shown camera. Both levelled frames in the world (right, up, back as columns),
        // then shown = Ls^T (Lg x levelled + pg - ps).
        CamPose g;
        float upW[3];
        const float upC[3] = {in.level[3], in.level[4], in.level[5]};
        if (!levelledPose(cam, g) || !camToWorld(cam, in, upC, false, upW))
            return;
        const float un = std::sqrt(upW[0] * upW[0] + upW[1] * upW[1] + upW[2] * upW[2]);
        if (un < 1e-6f)
            return;
        for (float &v : upW)
            v /= un;
        // the world's handedness against the camera's (the game's sense may flip an axis): right = hand x (fwd x up)
        float rg[3];
        const float rc[3] = {in.level[0], in.level[1], in.level[2]};
        if (!camToWorld(cam, in, rc, false, rg))
            return;
        const float cx[3] = {g.fwd[1] * upW[2] - g.fwd[2] * upW[1], g.fwd[2] * upW[0] - g.fwd[0] * upW[2], g.fwd[0] * upW[1] - g.fwd[1] * upW[0]};
        const float hand = rg[0] * cx[0] + rg[1] * cx[1] + rg[2] * cx[2] >= 0.0f ? 1.0f : -1.0f;
        auto frame = [&](const float fwd[3], float L[9]) // rows: right, up, back (world)
        {
            float f[3] = {fwd[0], fwd[1], fwd[2]};
            const float d = f[0] * upW[0] + f[1] * upW[1] + f[2] * upW[2];
            for (int k = 0; k < 3; ++k)
                f[k] -= d * upW[k];
            const float n = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
            if (n < 1e-6f)
                return false;
            for (float &v : f)
                v /= n;
            const float r[3] = {hand * (f[1] * upW[2] - f[2] * upW[1]), hand * (f[2] * upW[0] - f[0] * upW[2]), hand * (f[0] * upW[1] - f[1] * upW[0])};
            const float l[9] = {r[0], r[1], r[2], upW[0], upW[1], upW[2], -f[0], -f[1], -f[2]};
            std::memcpy(L, l, sizeof(l));
            return true;
        };
        float Lg[9], Ls[9];
        if (!frame(g.fwd, Lg) || !frame(cam.shownFwd, Ls))
            return;
        // shR = Ls Lg^T (rows of Ls, columns of Lg^T: the frames' rows are their axes in the world)
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                in.shR[r * 3 + c] = Ls[r * 3] * Lg[c * 3] + Ls[r * 3 + 1] * Lg[c * 3 + 1] + Ls[r * 3 + 2] * Lg[c * 3 + 2];
        const float d[3] = {g.pos[0] - cam.shownPos[0], g.pos[1] - cam.shownPos[1], g.pos[2] - cam.shownPos[2]};
        for (int r = 0; r < 3; ++r)
            in.shT[r] = Ls[r * 3] * d[0] + Ls[r * 3 + 1] * d[1] + Ls[r * 3 + 2] * d[2];
        return;
    }
    }

    void noteShown(const Shown &shown, const CamPose &raw, const float *player)
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        g_cam.smoothed = shown.on;
        std::memcpy(g_cam.shownPos, shown.on ? shown.pose.pos : raw.pos, sizeof(g_cam.shownPos));
        std::memcpy(g_cam.shownFwd, shown.on ? shown.pose.fwd : raw.fwd, sizeof(g_cam.shownFwd));
        std::memcpy(g_cam.rawPos, raw.pos, sizeof(g_cam.rawPos));
        std::memcpy(g_cam.rawFwd, raw.fwd, sizeof(g_cam.rawFwd));
        g_cam.cut = shown.on ? shown.cut : kCutNone;
        g_cam.viewScale = shown.on ? shown.scale : 0.0f;
        g_cam.hasPlayer = player != nullptr;
        if (player)
            std::memcpy(g_cam.player, player, sizeof(g_cam.player));
    }

    // ---------------------------------------------------------------- the calmer camera (cam1, game thread)
    namespace
    {
        struct Smoother
        {
            bool valid = false;
            uint64_t key = ~0ull;
            Shown last;
            float rawP[3] = {}, rawY = 0; // the game camera's last position and heading (radians)
            float rawV[3] = {}, rawW = 0; // its velocity (units/s, rad/s) over the last step
            float fP[3] = {}, fY = 0;     // the low-passed camera
            float fV[3] = {}, fW = 0;     // the low-pass's speed estimate
            float oP[3] = {}, oY = 0;     // a glide's offset (shown - low-passed) at its start
            float glideT = -1.0f;         // into the glide (s), -1 none
        };
        Smoother g_sm;
        uint64_t g_smGlides = 0, g_smFades = 0, g_smSteps = 0;
        float wrapPi(float a)
        {
            while (a > static_cast<float>(kPi))
                a -= static_cast<float>(2.0 * kPi);
            while (a < -static_cast<float>(kPi))
                a += static_cast<float>(2.0 * kPi);
            return a;
        }
        // The heading about the world's up: the forward's two horizontal components.
        void horizAxes(int &e1, int &e2)
        {
            const int locked = g_upAxis.load(std::memory_order_relaxed);
            const int a = locked >= 0 ? locked / 2 : 1;
            e1 = (a + 1) % 3, e2 = (a + 2) % 3;
        }
        float lowpassAlpha(float hz, float dt)
        {
            const float tau = 1.0f / (2.0f * static_cast<float>(kPi) * hz);
            return 1.0f / (1.0f + tau / dt);
        }
        float glideLeft(const Smoother &m, float glide) // the glide's offset left: 1 at its start, 0 at its end (smoothstep)
        {
            if (m.glideT < 0.0f || glide <= 0.0f)
                return 0.0f;
            const float u = std::min(1.0f, m.glideT / glide);
            return 1.0f - u * u * (3.0f - 2.0f * u);
        }
    }

    Shown smoothCamera(uint64_t key, const CamPose &raw, float dt, bool gameplay)
    {
        Smoother &m = g_sm;
        const Settings &s = settings();
        if (!s.calmCamera || !gameplay)
        {
            m = Smoother{};
            m.key = key;
            return m.last;
        }
        if (m.valid && key == m.key)
            return m.last;
        m.key = key;
        int e1, e2;
        horizAxes(e1, e2);
        const float y = std::atan2(raw.fwd[e1], raw.fwd[e2]);
        if (!(dt > 0.001f && dt < 0.25f))
            dt = 1.0f / 60.0f;
        Shown out;
        out.on = true;
        if (!m.valid)
        {
            m.valid = true;
            std::memcpy(m.rawP, raw.pos, sizeof(m.rawP));
            std::memcpy(m.fP, raw.pos, sizeof(m.fP));
            m.rawY = m.fY = y;
            out.pose = raw;
            m.last = out;
            return out;
        }
        ++g_smSteps;
        // A cut: the camera off its own motion (its last velocity carried over this step) by more than a frame's
        // worth of anything the game's camera does by itself.
        float ep = 0.0f;
        for (int k = 0; k < 3; ++k)
        {
            const float d = raw.pos[k] - (m.rawP[k] + m.rawV[k] * dt);
            ep += d * d;
        }
        ep = std::sqrt(ep);
        const float ey = std::fabs(wrapPi(y - (m.rawY + m.rawW * dt))) * static_cast<float>(180.0 / kPi);
        int cut = kCutNone;
        if (ep > 0.2f || ey > 4.0f)
            cut = (ep > 1.0f || ey > 20.0f || s.cutGlide <= 0.0f) ? kCutFade : kCutGlide; // (a glide's move isn't culled for: kept under 1 unit)
        // what's on show now (the low-passed camera and any glide), before this step
        const float k0 = glideLeft(m, s.cutGlide);
        float shownP[3];
        for (int j = 0; j < 3; ++j)
            shownP[j] = m.fP[j] + m.oP[j] * k0;
        const float shownY = m.fY + m.oY * k0;
        if (cut != kCutNone)
        {
            // the low-pass starts again from the game's camera; a glide carries what was on show in as an offset
            std::memcpy(m.fP, raw.pos, sizeof(m.fP));
            m.fY = y;
            std::memset(m.fV, 0, sizeof(m.fV));
            m.fW = 0.0f;
            std::memset(m.rawV, 0, sizeof(m.rawV));
            m.rawW = 0.0f;
            if (cut == kCutGlide)
            {
                for (int j = 0; j < 3; ++j)
                    m.oP[j] = shownP[j] - raw.pos[j];
                m.oY = wrapPi(shownY - y);
                m.glideT = 0.0f;
                ++g_smGlides;
            }
            else
            {
                std::memset(m.oP, 0, sizeof(m.oP));
                m.oY = 0.0f;
                m.glideT = -1.0f;
                ++g_smFades;
            }
            static int logged = 0;
            if (logged < 60)
                ++logged, std::fprintf(stderr, "[vr-cam] cut (%s): %.2f units and %.1f deg off the camera's own motion, frame key %llu\n",
                                       cut == kCutGlide ? "glide" : "fade", ep, ey, static_cast<unsigned long long>(key));
        }
        else
        {
            for (int k = 0; k < 3; ++k)
                m.rawV[k] = (raw.pos[k] - m.rawP[k]) / dt;
            m.rawW = wrapPi(y - m.rawY) / dt;
            // the speed-adaptive low-pass (a "one euro" filter): its cutoff rises with the camera's speed, so slow
            // swings are damped and travel isn't held back
            const float ad = lowpassAlpha(1.0f, dt);
            float sp = 0.0f;
            for (int k = 0; k < 3; ++k)
            {
                m.fV[k] += ad * ((raw.pos[k] - m.fP[k]) / dt - m.fV[k]);
                sp += m.fV[k] * m.fV[k];
            }
            sp = std::sqrt(sp);
            const float a = lowpassAlpha(s.camMinHz + s.camBeta * sp, dt);
            for (int k = 0; k < 3; ++k)
                m.fP[k] += a * (raw.pos[k] - m.fP[k]);
            m.fW += ad * (wrapPi(y - m.fY) / dt - m.fW);
            const float ay = lowpassAlpha(s.camMinHz + s.camBetaYaw * std::fabs(m.fW) * static_cast<float>(180.0 / kPi), dt);
            m.fY = wrapPi(m.fY + ay * wrapPi(y - m.fY));
            if (m.glideT >= 0.0f)
            {
                m.glideT += dt;
                if (m.glideT >= s.cutGlide)
                    m.glideT = -1.0f;
            }
        }
        std::memcpy(m.rawP, raw.pos, sizeof(m.rawP));
        m.rawY = y;
        const float k1 = glideLeft(m, s.cutGlide);
        const float sy = m.fY + m.oY * k1;
        for (int j = 0; j < 3; ++j)
            out.pose.pos[j] = m.fP[j] + m.oP[j] * k1;
        // the forward from the heading (levelled: nothing along up)
        out.pose.fwd[e1] = std::sin(sy), out.pose.fwd[e2] = std::cos(sy);
        out.pose.fwd[3 - e1 - e2] = 0.0f;
        out.cut = cut;
        m.last = out;
        if (s.camOffset[0] != 0.0f || s.camOffset[1] != 0.0f || s.camOffset[2] != 0.0f || s.camOffset[3] != 0.0f)
        {
            // the culling check (a test): the shown camera held off the game's, in its levelled frame
            const int a = 3 - e1 - e2;
            const float up = (g_upAxis.load(std::memory_order_relaxed) & 1) ? -1.0f : 1.0f;
            float f[3] = {}, rt[3] = {};
            f[e1] = std::sin(sy), f[e2] = std::cos(sy);
            // right = forward x up, with up = up x e_a
            float u[3] = {};
            u[a] = up;
            rt[0] = f[1] * u[2] - f[2] * u[1], rt[1] = f[2] * u[0] - f[0] * u[2], rt[2] = f[0] * u[1] - f[1] * u[0];
            for (int j = 0; j < 3; ++j)
                out.pose.pos[j] += rt[j] * s.camOffset[0] + u[j] * s.camOffset[1] - f[j] * s.camOffset[2];
            const float y2 = sy + s.camOffset[3] * static_cast<float>(kPi / 180.0);
            out.pose.fwd[e1] = std::sin(y2), out.pose.fwd[e2] = std::cos(y2);
            m.last = out;
        }
        if (g_smSteps % 3600u == 0u)
            std::fprintf(stderr, "[vr-cam] %llu steps: cuts glided %llu, faded %llu\n", static_cast<unsigned long long>(g_smSteps),
                         static_cast<unsigned long long>(g_smGlides), static_cast<unsigned long long>(g_smFades));
        return out;
    }

    namespace
    {
        // The world scale a frame's eyes use: the near view's own (offset 0), else the live one and its offset.
        float frameScale(const Intrinsics &in, float off[3])
        {
            if (in.scale > 0.0f)
            {
                off[0] = off[1] = off[2] = 0.0f;
                return in.scale;
            }
            return liveScale(off);
        }
    }

    // ---------------------------------------------------------------- the near view (near1, game thread)
    namespace
    {
        struct Near
        {
            bool valid = false;
            uint64_t key = ~0ull;
            Shown last;
            float rawA[3] = {};       // the last anchor taken (its foot point: the soles, or Agro's ground)
            float aP[3] = {}, aV[3] = {}; // the low-passed anchor and the low-pass's speed estimate (across the ground)
            float floor = 0.0f;       // the low-passed floor (the up axis' coordinate)
            float oP[3] = {};         // a glide's offset (shown - low-passed) at its start
            float glideT = -1.0f;
            bool riding = false;
            int held = 0;             // frames a far-off anchor has been held back
            int missing = 0;          // frames without an anchor the view has held
            float dEff = -1.0f;       // the distance in use (game units)
            float extra = 0.0f;       // riding: the further step back behind Agro, eased (game units)
            uint64_t steps = 0, fades = 0, glides = 0, heldN = 0, limited = 0;
        };
        Near g_nr;
        constexpr float kGlide = 0.5f; // s: a mount, a dismount or a short jump of the anchor glides in over this
    }

    Shown nearView(uint64_t key, const Shown &calm, const CamPose &raw, const float *anchor, bool riding, float dt, bool gameplay)
    {
        Near &m = g_nr;
        const Settings &s = settings();
        if (!nearOn() || !gameplay)
        {
            m = Near{};
            m.key = key;
            return calm;
        }
        if (m.valid && key == m.key)
            return m.last;
        // no anchor (or one far from the game's camera: not him) for a moment: the view holds; for longer it goes back to
        // the camera, under a fade
        const bool far = anchor && (anchor[0] - raw.pos[0]) * (anchor[0] - raw.pos[0]) + (anchor[1] - raw.pos[1]) * (anchor[1] - raw.pos[1]) +
                                           (anchor[2] - raw.pos[2]) * (anchor[2] - raw.pos[2]) > 40.0f * 40.0f;
        if (!anchor || far)
        {
            m.key = key;
            if (m.valid && ++m.missing <= 30)
            {
                m.last.cut = kCutNone;
                return m.last;
            }
            const bool was = m.valid;
            m = Near{};
            m.key = key;
            Shown out = calm;
            if (was)
                out.cut = kCutFade;
            return out;
        }
        m.missing = 0;
        m.key = key;
        int e1, e2;
        horizAxes(e1, e2);
        const int ua = 3 - e1 - e2;
        const float upS = (g_upAxis.load(std::memory_order_relaxed) & 1) ? -1.0f : 1.0f;
        // the heading: the calmer camera's (the game's levelled camera with it off), laid flat
        const CamPose &hp = calm.on ? calm.pose : raw;
        float f[3] = {hp.fwd[0], hp.fwd[1], hp.fwd[2]};
        f[ua] = 0.0f;
        const float fn = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        if (fn < 1e-4f)
            return calm;
        for (float &v : f)
            v /= fn;
        if (!(dt > 0.001f && dt < 0.25f))
            dt = 1.0f / 60.0f;
        const float scale = std::max(0.1f, g_scaleNow.load(std::memory_order_relaxed));
        // the foot point: Wander's place is 0.75 units over his soles (cam1's body measure); riding, Agro's is
        // ride_ground over the ground he stands on
        float a[3] = {anchor[0], anchor[1], anchor[2]};
        a[ua] -= upS * (riding ? s.rideGround : 0.75f);
        int cut = calm.on ? calm.cut : kCutNone;
        ++m.steps;
        bool reset = !m.valid || cut == kCutFade;
        if (!m.valid)
            cut = kCutFade; // (from the camera's place to his: under black)
        if (m.valid && !reset)
        {
            const float d = std::sqrt((a[0] - m.rawA[0]) * (a[0] - m.rawA[0]) + (a[1] - m.rawA[1]) * (a[1] - m.rawA[1]) + (a[2] - m.rawA[2]) * (a[2] - m.rawA[2]));
            if (d > 3.0f)
            {
                // far off its last place in one frame: a stray frame's value (the player's place reads near the
                // world's origin now and then) is held back; one that stays is a real move, under a fade
                if (++m.held <= 8)
                {
                    ++m.heldN;
                    std::memcpy(a, m.rawA, sizeof(a));
                }
                else
                    reset = true, cut = kCutFade, ++m.fades;
            }
            else
            {
                m.held = 0;
                if (riding != m.riding || d > 0.5f)
                {
                    // mounting, dismounting, a short jump of the anchor: what's on show glides over to it
                    const float k0 = m.glideT < 0.0f ? 0.0f : 1.0f - [](float u) { return u * u * (3.0f - 2.0f * u); }(std::min(1.0f, m.glideT / kGlide));
                    float shown[3];
                    for (int j = 0; j < 3; ++j)
                        shown[j] = (j == ua ? m.floor : m.aP[j]) + m.oP[j] * k0;
                    for (int j = 0; j < 3; ++j)
                        m.oP[j] = shown[j] - a[j], m.aP[j] = a[j], m.aV[j] = 0.0f;
                    m.floor = a[ua];
                    m.glideT = 0.0f;
                    ++m.glides;
                }
            }
        }
        m.riding = riding;
        if (reset)
        {
            std::memcpy(m.aP, a, sizeof(m.aP));
            std::memset(m.aV, 0, sizeof(m.aV));
            std::memset(m.oP, 0, sizeof(m.oP));
            m.floor = a[ua];
            m.glideT = -1.0f;
            m.held = 0;
            m.dEff = -1.0f;
            m.valid = true;
        }
        else
        {
            // across the ground: the calmer camera's speed-adaptive low-pass (slow drift damped, travel not held back);
            // the floor: a plain slow low-pass, so a jump barely lifts the wearer and slopes and climbs still carry them
            const float ad = lowpassAlpha(1.0f, dt);
            float sp = 0.0f;
            for (int k : {e1, e2})
            {
                m.aV[k] += ad * ((a[k] - m.aP[k]) / dt - m.aV[k]);
                sp += m.aV[k] * m.aV[k];
            }
            const float al = lowpassAlpha(s.anchorHz + s.anchorBeta * std::sqrt(sp), dt);
            for (int k : {e1, e2})
                m.aP[k] += al * (a[k] - m.aP[k]);
            m.floor += lowpassAlpha(s.floorHz, dt) * (a[ua] - m.floor);
            if (m.glideT >= 0.0f && (m.glideT += dt) >= kGlide)
                m.glideT = -1.0f;
        }
        std::memcpy(m.rawA, a, sizeof(m.rawA));
        const float k1 = m.glideT < 0.0f ? 0.0f : 1.0f - [](float u) { return u * u * (3.0f - 2.0f * u); }(std::min(1.0f, m.glideT / kGlide));
        float A[3];
        for (int j = 0; j < 3; ++j)
            A[j] = (j == ua ? m.floor : m.aP[j]) + m.oP[j] * k1;
        // the distance: metres over the scale, never further back than the game camera is behind the anchor along the
        // heading (the game keeps its camera out of the walls, so the line between them is clear); in fast, out slowly
        // riding, behind the horse rather than inside him: Agro's +0x170 is mid-body, so the view steps back by his half
        // length, eased in and out over about half a second as he's mounted and left
        m.extra = reset ? (riding ? s.rideBack : 0.0f) : m.extra + lowpassAlpha(1.5f, dt) * ((riding ? s.rideBack : 0.0f) - m.extra);
        const float want0 = g_nearD.load(std::memory_order_relaxed) / scale + m.extra;
        const float back = (A[e1] - raw.pos[e1]) * f[e1] + (A[e2] - raw.pos[e2]) * f[e2];
        const float want = std::min(want0, std::max(0.2f, back));
        if (want < want0)
            ++m.limited;
        if (m.dEff < 0.0f)
            m.dEff = want;
        else
            m.dEff += lowpassAlpha(want < m.dEff ? 8.0f : 1.5f, dt) * (want - m.dEff);
        Shown out;
        out.on = true;
        out.cut = cut;
        out.scale = scale;
        for (int j = 0; j < 3; ++j)
            out.pose.pos[j] = A[j] - f[j] * m.dEff;
        out.pose.pos[ua] += upS * g_eyeH.load(std::memory_order_relaxed) / scale;
        std::memcpy(out.pose.fwd, f, sizeof(f));
        // The culling camera: the game hides a model whose bounding sphere the camera stands in (Agro's is big: culled
        // from 2.7 units behind his middle he's left out, his tail alone drawn), so it stands on the same line but at
        // least the game camera's own distance back while he rides and 1.2 units on foot, never further than the camera
        const float cullD = std::max(m.dEff, riding ? std::max(0.2f, back) : std::min(1.2f, std::max(0.2f, back)));
        out.hasCull = true;
        for (int j = 0; j < 3; ++j)
            out.cull[j] = A[j] - f[j] * cullD;
        out.cull[ua] += upS * g_eyeH.load(std::memory_order_relaxed) / scale;
        m.last = out;
        static const int every = std::max(1, std::atoi(env("SOTC_VR_NEAR_LOG") ? env("SOTC_VR_NEAR_LOG") : "1800"));
        if (m.steps == 1 || m.steps % static_cast<uint64_t>(every) == 0u)
            std::fprintf(stderr,
                         "[vr-near] step %llu: %s, anchor %.3f %.3f %.3f floor %.3f, distance %.3f units (want %.3f, camera %.3f back), eyes %.3f units up "
                         "(%.2f m at %.2f), glides %llu, fades %llu, held %llu, limited %llu\n",
                         static_cast<unsigned long long>(m.steps), riding ? "riding" : "on foot", A[0], A[1], A[2], m.floor, m.dEff, want0, back,
                         g_eyeH.load(std::memory_order_relaxed) / scale, g_eyeH.load(std::memory_order_relaxed), scale, static_cast<unsigned long long>(m.glides),
                         static_cast<unsigned long long>(m.fades), static_cast<unsigned long long>(m.heldN), static_cast<unsigned long long>(m.limited));
        return out;
    }

    void eyeMatrix(const Intrinsics &in, const View &eye, int side, EyeMode mode, float G[16])
    {
        std::memset(G, 0, sizeof(float) * 16);
        if (mode == EyeMode::Identity || mode == EyeMode::Cinema)
        {
            cinemaEyeMatrix(in, side, mode == EyeMode::Cinema ? 0.032f : 0.0f, 3.0f, G);
            return;
        }
        // Gameplay: canonical camera -> the levelled game camera frame (the play space, scaled) -> the eye.
        // (int1: the scale and its offset live, as the wearer sets them)
        float off[3];
        const float ws = frameScale(in, off);
        float T[16] = {};
        // eye space = R^T (worldScale x level x q + offset - eyePos)
        float R[9]; // the eye's rotation, rows = its axes in the play space
        {
            const float ex[3] = {1, 0, 0}, ey[3] = {0, 1, 0}, ez[3] = {0, 0, 1};
            float ax[3], ay[3], az[3];
            quatRotate(eye.quat, ex, ax);
            quatRotate(eye.quat, ey, ay);
            quatRotate(eye.quat, ez, az);
            const float r[9] = {ax[0], ax[1], ax[2], ay[0], ay[1], ay[2], az[0], az[1], az[2]};
            std::memcpy(R, r, sizeof(r));
        }
        // cam1: the levelled game camera frame to the shown camera's first (shR, shT; identity without smoothing)
        float SL[9];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                SL[i * 3 + j] = in.shR[i * 3] * in.level[j] + in.shR[i * 3 + 1] * in.level[3 + j] + in.shR[i * 3 + 2] * in.level[6 + j];
        float M[9]; // R x shR x level x scale
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
            {
                float sum = 0.0f;
                for (int k = 0; k < 3; ++k)
                    sum += R[i * 3 + k] * SL[k * 3 + j];
                M[i * 3 + j] = sum * ws;
            }
        float t[3];
        for (int i = 0; i < 3; ++i)
            t[i] = -(R[i * 3 + 0] * (eye.pos[0] - off[0]) + R[i * 3 + 1] * (eye.pos[1] - off[1]) + R[i * 3 + 2] * (eye.pos[2] - off[2])) +
                   ws * (R[i * 3 + 0] * in.shT[0] + R[i * 3 + 1] * in.shT[1] + R[i * 3 + 2] * in.shT[2]);
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 3; ++r)
                T[c * 4 + r] = M[r * 3 + c];
        T[12] = t[0], T[13] = t[1], T[14] = t[2], T[15] = 1.0f;
        float P[16];
        fovProjection(eye.fov, P);
        mul4(P, T, G);
        // cam1: the clip over world_scale, the same picture (x / w, y / w) with w the depth in game units, as at scale 1:
        // the backend's fog, texture LOD, layer 1's near cut (170) and the near plane (0.1) all read w as the game's
        // own depth. (The near plane is then 0.1 game units, 0.1 x world_scale m in the play space.)
        if (ws != 1.0f)
            for (int i = 0; i < 16; ++i)
                G[i] /= ws;
    }

    void cinemaEyeMatrix(const Intrinsics &in, int side, float half, float convergence, float G[16])
    {
        // The game's own projection over canonical camera space (its x, y, w rows exactly: no separation gives back the
        // draw's own clip, the identity gate), from an eye b along x, with the picture shifted so that what lies
        // `convergence` units off sits on the screen: G = shift x Pgame x translate(-b).
        std::memset(G, 0, sizeof(float) * 16);
        const float b = half * (side == 0 ? -1.0f : 1.0f);
        const float shift = b * in.fx / std::max(convergence, 1e-3f);
        const int rows[4] = {0, 1, 2, 2}; // clip rows x, y, z (= w), w from LS's rows x, y, w
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                G[c * 4 + r] = in.fwd[rows[r] * 3 + c] + (r == 0 ? shift * in.fwd[6 + c] : 0.0f);
        for (int r = 0; r < 4; ++r)
            G[12 + r] = -b * G[r]; // translate(-b, 0, 0): column 3 = -b x column 0
    }

    bool cameraPose(const FrameCamera &cam, float pos[3], float fwd[3])
    {
        FrameCamera c = cam;
        c.smoothed = false;
        const Intrinsics in = intrinsics(c);
        if (!in.ok)
            return false;
        const float zero[3] = {0, 0, 0}, f[3] = {0, 0, -1}; // canonical camera space: forward is -z
        if (!camToWorld(cam, in, zero, true, pos) || !camToWorld(cam, in, f, false, fwd))
            return false;
        const float n = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
        if (n < 1e-6f)
            return false;
        for (int i = 0; i < 3; ++i)
            fwd[i] /= n;
        return true;
    }

    CinemaLimits cinemaLimits()
    {
        const Settings &s = settings();
        CinemaLimits l;
        l.screenWidth = s.cinemaWidth, l.screenDistance = s.cinemaDistance;
        l.maxHalf = s.cinemaHalf;
        l.crossedDeg = s.cinemaCrossed, l.uncrossedDeg = s.cinemaUncrossed;
        return l;
    }

    void eyeClip(const float G[16], const Intrinsics &in, const float clip[16], float out[16])
    {
        // CM: rows 0-2 = inv x (clip rows 0, 1, 3), row 3 = (0 0 0 1)
        float CM[16];
        for (int c = 0; c < 4; ++c)
        {
            const float qx = clip[c * 4 + 0], qy = clip[c * 4 + 1], qw = clip[c * 4 + 3];
            CM[c * 4 + 0] = in.inv[0] * qx + in.inv[1] * qy + in.inv[2] * qw;
            CM[c * 4 + 1] = in.inv[3] * qx + in.inv[4] * qy + in.inv[5] * qw;
            CM[c * 4 + 2] = in.inv[6] * qx + in.inv[7] * qy + in.inv[8] * qw;
            CM[c * 4 + 3] = c == 3 ? 1.0f : 0.0f;
        }
        // near1: the draws were culled from the shown camera's place: their fold gives the point less wideT (a
        // vertex's w is 1, so it's column 3's)
        CM[12] += in.wideT[0], CM[13] += in.wideT[1], CM[14] += in.wideT[2];
        mul4(G, CM, out);
    }

    void project(const View &eye, const float p[3], float clip[4])
    {
        const float d[3] = {p[0] - eye.pos[0], p[1] - eye.pos[1], p[2] - eye.pos[2]};
        const float qi[4] = {-eye.quat[0], -eye.quat[1], -eye.quat[2], eye.quat[3]};
        float e[3];
        quatRotate(qi, d, e);
        float P[16];
        fovProjection(eye.fov, P);
        clip[0] = P[0] * e[0] + P[8] * e[2];
        clip[1] = P[5] * e[1] + P[9] * e[2];
        clip[3] = -e[2];
        clip[2] = clip[3];
    }

    float headYaw(const View &v) { return yawOf(v.quat); }

    void steadyStats(const Intrinsics &in, const FrameCamera &cam, const View &eye, const float G[16], const float Gprev[16], const SteadyPoint *pts, int n,
                     double out[6])
    {
        for (int i = 0; i < 6; ++i)
            out[i] = 0.0;
        float cinv[16];
        if (n <= 0 || !in.ok || !invert4(cam.clip, cinv))
            return;
        if (cam.wide)
        {
            // the draws' clip is the wide camera's: back to the game camera's first (clip_game = wideInv x clip_wide)
            float t[16];
            mul4(cinv, cam.wideInv, t);
            std::memcpy(cinv, t, sizeof(t));
        }
        float off[3];
        const float ws = frameScale(in, off);
        const float qi[4] = {-eye.quat[0], -eye.quat[1], -eye.quat[2], eye.quat[3]};
        const float tl = std::tan(eye.fov[0]), tr = std::tan(eye.fov[1]), tu = std::tan(eye.fov[2]), td = std::tan(eye.fov[3]);
        std::vector<double> err[2];
        err[0].reserve(static_cast<size_t>(n));
        err[1].reserve(static_cast<size_t>(n));
        for (int k = 0; k < n; ++k)
        {
            const float *c = pts[k].clip;
            const float v[4] = {pts[k].v[0], pts[k].v[1], pts[k].v[2], 1.0f};
            float clip[4];
            for (int r = 0; r < 4; ++r)
                clip[r] = c[r] * v[0] + c[4 + r] * v[1] + c[8 + r] * v[2] + c[12 + r];
            // Where it belongs: the world point through the camera's full inverse, its view, the levelling, the scale,
            // then into the eye's own frame for the pose the frame is submitted with.
            float wp[4];
            for (int r = 0; r < 4; ++r)
                wp[r] = cinv[r] * clip[0] + cinv[4 + r] * clip[1] + cinv[8 + r] * clip[2] + cinv[12 + r] * clip[3];
            if (std::fabs(wp[3]) < 1e-9f)
                continue;
            for (int r = 0; r < 3; ++r)
                wp[r] /= wp[3];
            float pc[3];
            for (int r = 0; r < 3; ++r)
                pc[r] = (cam.view[r] * wp[0] + cam.view[4 + r] * wp[1] + cam.view[8 + r] * wp[2] + cam.view[12 + r]) * in.sign[r] + in.wideT[r]; // (near1)
            float pl[3], pp[3];
            for (int r = 0; r < 3; ++r)
                pl[r] = in.level[r * 3] * pc[0] + in.level[r * 3 + 1] * pc[1] + in.level[r * 3 + 2] * pc[2];
            for (int r = 0; r < 3; ++r) // (cam1: into the shown camera's frame, on its own path: the frame's camera fields)
                pp[r] = ws * (in.shR[r * 3] * pl[0] + in.shR[r * 3 + 1] * pl[1] + in.shR[r * 3 + 2] * pl[2] + in.shT[r]) + off[r];
            const float d[3] = {pp[0] - eye.pos[0], pp[1] - eye.pos[1], pp[2] - eye.pos[2]};
            float want[3];
            quatRotate(qi, d, want);
            if (want[2] > -0.2f) // behind or at the eye: not shown
                continue;
            const double wn = std::sqrt(static_cast<double>(want[0]) * want[0] + want[1] * want[1] + want[2] * want[2]);
            for (int g = 0; g < 2; ++g)
            {
                // As the eye shows it: the eye path's clip (G x [inv x (x, y, w); 0 0 0 1]), back to a direction by the fov.
                float ec[16];
                eyeClip(g == 0 ? G : Gprev, in, c, ec);
                float e[4];
                for (int r = 0; r < 4; ++r)
                    e[r] = ec[r] * v[0] + ec[4 + r] * v[1] + ec[8 + r] * v[2] + ec[12 + r];
                if (e[3] <= 1e-6f)
                    continue;
                const float nx = e[0] / e[3], ny = e[1] / e[3];
                const float tx = tl + (nx + 1.0f) * 0.5f * (tr - tl), ty = td + (ny + 1.0f) * 0.5f * (tu - td);
                const double sn = std::sqrt(static_cast<double>(tx) * tx + ty * ty + 1.0);
                const double cosang = (tx * want[0] + ty * want[1] - want[2]) / (sn * wn);
                err[g].push_back(std::acos(std::clamp(cosang, -1.0, 1.0)) * 180.0 / kPi);
            }
        }
        for (int g = 0; g < 2; ++g)
        {
            std::vector<double> &e = err[g];
            if (e.empty())
                continue;
            double sum = 0.0;
            for (double x : e)
                sum += x;
            std::sort(e.begin(), e.end());
            out[g * 3 + 0] = sum / static_cast<double>(e.size());
            out[g * 3 + 1] = e[std::min(e.size() - 1, static_cast<size_t>(0.95 * static_cast<double>(e.size())))];
            out[g * 3 + 2] = e.back();
        }
    }

    bool shownPose(const Intrinsics &in, const FrameCamera &cam, const View &head, float headOut[9], float camOut[9])
    {
        // play = s x level x sign x (V3 w + t): back to the world, w = V3^-1 (sign x level^T x play / s - t)
        if (!in.ok)
            return false;
        float V3[9], Vi[9];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                V3[r * 3 + c] = cam.view[c * 4 + r];
        if (!invert3(V3, Vi))
            return false;
        float off[3];
        const float s = frameScale(in, off);
        // (cam1: out of the shown camera's frame first: levelled = shR^T (play / s - shT); int1: the offset off first)
        auto unshift = [&](const float p[3], bool point, float o[3])
        {
            float q[3];
            for (int r = 0; r < 3; ++r)
                q[r] = (p[r] - (point ? off[r] : 0.0f)) / s - (point ? in.shT[r] : 0.0f);
            for (int r = 0; r < 3; ++r)
                o[r] = (in.shR[r] * q[0] + in.shR[3 + r] * q[1] + in.shR[6 + r] * q[2]) * s;
        };
        auto dirToWorld = [&](const float p0[3], float out[3])
        {
            float p[3];
            unshift(p0, false, p);
            float q[3];
            for (int r = 0; r < 3; ++r)
                q[r] = in.sign[r] * (in.level[0 * 3 + r] * p[0] + in.level[1 * 3 + r] * p[1] + in.level[2 * 3 + r] * p[2]) / s;
            for (int r = 0; r < 3; ++r)
                out[r] = Vi[r * 3] * q[0] + Vi[r * 3 + 1] * q[1] + Vi[r * 3 + 2] * q[2];
        };
        auto pointToWorld = [&](const float p0[3], float out[3])
        {
            float p[3];
            unshift(p0, true, p);
            float q[3];
            for (int r = 0; r < 3; ++r)
                q[r] = in.sign[r] * (in.level[0 * 3 + r] * p[0] + in.level[1 * 3 + r] * p[1] + in.level[2 * 3 + r] * p[2]) / s - cam.view[12 + r];
            for (int r = 0; r < 3; ++r)
                out[r] = Vi[r * 3] * q[0] + Vi[r * 3 + 1] * q[1] + Vi[r * 3 + 2] * q[2];
        };
        auto unit = [](float v[3])
        {
            const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (n > 1e-12f)
                v[0] /= n, v[1] /= n, v[2] /= n;
        };
        const float zero[3] = {0, 0, 0}, fwd[3] = {0, 0, -1}, up[3] = {0, 1, 0};
        pointToWorld(zero, camOut);
        dirToWorld(fwd, camOut + 3);
        dirToWorld(up, camOut + 6);
        unit(camOut + 3), unit(camOut + 6);
        float hf[3], hu[3];
        quatRotate(head.quat, fwd, hf);
        quatRotate(head.quat, up, hu);
        pointToWorld(head.pos, headOut);
        dirToWorld(hf, headOut + 3);
        dirToWorld(hu, headOut + 6);
        unit(headOut + 3), unit(headOut + 6);
        return true;
    }

    void cinemaCorners(float yaw, float height, float aspect, float out[4][3])
    {
        const Settings &s = settings();
        const float W = s.cinemaWidth, H = s.cinemaWidth * aspect, D = s.cinemaDistance;
        const float f[3] = {-std::sin(yaw), 0.0f, -std::cos(yaw)}, r[3] = {std::cos(yaw), 0.0f, -std::sin(yaw)};
        const float c[3] = {f[0] * D, height, f[2] * D};
        for (int k = 0; k < 4; ++k)
        {
            const float sxk = (k & 1) ? 0.5f : -0.5f, syk = (k & 2) ? -0.5f : 0.5f;
            for (int i = 0; i < 3; ++i)
                out[k][i] = c[i] + r[i] * W * sxk + (i == 1 ? H * syk : 0.0f);
        }
    }

    void hudCorners(const View &head, float aspect, float out[4][3])
    {
        const Settings &s = settings();
        const float yaw = yawOf(head.quat), pitch = pitchOf(head.quat);
        const float f[3] = {-std::sin(yaw) * std::cos(pitch), std::sin(pitch), -std::cos(yaw) * std::cos(pitch)};
        const float r[3] = {std::cos(yaw), 0.0f, -std::sin(yaw)};
        const float u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
        const float D = s.hudDistance, H = 2.0f * D * std::tan(s.hudFovDeg * 0.5f * static_cast<float>(kPi) / 180.0f), W = H / aspect;
        for (int k = 0; k < 4; ++k)
        {
            const float sxk = (k & 1) ? 0.5f : -0.5f, syk = (k & 2) ? -0.5f : 0.5f;
            for (int i = 0; i < 3; ++i)
                out[k][i] = head.pos[i] + f[i] * D + r[i] * W * sxk + u[i] * H * syk;
        }
    }

    // ---------------------------------------------------------------- OpenXR
    namespace
    {
#define SVR_XR_FUNCS(X)                                                                                                     \
    X(xrEnumerateInstanceExtensionProperties) X(xrCreateInstance) X(xrDestroyInstance) X(xrGetInstanceProperties)           \
    X(xrGetSystem) X(xrGetSystemProperties) X(xrCreateSession) X(xrDestroySession) X(xrCreateReferenceSpace)                \
    X(xrDestroySpace) X(xrEnumerateSwapchainFormats) X(xrEnumerateViewConfigurationViews) X(xrCreateSwapchain)               \
    X(xrDestroySwapchain) X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage)                   \
    X(xrReleaseSwapchainImage) X(xrPollEvent) X(xrBeginSession) X(xrEndSession) X(xrRequestExitSession) X(xrWaitFrame)       \
    X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) X(xrLocateSpace) X(xrResultToString) X(xrStringToPath) X(xrPathToString)   \
    X(xrCreateActionSet) X(xrDestroyActionSet) X(xrCreateAction) X(xrSuggestInteractionProfileBindings)                     \
    X(xrAttachSessionActionSets) X(xrSyncActions) X(xrGetActionStateBoolean) X(xrGetActionStateFloat)                       \
    X(xrGetActionStateVector2f) X(xrApplyHapticFeedback) X(xrGetCurrentInteractionProfile) X(xrGetActionStatePose)            \
    X(xrCreateActionSpace)

        // XR_KHR_opengl_enable's GLX binding and image, laid out as openxr_platform.h has them (without the X11 / GLX
        // headers: the handles are pointers and an XID).
        constexpr XrStructureType kBindingGlx = static_cast<XrStructureType>(1000023001);
        constexpr XrStructureType kImageGl = static_cast<XrStructureType>(1000023004);
        constexpr XrStructureType kReqGl = static_cast<XrStructureType>(1000023005);
        struct BindingGlx
        {
            XrStructureType type;
            const void *next;
            void *xDisplay;
            uint32_t visualid;
            void *glxFBConfig;
            unsigned long glxDrawable;
            void *glxContext;
        };
        struct ImageGl
        {
            XrStructureType type;
            void *next;
            uint32_t image;
        };
        struct ReqGl
        {
            XrStructureType type;
            void *next;
            XrVersion minApiVersionSupported, maxApiVersionSupported;
        };
        typedef XrResult(XRAPI_PTR *PfnGlReq)(XrInstance, XrSystemId, ReqGl *);
        // XR_KHR_vulkan_enable2, laid out as openxr_platform.h has them (the Vulkan handles as pointers)
        struct BindingVk
        {
            XrStructureType type;
            const void *next;
            void *instance, *physicalDevice, *device;
            uint32_t queueFamilyIndex, queueIndex;
        };
        struct ImageVk
        {
            XrStructureType type;
            void *next;
            uint64_t image;
        };
        struct VkInstanceCi
        {
            XrStructureType type;
            const void *next;
            XrSystemId systemId;
            uint64_t createFlags;
            void *pfnGetInstanceProcAddr;
            const void *vulkanCreateInfo;
            const void *vulkanAllocator;
        };
        struct VkDeviceCi
        {
            XrStructureType type;
            const void *next;
            XrSystemId systemId;
            uint64_t createFlags;
            void *pfnGetInstanceProcAddr;
            void *vulkanPhysicalDevice;
            const void *vulkanCreateInfo;
            const void *vulkanAllocator;
        };
        struct VkDeviceGet
        {
            XrStructureType type;
            const void *next;
            XrSystemId systemId;
            void *vulkanInstance;
        };
        typedef XrResult(XRAPI_PTR *PfnVkReq)(XrInstance, XrSystemId, ReqGl *);
        typedef XrResult(XRAPI_PTR *PfnVkInstance)(XrInstance, const VkInstanceCi *, void **, int32_t *);
        typedef XrResult(XRAPI_PTR *PfnVkDevice)(XrInstance, const VkDeviceCi *, void **, int32_t *);
        typedef XrResult(XRAPI_PTR *PfnVkPhys)(XrInstance, const VkDeviceGet *, void **);
        typedef XrResult(XRAPI_PTR *PfnEnumRates)(XrSession, uint32_t, uint32_t *, float *);
        typedef XrResult(XRAPI_PTR *PfnGetRate)(XrSession, float *);

        struct Api
        {
            void *lib = nullptr;
            PFN_xrGetInstanceProcAddr gipa = nullptr;
#define X(name) PFN_##name name = nullptr;
            SVR_XR_FUNCS(X)
#undef X
            PfnGlReq glReq = nullptr;
            PfnVkReq vkReq = nullptr;
            PfnVkInstance vkInstance = nullptr;
            PfnVkDevice vkDevice = nullptr;
            PfnVkPhys vkPhys = nullptr;
            PfnEnumRates enumRates = nullptr;
            PfnGetRate getRate = nullptr;
            XrResult(XRAPI_PTR *convertTimespec)(XrInstance, const struct timespec *, XrTime *) = nullptr; // XR_KHR_convert_timespec_time
        } a;

        struct Chain
        {
            XrSwapchain chain = XR_NULL_HANDLE;
            std::vector<uint32_t> images;
            uint32_t index = 0;
            bool acquired = false;
        };

        struct Actions
        {
            XrActionSet set = XR_NULL_HANDLE;
            XrPath hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
            XrAction stick = XR_NULL_HANDLE, stickClick = XR_NULL_HANDLE, bumper = XR_NULL_HANDLE, trigger = XR_NULL_HANDLE, haptic = XR_NULL_HANDLE;
            XrAction a = XR_NULL_HANDLE, b = XR_NULL_HANDLE, x = XR_NULL_HANDLE, y = XR_NULL_HANDLE, menu = XR_NULL_HANDLE;
            XrAction up = XR_NULL_HANDLE, down = XR_NULL_HANDLE, left = XR_NULL_HANDLE, right = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
            XrAction grip = XR_NULL_HANDLE; // int1: the left grip, the world scale's modifier (the game has no use for it)
            bool gripBound = false;
            bool gripRightBound = false;    // near1: the right grip too, the near view's distance modifier
            bool attached = false;
            double attachedAt = -1;
            bool profilesLogged = false;
        } g_act;

        // XR_EXT_eye_gaze_interaction: its own action set with the gaze pose, attached with the controllers', a space
        // for the pose, and the eye thread's sample state.
        struct GazeActions
        {
            XrActionSet set = XR_NULL_HANDLE;
            XrAction pose = XR_NULL_HANDLE;
            XrSpace space = XR_NULL_HANDLE;
            bool attached = false;
            bool filtered = false, lastValid = false;
            float ftx[2] = {}, fty[2] = {};
            int logged = 0;
            uint64_t frames = 0, valid = 0, aged = 0, timedNow = 0, active = 0;
            double ageMs = 0, ageMax = 0, logAt = 0, aheadMs = 0, behindMs = 0;
        } g_gz;

        struct Host
        {
            XrInstance instance = XR_NULL_HANDLE;
            XrSystemId system = XR_NULL_SYSTEM_ID;
            XrSession session = XR_NULL_HANDLE;
            XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
            XrSpace stage = XR_NULL_HANDLE; // near1: the floor, for the wearer's eye height
            std::atomic<int> state{XR_SESSION_STATE_UNKNOWN};
            std::atomic<bool> running{false}, quit{false}, exists{false};
            bool hasRefresh = false, hasFrameProfile = false;
            bool hasGaze = false, hasTimespec = false; // XR_EXT_eye_gaze_interaction, XR_KHR_convert_timespec_time
            bool vulkan = false; // SOTC_VK=1: XR_KHR_vulkan_enable2 on the Vulkan renderer's device
            Chain eyes[2];
            uint32_t w = 0, h = 0;
            int64_t format = 0;
            // recentre: the play space = yaw(-yaw0) (local - origin)
            float yaw0 = 0, origin[3] = {0, 0, 0};
            bool recentrePending = true, recentred = false;
            std::atomic<bool> recentreRequest{false};
            double focusedSince = -1;
            bool focused = false;
            uint64_t index = 0;
            // forced runs: own-clock frames in standby
            double pacedUntil = 0, nextPaced = 0, t0 = -1;
            // [vr-perf]
            double perfSince = 0;
            uint64_t frames = 0, missed = 0, submitted = 0, fresh = 0, paced = 0, gpuN = 0;
            double waitS = 0, cpuS = 0, gpuS = 0, eyeCpuS = 0, eyeWaitS = 0;
            double periodMs = 0;
            int64_t lastDisplay = 0;
            uint32_t eyeW = 0, eyeH = 0;
            uint64_t scenes[3] = {};
            uint64_t worldDraws = 0, drawFrames = 0;
            uint64_t gameFrames0 = 0, gameWide0 = 0, gameCpuUs0 = 0;
            // SAFETY
            bool safety = false;
            FILE *steady = nullptr;
            double steadyFlush = 0;
            bool paceSaid = false; // round 8: the [vr-pace] note once
        } x;

        bool ok(XrResult r, const char *what)
        {
            if (XR_SUCCEEDED(r))
                return true;
            char name[XR_MAX_RESULT_STRING_SIZE] = {};
            if (!x.instance || !a.xrResultToString || XR_FAILED(a.xrResultToString(x.instance, r, name)))
                std::snprintf(name, sizeof(name), "%d", static_cast<int>(r));
            std::fprintf(stderr, "[openxr] %s failed: %s\n", what, name);
            return false;
        }

        bool loadLoader()
        {
            std::string own;
            Dl_info info{};
            if (dladdr(reinterpret_cast<void *>(&loadLoader), &info) && info.dli_fname)
            {
                own = info.dli_fname;
                own = own.substr(0, own.find_last_of('/') + 1) + "lib/libopenxr_loader.so.1";
            }
            const char *names[] = {own.c_str(), "libopenxr_loader.so.1", "libopenxr_loader.so"};
            for (const char *n : names)
                if (*n && (a.lib = dlopen(n, RTLD_NOW | RTLD_LOCAL)))
                {
                    std::fprintf(stderr, "[openxr] loader: %s\n", n);
                    break;
                }
            if (!a.lib)
            {
                std::fprintf(stderr, "[openxr] no OpenXR loader (%s): the game runs flat\n", dlerror());
                return false;
            }
            a.gipa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(a.lib, "xrGetInstanceProcAddr"));
            if (!a.gipa)
                return false;
            a.gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", reinterpret_cast<PFN_xrVoidFunction *>(&a.xrEnumerateInstanceExtensionProperties));
            a.gipa(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction *>(&a.xrCreateInstance));
            return a.xrEnumerateInstanceExtensionProperties && a.xrCreateInstance;
        }

        bool loadFunctions()
        {
            bool all = true;
#define X(name)                                                                                                          \
    if (!a.name)                                                                                                         \
        all &= XR_SUCCEEDED(a.gipa(x.instance, #name, reinterpret_cast<PFN_xrVoidFunction *>(&a.name))) && a.name != nullptr;
            SVR_XR_FUNCS(X)
#undef X
            if (x.hasTimespec)
                a.gipa(x.instance, "xrConvertTimespecTimeToTimeKHR", reinterpret_cast<PFN_xrVoidFunction *>(&a.convertTimespec));
            if (x.vulkan)
            {
                a.gipa(x.instance, "xrGetVulkanGraphicsRequirements2KHR", reinterpret_cast<PFN_xrVoidFunction *>(&a.vkReq));
                a.gipa(x.instance, "xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&a.vkInstance));
                a.gipa(x.instance, "xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&a.vkDevice));
                a.gipa(x.instance, "xrGetVulkanGraphicsDevice2KHR", reinterpret_cast<PFN_xrVoidFunction *>(&a.vkPhys));
                return all && a.vkReq && a.vkInstance && a.vkDevice && a.vkPhys;
            }
            a.gipa(x.instance, "xrGetOpenGLGraphicsRequirementsKHR", reinterpret_cast<PFN_xrVoidFunction *>(&a.glReq));
            if (x.hasRefresh)
            {
                a.gipa(x.instance, "xrEnumerateDisplayRefreshRatesFB", reinterpret_cast<PFN_xrVoidFunction *>(&a.enumRates));
                a.gipa(x.instance, "xrGetDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction *>(&a.getRate));
            }
            return all && a.glReq;
        }

        XrPath toPath(const char *s)
        {
            XrPath p = XR_NULL_PATH;
            a.xrStringToPath(x.instance, s, &p);
            return p;
        }

        bool makeAction(XrAction &out, const char *name, const char *loc, XrActionType type, bool hands)
        {
            XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
            ci.actionType = type;
            std::snprintf(ci.actionName, sizeof(ci.actionName), "%s", name);
            std::snprintf(ci.localizedActionName, sizeof(ci.localizedActionName), "%s", loc);
            if (hands)
            {
                ci.countSubactionPaths = 2;
                ci.subactionPaths = g_act.hands;
            }
            return ok(a.xrCreateAction(g_act.set, &ci, &out), name);
        }

        bool suggest(const std::vector<std::pair<XrAction, const char *>> &binds, const char *what)
        {
            std::vector<XrActionSuggestedBinding> list;
            for (const auto &[act, path] : binds)
                list.push_back({act, toPath(path)});
            XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            s.interactionProfile = toPath("/interaction_profiles/valve/frame_controller_valve");
            s.suggestedBindings = list.data();
            s.countSuggestedBindings = static_cast<uint32_t>(list.size());
            const XrResult r = a.xrSuggestInteractionProfileBindings(x.instance, &s);
            char name[XR_MAX_RESULT_STRING_SIZE] = {};
            if (XR_FAILED(a.xrResultToString(x.instance, r, name)))
                std::snprintf(name, sizeof(name), "%d", static_cast<int>(r));
            std::fprintf(stderr, "[openxr] suggest /interaction_profiles/valve/frame_controller_valve (%zu bindings, %s): %s\n", list.size(), what, name);
            return XR_SUCCEEDED(r);
        }

        bool makeActions()
        {
            XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
            std::snprintf(si.actionSetName, sizeof(si.actionSetName), "gamepad");
            std::snprintf(si.localizedActionSetName, sizeof(si.localizedActionSetName), "Gamepad");
            if (!ok(a.xrCreateActionSet(x.instance, &si, &g_act.set), "xrCreateActionSet"))
                return false;
            g_act.hands[0] = toPath("/user/hand/left");
            g_act.hands[1] = toPath("/user/hand/right");
            const XrActionType B = XR_ACTION_TYPE_BOOLEAN_INPUT, F = XR_ACTION_TYPE_FLOAT_INPUT, V = XR_ACTION_TYPE_VECTOR2F_INPUT;
            const bool made = makeAction(g_act.stick, "stick", "Sticks", V, true) && makeAction(g_act.stickClick, "stick_click", "Stick Clicks (L3, R3)", B, true) &&
                              makeAction(g_act.bumper, "bumper", "Bumpers (L1, R1)", B, true) && makeAction(g_act.trigger, "trigger", "Triggers (L2, R2)", F, true) &&
                              makeAction(g_act.haptic, "rumble", "Rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT, true) &&
                              makeAction(g_act.a, "cross", "Cross", B, false) && makeAction(g_act.b, "circle", "Circle", B, false) &&
                              makeAction(g_act.x, "square", "Square", B, false) && makeAction(g_act.y, "triangle", "Triangle", B, false) &&
                              makeAction(g_act.menu, "start", "Start", B, false) && makeAction(g_act.view, "select", "Select (Hold to Recentre)", B, false) &&
                              makeAction(g_act.up, "dpad_up", "D-Pad Up", B, false) && makeAction(g_act.down, "dpad_down", "D-Pad Down", B, false) &&
                              makeAction(g_act.left, "dpad_left", "D-Pad Left", B, false) && makeAction(g_act.right, "dpad_right", "D-Pad Right", B, false) &&
                              makeAction(g_act.grip, "grip", "Grips (Hold Left for World Scale, Right for Distance)", F, true);
            if (!made)
            {
                std::fprintf(stderr, "[openxr] controller actions unavailable (an action wasn't made)\n");
                return false;
            }
            // Every path is in tools/steam_frame/check_xr_bindings.py's list for the Frame profile (A, B, X, Y and Menu on the
            // right only, View and the D-pad on the left only).
            std::vector<std::pair<XrAction, const char *>> binds = {
                {g_act.stick, "/user/hand/left/input/thumbstick"},       {g_act.stick, "/user/hand/right/input/thumbstick"},
                {g_act.bumper, "/user/hand/left/input/bumper/click"},    {g_act.bumper, "/user/hand/right/input/bumper/click"},
                {g_act.trigger, "/user/hand/left/input/trigger/value"},  {g_act.trigger, "/user/hand/right/input/trigger/value"},
                {g_act.haptic, "/user/hand/left/output/haptic"},         {g_act.haptic, "/user/hand/right/output/haptic"},
                {g_act.a, "/user/hand/right/input/a/click"},             {g_act.b, "/user/hand/right/input/b/click"},
                {g_act.x, "/user/hand/right/input/x/click"},             {g_act.y, "/user/hand/right/input/y/click"},
                {g_act.menu, "/user/hand/right/input/menu/click"},       {g_act.view, "/user/hand/left/input/view/click"},
                {g_act.up, "/user/hand/left/input/dpad_up/click"},       {g_act.down, "/user/hand/left/input/dpad_down/click"},
                {g_act.left, "/user/hand/left/input/dpad_left/click"},   {g_act.right, "/user/hand/left/input/dpad_right/click"},
            };
            auto clicks = binds;
            clicks.push_back({g_act.stickClick, "/user/hand/left/input/thumbstick/click"});
            clicks.push_back({g_act.stickClick, "/user/hand/right/input/thumbstick/click"});
            // int1: the left grip (squeeze/value, a float on the Frame profile) first; without it if the profile refuses.
            // near1: both grips first (the right one is the near view's distance), then the left alone.
            auto gripped = clicks;
            gripped.push_back({g_act.grip, "/user/hand/left/input/squeeze/value"});
            auto both = gripped;
            both.push_back({g_act.grip, "/user/hand/right/input/squeeze/value"});
            g_act.gripBound = g_act.gripRightBound = suggest(both, "with the stick clicks and both grips");
            if (!g_act.gripBound)
                g_act.gripBound = suggest(gripped, "with the stick clicks and the left grip");
            if (!g_act.gripBound && !suggest(clicks, "with the stick clicks") && !suggest(binds, "without the stick clicks"))
            {
                std::fprintf(stderr, "[openxr] controller actions unavailable (the Frame profile refused)\n");
                return false;
            }
            return true;
        }

        void logProfiles(const char *why)
        {
            if (!g_act.attached)
                return;
            std::string line;
            for (int h = 0; h < 2; ++h)
            {
                XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
                char name[XR_MAX_PATH_LENGTH] = "none";
                uint32_t n = 0;
                const XrResult r = a.xrGetCurrentInteractionProfile(x.session, g_act.hands[h], &st);
                if (XR_FAILED(r))
                    std::snprintf(name, sizeof(name), "error %d", static_cast<int>(r));
                else if (st.interactionProfile != XR_NULL_PATH)
                    a.xrPathToString(x.instance, st.interactionProfile, sizeof(name), &n, name);
                line += h == 0 ? " left " : ", right ";
                line += name;
            }
            std::fprintf(stderr, "[openxr] active interaction profile (%s):%s\n", why, line.c_str());
        }

        // ---- the pad (eye thread writes, input thread reads) ----
        std::mutex g_padMutex;
        std::atomic<bool> g_deskInput{false}; // a desk test run saw controller input (readPad): pollEvents stops the run
        uint32_t g_padButtons = 0;
        float g_padAxes[4] = {};
        bool g_padLive = false;
        struct PadLoop
        {
            bool live = false;
            uint32_t armed = 0;
            uint32_t last = 0;
            int logged = 0;
            double viewSince = -1;
            bool viewFired = false;
            double rumbleSent = -1;
            bool rumbleLogged = false;
            bool triggers[2] = {};
            // int1: the world scale's control (left grip held, right stick up / down)
            bool grip = false;
            int scaleDir = 0;
            double scaleNext = 0;
            bool rightHeld = false; // the right stick kept from the game until it's back near the middle
            // near1: the near view's distance (right grip held, right stick up / down)
            bool gripR = false;
            int nearDir = 0;
            double nearNext = 0;
        } g_pl;
        float g_scalePivot[3] = {0, 0, 0}; // the eyes' middle this frame (play space), set before readPad

        std::atomic<float> g_rumbleAmp{0.0f};
        std::atomic<double> g_rumbleAt{-1.0};
        void haptic(int hand, float amplitude, double seconds)
        {
            if (!g_act.attached || !g_act.haptic)
                return;
            XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
            v.amplitude = amplitude;
            v.duration = static_cast<XrDuration>(seconds * 1e9);
            v.frequency = XR_FREQUENCY_UNSPECIFIED;
            XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = g_act.haptic;
            hi.subactionPath = g_act.hands[hand];
            a.xrApplyHapticFeedback(x.session, &hi, reinterpret_cast<const XrHapticBaseHeader *>(&v));
        }

        void readPad(bool live, double now)
        {
            uint32_t b = 0;
            float axes[4] = {};
            if (g_act.attached)
            {
                XrActiveActionSet as[2] = {{g_act.set, XR_NULL_PATH}, {g_gz.set, XR_NULL_PATH}};
                XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
                si.countActiveActionSets = g_gz.attached ? 2u : 1u; // the gaze synced with the controllers, in one call
                si.activeActionSets = as;
                a.xrSyncActions(x.session, &si);
                XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
                const auto boolean = [&](XrAction act, int hand)
                {
                    gi.action = act;
                    gi.subactionPath = hand >= 0 ? g_act.hands[hand] : XR_NULL_PATH;
                    XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
                    return XR_SUCCEEDED(a.xrGetActionStateBoolean(x.session, &gi, &s)) && s.isActive && s.currentState;
                };
                const auto scalar = [&](XrAction act, int hand)
                {
                    gi.action = act;
                    gi.subactionPath = g_act.hands[hand];
                    XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
                    return XR_SUCCEEDED(a.xrGetActionStateFloat(x.session, &gi, &s)) && s.isActive ? s.currentState : 0.0f;
                };
                const auto vec = [&](int hand, float &vx, float &vy)
                {
                    gi.action = g_act.stick;
                    gi.subactionPath = g_act.hands[hand];
                    XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
                    vx = vy = 0.0f;
                    if (XR_SUCCEEDED(a.xrGetActionStateVector2f(x.session, &gi, &s)) && s.isActive)
                        vx = s.currentState.x, vy = s.currentState.y;
                };
                if (boolean(g_act.a, -1)) b |= kCross;
                if (boolean(g_act.b, -1)) b |= kCircle;
                if (boolean(g_act.x, -1)) b |= kSquare;
                if (boolean(g_act.y, -1)) b |= kTriangle;
                if (boolean(g_act.menu, -1)) b |= kStart;
                if (boolean(g_act.view, -1)) b |= kSelect;
                if (boolean(g_act.up, -1)) b |= kUp;
                if (boolean(g_act.down, -1)) b |= kDown;
                if (boolean(g_act.left, -1)) b |= kLeft;
                if (boolean(g_act.right, -1)) b |= kRight;
                if (boolean(g_act.bumper, 0)) b |= kL1;
                if (boolean(g_act.bumper, 1)) b |= kR1;
                if (boolean(g_act.stickClick, 0)) b |= kL3;
                if (boolean(g_act.stickClick, 1)) b |= kR3;
                for (int h = 0; h < 2; ++h)
                {
                    const float t = scalar(g_act.trigger, h);
                    g_pl.triggers[h] = g_pl.triggers[h] ? t > 0.35f : t > 0.55f;
                    if (g_pl.triggers[h])
                        b |= h == 0 ? kL2 : kR2;
                }
                float lx, ly, rx, ry;
                vec(0, lx, ly);
                vec(1, rx, ry);
                axes[0] = lx, axes[1] = -ly, axes[2] = rx, axes[3] = -ry; // OpenXR's y up -> the pad's y down
                // int1: the world scale, live. Left grip held: the right stick up / down steps it by 0.1 (again every
                // 0.2 s after 0.45 s held) and doesn't reach the game; let go, the stick reaches the game again once
                // it's back near the middle.
                const float gv = g_act.gripBound && live ? scalar(g_act.grip, 0) : 0.0f;
                g_pl.grip = g_pl.grip ? gv > 0.4f : gv > 0.7f;
                if (g_pl.grip)
                {
                    g_pl.rightHeld = true;
                    const int dir = ry > 0.6f ? 1 : ry < -0.6f ? -1 : 0;
                    if (dir && (dir != g_pl.scaleDir || now >= g_pl.scaleNext))
                    {
                        g_pl.scaleNext = now + (dir != g_pl.scaleDir ? 0.45 : 0.2);
                        setScale(scaleStep(scaleState().s, dir), g_scalePivot, now, "left grip and the right stick");
                        haptic(1, 0.25f, 0.02);
                    }
                    g_pl.scaleDir = dir;
                    if (dir || std::fabs(ry) > 0.3f)
                        scaleState().showUntil = std::max(scaleState().showUntil, now + 1.0); // (shown while it's being changed)
                }
                else
                    g_pl.scaleDir = 0;
                // near1: the near view's distance, live. Right grip held (and not the left): the right stick up brings
                // the view 0.25 m closer to Wander, down takes it 0.25 m further back (again every 0.2 s after 0.45 s
                // held); the stick doesn't reach the game meanwhile.
                const float gr = g_act.gripRightBound && live && nearOn() ? scalar(g_act.grip, 1) : 0.0f;
                g_pl.gripR = g_pl.gripR ? gr > 0.4f : gr > 0.7f;
                if (g_pl.gripR && !g_pl.grip)
                {
                    g_pl.rightHeld = true;
                    const int dir = ry > 0.6f ? 1 : ry < -0.6f ? -1 : 0;
                    if (dir && (dir != g_pl.nearDir || now >= g_pl.nearNext))
                    {
                        g_pl.nearNext = now + (dir != g_pl.nearDir ? 0.45 : 0.2);
                        setNearDistance(nearStep(g_nearD.load(std::memory_order_relaxed), -dir), now, "right grip and the right stick");
                        haptic(1, 0.25f, 0.02);
                    }
                    g_pl.nearDir = dir;
                    if (dir || std::fabs(ry) > 0.3f)
                        g_nearShowUntil = std::max(g_nearShowUntil, now + 1.0); // (shown while it's being changed)
                }
                else
                    g_pl.nearDir = 0;
                if (g_pl.rightHeld && !g_pl.grip && !g_pl.gripR && rx * rx + ry * ry < 0.09f)
                    g_pl.rightHeld = false;
                if (g_pl.rightHeld)
                    axes[2] = axes[3] = 0.0f;
                if (!g_act.profilesLogged && now - g_act.attachedAt > 2.0)
                {
                    g_act.profilesLogged = true;
                    logProfiles("2 s after attaching");
                }
            }
            // View held 1 s: recentre (its press still reaches the game as Select), with the system buzz on both hands.
            if (b & kSelect)
            {
                if (g_pl.viewSince < 0)
                    g_pl.viewSince = now;
                if (!g_pl.viewFired && now - g_pl.viewSince >= 1.0)
                {
                    g_pl.viewFired = true;
                    x.recentreRequest = true;
                    haptic(0, 0.6f, 0.08);
                    haptic(1, 0.6f, 0.08);
                    std::fprintf(stderr, "[vr] recentre: View held 1 s\n");
                }
            }
            else
                g_pl.viewSince = -1, g_pl.viewFired = false;
            // The game's rumble on both hands: refreshed every 40 ms while the game keeps a motor on (it writes its
            // motors every frame), so it stops within 60 ms of the game stopping it; never in a forced run.
            {
                const float amp = g_rumbleAmp.load(std::memory_order_relaxed);
                const double at = g_rumbleAt.load(std::memory_order_relaxed);
                if (live && amp > 0.02f && now - at < 0.25 && now - g_pl.rumbleSent >= 0.04)
                {
                    g_pl.rumbleSent = now;
                    haptic(0, amp, 0.06);
                    haptic(1, amp, 0.06);
                    if (!g_pl.rumbleLogged)
                        g_pl.rumbleLogged = true, std::fprintf(stderr, "[vr] rumble: the game's motors on the controllers (%.2f)\n", amp);
                }
            }
            // A desk test run (SOTC_VR_TEST_DESK): any button or stick on a controller means someone has picked it up.
            {
                static const bool desk = envB("SOTC_VR_TEST_DESK", false);
                if (desk && live && testRun() && (b || std::fabs(axes[0]) > 0.3f || std::fabs(axes[1]) > 0.3f || std::fabs(axes[2]) > 0.3f || std::fabs(axes[3]) > 0.3f))
                {
                    std::fprintf(stderr, "[vr] SAFETY: controller input (buttons %04x) during a desk test run\n", b);
                    g_deskInput.store(true, std::memory_order_relaxed);
                }
            }
            // Live input: a control acts only once it's been seen released since input went live.
            if (!live)
            {
                g_pl.live = false;
                g_pl.armed = 0;
            }
            else
            {
                if (!g_pl.live)
                {
                    g_pl.live = true;
                    g_pl.armed = 0;
                }
                g_pl.armed |= ~b;
                b &= g_pl.armed;
            }
            if (b != g_pl.last && g_pl.logged < 60)
            {
                ++g_pl.logged;
                std::fprintf(stderr, "[vr-pad] buttons %04x axes %+.2f %+.2f %+.2f %+.2f%s\n", b, axes[0], axes[1], axes[2], axes[3], live ? "" : " (not live)");
            }
            g_pl.last = b;
            std::lock_guard<std::mutex> lock(g_padMutex);
            g_padButtons = live ? b : 0u;
            for (int i = 0; i < 4; ++i)
                g_padAxes[i] = live ? axes[i] : 0.0f;
            g_padLive = live;
        }

        // ---- the scripted head (forced runs) ----
        // 30 s cycle (as God Hand's round 15): 4 s still; 12 s smooth (yaw 40 degrees either way every 4 s, pitch 12
        // every 5.3 s); 12 s of sharp turns (50 to 80 degrees in 0.3 s, held 1.2 s between); 2 s still.
        void headPath(double t, double &yaw, double &pitch)
        {
            const double c = std::fmod(std::max(0.0, t), 30.0);
            yaw = pitch = 0;
            if (c >= 4.0 && c < 16.0)
            {
                const double u = c - 4.0;
                yaw = 40.0 * std::sin(2.0 * kPi * u / 4.0);
                pitch = 12.0 * std::sin(2.0 * kPi * u / 5.3);
            }
            else if (c >= 16.0 && c < 28.0)
            {
                static const double stops[] = {0, 50, -30, 40, -40, 20, -30, 30, 0};
                const double u = c - 16.0;
                const int k = std::min(7, static_cast<int>(u / 1.5));
                const double v = std::clamp((u - 1.5 * k) / 0.3, 0.0, 1.0);
                const double s = v * v * v * (10.0 - 15.0 * v + 6.0 * v * v);
                yaw = stops[k] + (stops[k + 1] - stops[k]) * s;
            }
        }
        // A synthetic head in the local space: a neck pivot 1.5 m up, the eyes 11 cm above and 8 cm in front of it.
        void syntheticHead(double t, float q[4], float pos[3])
        {
            const Settings &s = settings();
            double yaw = s.diagYaw, pitch = s.diagPitch;
            if (const char *list = env("SOTC_VR_DIAG_YAW_LIST")) // "<yaw>[/<pitch>],...[:<seconds each>]" (eye dumps at several turns)
            {
                std::vector<double> yaws, pitches;
                double each = 6.0;
                const char *p = list;
                while (*p && *p != ':')
                {
                    yaws.push_back(std::atof(p));
                    pitches.push_back(0.0);
                    while (*p && *p != ',' && *p != ':' && *p != '/')
                        ++p;
                    if (*p == '/')
                    {
                        pitches.back() = std::atof(++p);
                        while (*p && *p != ',' && *p != ':')
                            ++p;
                    }
                    if (*p == ',')
                        ++p;
                }
                if (*p == ':')
                    each = std::max(0.5, std::atof(p + 1));
                if (!yaws.empty())
                {
                    const size_t i = static_cast<size_t>(std::max(0.0, t) / each) % yaws.size();
                    yaw += yaws[i], pitch += pitches[i];
                }
            }
            if (s.headPath)
            {
                double hy, hp;
                headPath(t, hy, hp);
                yaw += hy, pitch += hp;
            }
            if (const char *sw = env("SOTC_VR_DIAG_SWAY"))
            {
                // "<deg>[,<Hz>]": a worn head's small continuous motion (a forced run: the pose changes every display frame)
                const double amp = std::atof(sw);
                const char *c = std::strchr(sw, ',');
                const double hz = c ? std::max(0.05, std::atof(c + 1)) : 0.7, w = 2.0 * kPi * hz;
                yaw += amp * (std::sin(w * t) + 0.3 * std::sin(3.7 * w * t + 0.5));
                pitch += 0.7 * amp * std::sin(1.31 * w * t + 1.0);
            }
            const double y = yaw * kPi / 180.0, p = pitch * kPi / 180.0;
            const double cy = std::cos(y / 2), sy = std::sin(y / 2), cp = std::cos(p / 2), sp = std::sin(p / 2);
            q[0] = static_cast<float>(cy * sp), q[1] = static_cast<float>(sy * cp), q[2] = static_cast<float>(-sy * sp), q[3] = static_cast<float>(cy * cp);
            const float neck[3] = {0.0f, 0.11f, -0.08f};
            float off[3];
            quatRotate(q, neck, off);
            pos[0] = off[0], pos[1] = 1.5f + off[1], pos[2] = off[2];
        }

        double diagEach()
        {
            const char *list = env("SOTC_VR_DIAG_YAW_LIST");
            const char *c = list ? std::strchr(list, ':') : nullptr;
            return list ? (c ? std::max(0.5, std::atof(c + 1)) : 6.0) : -1.0;
        }

        void tripSafety(int state)
        {
            if (x.safety)
                return;
            x.safety = true;
            for (int i = 0; i < 3; ++i)
                std::fprintf(stderr, "[vr] SAFETY: session state %d (someone may be wearing the headset) during a test run: the run stops now\n", state);
            std::fflush(stderr);
            if (x.session)
                a.xrRequestExitSession(x.session);
            x.quit = true;
        }

        void pollEvents()
        {
            if (g_deskInput.load(std::memory_order_relaxed))
                tripSafety(5);
            XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
            while (a.xrPollEvent(x.instance, &ev) == XR_SUCCESS)
            {
                if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
                {
                    const auto *sc = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
                    x.state = sc->state;
                    std::fprintf(stderr, "[vr] session state %d\n", static_cast<int>(sc->state));
                    if (sc->state == XR_SESSION_STATE_READY)
                    {
                        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        if (ok(a.xrBeginSession(x.session, &bi), "xrBeginSession"))
                            x.running = true;
                    }
                    else if (sc->state == XR_SESSION_STATE_STOPPING)
                    {
                        a.xrEndSession(x.session);
                        x.running = false;
                    }
                    else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING)
                    {
                        x.running = false;
                        x.quit = true;
                    }
                    // SOTC_VR_TEST_DESK=1: a test run on a headset left awake on a desk (the user's call for a round) goes on
                    // while the session is visible or focused, as an awake headset gives a scene app focus by itself; the first
                    // controller input stops it instead (readPad).
                    static const bool desk = envB("SOTC_VR_TEST_DESK", false);
                    if ((sc->state == XR_SESSION_STATE_VISIBLE || sc->state == XR_SESSION_STATE_FOCUSED) && testRun() && !desk)
                        tripSafety(static_cast<int>(sc->state));
                    x.focusedSince = sc->state == XR_SESSION_STATE_FOCUSED ? nowS() : -1.0;
                }
                else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED)
                    logProfiles("changed");
                else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING)
                    x.recentrePending = true; // a system recentre: taken the same way
                else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
                    x.quit = true;
                ev = {XR_TYPE_EVENT_DATA_BUFFER};
            }
        }

        // The head's local pose into the recentred play space.
        void toPlay(const float qIn[4], const float pIn[3], float qOut[4], float pOut[3])
        {
            float qy[4];
            quatYaw(-x.yaw0, qy);
            quatMul(qy, qIn, qOut);
            const float d[3] = {pIn[0] - x.origin[0], pIn[1] - x.origin[1], pIn[2] - x.origin[2]};
            quatRotate(qy, d, pOut);
        }

        void perfLine(double now)
        {
            const double span = now - x.perfSince;
            if (x.perfSince <= 0 || span < 10.0)
                return;
            const double n = std::max<double>(1.0, static_cast<double>(x.frames));
            const uint64_t gAll = g_gameFrames.load(std::memory_order_relaxed), gw = g_gameWide.load(std::memory_order_relaxed),
                           gc = g_gameCpuUs.load(std::memory_order_relaxed);
            const uint64_t gf = gAll - x.gameFrames0;
            // GPU: that frame's timestamps (begin of the first eye to the end of the last copy), read 3 frames later.
            std::fprintf(stderr,
                         "[vr-perf] fps=%.1f missed=%llu cpu=%.2fms gpu=%.2fms wait=%.2fms eye=%ux%u period=%.2fms fresh=%.1f/s submitted=%llu paced=%llu "
                         "scenes play %llu cinema %llu flat %llu | thread cpu %.2fms | draws=%.0f game=%.2fms wide=%.2f\n",
                         x.frames / span, static_cast<unsigned long long>(x.missed), x.eyeCpuS / n * 1e3, x.gpuN ? x.gpuS / static_cast<double>(x.gpuN) * 1e3 : 0.0,
                         x.waitS / n * 1e3, x.eyeW, x.eyeH, x.periodMs, x.fresh / span, static_cast<unsigned long long>(x.submitted),
                         static_cast<unsigned long long>(x.paced), static_cast<unsigned long long>(x.scenes[0]), static_cast<unsigned long long>(x.scenes[1]),
                         static_cast<unsigned long long>(x.scenes[2]), x.cpuS / n * 1e3, x.drawFrames ? static_cast<double>(x.worldDraws) / x.drawFrames : 0.0,
                         gf ? (gc - x.gameCpuUs0) / 1e3 / gf : 0.0, gf ? static_cast<double>(gw - x.gameWide0) / gf : 0.0);
            if (paceOn())
            {
                // round 8: the display's guest VBlanks, the 60 Hz ones that stood by, the VBlank thread's turns that did
                // the 60 Hz work and the ones that didn't, over the window
                const uint64_t v = g_paceVBlanks.exchange(0), sb = g_paceStandby.exchange(0), sd = g_paceSlowDone.exchange(0),
                               ss = g_paceSlowSkipped.exchange(0);
                std::fprintf(stderr, "[vr-pace] %.1f s: display VBlanks %.1f/s, 60 Hz ones standing by %.1f/s, the 60 Hz work %.1f/s (turns without it %.1f/s), "
                                     "the display's interval %.2f ms\n",
                             span, v / span, sb / span, sd / span, ss / span, g_displayPeriodNs.load() / 1e6);
            }
            x.gameFrames0 = gAll, x.gameWide0 = gw, x.gameCpuUs0 = gc;
            x.worldDraws = x.drawFrames = 0;
            x.perfSince = now;
            x.frames = x.missed = x.submitted = x.fresh = x.paced = x.gpuN = 0;
            x.waitS = x.cpuS = x.gpuS = x.eyeCpuS = x.eyeWaitS = 0;
            x.scenes[0] = x.scenes[1] = x.scenes[2] = 0;
        }

        // ---- GLX (the binding), through libGL's own exports ----
        struct Glx
        {
            void *(*getCurrentDisplay)() = nullptr;
            void *(*getCurrentContext)() = nullptr;
            unsigned long (*getCurrentDrawable)() = nullptr;
            int (*queryDrawable)(void *, unsigned long, int, unsigned int *) = nullptr;
            int (*queryContext)(void *, void *, int, int *) = nullptr;
            void **(*chooseFBConfig)(void *, int, const int *, int *) = nullptr;
            void *(*getVisualFromFBConfig)(void *, void *) = nullptr;
        };
        bool glxBinding(BindingGlx &b)
        {
            void *gl = dlopen("libGL.so.1", RTLD_NOW | RTLD_NOLOAD);
            if (!gl)
                gl = dlopen("libGL.so.1", RTLD_NOW);
            if (!gl)
            {
                std::fprintf(stderr, "[openxr] no libGL.so.1 for the GLX binding\n");
                return false;
            }
            Glx g;
            g.getCurrentDisplay = reinterpret_cast<void *(*)()>(dlsym(gl, "glXGetCurrentDisplay"));
            g.getCurrentContext = reinterpret_cast<void *(*)()>(dlsym(gl, "glXGetCurrentContext"));
            g.getCurrentDrawable = reinterpret_cast<unsigned long (*)()>(dlsym(gl, "glXGetCurrentDrawable"));
            g.queryDrawable = reinterpret_cast<int (*)(void *, unsigned long, int, unsigned int *)>(dlsym(gl, "glXQueryDrawable"));
            g.queryContext = reinterpret_cast<int (*)(void *, void *, int, int *)>(dlsym(gl, "glXQueryContext"));
            g.chooseFBConfig = reinterpret_cast<void **(*)(void *, int, const int *, int *)>(dlsym(gl, "glXChooseFBConfig"));
            g.getVisualFromFBConfig = reinterpret_cast<void *(*)(void *, void *)>(dlsym(gl, "glXGetVisualFromFBConfig"));
            if (!g.getCurrentDisplay || !g.getCurrentContext || !g.getCurrentDrawable || !g.chooseFBConfig)
                return false;
            b = BindingGlx{};
            b.type = kBindingGlx;
            b.xDisplay = g.getCurrentDisplay();
            b.glxContext = g.getCurrentContext();
            b.glxDrawable = g.getCurrentDrawable();
            if (!b.xDisplay || !b.glxContext)
            {
                std::fprintf(stderr, "[openxr] the renderer's context isn't a GLX one (display %p, context %p): no session\n", b.xDisplay, b.glxContext);
                return false;
            }
            // The FBConfig from the drawable (Zink's glXQueryContext(GLX_FBCONFIG_ID) reads -1: performance-and-graphics.md).
            constexpr int kFbConfigId = 0x8013, kScreen = 0x800C;
            unsigned int id = 0;
            if (g.queryDrawable)
                g.queryDrawable(b.xDisplay, b.glxDrawable, kFbConfigId, &id);
            int ctxId = -1, screen = 0;
            if (g.queryContext)
            {
                g.queryContext(b.xDisplay, b.glxContext, kFbConfigId, &ctxId);
                g.queryContext(b.xDisplay, b.glxContext, kScreen, &screen);
            }
            const int attrs[] = {kFbConfigId, static_cast<int>(id ? id : static_cast<unsigned int>(std::max(ctxId, 0))), 0};
            int count = 0;
            void **configs = (id || ctxId > 0) ? g.chooseFBConfig(b.xDisplay, screen, attrs, &count) : nullptr;
            if (configs && count > 0)
            {
                b.glxFBConfig = configs[0];
                if (g.getVisualFromFBConfig)
                    if (void *vi = g.getVisualFromFBConfig(b.xDisplay, configs[0]))
                    {
                        struct XVisualInfoHead
                        {
                            void *visual;
                            unsigned long visualid;
                        };
                        b.visualid = static_cast<uint32_t>(static_cast<XVisualInfoHead *>(vi)->visualid);
                    }
            }
            std::fprintf(stderr, "[openxr] GLX binding: display %p context %p drawable 0x%lx, FBConfig id %u from the drawable (context's %d), %d matched, visual 0x%x\n",
                         b.xDisplay, b.glxContext, b.glxDrawable, id, ctxId, count, b.visualid);
            return true;
        }
    }

    namespace
    {
        // ---- eye gaze and the foveation's full region (render thread) ----
        // SOTC_VR_GAZE_TEST (a test, forced runs: nobody wearing means no gaze): a made-up gaze in place of the
        // tracker's. "<x>,<y>": fixed, degrees right and up of the head's forward. "wander[:<ax>,<ay>[:<dwell>]]":
        // fixations at pseudo-random points within +-ax, +-ay degrees (default 35, 30), dwell seconds each (0.5),
        // jumping between them like saccades, with 0.3 degrees of jitter. "sweep[:<ax>,<ay>[:<period>]]": a smooth path
        // across +-ax, +-ay over period seconds (4) across and 1.618 times that up and down. "off": no valid gaze.
        // SOTC_VR_GAZE_TEST_DROP="<at>:<for>[,...]": invalid for those windows (seconds since the first eye frame).
        struct GazeTest
        {
            int mode = 0; // 0 none, 1 fixed, 2 wander, 3 sweep, 4 lost
            float x = 0, y = 0, ax = 35, ay = 30, t = 0.5f;
            std::vector<std::pair<double, double>> drops;
            double t0 = -1;
        };
        GazeTest &gazeTest()
        {
            static GazeTest g = []
            {
                GazeTest t;
                const char *e = std::getenv("SOTC_VR_GAZE_TEST");
                if (!e || !*e || !settings().forceRender)
                    return t;
                const std::string v = e;
                const auto args = [&](size_t from, float defT)
                {
                    t.t = defT;
                    if (from < v.size())
                        std::sscanf(v.c_str() + from, ":%f,%f:%f", &t.ax, &t.ay, &t.t);
                };
                if (v.rfind("wander", 0) == 0)
                    t.mode = 2, args(6, 0.5f);
                else if (v.rfind("sweep", 0) == 0)
                    t.mode = 3, args(5, 4.0f);
                else if (v.rfind("off", 0) == 0)
                    t.mode = 4;
                else if (std::sscanf(v.c_str(), "%f,%f", &t.x, &t.y) == 2)
                    t.mode = 1;
                if (const char *d = std::getenv("SOTC_VR_GAZE_TEST_DROP"))
                    for (const char *p = d; *p;)
                    {
                        double at = 0, len = 0;
                        if (std::sscanf(p, "%lf:%lf", &at, &len) == 2)
                            t.drops.push_back({at, len});
                        const char *c = std::strchr(p, ',');
                        p = c ? c + 1 : p + std::strlen(p);
                    }
                std::fprintf(stderr, "[vr-gaze] injected gaze (a test): %s, %zu dropout window(s)\n", e, t.drops.size());
                return t;
            }();
            return g;
        }
        bool injectedGaze(double now, double &dx, double &dy)
        {
            GazeTest &g = gazeTest();
            if (g.t0 < 0)
                g.t0 = now;
            const double s = now - g.t0;
            if (g.mode == 4)
                return false;
            for (const auto &[at, len] : g.drops)
                if (s >= at && s < at + len)
                    return false;
            const auto hash = [](uint64_t k)
            {
                k ^= k >> 33;
                k *= 0xff51afd7ed558ccdull;
                k ^= k >> 33;
                k *= 0xc4ceb9fe1a85ec53ull;
                k ^= k >> 33;
                return static_cast<double>(k & 0xFFFFFF) / static_cast<double>(0xFFFFFF);
            };
            if (g.mode == 1)
                dx = g.x, dy = g.y;
            else if (g.mode == 2)
            {
                const uint64_t k = static_cast<uint64_t>(std::max(0.0, s) / std::max(0.05f, g.t));
                dx = (2 * hash(k * 2 + 1) - 1) * g.ax;
                dy = (2 * hash(k * 2 + 2) - 1) * g.ay;
                const uint64_t j = static_cast<uint64_t>(s * 90.0);
                dx += (hash(j * 2 + 77) - 0.5) * 0.6;
                dy += (hash(j * 2 + 78) - 0.5) * 0.6;
            }
            else
            {
                const double w = 2 * kPi * s / std::max(0.2f, g.t);
                dx = g.ax * std::sin(w);
                dy = g.ay * std::sin(w / 1.618);
            }
            return true;
        }
        void rotateD(const XrQuaternionf &q, const double v[3], double out[3], bool inverse)
        {
            const double qx = inverse ? -q.x : q.x, qy = inverse ? -q.y : q.y, qz = inverse ? -q.z : q.z, qw = q.w;
            const double tx = 2 * (qy * v[2] - qz * v[1]), ty = 2 * (qz * v[0] - qx * v[2]), tz = 2 * (qx * v[1] - qy * v[0]);
            out[0] = v[0] + qw * tx + (qy * tz - qz * ty);
            out[1] = v[1] + qw * ty + (qz * tx - qx * tz);
            out[2] = v[2] + qw * tz + (qx * ty - qy * tx);
        }
        struct Gaze
        {
            bool valid = false, injected = false;
            float tx[2] = {}, ty[2] = {}; // per eye: tangents of the eye's picture (x right, y up)
        };
        // Where the eyes look at display time t (0: nothing to locate at; an injected gaze still works), as each eye's
        // picture tangents. The tracker's pose is located in the views' space; its direction goes into each eye's own
        // frame (vergence ignored). Light noise filtering: 0.6 of the way to each new sample, jumps over 4 degrees
        // (saccades) taken at once.
        Gaze readGaze(const XrView views[2], XrTime t)
        {
            Gaze g;
            GazeActions &z = g_gz;
            double dir[3] = {0, 0, -1};
            bool valid = false;
            double age = -1;
            const double now = nowS();
            if (gazeTest().mode)
            {
                double dx = 0, dy = 0;
                valid = injectedGaze(now, dx, dy);
                const double h[3] = {std::tan(dx * kPi / 180.0), std::tan(dy * kPi / 180.0), -1.0};
                rotateD(views[0].pose.orientation, h, dir, false);
                g.injected = true;
            }
            else if (z.attached && t)
            {
                XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
                XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
                gi.action = z.pose;
                XrEyeGazeSampleTimeEXT st{XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT};
                XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                loc.next = &st;
                const bool active = XR_SUCCEEDED(a.xrGetActionStatePose(x.session, &gi, &ps)) && ps.isActive;
                z.active += active;
                if (active && XR_SUCCEEDED(a.xrLocateSpace(z.space, x.local, t, &loc)) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                    (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT))
                {
                    const double fw[3] = {0, 0, -1};
                    rotateD(loc.pose.orientation, fw, dir, false);
                    valid = true;
                    if (st.time > 0)
                    {
                        age = static_cast<double>(t - st.time) * 1e-6;
                        timespec ts{};
                        XrTime nowXr = 0;
                        if (a.convertTimespec && clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && XR_SUCCEEDED(a.convertTimespec(x.instance, &ts, &nowXr)) && nowXr > 0)
                        {
                            ++z.timedNow;
                            z.aheadMs += static_cast<double>(t - nowXr) * 1e-6;
                            z.behindMs += static_cast<double>(nowXr - st.time) * 1e-6;
                        }
                    }
                }
            }
            if (valid)
                for (int e = 0; e < 2; ++e)
                {
                    double d[3];
                    rotateD(views[e].pose.orientation, dir, d, true);
                    if (!(-d[2] > 0.2))
                    {
                        valid = false;
                        break;
                    }
                    g.tx[e] = static_cast<float>(d[0] / -d[2]);
                    g.ty[e] = static_cast<float>(d[1] / -d[2]);
                }
            g.valid = valid;
            if (valid)
            {
                const double jump = z.filtered ? std::hypot(std::atan(g.tx[0]) - std::atan(z.ftx[0]), std::atan(g.ty[0]) - std::atan(z.fty[0])) : 1.0;
                for (int e = 0; e < 2; ++e)
                {
                    if (z.filtered && jump < 4.0 / 57.29578)
                        z.ftx[e] += 0.6f * (g.tx[e] - z.ftx[e]), z.fty[e] += 0.6f * (g.ty[e] - z.fty[e]);
                    else
                        z.ftx[e] = g.tx[e], z.fty[e] = g.ty[e];
                    g.tx[e] = z.ftx[e], g.ty[e] = z.fty[e];
                }
            }
            z.filtered = valid;
            ++z.frames;
            z.valid += valid;
            if (age >= 0)
                ++z.aged, z.ageMs += age, z.ageMax = std::max(z.ageMax, age);
            if (valid != z.lastValid && z.logged < 40)
            {
                ++z.logged;
                std::fprintf(stderr, "[vr-gaze] gaze %s%s (left eye %.1f, %.1f degrees)\n", valid ? "valid" : "lost", g.injected ? " (injected)" : "",
                             std::atan(g.tx[0]) * 57.29578, std::atan(g.ty[0]) * 57.29578);
            }
            z.lastValid = valid;
            if (now - z.logAt > 10.0)
            {
                if (z.logAt > 0 && (z.attached || gazeTest().mode))
                    std::fprintf(stderr, "[vr-gaze] last %.0f s: gaze valid in %llu of %llu eye frames%s (action active in %llu); sample age %.1f ms average, %.1f max "
                                         "(%llu timed): the display time %.1f ms ahead of now, the sample %.1f ms old now (%llu)\n",
                                 now - z.logAt, static_cast<unsigned long long>(z.valid), static_cast<unsigned long long>(z.frames), gazeTest().mode ? " (injected)" : "",
                                 static_cast<unsigned long long>(z.active), z.aged ? z.ageMs / z.aged : 0.0, z.ageMax, static_cast<unsigned long long>(z.aged),
                                 z.timedNow ? z.aheadMs / z.timedNow : 0.0, z.timedNow ? z.behindMs / z.timedNow : 0.0, static_cast<unsigned long long>(z.timedNow));
                z.logAt = now;
                z.frames = z.valid = z.aged = z.timedNow = z.active = 0;
                z.ageMs = z.ageMax = z.aheadMs = z.behindMs = 0;
            }
            return g;
        }

        // The full region's shape: with the gaze, full within SOTC_VR_GAZE_INNER degrees (8), then down to the level's
        // coarsest over SOTC_VR_GAZE_RAMP (16); the fixed map on the eye's axis, wider (30 and 20; 25 and 25 at level 3).
        void foveaShape(bool gaze, float out[3])
        {
            const Settings &s = settings();
            static const float gInner = std::clamp(envF("SOTC_VR_GAZE_INNER", 8.0f), 0.0f, 60.0f);
            static const float gRamp = std::clamp(envF("SOTC_VR_GAZE_RAMP", 16.0f), 1.0f, 60.0f);
            static const float fInner = envF("SOTC_VR_FIXED_INNER", s.foveation >= 3 ? 25.0f : 30.0f);
            static const float fRamp = envF("SOTC_VR_FIXED_RAMP", s.foveation >= 3 ? 25.0f : 20.0f);
            out[2] = s.foveation >= 3 ? 4.0f : s.foveation == 2 ? 2.0f : 1.0f;
            out[0] = gaze ? gInner : fInner;
            out[1] = gaze ? gRamp : fRamp;
        }
        double angleBetween(float ax, float ay, float bx, float by)
        {
            const double na = std::sqrt(1.0 + double(ax) * ax + double(ay) * ay), nb = std::sqrt(1.0 + double(bx) * bx + double(by) * by);
            return std::acos(std::clamp((double(ax) * bx + double(ay) * by + 1.0) / (na * nb), -1.0, 1.0)) * 57.29577951308232;
        }
        // Once an eye frame: the centre trails the gaze on a leash (SOTC_VR_GAZE_LEASH degrees, 2): it stays put while
        // the gaze is within the leash and moves only as far as it must when the gaze leaves it. A lost gaze (a blink,
        // a dropout) holds the centre for SOTC_VR_GAZE_HOLD s (0.3), then eases back to the fixed map over
        // SOTC_VR_GAZE_EASE s (0.5). A gaze coming back puts the centre on it at once.
        struct Steer
        {
            int state = 0;
            float cx[2] = {}, cy[2] = {}, fromX[2] = {}, fromY[2] = {};
            double lostAt = 0, easeAt = 0, logAt = 0;
            uint64_t frames[4] = {}, moves = 0;
            int logged = 0;
        } g_steer;
        void steerFovea(const Gaze &gaze, Frame &f)
        {
            const Settings &st = settings();
            static const float leash = std::clamp(envF("SOTC_VR_GAZE_LEASH", 2.0f), 0.0f, 20.0f);
            static const double hold = std::clamp(envF("SOTC_VR_GAZE_HOLD", 0.3f), 0.0f, 10.0f);
            static const double ease = std::clamp(envF("SOTC_VR_GAZE_EASE", 0.5f), 0.01f, 10.0f);
            Steer &s = g_steer;
            const double now = nowS();
            const int before = s.state;
            const bool valid = st.gazeFoveation && gaze.valid && std::isfinite(gaze.tx[0] + gaze.ty[0] + gaze.tx[1] + gaze.ty[1]);
            if (valid)
            {
                if (s.state == 0 || s.state == 3)
                    for (int e = 0; e < 2; ++e)
                        s.cx[e] = gaze.tx[e], s.cy[e] = gaze.ty[e];
                else
                {
                    bool moved = false;
                    for (int e = 0; e < 2; ++e)
                    {
                        const double d = angleBetween(gaze.tx[e], gaze.ty[e], s.cx[e], s.cy[e]);
                        if (d > leash && d > 1e-6)
                        {
                            // along the arc from the centre toward the gaze, to the leash's length from the gaze
                            const double na = std::sqrt(1.0 + double(s.cx[e]) * s.cx[e] + double(s.cy[e]) * s.cy[e]);
                            const double nb = std::sqrt(1.0 + double(gaze.tx[e]) * gaze.tx[e] + double(gaze.ty[e]) * gaze.ty[e]);
                            const double A[3] = {s.cx[e] / na, s.cy[e] / na, 1 / na}, B[3] = {gaze.tx[e] / nb, gaze.ty[e] / nb, 1 / nb};
                            const double t = 1.0 - leash / d;
                            double v[3];
                            for (int k = 0; k < 3; ++k)
                                v[k] = A[k] + (B[k] - A[k]) * t;
                            if (v[2] > 1e-3)
                                s.cx[e] = static_cast<float>(v[0] / v[2]), s.cy[e] = static_cast<float>(v[1] / v[2]);
                            else
                                s.cx[e] = gaze.tx[e], s.cy[e] = gaze.ty[e];
                            moved = true;
                        }
                    }
                    s.moves += moved;
                }
                s.state = 1;
            }
            else if (s.state == 1)
                s.state = 2, s.lostAt = now;
            else if (s.state == 2 && now - s.lostAt > hold)
            {
                s.state = 3;
                s.easeAt = now;
                for (int e = 0; e < 2; ++e)
                    s.fromX[e] = s.cx[e], s.fromY[e] = s.cy[e];
            }
            float fixed[3], follow[3];
            foveaShape(false, fixed);
            foveaShape(true, follow);
            Frame::Fovea &fv = f.fovea;
            fv.level = st.foveation;
            if (s.state == 3)
            {
                double b = std::clamp((now - s.easeAt) / ease, 0.0, 1.0);
                b = b * b * (3 - 2 * b);
                for (int e = 0; e < 2; ++e)
                    fv.c[e][0] = static_cast<float>(s.fromX[e] * (1 - b)), fv.c[e][1] = static_cast<float>(s.fromY[e] * (1 - b));
                fv.inner = static_cast<float>(follow[0] + (fixed[0] - follow[0]) * b);
                fv.ramp = static_cast<float>(follow[1] + (fixed[1] - follow[1]) * b);
                fv.gmax = fixed[2];
                if (now - s.easeAt >= ease)
                    s.state = 0;
            }
            if (s.state == 0)
            {
                for (int e = 0; e < 2; ++e)
                    fv.c[e][0] = fv.c[e][1] = 0.0f;
                fv.inner = fixed[0], fv.ramp = fixed[1], fv.gmax = fixed[2];
            }
            else if (s.state == 1 || s.state == 2)
            {
                for (int e = 0; e < 2; ++e)
                    fv.c[e][0] = s.cx[e], fv.c[e][1] = s.cy[e];
                fv.inner = follow[0], fv.ramp = follow[1], fv.gmax = follow[2];
            }
            fv.state = s.state;
            ++s.frames[s.state];
            static const char *names[4] = {"the fixed map", "following the gaze", "holding through a lost gaze", "easing back to the fixed map"};
            if (s.state != before && s.logged < 60)
            {
                ++s.logged;
                std::fprintf(stderr, "[vr-gaze] eye frame %llu: %s%s (left eye centre %.1f, %.1f degrees)\n", static_cast<unsigned long long>(x.index), names[s.state],
                             gaze.injected ? ", injected gaze" : "", std::atan(fv.c[0][0]) * 57.29578, std::atan(fv.c[0][1]) * 57.29578);
            }
            if (now - s.logAt > 20.0)
            {
                s.logAt = now;
                std::fprintf(stderr, "[vr-gaze] eye frames: following %llu (leash moved %llu), holding %llu, easing %llu, fixed %llu; now %s, left eye centre %.1f, %.1f degrees\n",
                             static_cast<unsigned long long>(s.frames[1]), static_cast<unsigned long long>(s.moves), static_cast<unsigned long long>(s.frames[2]),
                             static_cast<unsigned long long>(s.frames[3]), static_cast<unsigned long long>(s.frames[0]), names[s.state], std::atan(fv.c[0][0]) * 57.29578,
                             std::atan(fv.c[0][1]) * 57.29578);
            }
        }

        bool makeGazeActions()
        {
            XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
            std::snprintf(si.actionSetName, sizeof(si.actionSetName), "gaze");
            std::snprintf(si.localizedActionSetName, sizeof(si.localizedActionSetName), "Eye Gaze");
            if (!ok(a.xrCreateActionSet(x.instance, &si, &g_gz.set), "xrCreateActionSet (eye gaze)"))
                return false;
            XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
            ci.actionType = XR_ACTION_TYPE_POSE_INPUT;
            std::snprintf(ci.actionName, sizeof(ci.actionName), "gaze");
            std::snprintf(ci.localizedActionName, sizeof(ci.localizedActionName), "Eye Gaze");
            if (!ok(a.xrCreateAction(g_gz.set, &ci, &g_gz.pose), "xrCreateAction (eye gaze)"))
                return false;
            XrActionSuggestedBinding b{g_gz.pose, toPath("/user/eyes_ext/input/gaze_ext/pose")};
            XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            sb.interactionProfile = toPath("/interaction_profiles/ext/eye_gaze_interaction");
            sb.suggestedBindings = &b;
            sb.countSuggestedBindings = 1;
            return ok(a.xrSuggestInteractionProfileBindings(x.instance, &sb), "suggest /interaction_profiles/ext/eye_gaze_interaction");
        }
    }

    bool start(uint32_t &eyeW, uint32_t &eyeH)
    {
        if (!enabled() || !loadLoader())
            return false;
        uint32_t n = 0;
        if (XR_FAILED(a.xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr)))
            return false;
        std::vector<XrExtensionProperties> ext(n, {XR_TYPE_EXTENSION_PROPERTIES});
        a.xrEnumerateInstanceExtensionProperties(nullptr, n, &n, ext.data());
        const auto offered = [&](const char *name)
        {
            for (const auto &e : ext)
                if (!std::strcmp(e.extensionName, name))
                    return true;
            return false;
        };
#if defined(PS2X_VK)
        // (SOTC_VR_NO_XR_VULKAN=1, a test: as if the runtime didn't offer it, to check the fall back to GL)
        const bool hideVk = std::getenv("SOTC_VR_NO_XR_VULKAN") && std::atoi(std::getenv("SOTC_VR_NO_XR_VULKAN")) != 0;
        x.vulkan = vkgl::mode() == vkgl::Mode::Present && !hideVk && offered("XR_KHR_vulkan_enable2");
        if (vkgl::mode() == vkgl::Mode::Present && !x.vulkan)
        {
            std::fprintf(stderr, "[openxr] SOTC_VK=1 but %s: the eyes on GL\n", hideVk ? "SOTC_VR_NO_XR_VULKAN=1" : "the runtime has no XR_KHR_vulkan_enable2");
            vkgl::disable();
        }
#endif
        if (!x.vulkan && !offered("XR_KHR_opengl_enable"))
        {
            std::fprintf(stderr, "[openxr] the runtime has no XR_KHR_opengl_enable: the game runs flat\n");
            return false;
        }
        std::vector<const char *> on{x.vulkan ? "XR_KHR_vulkan_enable2" : "XR_KHR_opengl_enable"};
        x.hasRefresh = offered("XR_FB_display_refresh_rate");
        if (x.hasRefresh)
            on.push_back("XR_FB_display_refresh_rate");
        x.hasFrameProfile = offered("XR_VALVE_frame_controller_interaction");
        if (x.hasFrameProfile)
            on.push_back("XR_VALVE_frame_controller_interaction");
        else
            std::fprintf(stderr, "[openxr] the runtime has no XR_VALVE_frame_controller_interaction: no controller actions\n");
        // Eye gaze for the foveation's full region (foveation and gaze_foveation on).
        {
            const bool offeredGaze = offered(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            x.hasGaze = offeredGaze && settings().foveation > 0 && settings().gazeFoveation;
            if (x.hasGaze)
                on.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            x.hasTimespec = offered("XR_KHR_convert_timespec_time"); // (the ring's margins too, round 9)
            if (x.hasTimespec)
                on.push_back("XR_KHR_convert_timespec_time");
            std::fprintf(stderr, "[openxr] %s %s%s\n", XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, offeredGaze ? "offered" : "not offered",
                         x.hasGaze ? (x.hasTimespec ? ", enabled (with XR_KHR_convert_timespec_time)" : ", enabled") : offeredGaze ? ", not enabled (foveation or gaze_foveation off)" : "");
            std::fprintf(stderr, "[openxr] XR_KHR_convert_timespec_time %s\n", x.hasTimespec ? "enabled" : "not offered");
        }
        XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
        std::snprintf(ci.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "SotC Frame VR");
        std::snprintf(ci.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "celosia");
        ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        ci.enabledExtensionCount = static_cast<uint32_t>(on.size());
        ci.enabledExtensionNames = on.data();
        if (!ok(a.xrCreateInstance(&ci, &x.instance), "xrCreateInstance"))
            return false;
        if (!loadFunctions())
        {
            std::fprintf(stderr, "[openxr] the runtime is missing a function this build uses\n");
            return false;
        }
        XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
        a.xrGetInstanceProperties(x.instance, &props);
        std::fprintf(stderr, "[openxr] runtime %s %u.%u.%u, %u extensions offered\n", props.runtimeName, static_cast<unsigned>(XR_VERSION_MAJOR(props.runtimeVersion)),
                     static_cast<unsigned>(XR_VERSION_MINOR(props.runtimeVersion)), static_cast<unsigned>(XR_VERSION_PATCH(props.runtimeVersion)), n);
        XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
        si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (!ok(a.xrGetSystem(x.instance, &si, &x.system), "xrGetSystem"))
            return false;
        if (x.hasGaze)
        {
            XrSystemEyeGazeInteractionPropertiesEXT gp{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
            XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
            sp.next = &gp;
            const bool got = XR_SUCCEEDED(a.xrGetSystemProperties(x.instance, x.system, &sp));
            std::fprintf(stderr, "[openxr] system %s: eye gaze interaction %s\n", sp.systemName, !got ? "unknown" : gp.supportsEyeGazeInteraction ? "supported" : "not supported");
            if (got && !gp.supportsEyeGazeInteraction)
                x.hasGaze = false;
        }
#if defined(PS2X_VK)
        if (x.vulkan)
        {
            ReqGl vreq{static_cast<XrStructureType>(1000025002), nullptr, 0, 0};
            if (!ok(a.vkReq(x.instance, x.system, &vreq), "xrGetVulkanGraphicsRequirements2KHR"))
                return false;
            std::fprintf(stderr, "[openxr] Vulkan %u.%u to %u.%u\n", static_cast<unsigned>(XR_VERSION_MAJOR(vreq.minApiVersionSupported)),
                         static_cast<unsigned>(XR_VERSION_MINOR(vreq.minApiVersionSupported)), static_cast<unsigned>(XR_VERSION_MAJOR(vreq.maxApiVersionSupported)),
                         static_cast<unsigned>(XR_VERSION_MINOR(vreq.maxApiVersionSupported)));
            vkgl::XrVk hooks;
            hooks.createInstance = [](const void *ci, void *gipa, void **instance) -> bool
            {
                VkInstanceCi c{static_cast<XrStructureType>(1000090000), nullptr, x.system, 0, gipa, ci, nullptr};
                int32_t vr = 0;
                const bool good = ok(a.vkInstance(x.instance, &c, instance, &vr), "xrCreateVulkanInstanceKHR") && vr == 0;
                if (!good)
                    std::fprintf(stderr, "[openxr] xrCreateVulkanInstanceKHR: VkResult %d\n", vr);
                return good;
            };
            hooks.physicalDevice = [](void *instance, void **phys) -> bool
            {
                VkDeviceGet c{static_cast<XrStructureType>(1000090003), nullptr, x.system, instance};
                return ok(a.vkPhys(x.instance, &c, phys), "xrGetVulkanGraphicsDevice2KHR");
            };
            hooks.createDevice = [](void *phys, const void *ci, void *gipa, void **device) -> bool
            {
                VkDeviceCi c{static_cast<XrStructureType>(1000090001), nullptr, x.system, 0, gipa, phys, ci, nullptr};
                int32_t vr = 0;
                const bool good = ok(a.vkDevice(x.instance, &c, device, &vr), "xrCreateVulkanDeviceKHR") && vr == 0;
                if (!good)
                    std::fprintf(stderr, "[openxr] xrCreateVulkanDeviceKHR: VkResult %d\n", vr);
                return good;
            };
            BindingVk vb{static_cast<XrStructureType>(1000025000), nullptr, nullptr, nullptr, nullptr, 0, 0};
            if (!vkgl::initForXr(hooks, &vb.instance, &vb.physicalDevice, &vb.device, &vb.queueFamilyIndex))
                return false;
            XrSessionCreateInfo vsci{XR_TYPE_SESSION_CREATE_INFO};
            vsci.next = &vb;
            vsci.systemId = x.system;
            if (!ok(a.xrCreateSession(x.instance, &vsci, &x.session), "xrCreateSession"))
                return false;
            x.exists = true;
            std::fprintf(stderr, "[openxr] session on the Vulkan renderer's device (XR_KHR_vulkan_enable2)\n");
        }
        else
#endif
        {
        ReqGl req{kReqGl, nullptr, 0, 0};
        if (!ok(a.glReq(x.instance, x.system, &req), "xrGetOpenGLGraphicsRequirementsKHR"))
            return false;
        std::fprintf(stderr, "[openxr] OpenGL %u.%u to %u.%u\n", static_cast<unsigned>(XR_VERSION_MAJOR(req.minApiVersionSupported)),
                     static_cast<unsigned>(XR_VERSION_MINOR(req.minApiVersionSupported)), static_cast<unsigned>(XR_VERSION_MAJOR(req.maxApiVersionSupported)),
                     static_cast<unsigned>(XR_VERSION_MINOR(req.maxApiVersionSupported)));
        BindingGlx binding{};
        if (!glxBinding(binding))
            return false;
        XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
        sci.next = &binding;
        sci.systemId = x.system;
        if (!ok(a.xrCreateSession(x.instance, &sci, &x.session), "xrCreateSession"))
            return false;
        x.exists = true;
        std::fprintf(stderr, "[openxr] session on the native renderer's GL context\n");
        }
        XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rs.poseInReferenceSpace.orientation.w = 1.0f;
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        if (!ok(a.xrCreateReferenceSpace(x.session, &rs, &x.local), "LOCAL space"))
            return false;
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        ok(a.xrCreateReferenceSpace(x.session, &rs, &x.view), "VIEW space");
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE; // near1: the floor (the wearer's eye height)
        if (!ok(a.xrCreateReferenceSpace(x.session, &rs, &x.stage), "STAGE space"))
            x.stage = XR_NULL_HANDLE;
        // Eye size: square images at eye_size (1440 by default: Measured in docs/VR_ARCHITECTURE.md), clamped.
        uint32_t vc = 0;
        a.xrEnumerateViewConfigurationViews(x.instance, x.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vc, nullptr);
        std::vector<XrViewConfigurationView> views(vc, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
        a.xrEnumerateViewConfigurationViews(x.instance, x.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vc, &vc, views.data());
        if (vc < 2)
            return false;
        const uint32_t want = settings().eyeSize ? settings().eyeSize : 1440u;
        x.w = std::min(want, views[0].maxImageRectWidth);
        x.h = std::min(want, views[0].maxImageRectHeight);
        std::fprintf(stderr, "[openxr] eyes: recommended %ux%u, max %ux%u; drawing %ux%u\n", views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight,
                     views[0].maxImageRectWidth, views[0].maxImageRectHeight, x.w, x.h);
        uint32_t fc = 0;
        a.xrEnumerateSwapchainFormats(x.session, 0, &fc, nullptr);
        std::vector<int64_t> formats(fc);
        a.xrEnumerateSwapchainFormats(x.session, fc, &fc, formats.data());
        std::string list;
        for (int64_t f : formats)
            list += " 0x" + [&] { char b[16]; std::snprintf(b, sizeof b, "%llx", static_cast<long long>(f)); return std::string(b); }();
        const int64_t srgb = x.vulkan ? 43 : 0x8C43, rgba8 = x.vulkan ? 37 : 0x8058; // (VK_FORMAT_R8G8B8A8_SRGB / _UNORM)
        x.format = std::find(formats.begin(), formats.end(), srgb) != formats.end() ? srgb : std::find(formats.begin(), formats.end(), rgba8) != formats.end() ? rgba8 : (fc ? formats[0] : 0);
        std::fprintf(stderr, "[openxr] swapchain formats:%s; using 0x%llx (the pictures are gamma-encoded: copied raw, framebuffer sRGB off)\n", list.c_str(),
                     static_cast<long long>(x.format));
        for (int e = 0; e < 2; ++e)
        {
            XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                            (x.vulkan ? XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT : 0); // (drawn through an RGBA8 view)
            sc.format = x.format;
            sc.sampleCount = 1;
            sc.width = x.w;
            sc.height = x.h;
            sc.faceCount = 1;
            sc.arraySize = 1;
            sc.mipCount = 1;
            if (!ok(a.xrCreateSwapchain(x.session, &sc, &x.eyes[e].chain), "xrCreateSwapchain"))
                return false;
            uint32_t ic = 0;
            a.xrEnumerateSwapchainImages(x.eyes[e].chain, 0, &ic, nullptr);
#if defined(PS2X_VK)
            if (x.vulkan)
            {
                // each image a GL name of the Vulkan renderer's, so the eye loop draws into it as before
                std::vector<ImageVk> vimgs(ic, ImageVk{static_cast<XrStructureType>(1000025001), nullptr, 0});
                a.xrEnumerateSwapchainImages(x.eyes[e].chain, ic, &ic, reinterpret_cast<XrSwapchainImageBaseHeader *>(vimgs.data()));
                for (const ImageVk &im : vimgs)
                    x.eyes[e].images.push_back(vkgl::swapchainImage(im.image, x.w, x.h));
                continue;
            }
#endif
            std::vector<ImageGl> imgs(ic, ImageGl{kImageGl, nullptr, 0});
            a.xrEnumerateSwapchainImages(x.eyes[e].chain, ic, &ic, reinterpret_cast<XrSwapchainImageBaseHeader *>(imgs.data()));
            for (const ImageGl &im : imgs)
                x.eyes[e].images.push_back(im.image);
        }
        std::fprintf(stderr, "[openxr] two eye swapchains, %zu images each\n", x.eyes[0].images.size());
        {
            // the controllers' actions and the eye gaze's, attached together (attach works once a session)
            const bool pad = x.hasFrameProfile && makeActions();
            const bool gaze = x.hasGaze && makeGazeActions();
            XrActionSet sets[2];
            uint32_t n = 0;
            if (pad)
                sets[n++] = g_act.set;
            if (gaze)
                sets[n++] = g_gz.set;
            if (n)
            {
                XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
                ai.countActionSets = n;
                ai.actionSets = sets;
                if (ok(a.xrAttachSessionActionSets(x.session, &ai), "xrAttachSessionActionSets"))
                {
                    g_act.attached = pad;
                    g_act.attachedAt = nowS();
                    if (pad)
                        std::fprintf(stderr, "[openxr] controller actions attached\n");
                    if (gaze)
                    {
                        XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
                        sci.action = g_gz.pose;
                        sci.poseInActionSpace.orientation.w = 1.0f;
                        g_gz.attached = ok(a.xrCreateActionSpace(x.session, &sci, &g_gz.space), "xrCreateActionSpace (eye gaze)");
                    }
                }
            }
            if (x.hasGaze)
                std::fprintf(stderr, "[openxr] eye gaze action %s\n", g_gz.attached ? "attached: the full region follows the gaze while it's valid" : "unavailable: the fixed map");
        }
        if (x.hasRefresh && a.getRate)
        {
            float rate = 0;
            if (XR_SUCCEEDED(a.getRate(x.session, &rate)))
                std::fprintf(stderr, "[openxr] display refresh %.1f Hz (the per-app SteamVR setting decides; no request made)\n", rate);
        }
        const Settings &s = settings();
        std::fprintf(stderr, "[vr] settings: world_scale %.2f head_translation %.2f level_pitch %d hud_distance %.2f hud_fov %.0f cinema %.1f m x %.1f m at %.1f m "
                             "(cutscenes %s) eye %s%s%s\n",
                     s.worldScale, s.headTranslation, s.levelPitch ? 1 : 0, s.hudDistance, s.hudFovDeg, s.cinemaWidth, s.cinemaWidth * 0.75f, s.cinemaDistance,
                     s.cinema ? "cinema" : "immersive", s.eyeMode == EyeMode::Identity ? "identity" : "gameplay", s.forceRender ? ", forced render" : "",
                     s.headPath ? ", scripted head" : "");
        if (testRun())
            std::fprintf(stderr, "[vr] test run: it stops if the session goes visible or focused (someone may be wearing the headset)\n");
        eyeW = x.w;
        eyeH = x.h;
        x.eyeW = x.w, x.eyeH = x.h;
        x.perfSince = nowS();
        return true;
    }

    bool running() { return x.exists; }
    bool quit() { return x.quit.load(); }

    // ---------------------------------------------------------------- the display-frame ring (round 9)
    namespace
    {
        constexpr size_t kRing = 4096;
        RingRec g_ring[kRing];
        uint64_t g_ringFlushed = 0; // records before this one have gone to the writer
        int64_t steadyNsNow()
        {
            return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        XrTime xrNow()
        {
            timespec ts{};
            XrTime t = 0;
            if (a.convertTimespec && clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && XR_SUCCEEDED(a.convertTimespec(x.instance, &ts, &t)))
                return t;
            return 0;
        }
        void fwdOf(const float q[4], float out[3])
        {
            const float f[3] = {0, 0, -1};
            quatRotate(q, f, out);
        }
        double quatDeg(const float a4[4], const float b4[4])
        {
            // 2 asin(|a - b| / 2) for unit quaternions on the same side, exactly 0 for the same numbers
            double d = 0, e = 0;
            for (int i = 0; i < 4; ++i)
                d += (static_cast<double>(a4[i]) - b4[i]) * (static_cast<double>(a4[i]) - b4[i]),
                    e += (static_cast<double>(a4[i]) + b4[i]) * (static_cast<double>(a4[i]) + b4[i]);
            return 4.0 * std::asin(std::min(1.0, 0.5 * std::sqrt(std::min(d, e)))) * 180.0 / kPi;
        }

        // A window's patterns: what alternates from one display frame to the next (the period-2 part: the mean of the
        // series against (-1)^index, so a steady +-a alternation reads a, noise about its spread / sqrt(n)), what the
        // picture shown jumps by against its neighbours, drawn against submitted, repeated and skipped game frames.
        struct P2
        {
            double sum = 0, sum2 = 0, alt = 0;
            double v3[3] = {0, 0, 0};
            uint64_t n = 0;
            void add(double v, uint64_t index)
            {
                sum += v, sum2 += v * v, ++n;
                alt += (index & 1u) ? -v : v;
            }
            void add3(const double e[3], uint64_t index)
            {
                const double s = (index & 1u) ? -1.0 : 1.0;
                const double m = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
                sum += m, sum2 += m * m, ++n;
                for (int i = 0; i < 3; ++i)
                    v3[i] += s * e[i];
            }
            double mean() const { return n ? sum / n : 0.0; }
            double sd() const { return n > 1 ? std::sqrt(std::max(0.0, sum2 / n - mean() * mean())) : 0.0; }
            double p2() const { return n ? std::fabs(alt) / n : 0.0; }
            double p2v() const { return n ? std::sqrt(v3[0] * v3[0] + v3[1] * v3[1] + v3[2] * v3[2]) / n : 0.0; }
        };
        std::string ringSummary(const std::vector<RingRec> &v)
        {
            P2 camPos, camTurn, subPos, subTurn, wait, dstep, margin, ahead, gdt, gtime, lag;
            uint64_t play = 0, repeats = 0, skips = 0, missed = 0, readyN = 0, readyY = 0, mism = 0, cuts = 0;
            double drawnSubDeg = 0, drawnSubMs = 0;
            for (size_t i = 0; i < v.size(); ++i)
            {
                const RingRec &r = v[i];
                if (r.ready >= 0)
                    ++readyN, readyY += r.ready ? 1u : 0u;
                const RingRec *p = i > 0 && v[i - 1].index + 1 == r.index ? &v[i - 1] : nullptr;
                const RingRec *n = i + 1 < v.size() && v[i + 1].index == r.index + 1 ? &v[i + 1] : nullptr;
                if (p && r.tWait && p->tWait)
                {
                    // (a stall over 1.5 periods is a missed frame or a forced run's standby frame, not part of the pattern)
                    if (r.period > 0 && r.tWait - p->tWait < r.period * 3 / 2)
                        wait.add((r.tWait - p->tWait) * 1e-6, r.index);
                    if (r.displayTime && p->displayTime && r.period)
                    {
                        if (r.displayTime - p->displayTime > r.period * 3 / 2)
                            ++missed;
                        else
                            dstep.add((r.displayTime - p->displayTime - r.period) * 1e-6, r.index);
                    }
                }
                if (r.submit && r.subDisplayTime && r.nowXrEnd)
                    margin.add((r.subDisplayTime - r.nowXrEnd) * 1e-6, r.index);
                if (r.submit && !r.paced && r.locatedFor && r.nowXr)
                    ahead.add((r.locatedFor - r.nowXr) * 1e-6, r.index);
                if (r.scene != 0 || !r.drawn || !r.shown.valid)
                    continue;
                ++play;
                gdt.add(r.shown.dt * 1e3, r.index);
                lag.add(static_cast<double>(r.picked) - static_cast<double>(r.shown.gameFrame), r.index);
                {
                    const double d = quatDeg(r.shown.q, r.subQ);
                    drawnSubDeg = std::max(drawnSubDeg, d);
                    // (times on the same clock only: a forced run's own-clock frames are on the steady clock)
                    const double ms = r.subDisplayTime && r.shown.locatedFor && r.shown.xrTime == r.submit ? std::fabs((r.subDisplayTime - r.shown.locatedFor) * 1e-6) : 0.0;
                    drawnSubMs = std::max(drawnSubMs, ms);
                    mism += d > 0.01 || ms > 0.5 ? 1u : 0u;
                }
                if (p && p->scene == 0 && p->drawn && p->shown.valid)
                {
                    if (r.shown.gameFrame == p->shown.gameFrame)
                        ++repeats;
                    else if (r.shown.gameFrame > p->shown.gameFrame + 1)
                        ++skips;
                    // the shown game time's step against the display's: what the picture's world moves by, in time
                    if (r.subDisplayTime && p->subDisplayTime && r.submit == p->submit)
                        gtime.add(((r.shown.gameTime - p->shown.gameTime) - (r.subDisplayTime - p->subDisplayTime) * 1e-9) * 1e3, r.index);
                }
                if (!p || !n || p->scene != 0 || n->scene != 0 || !p->shown.valid || !n->shown.valid || !p->drawn || !n->drawn)
                    continue;
                double e[3], t[3], se[3], st[3];
                float f0[3], f1[3], f2[3];
                fwdOf(p->subQ, f0), fwdOf(r.subQ, f1), fwdOf(n->subQ, f2);
                for (int k = 0; k < 3; ++k)
                {
                    e[k] = (r.shown.cam[k] - 0.5 * (p->shown.cam[k] + n->shown.cam[k])) * 1e3;                     // mm
                    t[k] = (r.shown.cam[3 + k] - 0.5 * (p->shown.cam[3 + k] + n->shown.cam[3 + k])) * 180.0 / kPi; // deg
                    se[k] = (r.subP[k] - 0.5 * (p->subP[k] + n->subP[k])) * 1e3;
                    st[k] = (f1[k] - 0.5 * (f0[k] + f2[k])) * 180.0 / kPi;
                }
                // a camera cut (a jump over 20 cm or 5 degrees) is counted apart, not as a jump
                const double em = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), tm = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                if (em > 200.0 || tm > 5.0)
                {
                    ++cuts;
                    continue;
                }
                camPos.add3(e, r.index), camTurn.add3(t, r.index), subPos.add3(se, r.index), subTurn.add3(st, r.index);
            }
            char line[1600];
            std::snprintf(line, sizeof line,
                          "%zu frames (gameplay %llu, camera cuts %llu): camera jump %.2f mm mean, period-2 %.2f mm (%.3f deg at 3 m); camera turn jump %.3f deg, period-2 %.3f; "
                          "submitted head jump %.2f mm / %.3f deg, period-2 %.2f mm / %.3f deg; wait interval %.2f ms sd %.2f period-2 %.2f; display step off %.3f ms "
                          "period-2 %.3f, missed %llu; end margin %.2f ms sd %.2f period-2 %.2f; located %.2f ms ahead of the wait, period-2 %.2f; game step %.2f ms "
                          "sd %.2f period-2 %.2f, against the display %.2f ms sd %.2f period-2 %.2f; held minus shown %.2f period-2 %.2f; repeats %llu skips %llu; "
                          "drawn vs submitted %llu off (max %.3f deg, %.2f ms); GPU done by the next wait %s%.1f%%",
                          v.size(), static_cast<unsigned long long>(play), static_cast<unsigned long long>(cuts), camPos.mean(), camPos.p2v(), std::atan(camPos.p2v() / 3000.0) * 180.0 / kPi,
                          camTurn.mean(), camTurn.p2v(), subPos.mean(), subTurn.mean(), subPos.p2v(), subTurn.p2v(), wait.mean(), wait.sd(), wait.p2(),
                          dstep.mean(), dstep.p2(), static_cast<unsigned long long>(missed), margin.mean(), margin.sd(), margin.p2(), ahead.mean(), ahead.p2(),
                          gdt.mean(), gdt.sd(), gdt.p2(), gtime.mean(), gtime.sd(), gtime.p2(), lag.mean(), lag.p2(),
                          static_cast<unsigned long long>(repeats), static_cast<unsigned long long>(skips),
                          static_cast<unsigned long long>(mism), drawnSubDeg, drawnSubMs, readyN ? "" : "(unknown) ", readyN ? 100.0 * readyY / readyN : 0.0);
            return line;
        }

        // The writer: raw records to the file, the summaries to the log, off the eye thread.
        struct RingWriter
        {
            std::mutex m;
            std::condition_variable cv;
            std::deque<std::vector<RingRec>> q;
            std::thread th;
            bool started = false;
            FILE *f = nullptr;
            size_t bytes = 0;
            std::string path;
            std::vector<RingRec> seg;
            int segNow = -2;
            void line(const RingRec &r)
            {
                if (!f)
                    return;
                const int n = std::fprintf(
                    f,
                    "R %llu %d %d %d%d%d%d%d%d%d %lld %lld %lld %lld %lld %.5f %.5f %.5f %.5f %.4f %.4f %.4f %llu %d %llu %.3f %.6f %.4f %.4f %.4f %.5f %.5f %.5f "
                    "%.7f %.7f %.7f %.7f %.5f %.5f %.5f %lld %lld %.7f %.7f %.7f %.7f %.5f %.5f %.5f %u %u %lld %lld %lld %.3f %d %d %.4f %.4f %.4f %.5f %.5f %.5f %d\n",
                    static_cast<unsigned long long>(r.index), r.seg, r.scene, r.submit, r.render, r.focused, r.paced, r.ahead, r.drawn, r.fresh,
                    static_cast<long long>(r.tWait), static_cast<long long>(r.displayTime), static_cast<long long>(r.period), static_cast<long long>(r.nowXr),
                    static_cast<long long>(r.locatedFor), r.locQ[0], r.locQ[1], r.locQ[2], r.locQ[3], r.locP[0], r.locP[1], r.locP[2],
                    static_cast<unsigned long long>(r.picked), r.shown.valid ? 1 : 0, static_cast<unsigned long long>(r.shown.gameFrame), r.shown.dt * 1e3,
                    r.shown.gameTime, r.shown.cam[0], r.shown.cam[1], r.shown.cam[2], r.shown.cam[3], r.shown.cam[4], r.shown.cam[5], r.shown.q[0], r.shown.q[1],
                    r.shown.q[2], r.shown.q[3], r.shown.p[0], r.shown.p[1], r.shown.p[2], static_cast<long long>(r.shown.locatedFor),
                    static_cast<long long>(r.subDisplayTime), r.subQ[0], r.subQ[1], r.subQ[2], r.subQ[3], r.subP[0], r.subP[1], r.subP[2], r.image[0], r.image[1],
                    static_cast<long long>(r.tRelease), static_cast<long long>(r.tEnd), static_cast<long long>(r.nowXrEnd), r.fenceMs, r.ready,
                    r.shown.xrTime ? 1 : 0, r.shown.raw[0], r.shown.raw[1], r.shown.raw[2], r.shown.raw[3], r.shown.raw[4], r.shown.raw[5], r.shown.cut);
                bytes += n > 0 ? static_cast<size_t>(n) : 0u;
            }
            void run()
            {
                for (;;)
                {
                    std::vector<RingRec> v;
                    {
                        std::unique_lock<std::mutex> lock(m);
                        cv.wait(lock, [&] { return !q.empty(); });
                        v = std::move(q.front());
                        q.pop_front();
                    }
                    if (v.empty())
                        break; // (the last batch)
                    if (f)
                    {
                        for (const RingRec &r : v)
                            line(r);
                        std::fflush(f);
                        if (bytes > (64u << 20))
                        {
                            std::fprintf(stderr, "[vr-ring] %s is 64 MB: the raw records stop, the summaries go on\n", path.c_str());
                            std::fclose(f), f = nullptr;
                        }
                    }
                    std::fprintf(stderr, "[vr-ring] %s\n", ringSummary(v).c_str());
                    // the bench: a summary per finished segment
                    for (const RingRec &r : v)
                    {
                        if (r.seg != segNow)
                        {
                            if (segNow >= 0 && seg.size() > 72)
                            {
                                static const char *names[kSegCount] = {"as shipped", "render-ahead off", "the newest views", "pace off", "early release"};
                                std::fprintf(stderr, "[vr-bench] vibration segment %d (%s, %d blinks): %s\n", segNow, names[segNow], segNow + 1,
                                             ringSummary(seg).c_str());
                            }
                            seg.clear();
                            segNow = r.seg;
                        }
                        if (r.seg >= 0)
                            seg.push_back(r);
                    }
                }
                if (f)
                    std::fclose(f), f = nullptr;
            }
            void push(std::vector<RingRec> &&v)
            {
                if (!started)
                {
                    started = true;
                    const char *e = std::getenv("SOTC_VR_RING");
                    if (e && *e)
                        path = std::strcmp(e, "0") ? e : "";
                    else
                    {
                        const char *data = std::getenv("XDG_DATA_HOME"), *home = std::getenv("HOME");
                        path = data && *data ? std::string(data) + "/SotCFrameVR/vr-ring.txt" : home ? std::string(home) + "/.local/share/SotCFrameVR/vr-ring.txt" : "";
                    }
                    if (!path.empty() && (f = std::fopen(path.c_str(), "w")))
                        std::fprintf(f, "#ring 1 index seg scene flags(submit render focused paced ahead drawn fresh) tWait displayTime period nowXr locatedFor locQ4 "
                                        "locP3 picked shownValid shownFrame dtMs gameTime cam6 drawnQ4 drawnP3 drawnFor subDisplayTime subQ4 subP3 img0 img1 tRelease "
                                        "tEnd nowXrEnd fenceMs ready drawnXr raw6 cut\n");
                    std::fprintf(stderr, "[vr-ring] a record per display frame: summaries here every 10 s, the records %s%s\n", f ? "in " : "not kept",
                                 f ? path.c_str() : "");
                    th = std::thread([this] { run(); });
                }
                if (v.empty() && !th.joinable())
                    return;
                {
                    std::lock_guard<std::mutex> lock(m);
                    q.push_back(std::move(v));
                }
                cv.notify_one();
            }
            void finish()
            {
                if (!started || !th.joinable())
                    return;
                {
                    std::lock_guard<std::mutex> lock(m);
                    q.push_back(std::vector<RingRec>{});
                }
                cv.notify_one();
                th.join();
            }
        } g_ringWriter;

        // Hand the finished records to the writer: every one before `upTo` (a record is finished once the next frame's
        // wait has said whether its GPU work was done).
        void ringFlush(uint64_t upTo)
        {
            if (upTo <= g_ringFlushed)
                return;
            if (upTo - g_ringFlushed > kRing)
                g_ringFlushed = upTo - kRing;
            std::vector<RingRec> v;
            v.reserve(static_cast<size_t>(upTo - g_ringFlushed));
            for (uint64_t i = g_ringFlushed; i < upTo; ++i)
            {
                const RingRec &r = g_ring[i % kRing];
                if (r.index == i && (r.submit || r.paced))
                    v.push_back(r);
            }
            g_ringFlushed = upTo;
            if (!v.empty())
                g_ringWriter.push(std::move(v));
        }

        // ---- the vibration bench
        int g_benchSeg = -1;
        double g_benchT0 = -1;
        float benchLen()
        {
            static const float len = std::max(0.0f, envF("SOTC_VR_VIB_BENCH", 0.0f));
            return len;
        }
        void benchStep(double now)
        {
            const float len = benchLen();
            if (len <= 0)
                return;
            if (g_benchT0 < 0)
                g_benchT0 = now;
            const int seg = static_cast<int>(static_cast<long>((now - g_benchT0) / len) % kSegCount);
            if (seg != g_benchSeg)
            {
                std::fprintf(stderr, "[vr-bench] vibration segment %d from %.1f s (%d blinks)\n", seg, now - g_benchT0, seg + 1);
                g_benchSeg = seg;
            }
        }
    }
    RingRec &ringNow() { return g_ring[(x.index + kRing - 1) % kRing]; } // (beginFrame has counted this turn's frame)
    int benchSegment() { return g_benchSeg; }
    float benchBlink(double now)
    {
        const float len = benchLen();
        if (len <= 0 || g_benchSeg < 0)
            return 1.0f;
        const double into = std::fmod(now - g_benchT0, static_cast<double>(len));
        // segment k opens with k + 1 blinks, 0.12 s of black every 0.4 s
        const int k = static_cast<int>(into / 0.4);
        return k <= g_benchSeg && into - k * 0.4 < 0.12 ? 0.0f : 1.0f;
    }
    // SOTC_VR_AHEAD (default on): the GL backend draws the gameplay eyes one display frame ahead, so the views are
    // located for the frame after this one's display time. The bench's segment 1 turns it off.
    bool aheadNow()
    {
        static const bool on = !std::getenv("SOTC_VR_AHEAD") || std::atoi(std::getenv("SOTC_VR_AHEAD")) != 0;
        return on && g_benchSeg != kSegAheadOff;
    }
    bool earlyReleaseNow()
    {
        static const bool on = std::getenv("SOTC_VR_EARLY_RELEASE") && std::atoi(std::getenv("SOTC_VR_EARLY_RELEASE")) != 0;
        return x.vulkan && aheadNow() && (on || g_benchSeg == kSegEarlyRelease);
    }
    bool newestViewsNow() { return g_benchSeg == kSegNewestViews; }
    namespace
    {
        std::atomic<bool> g_vibCapturing{false};
    }
    bool vibCapturing() { return g_vibCapturing.load(std::memory_order_relaxed); }
    void setVibCapturing(bool on) { g_vibCapturing.store(on, std::memory_order_relaxed); }

    static bool aheadOn() { return aheadNow(); }
    bool beginFrame(Frame &f)
    {
        f = Frame{};
        if (!x.session)
            return false;
        pollEvents();
        if (x.quit)
            return false;
        const Settings &s = settings();
        const double now = nowS();
        f.now = now;
        if (!x.running)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return false;
        }
        perfLine(now);
        benchStep(now);
        if (x.index >= 2 && (x.index - g_ringFlushed) >= 720u)
            ringFlush(x.index - 1); // (every 10 s at 72 Hz; the newest one waits for its GPU check below)
        RingRec &rr = g_ring[x.index % kRing];
        rr = RingRec{};
        rr.index = x.index;
        rr.seg = g_benchSeg;
        // A forced run in standby: own-clock frames for force_hz between the runtime's (about 10 a second there).
        if (s.forceRender && s.forceHz > 0 && now < x.pacedUntil)
        {
            const double period = 1.0 / s.forceHz;
            if (x.nextPaced > now)
            {
                const double waitStart = nowS();
                std::this_thread::sleep_for(std::chrono::duration<double>(x.nextPaced - now));
                x.waitS += nowS() - waitStart;
            }
            x.nextPaced = std::max(x.nextPaced + period, nowS());
            f.paced = true;
            f.render = true;
            f.focused = false;
            f.period = static_cast<int64_t>(period * 1e9);
            ++x.paced;
            rr.paced = true;
        }
        else
        {
            XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            const double waitStart = nowS();
            if (!ok(a.xrWaitFrame(x.session, &wi, &fs), "xrWaitFrame"))
                return false;
            x.waitS += nowS() - waitStart;
            XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
            if (!ok(a.xrBeginFrame(x.session, &bi), "xrBeginFrame"))
                return false;
            f.submit = true;
            f.displayTime = fs.predictedDisplayTime;
            f.period = fs.predictedDisplayPeriod;
            f.render = fs.shouldRender || s.forceRender;
            x.periodMs = fs.predictedDisplayPeriod / 1e6;
            if (x.lastDisplay && fs.predictedDisplayPeriod > 0)
            {
                const double steps = static_cast<double>(fs.predictedDisplayTime - x.lastDisplay) / static_cast<double>(fs.predictedDisplayPeriod);
                if (steps > 1.5)
                    x.missed += static_cast<uint64_t>(steps - 0.5);
            }
            x.lastDisplay = fs.predictedDisplayTime;
            if (s.forceRender && !fs.shouldRender && s.forceHz > 0)
            {
                x.pacedUntil = now + 2.0;
                x.nextPaced = nowS() + 1.0 / s.forceHz;
            }
        }
        rr.tWait = steadyNsNow();
        rr.nowXr = xrNow();
        rr.submit = f.submit, rr.render = f.render, rr.displayTime = f.displayTime, rr.period = f.period;
        {
            // the last frame's GPU work: done by this wait? (its picture was due at its display time, before now)
            RingRec &prev = g_ring[(x.index + kRing - 1) % kRing];
#if defined(PS2X_VK)
            if (prev.index + 1 == x.index && prev.serial && x.vulkan)
                prev.ready = vkgl::submissionDone(prev.serial);
#endif
        }
        // The game's pace (round 8): this display frame's guest VBlank, so the game starts its next frame now and it's
        // there for the next display frame's pick-up. The interval is the eye loop's own, smoothed (a forced run's
        // own clock can run under its rate).
        if (g_vblankPost && paceOn() && g_benchSeg != kSegPaceOff)
        {
            const uint64_t t = steadyNs();
            const uint64_t last = g_lastDisplayVBlankNs.load(std::memory_order_relaxed);
            if (last && t > last && t - last < 100000000u)
            {
                const uint64_t p = g_displayPeriodNs.load(std::memory_order_relaxed);
                g_displayPeriodNs.store(p ? (p * 15u + (t - last)) / 16u : t - last, std::memory_order_relaxed);
            }
            g_lastDisplayVBlankNs.store(t, std::memory_order_relaxed);
            g_vblankPost(g_vblankPostArg, t);
            if (!x.paceSaid)
            {
                x.paceSaid = true;
                std::fprintf(stderr, "[vr-pace] the game's frames released at the display's rate (a guest VBlank each display frame)\n");
            }
        }
        // Focus.
        const int state = x.state.load();
        x.focused = state == XR_SESSION_STATE_FOCUSED;
        f.focused = x.focused;
        // The head.
        float headQ[4] = {0, 0, 0, 1}, headP[3] = {0, 1.5f, 0};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        bool located = false;
        if (f.submit && !s.forceRender)
        {
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = f.displayTime + (aheadOn() ? f.period : 0); // (drawn one frame ahead: located for the frame it goes out in)
            rr.locatedFor = li.displayTime;
            li.space = x.local;
            XrViewState vs{XR_TYPE_VIEW_STATE};
            uint32_t vn = 0;
            if (XR_SUCCEEDED(a.xrLocateViews(x.session, &li, &vs, 2, &vn, views)) && vn == 2 &&
                (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) && (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
            {
                located = true;
                // the head: the eyes' middle, their orientation
                for (int i = 0; i < 3; ++i)
                    headP[i] = 0.5f * ((&views[0].pose.position.x)[i] + (&views[1].pose.position.x)[i]);
                std::memcpy(headQ, &views[0].pose.orientation, sizeof(headQ));
                static bool fovLogged = false;
                if (!fovLogged)
                {
                    fovLogged = true;
                    for (int e = 0; e < 2; ++e)
                        std::fprintf(stderr, "[vr] eye %d fov L %.3f R %.3f U %.3f D %.3f rad, at %.4f %.4f %.4f\n", e, views[e].fov.angleLeft, views[e].fov.angleRight,
                                     views[e].fov.angleUp, views[e].fov.angleDown, views[e].pose.position.x, views[e].pose.position.y, views[e].pose.position.z);
                }
            }
        }
        if (s.forceRender)
        {
            if (x.t0 < 0)
                x.t0 = now;
            syntheticHead(now - x.t0 + (aheadOn() ? f.period / 1e9 : 0.0), headQ, headP);
            for (int e = 0; e < 2; ++e)
            {
                const float off[3] = {e == 0 ? -0.032f : 0.032f, 0, 0};
                float o[3];
                quatRotate(headQ, off, o);
                std::memcpy(&views[e].pose.orientation, headQ, sizeof(headQ));
                views[e].pose.position = {headP[0] + o[0], headP[1] + o[1], headP[2] + o[2]};
                views[e].fov = {e == 0 ? -1.028f : -0.885f, e == 0 ? 0.885f : 1.028f, 0.864f, -1.048f}; // the Frame's (platform.md)
            }
            if (const char *fa = env("SOTC_VR_DIAG_FOV_ALT"))
            {
                // "<deg>": the views' fov shifted by +-deg on alternate display frames, as the worn runtime reports them
                // (vib3: two sets a frame apart, about 0.03 degrees)
                static uint64_t turn = 0;
                const float d = static_cast<float>(std::atof(fa) * kPi / 180.0) * ((turn++ & 1u) ? 1.0f : -1.0f);
                for (int e = 0; e < 2; ++e)
                    views[e].fov.angleLeft += d, views[e].fov.angleRight += d, views[e].fov.angleUp += d, views[e].fov.angleDown += d;
            }
            located = true;
        }
        // Recentre: once the app is really in view (0.4 s focused), on View held, on a system recentre; forced runs at once.
        if (x.recentreRequest.exchange(false))
            x.recentrePending = true;
        const bool inView = s.forceRender || (x.focused && x.focusedSince > 0 && now - x.focusedSince >= 0.4);
        if (located && x.recentrePending && inView)
        {
            x.recentrePending = false;
            x.yaw0 = yawOf(headQ);
            std::memcpy(x.origin, headP, sizeof(x.origin));
            x.recentred = true;
            f.recentred = true;
            std::fprintf(stderr, "[vr] recentred: yaw %.1f deg, head at %.3f %.3f %.3f\n", x.yaw0 * 180.0 / kPi, headP[0], headP[1], headP[2]);
            {
                // near1: the wearer's eye height, which the near view stands them at over Wander's ground: eye_height if
                // set; the head over the floor (STAGE) when the runtime knows it and it's a person's (0.9 to 2.2 m);
                // else 1.6 m. A forced run's synthetic head stands 1.5 m up on its neck: its own height.
                float h = s.eyeHeight;
                const char *how = "eye_height";
                if (!(h > 0.0f) && s.forceRender)
                    h = headP[1], how = "the synthetic head";
                if (!(h > 0.0f) && x.stage && f.submit)
                {
                    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                    if (XR_SUCCEEDED(a.xrLocateSpace(x.view, x.stage, f.displayTime, &loc)) && (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
                    {
                        const float y = loc.pose.position.y;
                        if (y >= 0.9f && y <= 2.2f)
                            h = y, how = "the headset over the floor";
                        else
                            std::fprintf(stderr, "[vr-near] the headset reads %.2f m over the floor: not taken\n", y);
                    }
                }
                if (!(h > 0.0f))
                    h = 1.6f, how = "the default";
                g_eyeH.store(h, std::memory_order_relaxed);
                std::fprintf(stderr, "[vr-near] eye height %.2f m (%s)\n", h, how);
            }
            LiveScale &ls = scaleState(); // (the eyes back at the shown camera: the live scale's offset goes)
            ls.off[0] = ls.off[1] = ls.off[2] = 0.0f;
        }
        if (!located)
            f.render = false;
        for (int e = 0; e < 2; ++e)
        {
            float q[4], p[3];
            toPlay(&views[e].pose.orientation.x, &views[e].pose.position.x, q, p);
            std::memcpy(f.eye[e].quat, q, sizeof(q));
            std::memcpy(f.eye[e].pos, p, sizeof(p));
            f.eye[e].fov[0] = views[e].fov.angleLeft, f.eye[e].fov[1] = views[e].fov.angleRight;
            f.eye[e].fov[2] = views[e].fov.angleUp, f.eye[e].fov[3] = views[e].fov.angleDown;
            if (!(f.eye[e].fov[1] > f.eye[e].fov[0]) || !(f.eye[e].fov[2] > f.eye[e].fov[3]))
            {
                const float fb[4] = {e == 0 ? -1.028f : -0.885f, e == 0 ? 0.885f : 1.028f, 0.864f, -1.048f};
                std::memcpy(f.eye[e].fov, fb, sizeof(fb));
            }
        }
        {
            float q[4], p[3];
            toPlay(headQ, headP, q, p);
            std::memcpy(f.head.quat, q, sizeof(q));
            std::memcpy(f.head.pos, p, sizeof(p));
        }
        if (located)
        {
            // The culling view for the game thread: on each side (left, right, up, down) the furthest either eye
            // reaches, plus the margin, kept short of 90 degrees. (The eyes' own fov: the left eye reaches further
            // left than right, the Frame's look further down than up.)
            float side[4] = {0, 0, 0, 0};
            for (int e = 0; e < 2; ++e)
            {
                side[0] = std::max(side[0], -f.eye[e].fov[0]);
                side[1] = std::max(side[1], f.eye[e].fov[1]);
                side[2] = std::max(side[2], f.eye[e].fov[2]);
                side[3] = std::max(side[3], -f.eye[e].fov[3]);
            }
            const float m = s.cullMarginDeg * static_cast<float>(kPi / 180.0), cap = static_cast<float>(84.0 * kPi / 180.0);
            std::lock_guard<std::mutex> lock(g_cullMutex);
            std::memcpy(g_cullQuat, f.head.quat, sizeof(g_cullQuat));
            for (int i = 0; i < 4; ++i)
                g_cullTan[i] = std::tan(std::clamp(side[i] + m, 0.05f, cap));
            g_cullValid = true;
        }
        // head_translation: the head centre's movement scaled, the eye offsets kept.
        if (s.headTranslation != 1.0f)
            for (int e = 0; e < 2; ++e)
                for (int i = 0; i < 3; ++i)
                    f.eye[e].pos[i] = f.head.pos[i] * s.headTranslation + (f.eye[e].pos[i] - f.head.pos[i]);
        for (int i = 0; i < 3; ++i)
            g_scalePivot[i] = 0.5f * (f.eye[0].pos[i] + f.eye[1].pos[i]);
        readPad(x.focused && !s.forceRender, now);
        if (s.forceRender && located && x.t0 >= 0)
            if (const char *list = env("SOTC_VR_DIAG_SCALE"))
            {
                // int1, a forced run: "<s>:<scale>,..." the live scale set at those seconds into the eye loop, the same
                // way the control sets it
                static size_t next = 0;
                const char *p = list;
                for (size_t k = 0; *p; ++k)
                {
                    char *e = nullptr;
                    const double at = std::strtod(p, &e);
                    if (e == p || *e != ':')
                        break;
                    const float v = std::clamp(static_cast<float>(std::strtod(e + 1, &e)), 1.0f, 4.0f);
                    if (k == next && now - x.t0 >= at)
                    {
                        ++next;
                        setScale(v, g_scalePivot, now, "SOTC_VR_DIAG_SCALE");
                        scaleState().showUntil = now + 1.0;
                    }
                    p = *e == ',' ? e + 1 : e;
                }
            }
        if (s.forceRender && located && x.t0 >= 0)
            if (const char *list = env("SOTC_VR_DIAG_NEAR"))
            {
                // near1, a forced run: "<s>:<metres>,..." the near view's distance set at those seconds into the eye loop,
                // the same way the control sets it
                static size_t next = 0;
                const char *p = list;
                for (size_t k = 0; *p; ++k)
                {
                    char *e = nullptr;
                    const double at = std::strtod(p, &e);
                    if (e == p || *e != ':')
                        break;
                    const float v = static_cast<float>(std::strtod(e + 1, &e));
                    if (k == next && now - x.t0 >= at)
                    {
                        ++next;
                        setNearDistance(v, now, "SOTC_VR_DIAG_NEAR");
                    }
                    p = *e == ',' ? e + 1 : e;
                }
            }
        if (!g_act.attached && g_gz.attached)
        {
            // no controllers: the gaze alone
            XrActiveActionSet as{g_gz.set, XR_NULL_PATH};
            XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
            si.countActiveActionSets = 1;
            si.activeActionSets = &as;
            a.xrSyncActions(x.session, &si);
        }
        if (s.sameEyes)
            f.eye[1] = f.eye[0]; // (a test: both eyes the left eye's view, for an exact one-eye A/B)
        if (s.foveation > 0)
        {
            // The gaze at the same display time as the views the frame is drawn with (located in the same space).
            Gaze gz = readGaze(views, located && f.submit && !s.forceRender ? f.displayTime + (aheadOn() ? f.period : 0) : 0);
            // SOTC_VR_FOVEATION_CYCLE=<s> (the wear bench, diag.env): foveation off, the fixed map, then following the
            // gaze, each for that many seconds in turn, with each segment's eye frames and missed display frames.
            static const double cycle = std::max(0.0, static_cast<double>(envF("SOTC_VR_FOVEATION_CYCLE", 0.0f)));
            int seg = -1;
            if (cycle > 0)
            {
                static double t0 = now;
                static int lastSeg = -1;
                static uint64_t segFrames = 0, segMissed = 0;
                static double segAt = now;
                const long n = static_cast<long>((now - t0) / cycle);
                seg = static_cast<int>(n % 3);
                if (seg != lastSeg)
                {
                    static const char *names[3] = {"off", "fixed", "gaze"};
                    if (lastSeg >= 0)
                        std::fprintf(stderr, "[vr-bench] segment %ld (%s): %llu eye frames in %.1f s (%.1f a second), %llu display frames missed\n", n - 1, names[lastSeg],
                                     static_cast<unsigned long long>(x.index - segFrames), now - segAt, (x.index - segFrames) / std::max(0.001, now - segAt),
                                     static_cast<unsigned long long>(x.missed - segMissed));
                    lastSeg = seg, segFrames = x.index, segMissed = x.missed, segAt = now;
                }
                if (seg != 2)
                    gz = Gaze{};
            }
            steerFovea(gz, f);
            if (seg == 0)
                f.fovea.level = 0;
        }
        rr.focused = f.focused;
        rr.ahead = aheadOn();
        std::memcpy(rr.locQ, f.head.quat, sizeof(rr.locQ));
        std::memcpy(rr.locP, f.head.pos, sizeof(rr.locP));
        if (s.forceRender)
            rr.locatedFor = static_cast<int64_t>((now + (aheadOn() ? f.period / 1e9 : 0.0)) * 1e9); // (forced: the steady clock's)
        f.index = x.index++;
        return true;
    }

    uint32_t acquire(int eye)
    {
        Chain &c = x.eyes[eye];
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (!ok(a.xrAcquireSwapchainImage(c.chain, &ai, &c.index), "xrAcquireSwapchainImage"))
            return 0;
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        if (!ok(a.xrWaitSwapchainImage(c.chain, &wi), "xrWaitSwapchainImage"))
            return 0;
        c.acquired = true;
#if defined(PS2X_VK)
        if (x.vulkan && c.index < c.images.size())
            vkgl::swapchainUse(c.images[c.index], true);
#endif
        g_ring[(x.index + kRing - 1) % kRing].image[eye & 1] = c.index;
        return c.index < c.images.size() ? c.images[c.index] : 0;
    }

    void release(int eye)
    {
        Chain &c = x.eyes[eye];
        if (!c.acquired)
            return;
#if defined(PS2X_VK)
        if (x.vulkan && c.index < c.images.size())
            vkgl::swapchainUse(c.images[c.index], false);
#endif
        {
            RingRec &rr = g_ring[(x.index + kRing - 1) % kRing];
            rr.tRelease = steadyNsNow();
#if defined(PS2X_VK)
            if (x.vulkan)
                rr.serial = vkgl::lastSubmitted();
#endif
        }
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        a.xrReleaseSwapchainImage(c.chain, &ri);
        c.acquired = false;
    }

    void endFrame(const Frame &f, bool drawn, uint32_t w, uint32_t h)
    {
        ++x.frames;
        RingRec &rr = g_ring[f.index % kRing];
        if (rr.index == f.index)
        {
            rr.drawn = drawn;
            std::memcpy(rr.subQ, f.head.quat, sizeof(rr.subQ));
            std::memcpy(rr.subP, f.head.pos, sizeof(rr.subP));
            rr.subDisplayTime = f.submit ? f.displayTime : static_cast<int64_t>(f.now * 1e9); // (forced: this turn's own clock)
        }
        if (!f.submit)
        {
            if (rr.index == f.index)
                rr.tEnd = steadyNsNow();
            return;
        }
        XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        const XrCompositionLayerBaseHeader *layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer)};
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = f.displayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        if (drawn)
        {
            // Each view with the pose it was drawn from, back in the local space (the recentre's inverse).
            float qy[4];
            quatYaw(x.yaw0, qy);
            for (int e = 0; e < 2; ++e)
            {
                float q[4], p[3];
                quatMul(qy, f.eye[e].quat, q);
                quatRotate(qy, f.eye[e].pos, p);
                pv[e].pose.orientation = {q[0], q[1], q[2], q[3]};
                pv[e].pose.position = {p[0] + x.origin[0], p[1] + x.origin[1], p[2] + x.origin[2]};
                pv[e].fov = {f.eye[e].fov[0], f.eye[e].fov[1], f.eye[e].fov[2], f.eye[e].fov[3]};
                pv[e].subImage.swapchain = x.eyes[e].chain;
                pv[e].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(w), static_cast<int32_t>(h)}};
                pv[e].subImage.imageArrayIndex = 0;
            }
            layer.space = x.local;
            layer.viewCount = 2;
            layer.views = pv;
            ei.layerCount = 1;
            ei.layers = layers;
            ++x.submitted;
        }
        ok(a.xrEndFrame(x.session, &ei), "xrEndFrame");
        if (rr.index == f.index)
            rr.tEnd = steadyNsNow(), rr.nowXrEnd = xrNow();
    }

    void notePerf(double cpuMs, double gpuMs, double waitMs, bool fresh, uint32_t, uint32_t, const char *scene, uint32_t worldDraws)
    {
        if (fresh)
            x.worldDraws += worldDraws, ++x.drawFrames;
        x.eyeCpuS += cpuMs / 1e3;
        x.cpuS += threadS() * 0.0; // (the thread's CPU is sampled from /proc by the run scripts)
        if (gpuMs > 0)
            x.gpuS += gpuMs / 1e3, ++x.gpuN;
        x.eyeWaitS += waitMs / 1e3;
        x.fresh += fresh ? 1u : 0u;
        if (scene)
            ++x.scenes[scene[0] == 'p' ? 0 : scene[0] == 'c' ? 1 : 2];
    }

    long diagTurn(double now, double &into)
    {
        const double each = diagEach();
        into = 0;
        if (each <= 0 || x.t0 < 0 || !settings().forceRender)
            return -1;
        const double t = std::max(0.0, now - x.t0);
        into = t - std::floor(t / each) * each;
        return static_cast<long>(t / each);
    }

    void steadyLine(const char *line)
    {
        const char *path = settings().steady;
        if (!path)
            return;
        if (!x.steady)
            x.steady = std::fopen(path, "w");
        if (!x.steady)
            return;
        std::fputs(line, x.steady);
        const double now = nowS();
        if (now - x.steadyFlush > 1.0)
            std::fflush(x.steady), x.steadyFlush = now;
    }

    void stop()
    {
        if (x.steady)
            std::fclose(x.steady), x.steady = nullptr;
        ringFlush(x.index);
        g_ringWriter.finish();
        if (x.session && x.running)
        {
            a.xrRequestExitSession(x.session);
            // keep polling until it stops (a second at most)
            const double until = nowS() + 1.0;
            while (x.running && nowS() < until)
            {
                pollEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        for (Chain &c : x.eyes)
            if (c.chain)
                a.xrDestroySwapchain(c.chain), c.chain = XR_NULL_HANDLE;
        if (g_act.set)
            a.xrDestroyActionSet(g_act.set), g_act = Actions{};
        if (x.view)
            a.xrDestroySpace(x.view), x.view = XR_NULL_HANDLE;
        if (x.stage)
            a.xrDestroySpace(x.stage), x.stage = XR_NULL_HANDLE;
        if (x.local)
            a.xrDestroySpace(x.local), x.local = XR_NULL_HANDLE;
        if (x.session)
            a.xrDestroySession(x.session), x.session = XR_NULL_HANDLE;
        if (x.instance)
            a.xrDestroyInstance(x.instance), x.instance = XR_NULL_HANDLE;
        x.exists = false;
        x.running = false;
        std::lock_guard<std::mutex> lock(g_padMutex);
        g_padLive = false;
        g_padButtons = 0;
        std::fprintf(stderr, "[vr] OpenXR shut down%s\n", x.safety ? " (SAFETY stop)" : "");
    }

    // ---------------------------------------------------------------- the game's side
    bool held()
    {
        if (!enabled() || !x.exists || settings().forceRender)
            return false;
        const int s = x.state.load();
        return s != XR_SESSION_STATE_FOCUSED && s != XR_SESSION_STATE_STOPPING && s != XR_SESSION_STATE_EXITING && s != XR_SESSION_STATE_LOSS_PENDING &&
               !x.quit.load();
    }

    void holdWhileUnfocused()
    {
        if (!held())
            return;
        std::fprintf(stderr, "[vr] not focused: the game holds\n");
        const double start = nowS();
        while (held())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::fprintf(stderr, "[vr] headset focused: the game goes on (held %.1f s)\n", nowS() - start);
    }

    void rumble(float small, float large)
    {
        static int logged = 0;
        if ((small > 0.0f || large > 0.0f) && logged < 3)
            ++logged, std::fprintf(stderr, "[vr] the game's motors: small %.0f large %.2f\n", small, large);
        g_rumbleAmp.store(std::clamp(std::max(small * 0.6f, large), 0.0f, 1.0f), std::memory_order_relaxed);
        g_rumbleAt.store(nowS(), std::memory_order_relaxed);
    }

    bool pad(uint32_t &buttons, float axes[4])
    {
        std::lock_guard<std::mutex> lock(g_padMutex);
        buttons = g_padButtons;
        for (int i = 0; i < 4; ++i)
            axes[i] = g_padAxes[i];
        return g_padLive;
    }
}

#else // !PS2X_VR

namespace native_vr
{
    bool enabled() { return false; }
    void noteFrameCamera(const float *, const float *, float, uint64_t, const float *, float, const float *) {}
    bool paceOn() { return false; }
    bool cullView(float *, float *) { return false; }
    void noteGameFrame(double, bool) {}
    FrameCamera takeFrameCamera() { return {}; }
    void holdWhileUnfocused() {}
    bool held() { return false; }
    void rumble(float, float) {}
    bool pad(uint32_t &buttons, float axes[4])
    {
        buttons = 0;
        axes[0] = axes[1] = axes[2] = axes[3] = 0.0f;
        return false;
    }
}

#endif
