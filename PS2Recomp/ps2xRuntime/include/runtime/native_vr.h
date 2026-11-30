#pragma once

// The Steam Frame VR title (SOTC_VR=1, set by the launcher for the SotCFrameVR folder): an OpenXR session on the
// native renderer's own GL context, the eyes drawn by the GL backend's render thread (native_renderer_gl.cpp) from the
// newest recorded frame at the display's rate, the Frame's controllers merged into the game's pad. Linux AArch64 only
// (PS2X_VR); everywhere else enabled() is false and nothing here runs.

#include <cstdint>

namespace native_vr
{
    // SOTC_VR=1 on a PS2X_VR build. Read once.
    bool enabled();

    // ---- game thread ----
    // The camera the frame being recorded was drawn with: the camera context's clip matrix (+0x5A0, the model hooks'
    // camera) and view matrix (+0x1A0), columns; the cinema bars' amount (0 none, 1 full). Called before endFrame.
    // wideInv: the frame was drawn and culled through the head's wide camera (the camera context's projections turned
    // to where the head looks and widened, cullView below): the clip-space map back from those matrices to the game's
    // own (clip_game = wideInv x clip_wide); clip and view stay the game's own camera.
    // dt: the game's step for this frame (seconds, GAMECORE's +0x180), for the cadence log.
    void noteFrameCamera(const float clip[16], const float view[16], float bars, uint64_t gameFrame, const float *wideInv = nullptr, float dt = 0.0f);
    struct FrameCamera
    {
        float clip[16] = {};
        float view[16] = {};
        float bars = 0.0f;
        uint64_t gameFrame = 0;
        bool valid = false;
        bool wide = false;       // the frame's draws went through the head's wide camera
        float wideInv[16] = {};  // their clip back to the game camera's (see noteFrameCamera)
        float dt = 0.0f;         // the game's step for this frame (s)
        double gameTime = 0.0;   // the game's steps summed (s)
    };
    // The game's view for culling and level of detail (game thread, once a game frame): the newest head orientation
    // (play space) and the tangents of the angles the culling camera must cover left, right, up and down (the two eyes'
    // own fov on each side plus the cull margin). False: no head yet, or not wanted (cull=game, the identity gate).
    bool cullView(float quat[4], float tanSide[4]);
    // The game thread's CPU over its last frame and whether that frame used the wide camera ([vr-perf]).
    void noteGameFrame(double cpuMs, bool wide);
    FrameCamera takeFrameCamera(); // the GL backend's endFrame: what was noted for the frame it hands over

    // ---- the game's pace (SOTC_VR_PACE, round 8) ----
    // The game makes a frame per guest VBlank at most (its GP thread releases the next one at a VBlank once the last has
    // ended). With pacing on, the eye loop posts a guest VBlank at every display frame (beginFrame, right after the
    // wait), so the game releases one frame per display frame; the 60 Hz VBlank stands by while those come. The game's
    // VBlank thread still does its 60 Hz work (the VBlank count the cutscenes run on, the sound engine's tick) 60 times
    // a second: takeSlowTick says which of its turns do it.
    bool paceOn(); // SOTC_VR_PACE (and VR on)
    // The EE scheduler's: how a display frame posts its guest VBlank (called on the render thread).
    void setVBlankPoster(void (*post)(void *arg, uint64_t hostNs), void *arg);
    bool displayDrivesVBlank(); // a display VBlank came within the last 50 ms: the 60 Hz one stands by
    // At each guest VBlank (EE thread): a display one or the 60 Hz one, and the host time it stands for (steady clock ns).
    void noteVBlank(bool display, uint64_t hostNs);
    // The VBlank thread's turn (tickProcSound's hook): how many 60 Hz ticks' work this turn does (0, 1, or 2 after a
    // long display frame); giveBackSlowTick: one taken but not done (the turn switched threads first).
    int takeSlowTicks();
    void giveBackSlowTick();
    // Focus pause: while a session runs unfocused (standby, the system menu, a Steam launch before the headset is in
    // view) the game thread waits here; forced test runs never wait. Called by the GL backend's endFrame.
    void holdWhileUnfocused();
    bool held(); // the host loop pauses the sound stream while this is true

    // ---- input thread ----
    // The controllers as the game's pad. Buttons are PadButton bits (pressed = 1), axes left x, left y, right x,
    // right y in -1..1 with y down (the pad's own sense). False while there's no live input (no session, unfocused,
    // or a control still held from before focus came back).
    enum PadButton : uint32_t
    {
        kCross = 1u << 0, kCircle = 1u << 1, kSquare = 1u << 2, kTriangle = 1u << 3,
        kL1 = 1u << 4, kR1 = 1u << 5, kL2 = 1u << 6, kR2 = 1u << 7, kL3 = 1u << 8, kR3 = 1u << 9,
        kStart = 1u << 10, kSelect = 1u << 11, kUp = 1u << 12, kDown = 1u << 13, kLeft = 1u << 14, kRight = 1u << 15,
    };
    bool pad(uint32_t &buttons, float axes[4]);
    // The game's rumble (scePadSetActDirect: the small motor on or off, the large one's strength), 0..1 each; the eye
    // loop buzzes both controllers with the stronger while it's live.
    void rumble(float small, float large);

