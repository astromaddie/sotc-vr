#pragma once

// The Steam Frame VR title (SOTC_VR=1, set by the launcher for the SotCFrameVR folder): an OpenXR session on the
// native renderer's own GL context, the eyes drawn by the GL backend's render thread (native_renderer_gl.cpp) from the
// newest recorded frame at the display's rate, the Frame's controllers merged into the game's pad. Linux AArch64 only
// (PS2X_VR); everywhere else enabled() is false and nothing here runs.

#include <cstdint>
#include "runtime/native_vr_cinema.h"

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
    // wideT (near1): the culling camera stood at the shown camera's place, not the game camera's: the draws' clip x, y, w
    // rows, mapped back through wideInv and the game's intrinsics, give the canonical camera space point less wideT.
    void noteFrameCamera(const float clip[16], const float view[16], float bars, uint64_t gameFrame, const float *wideInv = nullptr, float dt = 0.0f,
                         const float *wideT = nullptr);
    struct FrameCamera
    {
        float clip[16] = {};
        float view[16] = {};
        float bars = 0.0f;
        uint64_t gameFrame = 0;
        bool valid = false;
        bool wide = false;       // the frame's draws went through the head's wide camera
        float wideInv[16] = {};  // their clip back to the game camera's (see noteFrameCamera)
        float wideT[3] = {};     // near1: where the culling camera stood, canonical game camera space (see noteFrameCamera)
        float dt = 0.0f;         // the game's step for this frame (s)
        double gameTime = 0.0;   // the game's steps summed (s)
        // The calmer camera (cam1, smoothCamera below): where the eyes stand for this frame, the levelled game camera
        // smoothed (world: position and the horizontal forward), the game's own levelled camera, and what the frame's
        // camera did (kCut*). The draws were culled for the shown camera.
        bool smoothed = false;
        float shownPos[3] = {}, shownFwd[3] = {0, 0, -1};
        float rawPos[3] = {}, rawFwd[3] = {0, 0, -1};
        int cut = 0;
        // near1: the eyes stand near Wander (nearView): the world scale the shown camera was placed with (the eye path
        // uses it, not the live one, so a scale step can't move the frame off its own placing); 0 the live scale.
        float viewScale = 0.0f;
        // The player character's position (world), for the body measure (SOTC_VR_BODY). near1: the view's anchor (Wander,
        // or Agro while he rides).
        bool hasPlayer = false;
        float player[3] = {};
    };
    // The levelled game camera in the game's world from a frame's camera (its clip and view; smoothing ignored):
    // position and the forward laid flat (unit). The world's up is locked to the game's vertical axis once it's
    // been seen near level (cam1: before, a camera looking steeply up or down could pick another world axis as up
    // and turn the world 90 degrees round the wearer).
    struct CamPose
    {
        float pos[3] = {};
        float fwd[3] = {0, 0, -1};
    };
    struct FrameCamera;
    bool levelledPose(const FrameCamera &cam, CamPose &out);
    // The calmer camera (cam1, SOTC_VR_CAMERA): one step per game frame (game thread). `key` names the frame it's for:
    // asked again with the same key it gives the same answer. Not gameplay (the cinema, no camera): it lets go, and
    // the next gameplay frame starts from the game's camera. A jump off the camera's own motion is a cut: a small one
    // glides in over SOTC_VR_CUT_GLIDE seconds, a big one is hidden by a quick fade (kCutFade, the eye loop's); the
    // camera's own motion goes through a light speed-adaptive low-pass. Head motion never goes through any of it.
    enum : int
    {
        kCutNone = 0,
        kCutGlide = 1,
        kCutFade = 2,
    };
    struct Shown
    {
        bool on = false; // false: the eyes at the game's camera (smoothing off, or not gameplay)
        CamPose pose;
        int cut = kCutNone;
        float scale = 0.0f; // near1: the world scale the near view was placed with (0: not the near view)
        // near1: where the game culls from for the near view (world): on the line from the anchor through the view, but
        // never closer to the anchor than the game hides him at (riding: the game camera's own distance)
        bool hasCull = false;
        float cull[3] = {};
    };
    Shown smoothCamera(uint64_t key, const CamPose &raw, float dt, bool gameplay);
    // near1 (SOTC_VR_VIEW=near, the default): the eyes stand near Wander at the wearer's own eye height, not at the game
    // camera. One step per game frame (game thread), after smoothCamera, keyed the same way. `calm` gives the heading
    // (the calmer camera's, or the game's own levelled camera when it's off), `raw` the game camera (the walls' limit:
    // never further back than it). anchor: Wander's position (+0x170), or Agro's while he rides; null: none this frame.
    // The view stands D metres (the live distance) behind the anchor along the heading, the floor at his soles (Agro's
    // ground riding), the wearer's eye height above it. Not gameplay, no anchor or SOTC_VR_VIEW=camera: `calm` as given.
    Shown nearView(uint64_t key, const Shown &calm, const CamPose &raw, const float *anchor, bool riding, float dt, bool gameplay);
    bool nearOn(); // SOTC_VR_VIEW is near (and VR on)
    // The frame's shown camera and the player's position, handed over with noteFrameCamera (called before it).
    void noteShown(const Shown &shown, const CamPose &raw, const float *player);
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

    // ---- the display-frame ring (round 9) ----
    // Always on: one record per display frame, filled by beginFrame, the eye loop and endFrame. Every 10 s a writer
    // thread prints a [vr-ring] summary (period-2 patterns, drawn against submitted, repeated game frames) and appends
    // the raw records to SOTC_VR_RING (default <data>/SotCFrameVR/vr-ring.txt, 0 for none; tools/steam_frame/vr_ring.py
    // reads it). The eye loop fills `shown` from the picture that goes out this turn.
    struct RingShown
    {
        bool valid = false;       // a gameplay picture with a readable camera
        uint64_t gameFrame = 0;   // the game frame it shows
        float dt = 0;             // that frame's game step (s)
        double gameTime = 0;      // the game's steps summed (s)
        float cam[6] = {};        // the levelled game camera as the eyes show it: position, forward (shownPose)
        float raw[6] = {};        // the game's own levelled camera (cam1: before the calmer camera), position, forward
        int cut = 0;              // the frame's cut (kCut*), 0 on repeats
        float q[4] = {0, 0, 0, 1}, p[3] = {}; // the head pose the picture was drawn with (play space)
        int64_t locatedFor = 0;   // the display time those views were located for
        bool xrTime = false;      // on XR time (a real frame); false: the steady clock (a forced run's own-clock frame)
    };
    struct RingRec
    {
        uint64_t index = 0;
        int seg = -1;             // the vibration bench's segment (SOTC_VR_VIB_BENCH), -1 without it
        int scene = -1;           // 0 gameplay, 1 cinema, -1 nothing drawn
        bool submit = false, render = false, focused = false, paced = false, ahead = false, drawn = false, fresh = false;
        int64_t tWait = 0;        // steady clock (ns) when the frame's wait returned
        int64_t displayTime = 0, period = 0, nowXr = 0; // xrWaitFrame's, and the XR time at the wait's return (0: unknown)
        int64_t locatedFor = 0;   // the display time this turn located the views for
        float locQ[4] = {0, 0, 0, 1}, locP[3] = {}; // this turn's located head (play space)
        uint64_t picked = 0;      // the newest game frame the eye loop holds this turn
        RingShown shown;
        int64_t subDisplayTime = 0; // what xrEndFrame was given
        float subQ[4] = {0, 0, 0, 1}, subP[3] = {}; // the submitted views' middle (play space)
        uint32_t image[2] = {0, 0}; // the swapchain images used
        int64_t tRelease = 0, tEnd = 0, nowXrEnd = 0; // steady ns at the release and after xrEndFrame; XR time after it
        float fenceMs = 0;        // the eye loop's wait before the release
        int ready = -1;           // the frame's GPU work done by the next frame's wait (Vulkan): 1, 0, -1 unknown
        uint64_t serial = 0;      // (the Vulkan submission that released the images)
    };
    RingRec &ringNow(); // this turn's record (render thread, between beginFrame and endFrame)
    void ringRelease(uint64_t vkSerial); // the images are being released now (the Vulkan submission's serial, 0 on GL)

    // ---- the vibration bench (SOTC_VR_VIB_BENCH=<seconds>, round 9) ----
    // Segments in turn, each that long, each starting with as many short black blinks as its number (1, 2, ...):
    // 0 as shipped, 1 render-ahead off, 2 the layer with the newest located views, 3 the game's pace off,
    // 4 render-ahead with the images released and the frame ended before the next pictures are recorded (Vulkan).
    enum BenchSeg : int
    {
        kSegShipped = 0, kSegAheadOff = 1, kSegNewestViews = 2, kSegPaceOff = 3, kSegEarlyRelease = 4, kSegCount = 5
    };
    int benchSegment();           // this display frame's segment, -1 without the bench
    float benchBlink(double now); // 0 during a segment's opening blinks, else 1
    bool aheadNow();              // render-ahead for this display frame (SOTC_VR_AHEAD, the bench)
    bool earlyReleaseNow();       // the images released and the frame ended before the next pictures (SOTC_VR_EARLY_RELEASE, segment 4)
    bool newestViewsNow();        // the layer with this turn's views instead of the drawn ones (segment 2)
    // The picture measure (SOTC_VR_VIB_MEASURE, round 10): while the eye loop captures, the game thread logs the
    // camera context it ended each frame with ([vr-vib-cam]).
    bool vibCapturing();
    void setVibCapturing(bool on);

    // ---- the eye maths ----
    // From a frame's camera: the game's intrinsics (clip x, y, w rows over camera space) inverted, with the camera
    // space turned into the play space's sense (x right, y up, z back); false when the camera can't be read.
    struct Intrinsics
    {
        float inv[9] = {}; // rows: canonical camera space = inv x (clip x, clip y, clip w)
        // cam1: the levelled game camera frame to the shown (smoothed) camera's: shown = shR x levelled + shT (game
        // units). Identity and 0 without the calmer camera.
        float shR[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        float shT[3] = {};
        float wideT[3] = {}; // near1: added to the camera space point the x, y, w fold gives (the culling camera's place)
        float scale = 0.0f;  // near1: the frame's own world scale (the near view's), 0 the live one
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
    // cine (2026-12-02): a cinema eye from h game units along the game camera's x (side 0 left, 1 right), the picture
    // shifted so what lies `convergence` units off sits on the screen. eyeMatrix's Cinema is this at 0.032 and 3.
    void cinemaEyeMatrix(const Intrinsics &in, int side, float half, float convergence, float G[16]);
    // The game camera of a frame in the game's world: its place and forward (the cinema's cut detector).
    bool cameraPose(const FrameCamera &cam, float pos[3], float fwd[3]);
    // The cinema stereo's limits from the settings (native_vr_cinema.h).
    CinemaLimits cinemaLimits();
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
        bool cinemaAdapt = true;     // cinema_adapt (cine): the cinema's stereo fitted to each shot's depth; 0 the fixed 32 mm at 3 m
        float cinemaHalf = 0.032f;   // cinema_separation: half the cinema eyes' separation at most (game units)
        float cinemaCrossed = 0.4f;  // cinema_crossed, cinema_uncrossed: the nearest content in front of the screen and the
        float cinemaUncrossed = 1.0f;// furthest behind it at most (degrees at the viewer)
        float cinemaBarRows = 0.15f; // cinema_bar_rows: the share of the picture's height under each bar left out of the depth
        int cineDump = 0;            // cine_dump (a test): both cinema pictures dumped this many cinema frames into each shot
        bool cineAB = false;         // cine_ab (a test): the dumps also draw the fixed stereo's pair, the same frame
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
        bool calmCamera = true;      // camera: calm (cam1, smoothCamera) / game (the eyes at the game's camera as it is)
        float cutGlide = 0.25f;      // cut_glide: seconds a small cut glides in over
        float cutFade = 0.25f;       // cut_fade: seconds a big cut's fade takes to come up from black
        float camMinHz = 4.0f;       // camera_min_hz, camera_beta: the low-pass's cutoff, min + beta x speed (units/s)
        float camBeta = 3.0f;
        float camBetaYaw = 0.15f;    // camera_beta_yaw: the same for the heading (per degree a second)
        int bodyEvery = 0;           // body: the body measure every n game frames (0 off)
        bool nearView = true;        // view: near (near1, nearView) / camera (the eyes at the shown game camera, rounds 1 to 13)
        float nearDistance = 2.0f;   // near_distance: metres behind Wander to start with (0.5 to 8)
        float eyeHeight = 0.0f;      // eye_height: the wearer's eye height in metres (0: the headset's, from the floor)
        float rideGround = 1.9f;     // ride_ground: Agro's place (+0x170) over the ground he stands on, game units
        float rideBack = 1.2f;       // ride_back: riding, the view stands this much further back (game units: Agro's half length)
        float anchorHz = 3.0f;       // near_hz: the anchor's low-pass across the ground (+ near_beta per unit/s)
        float anchorBeta = 1.0f;
        float floorHz = 1.2f;        // near_floor_hz: the floor's low-pass (a jump barely lifts the wearer)
        float camOffset[4] = {};     // camera_offset (a test): the shown camera moved x, y, z (right, up, back, game units) and turned (deg, left)
    };
    const Settings &settings();
    // int1: the world scale as the eye loop has it now (render thread). world_scale to start with; in gameplay, left
    // grip held with the right stick up or down steps it by 0.1 between 1.0 and 4.0, for the session only, scaled
    // about the wearer's eyes: play = scale x (the shown camera's levelled frame) + offset. A recentre puts the offset
    // back to 0. A forced run takes SOTC_VR_DIAG_SCALE=<s>:<value>,... (seconds into the eye loop) instead.
    float liveScale(float offset[3] = nullptr);
    // While the scale or the near view's distance is being changed and for a second after: the value to show near the
    // HUD ("1.8x", "2.0 m"; the newer of the two).
    bool scaleLabel(double now, char out[8]);
    // near1: the near view's distance behind Wander (metres, the live value: right grip held with the right stick up or
    // down steps it by 0.25 between 0.5 and 8) and the wearer's eye height the view stands them at (metres).
    float nearDistance();
    float eyeHeight();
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