    // ---- render thread (the GL backend's eye loop, its GL context current) ----
    struct View
    {
        float pos[3] = {};               // metres, in the recentred play space (x right, y up, z back)
        float quat[4] = {0, 0, 0, 1};    // x y z w
        float fov[4] = {-1, 1, 1, -1};   // angle left, right, up, down (radians)
    };
    struct Frame
    {
        bool render = false;     // draw the eyes (the runtime asked, or a forced run)
        bool submit = false;     // a real OpenXR frame (xrBeginFrame done): end it with endFrame
        bool paced = false;      // a forced run's own-clock frame in standby (no OpenXR frame)
        bool focused = false;
        int64_t displayTime = 0; // predictedDisplayTime (ns)
        int64_t period = 0;      // predictedDisplayPeriod (ns)
        View eye[2];
        View head;               // the head between the eyes (for the HUD plane and the cinema's placing)
        double now = 0;          // seconds (steady clock)
        uint64_t index = 0;      // eye frames so far
        bool recentred = false;  // this frame applied a recentre (the HUD and the cinema are placed again)
        // Foveation (foveation above 0): where each eye's full-density region sits for this frame, as tangents of the
        // eye's picture (x right, y up), and its shape. state: 0 the fixed map (on the eye's axis), 1 following the
        // gaze, 2 holding through a lost gaze, 3 easing back to the fixed map.
        struct Fovea
        {
            int level = 0;
            int state = 0;
            float c[2][2] = {};
            float inner = 0, ramp = 1, gmax = 1; // degrees, degrees, the coarsest (1 / density)
        } fovea;
    };
    // Instance, session, swapchains and actions on the current GL context; eye size out. False: no runtime, the game
    // runs flat (the caller keeps its flat loop).
    bool start(uint32_t &eyeWidth, uint32_t &eyeHeight);
    bool running(); // a session exists (until it ends)
    // Waits for the next display frame (xrWaitFrame, or a forced run's own clock) and begins it. False: nothing to
    // draw this time round (no session yet, stopping, idle); quit() says whether to stop for good.
    bool beginFrame(Frame &f);
    bool quit();
    // The eye swapchains (0 left, 1 right): the GL texture to draw into this frame.
    uint32_t acquire(int eye);
    void release(int eye);
    // Ends a real frame: one projection layer, each view with the pose it was drawn from, the eye's image rect.
    void endFrame(const Frame &f, bool drawn, uint32_t width, uint32_t height);
    void stop();

    // ---- the eye maths ----
    // From a frame's camera: the game's intrinsics (clip x, y, w rows over camera space) inverted, with the camera
    // space turned into the play space's sense (x right, y up, z back); false when the camera can't be read.
    struct Intrinsics
    {
        float inv[9] = {}; // rows: canonical camera space = inv x (clip x, clip y, clip w)
        float fwd[9] = {}; // its inverse: (clip x, clip y, clip w) = fwd x canonical camera space
        float sign[3] = {1, 1, 1}; // canonical = sign x the game's camera space, axis by axis
        float fx = 0, fy = 0, cx = 0, cy = 0; // the game's: x_ndc = fx x / d + cx (d the depth), y alike
        float level[9] = {}; // rows: the levelled game camera frame from the canonical camera frame (pitch and roll out)
        float pitchDeg = 0, rollDeg = 0;
        bool ok = false;
    };
    Intrinsics intrinsics(const FrameCamera &camera);
    enum class EyeMode : int
    {
        Gameplay, // the game camera, levelled, plus the head's pose; the runtime's fov
        Cinema,   // the game camera from +-32 mm, its own projection, shifted so 3 m sits on the screen
        Identity, // the game camera and projection, both eyes (the replay purity gate)
    };
    // G: canonical camera space (model space through the draw's own clip and inv) to the eye's clip (x, y, w rows;
    // z row = w row). worldScale: apparent size (2 = twice as big).
    void eyeMatrix(const Intrinsics &in, const View &eye, int side, EyeMode mode, float G[16]);
    // A draw's clip matrix to the eye's: G x [inv x (clip rows x, y, w); 0 0 0 1].
    void eyeClip(const float G[16], const Intrinsics &in, const float clip[16], float out[16]);
    // The cinema screen: corners (top left, top right, bottom left, bottom right) in the play space, placed at yaw
    // `yaw` (radians) in front of a head at `height`, `aspect` = height / width of the picture.
    void cinemaCorners(float yaw, float height, float aspect, float out[4][3]);
    // The HUD plane's corners for a head view (yaw and pitch of the head, no roll), `aspect` as above.
    void hudCorners(const View &head, float aspect, float out[4][3]);
    // A play-space point into the eye's clip (x, y, w; z = w).
    void project(const View &eye, const float p[3], float clip[4]);
    float headYaw(const View &v); // radians, 0 looking down -z, left positive

    // The world's steadiness for one eye of one displayed frame: static points (a draw's clip and a model-space point)
    // as this eye shows them (through G) against where they belong for the pose it goes out with (through the frame
    // camera's full inverse, not the eye path's), in degrees: out = mean, 95th, max; then the same for the picture
    // drawn with the last eye frame's G (what showing a stale picture without reprojection would be off by).
    struct SteadyPoint
    {
        const float *clip = nullptr;
        float v[3] = {};
    };
    void steadyStats(const Intrinsics &in, const FrameCamera &cam, const View &eye, const float G[16], const float Gprev[16], const SteadyPoint *pts, int n,
                     double out[6]);

    // ---- settings and diagnostics (SOTC_VR_<KEY> at start) ----
    struct Settings
    {
        float worldScale = 1.0f;     // world_scale
        float headTranslation = 1.0f;// head_translation
        bool levelPitch = true;      // level_pitch
        float hudDistance = 1.5f;    // hud_distance (m)
        float hudFovDeg = 50.0f;     // hud_fov: degrees tall the game's 448 lines are on the HUD plane
        float cinemaDistance = 3.0f; // cinema_distance (m)
        float cinemaWidth = 3.6f;    // cinema_width (m)
        bool cinema = true;          // cutscenes = cinema
        uint32_t eyeSize = 0;        // eye_size: square eye images (0: 1440, clamped to the runtime's limit)
        float hudScale = 2.0f;       // the HUD picture's scale over 512 x 448
        bool forceRender = false;    // force_render
        bool headPath = false;       // head_path: the scripted head of a forced run
        float diagYaw = 0, diagPitch = 0; // diag_yaw, diag_pitch (degrees)
        float forceHz = 72.0f;       // force_hz: a forced run's own-clock rate in standby
        int dumpEvery = 0;           // dump_every: eye pictures every n eye frames (dump_dir)
        const char *dumpDir = nullptr;
        const char *steady = nullptr;// steady: the steadiness measure's file
        EyeMode eyeMode = EyeMode::Gameplay; // eye: gameplay / identity
        float runSeconds = 0;        // the run's length (forced runs), for the log
        bool cullHead = true;        // cull: head (the game culls for where the head looks) / game (its own camera)
        float cullMarginDeg = 15.0f; // cull_margin: degrees past the eyes' fov on every side
        int foveation = 0;           // foveation: 0 off, 1 never below the middle's density, 2 down to half, 3 to a quarter
        bool gazeFoveation = true;   // gaze_foveation: the full region follows the eyes (XR_EXT_eye_gaze_interaction)
        int foveationEyes = 3;       // foveation_eyes (a test): left / right foveates that eye only
        bool sameEyes = false;       // same_eyes (a test): both eyes the left eye's view (an exact A/B with foveation_eyes)
        bool pace = true;            // pace: a game frame per display frame (paceOn above); 0 the game's own 60 Hz VBlanks
    };
    const Settings &settings();
    // A forced run's head path is on and this is a test run: the [vr] SAFETY rule (a run that sees the session go
    // visible or focused stops at once).
    bool testRun();
    // A forced run's SOTC_VR_DIAG_YAW_LIST: the turn it's on now (counting from 0 over the whole run) and the seconds
    // into it; -1 without a list (SOTC_VR_DUMP_TURNS: the eye pictures once per turn, 3 s into it).
    long diagTurn(double now, double &into);
    // The cadence log (round 8, in the steadiness file as "C" lines): the shown world's pose for one displayed frame.
    // The head (the eyes' middle) and the levelled game camera in the game's world, as the eyes show the world: the
    // head's play-space pose taken back through the levelling, the camera's own sense and its view. pos 3, then the
    // forward (-z) and up (+y) directions, both for the head and for the camera. False when the camera can't be read.
    bool shownPose(const Intrinsics &in, const FrameCamera &cam, const View &head, float headOut[9], float camOut[9]);
    // The steadiness measure's line for one displayed frame (render thread).
    void steadyLine(const char *line);
    // [vr-perf] parts the eye loop times (render thread).
    void notePerf(double cpuMs, double gpuMs, double waitMs, bool fresh, uint32_t eyeW, uint32_t eyeH, const char *scene, uint32_t worldDraws = 0);
}
