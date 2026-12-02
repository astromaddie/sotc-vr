# Shadow of the Colossus VR: architecture

2026-12-02, rounds 1 to 14 and 16 to 19. Celosia as a VR title on the Steam Frame: `SotCFrameVR`, the same package as the flat
`SotCFrame` (docs/STEAM_FRAME.md), with the launcher turning VR on by the folder's name. This is the current state;
chronology and the run notes go in docs/STEAM_FRAME.md.

## The probe facts

- Simulation: the game's own variable-step loop, released on guest VBlanks. Flat, those come at 60 Hz. In the VR title
  the eye loop posts one every display frame (round 8, below), so the game makes a frame per display frame. Its step
  is the EE clock between frame starts either way, so it doesn't know about the headset.
- Units: Wander stands 1.25 game units tall (measured, cam1 below), so a game unit is about 1.36 m if he's 1.7 m.
  The launcher sets `world_scale` 1.36; at 1 a game unit is a metre, as rounds 1 to 10 had it (from a decomp note,
  never checked).
- Camera: the camera context (`*(0x122A8F0 + 4 * *0x118FE4C)`) has the view matrix at +0x1A0 (world to camera) and
  the model hooks' clip matrix at +0x5A0 (projection times view, in the clip convention the native renderer draws with:
  x/w and y/w in -1..1, y up, depth from w). Every model draw's matrix is that clip matrix times the model's
  (`clipOf` in sotc_native.cpp). Layer 1 (the sky and the far scenery) and the shadow volumes use projections of their
  own (+0x40 and the third camera packet) with other near planes: the same x, y and w rows, another z row.
- Renderer: every 3D draw reaches the GL backend as `draw(mesh, clip[16], DrawState)`, recorded into a frame (draws,
  per-frame vertices, palettes, effects, uploads) that a render thread draws later. 2D draws (`DrawState::screen`)
  are already in clip space with an identity matrix: sprites, fades, the cinema bars, subtitles, the HUD gauges and
  the menus. The heat haze behind the eagle is the one 2D draw tested against depth (`screenDepthTest`), with a matrix
  that takes (x w, y w, w) to clip space.
- Cutscenes: the game draws its cinema bars (`drawDemoBar`) while one runs; their amount is the float at 0x1465A68
  (`getDemoBarFade` returns 1 minus it).

## How a display frame is drawn

The playbook's lesson from God Hand: there the picture was made at the game's rate and the eyes were resent between
game frames, and head turns judder. Here the eye loop draws the newest recorded frame again for every display frame
with that frame's predicted head pose. The game's frames only change what's drawn, never which pose it's drawn for.

- The render thread is the eye thread (`GlBackend::vrLoop`, native_renderer_gl.cpp). The OpenXR session runs on its
  GL context (native_vr.cpp). Each turn: `xrWaitFrame` and `xrBeginFrame`, the eyes located for the predicted display
  time, then the newest frame the game handed over is picked up if there is one (its uploads applied, its draws
  expanded), and both eyes are drawn from whatever frame is current.
- The hand-over: the game thread's `endFrame` puts its frame into a pending slot and goes on. It only waits while the
  frame before is still pending (the eye loop takes one at every display frame, so that's less than one period), never
  for a picture. The eviction of meshes and textures nobody drew for a long time (every 256 frames) waits for the eye
  loop to be between passes, since it walks the render thread's maps.
- Both eyes in one go (round 3, `Renderer::vrRenderStereo`, below): every recorded draw goes through the driver
  once for both eyes; the effects still run per eye. `SOTC_VR_STEREO=twopass` gives round 2's way, described next.
- Two-pass (rounds 1 and 2, and the HUD and the cinema now): per eye, the whole picture pipeline runs again
  (`Renderer::vrRender`): the world passes, the shadow volumes, the
  background and sky image, reflections, water refraction, the bloom chain, the glow, depth of field and the screen
  blur. Each eye has its own set of every picture-sized target and every bit of history that goes from one frame to the
  next (`VrSlot`, swapped in for its pass): the bloom's temporal history and the background's alternating copy are
  per eye, so no eye reads the other's last picture.
- Replays don't resend the frame's own vertices (`vrArenaUploaded`) and don't touch game state. The motion trail
  (`feedbackBlur`, the last picture shown laid over the new one) is left out in VR: it reads a picture drawn for
  another pose.
- Each eye's picture is copied into its swapchain image (framebuffer sRGB off: the pictures are gamma-encoded), the
  HUD plane drawn over it, flushed; after both, one `glFinish` (SteamVR's GL path doesn't wait for the app's GL work
  itself, performance-and-graphics.md) and the images released. One projection layer, each view with the pose and fov
  it was drawn with.

## The eye maths

`native_vr::intrinsics` reads the frame's camera once per game frame: the projection the clip matrix was made with
(`clip * view^-1`), its x, y and w rows over camera space (the game's intrinsics; no translation column), and world
up in camera space. Then for any draw, the camera-space matrix is

    CM = [ inv * (clip rows x, y, w) ; 0 0 0 1 ]

with `inv` the inverse of those rows, turned into the play space's sense (x right, y up, z back). That needs no model
matrix and no z row, so layer 1 and the shadow volumes, whose clip matrices have other z rows, come out right too.
Each eye's matrix is `G = P_eye * T_eye`, with `P_eye` the runtime's asymmetric fov and `T_eye` the camera space
levelled (pitch and roll out, `level_pitch`), moved to the calmer camera (cam1, below), scaled by `world_scale`, then
into the eye's frame at its pose in the recentred play space. The draw's eye clip is `G * CM`, made on the CPU per
draw and sent as the draw's `uClip` (`VR_CLIP`). G is divided by `world_scale` at the end (the same picture, since
x / w and y / w don't change), so w is the eye's depth in game units at any scale: the backend's fog, texture LOD,
layer 1's near cut (170) and the near plane (w = 0.1) all read w as the game's own depth. The near plane is then 0.1
game units, 0.136 m in the play space at 1.36.

- The scale is live (int1): the wearer can change it in play (Controls), and it's kept about the eyes, so the play
  space is `scale x (the shown camera's levelled frame) + offset` with the offset what keeps the game point between
  the eyes where it was when the scale changed. Recentring puts the offset back to 0. The eye matrices, the cadence
  log's shown pose and the steadiness measure all read the live value and offset.

- The world's up is the view's world axis that's most vertical in the picture, locked (axis and sign) once one is
  seen within 18 degrees of level (`[vr] the world's up: axis 1`). The heading is `(u . up) f - (f . up) u` from the
  camera's forward f and up u: the forward laid flat when there's no roll, and still defined looking straight up or
  down. Before cam1 the axis was picked every frame and the heading was the forward laid flat, so a game camera
  looking steeply up or down could pick another axis and stand the world on its side round the wearer: the worn ring
  logs have it six times in one session (a 90 degree "turn" with no travel, and back).

- Third person: the game camera stays the game's. Since round 14 (near1) the play space's origin is the near view, 2 m
  behind Wander at the wearer's own eye height over his ground, facing the calmer camera's heading; recentring puts
  the head there. `SOTC_VR_VIEW=camera` puts it at the game camera, levelled, as rounds 1 to 13 had it.
- IPD and the eye offsets come from the runtime only. `head_translation` scales the head centre's movement.
- A forced run's scripted head has a neck: the eyes 11 cm above and 8 cm in front of a pivot 1.5 m up.

## Draw inventory

| Draw | What | VR rule |
| --- | --- | --- |
| Model, terrain, water, cloth, skinned characters (3D, `clip = camera * model`) | the world | eye clip `G * CM` |
| Layer 1 sky and far scenery (own projection, near 170 m) | the backdrop | eye clip; its near-plane cut uses the eye's w; the planner's w bounds (`minW`, `maxW`) are off in VR |
| Shadow volumes (camera-space volumes through +0x40) | stencil shadows | eye clip |
| Reflection source and sample, water refraction | mirrored world into a 256 x 256 image, sampled at the draw's screen spot | per eye: drawn and sampled with the eye's matrices |
| Heat haze (2D tested against depth) | the shimmer behind the eagle | eye clip (its matrix is a real clip matrix) |
| Bloom, glow, depth of field, screen blur, background image | screen-space effects on the eye's picture | per eye, each eye's own targets and history |
| Motion trail (`previousFrame`) | last picture over the new one | left out |
| 2D over the whole screen (fades, the pause dim, the front fog), and see-through 2D over at least 90% of it (round 16) | full-screen veils | in the eyes and on the cinema screen as drawn (a uniform veil has no depth to get wrong); one that stops short of an edge is stretched out to it |
| Flat geometry hung just in front of the game camera, covering its screen (Reminiscence's sepia, round 17) | full-screen veils made of models | the game camera's own clip in the eyes and on the cinema screen, no depth test |
| Other 2D (HUD gauges, subtitles, menus, windows) | flat overlays | the HUD plane, below |
| Every draw while the cinema bars are up, or a frame with no 3D at all | cutscenes, logos, title, loading | the cinema, below |

## Culling (round 2, 2026-11-28)

The game culls to its own camera, 50.6 by 41.2 degrees, while the eyes see about 110 and the head turns anywhere.
Round 1's dumps had walls ending in mid-air and floors gone from about 45 degrees of head turn. Every cull and level of
detail choice the display makes reads the camera context (`*(0x122A8F0 + 4 * *0x118FE4C)`), which
`update_camera_context` builds each frame from the camera object (called from `doit_cameraman_manager`, then
`gluUpdateCameraContext` points the gl block at it). What reads what:

| Decision | Where | Reads |
| --- | --- | --- |
| Model sphere test (modelClipSolid, modelClipSkin through modelClipPoint, the walk's clip83 / d1w copies) | decomp_walk.cpp, decomp_modelclip.cpp | +0x5A0 (clip), +0x1E0's x row for the radius margin |
| Model root box test, far cull | the walk (clipByMinMaxCube inline), the LOD record's +0x30 | +0x5A0 x model; the eye distance |
| Part culling (modelDisp's tree, the lane) | sotc_native.cpp modelDispState / mdslane | +0x5A0 x model |
| LOD level | modelClipSolid's modes | the 3D or ground distance, or the view depth keys from +0x1A0 |
| Particle systems (clipBySphere, ClipPoint, clip_particle_geodisp) | recompiled / worker | +0x5A0, +0x1E0 |
| Off-screen particle systems put off (ptcl79, a port optimisation) | decomp_hot47e.cpp | +0x5A0's planes |
| Immediate primitives (glVertex's kick, the haze strips) | decomp_walk.cpp | +0x5E0 (scissor x view), +0x660 |
| Effects (dischargeMain, fallenLeafMain: clipByMinMaxCube) | recompiled | +0x5A0 |
| Sky, far scenery, shadow volumes | VU1 packets | +0x40, +0x4A0 / +0x4E0 / +0x520 |
| Character update rate off screen (ViewIntervalClip), AI frame sampling (AI_OptFloatFrameSample) | game logic | GetScreenRadius: +0x1A0 and +0xC0 |
| AI view tests (AI_CheckViewInCameraClipVolume) | game logic | the camera object's WVC matrix, not the context |
| Hiding Wander or Agro when the camera clips into them (+0xCC0 `nico_hyde*ByNearClip`) | the walk's visibility change | the clip results above |

What I chose: a widened forward frustum that follows the head, not an omnidirectional cull. Right after the camera
manager builds the context (`decomp_hot47e`'s camera native calls `sotc_native::vrAfterCamera`), the VR title turns
the context's display projections to where the head looks now and widens them to the eyes' widest fov plus a margin
(`cull_margin`, 15 degrees by default, capped at 84): every projection-like matrix M (+0x40, +0x100, +0x220, +0x260,
+0x2A0, +0x360, +0x420, +0x5A0, +0x5E0) becomes `Wm x M` with `Wm = D x P x B x P^-1` (P the game's projection
+0x1E0, B the head's turn from the levelled game camera, D the widening in clip x and y), the screen products
(+0x4A0, +0x4E0, +0x520, +0x560, +0x660) are made again from them, and +0x1E0 itself gets `D x P` (it's only read for
a sphere's margin and by the solar flare, and a turned one would shrink the margin by the turn's cosine). The view
(+0x1A0), the eye (+0x140), the lens factor (+0xC), +0x80 and +0xC0 stay the game's, so ViewIntervalClip,
AI_OptFloatFrameSample, the camera finalizer and the AI's own view tests see exactly the camera they saw before. Game
logic is unchanged; the near-clip hide still comes from the same tests along the head's axis.

- Every reader follows at once, recompiled, lifted, typed or native, since it's the guest data that changed.
- The frame's draws carry the wide camera's clip. `noteFrameCamera` gets the game's own clip and `Wm^-1`; the eye
  path's inverse becomes `inv x Q` (Q the x, y, w block of `Wm^-1`; its z column is 0 for a perspective camera), so
  the eye maths and the steadiness reference are as in round 1.
- Depth keys and LOD by view depth use the head's view (`B x view`, `vrHeadView`) in the walk and modelClipPoint
  natives, so what's behind the game camera isn't all at the finest level with negative sort keys.
- cameraBlur and depthOfField run with the game's matrices swapped back for their call; the bloom and DoF depth
  conversions read the game's +0x4A0 (`vrGameMatrix`). Without the swap the radial blur read a look-at point off the
  picture and smeared the whole view when the head was turned.
- Not while the cinema bars are up, in the identity gate, or with `SOTC_VR_CULL=game`. A frame made wide whose bars
  came up later in the same frame stays in the eyes instead of going on the cinema screen.
- The head the game culls for is the one the eye loop last located; the margin covers the head moving while that
  frame is shown (15 degrees is about 300 degrees a second over 50 ms).

Evidence (forced runs, fixed head, the stage 1 route). Run rA went through the turns 0, 45, 90, 135, 180, 0 down 55
and 0 up 50, 4 s each, once with the game's culling and once with the head's, in turn, at the shrine and in the open
field (`SOTC_VR_CULL_AB`, a dump 3 s into each turn). I looked at all of them:

- Game's culling at the shrine (game frames 6 515 to 7 675): yaw 45 the floor to the left is white sky, yaw 90 only a
  wedge of wall, yaw 135 and 180 nearly all white, looking up the tops of the pillars cut off.
- Head's culling at the shrine (8 041 to 8 846): floor and walls complete at every turn, behind included; looking up and
  down complete. Run rB's dump at yaw 40 (game frame 7 659) is the same spot as round 1's yaw 45 hole, now whole.
- Open field: the game's culling lost terrain pieces and the shrine's walls at 90 and 135; the head's had the full
  landscape at every turn.

World draws a game frame (from the dumps; the game's view against the head's at the same places):

| Place | Game's culling | Head's culling |
| --- | --- | --- |
| Shrine, turns 0 to 180 | 438 to 461 | 950 to 1 821 |
| Field, riding | 277 to 1 299 | 623 to 2 305 |

Game thread CPU a frame (the `[vr-perf]` game field, run rB): 2.1 to 2.4 ms with the game's culling, 3.2 to 4.0 ms
with the head's. Its cost is on the GPU: see Measured.
## The headset

- Binding: `XR_KHR_opengl_enable` with the GLX binding, from the render thread's current context (glXGetCurrentDisplay,
  Context and Drawable; the FBConfig from the drawable's `GLX_FBCONFIG_ID`, since Zink's context query reads -1). The
  renderer's hidden GLFW window is a GLX context on Zink, so the session runs on the native renderer's own GL with no
  renderer port.
- The loader is Khronos' from the pinned OpenXR SDK 1.1.63, built by tools/steam_frame/build.sh and shipped as
  `lib/libopenxr_loader.so.1`, opened with dlopen only when `SOTC_VR=1`. The headers are in
  PS2Recomp/ps2xRuntime/thirdparty/openxr.
- Swapchains: one per eye, square, `eye_size` (1024 from the launcher, 1440 without it) clamped to the runtime's limit, sRGB
  (`GL_SRGB8_ALPHA8`), 3 images.
- No refresh request: the per-app SteamVR setting decides (72 Hz set for SotCFrameVR).
- Lifecycle: begin on READY, end on STOPPING, quit on EXITING or LOSS_PENDING, everything destroyed before the
  process exits.

## HUD, cinema and fades

- HUD: the 2D draws alone, drawn twice per game frame at 2x (1024 x 896), over black and over white, and the alpha
  solved from the two (premultiplied). It goes on a plane 1.5 m ahead of the head (`hud_distance`), 50 degrees tall
  (`hud_fov`, 4:3), following the head's yaw and pitch and never its roll, drawn into each eye with that eye's own
  projection, so it has its own correct disparity.
- Cinema: while the cinema bars are up (or a frame has no 3D), both eyes are drawn once per game frame with the
  game's own camera and projection, moved apart and shifted so the shot's subject sits on the screen (round 19: the
  separation and convergence fitted to each shot's depth; 32 mm and 3 m, fixed, before), at 2x. That
  picture goes on a screen 3 m ahead, 3.6 m wide (4:3), placed where the head looks as the cinema opens, drawn into each
  eye (one projection layer, black round it). Into the cinema at once, back to gameplay after 8 frames without the bars.
- Fades: every switch goes to black at once, holds 0.25 s and comes up over 0.35 s, applied to the whole eye picture.

## Controls

The Frame's controllers come in through OpenXR as one ordinary pad, OR-ed with whatever pad and keyboard the game
reads (`ps2_pad.cpp`), each stick whichever is further from rest. The face buttons by position, as the PS2's:

| Frame | PS2 |
| --- | --- |
| A, B, X, Y | Cross, Circle, Square, Triangle |
| Bumpers | L1, R1 |
| Triggers | L2, R2 |
| Sticks, stick clicks | sticks, L3, R3 |
| D-pad (left) | D-pad |
| Menu (right) | Start |
| View (left) | Select. Held 1 s: recentre, with a buzz on both hands |
| Left grip held, right stick up / down | the world scale, 0.1 a step from 1.0 to 4.0 (int1, below) |
| Right grip held, right stick up / down | the near view's distance behind Wander, 0.25 m a step from 0.5 to 8 m; up is closer (near1) |

The world scale (int1): with the left grip held (`squeeze/value` over 0.7, let go under 0.4) the right stick doesn't
reach the game; pushed up or down past 0.6 it steps the scale by 0.1 onto the tenths, again every 0.2 s after 0.45 s
held, with a short buzz on the right hand. The value ("1.8x") shows on the HUD plane, centred a little below the
middle, while the stick's being used and for a second after. Every change is logged (`[vr-scale] 1.80 ...`). It lasts
for the session; the next launch starts at `world_scale` again. After the grip's let go the right stick reaches the
game again once it's back near the middle. The game has no use for the grip, and the stick alone does nothing to the
scale, so it's hard to change by accident.

Actions: one set, 16 actions, the Frame profile only; the suggest result, `controller actions attached` and the active
profile are logged. While the session isn't focused the pad reads released, and a control acts again only once it's
been seen released.

## Focus

While a session runs unfocused (standby, the SteamVR menu, a Steam launch before the headset is in view), the game
thread waits at its frame's hand-over and the sound callback plays silence without running the SPU2, so the game and
its sound stop together. Forced test runs never hold. The log says `[vr] not focused: the game holds` and
`[vr] headset focused: the game goes on`.

## Settings and diagnostics

Every key is an environment variable at start, `SOTC_VR_<KEY>` (the launcher's one-shot diag.env sets the test ones):

| Key | Default | What |
| --- | --- | --- |
| `SOTC_VR` | 1 in SotCFrameVR | VR on |
| `SOTC_VR_WORLD_SCALE` | 1.36 (launcher; 1.0 without it) | apparent size: 1.36 makes Wander 1.7 m (cam1) |
| `SOTC_VR_CAMERA` | calm | the calmer camera (cam1); `game` puts the eyes at the game's camera exactly |
| `SOTC_VR_VIEW` | near (launcher) | near1: the eyes near Wander; `camera` at the (calmer) game camera |
| `SOTC_VR_NEAR_DISTANCE`, `SOTC_VR_EYE_HEIGHT` | 2.0 m, the headset's | the near view's distance to start with; the wearer's eye height (0: over the STAGE floor at a recentre, 1.6 m if that's unknown) |
| `SOTC_VR_RIDE_GROUND`, `SOTC_VR_RIDE_BACK` | 1.9, 1.2 units | riding: Agro's place over his ground; how much further back the view stands |
| `SOTC_VR_NEAR_HZ`, `_BETA`, `_FLOOR_HZ` | 3 Hz, 1 per unit/s, 1.2 Hz | the anchor's low-pass across the ground, and the floor's |
| `SOTC_VR_DIAG_NEAR`, `SOTC_VR_NEAR_LOG` | off, 1800 | a forced run: `<s>:<metres>,...` the distance set at those seconds; the `[vr-near]` line every n game frames |
| `SOTC_VR_CUT_GLIDE`, `SOTC_VR_CUT_FADE` | 0.25 s, 0.25 s | a small cut's glide; a big cut's fade up from black |
| `SOTC_VR_CAMERA_MIN_HZ`, `_BETA`, `_BETA_YAW` | 4 Hz, 3 per unit/s, 0.15 per deg/s | the low-pass on the camera's own motion: cutoff min + beta x speed |
| `SOTC_VR_CAMERA_OFFSET`, `SOTC_VR_CAMERA_CULL_RAW` | off | tests: the shown camera held `x,y,z,yaw` off the game's; the culling left on the game's camera |
| `SOTC_VR_DIAG_SCALE` | off | a forced run: `<s>:<scale>,...` the live scale set at those seconds into the eye loop, as the control sets it (int1) |
| `SOTC_VR_BODY` | off | every n game frames, the posed extent of what's drawn near the player (`[vr-body]`, `tools/steam_frame/vr_body.py`) |
| `SOTC_VR_HEAD_TRANSLATION` | 1.0 | head centre movement |
| `SOTC_VR_LEVEL_PITCH` | 1 | the game camera's pitch and roll taken out |
| `SOTC_VR_HUD_DISTANCE`, `SOTC_VR_HUD_FOV` | 1.5 m, 50 degrees | the HUD plane |
| `SOTC_VR_CINEMA_DISTANCE`, `SOTC_VR_CINEMA_WIDTH` | 3 m, 3.6 m | the cinema screen |
| `SOTC_VR_CINEMA_ADAPT` | 1 | the cinema's stereo fitted to each shot (round 19); 0 the fixed 32 mm at 3 m |
| `SOTC_VR_CINEMA_SEPARATION` | 0.032 | half the cinema eyes' separation at most, game units |
| `SOTC_VR_CINEMA_CROSSED`, `_UNCROSSED` | 0.4, 1.0 degrees | the nearest content in front of the cinema screen and the furthest behind it at most, at the viewer |
| `SOTC_VR_CINEMA_BAR_ROWS` | 0.15 | the share of the picture's height under each cinema bar left out of the depth |
| `SOTC_VR_CINE_DUMP`, `SOTC_VR_CINE_AB` | off | tests: both cinema pictures this many frames into each shot; with AB the fixed stereo's pair of the same frame too |
| `SOTC_VR_CUTSCENES` | cinema | `immersive` keeps cutscenes in the eyes |
| `SOTC_VR_EYE_SIZE` | 1600 (launcher; 1440 in round 6, 1024 to round 5) | square eye images |
| `SOTC_VR_FORCE_RENDER` | 0 | eyes in standby from a synthetic head, the game running |
| `SOTC_VR_FORCE_HZ` | 72 | a forced run's own-clock eye rate between the runtime's standby frames |
| `SOTC_VR_HEAD_PATH` | 0 | the scripted head (30 s cycle: still, smooth turns, sharp turns) |
| `SOTC_VR_DIAG_YAW`, `_PITCH`, `_YAW_LIST` | 0 | a fixed synthetic head, or yaws in turn (`0,45,90:6` six seconds each) |
| `SOTC_VR_DUMP_EVERY`, `SOTC_VR_DUMP_DIR` | off | both eye images and the HUD as PPMs every n eye frames |
| `SOTC_VR_STEADY` | off | the steadiness measure, a line per displayed frame, and the cadence log's C lines (round 8) |
| `SOTC_VR_PACE` | 1 (launcher) | a guest VBlank every display frame, so a game frame per display frame; 0 the game's own 60 Hz (round 8) |
| `SOTC_VR_AHEAD` | 1 | the gameplay eyes drawn one display frame ahead (round 3); 0 drawn, finished and released in the same frame |
| `SOTC_VR_RING` | `~/.local/share/SotCFrameVR/vr-ring.txt` | the ring log's records (round 9); 0 keeps only the `[vr-ring]` summaries |
| `SOTC_VR_VIB_BENCH` | off | the vibration bench: five ways of sending the frame, that many seconds each, opened by 1 to 5 blinks (round 9) |
| `SOTC_VR_EARLY_RELEASE` | 0 | Vulkan, render-ahead: the images released and the frame ended before the next pictures are recorded (the bench's segment 4) |
| `SOTC_VR_EYE` | gameplay | `identity`: both eyes the game's own view (the replay purity gate) |
| `SOTC_VR_CAM_VEIL` | 1 | geometry hung in front of the game camera drawn as a full-screen veil (round 17); 0 drawn as the world |
| `SOTC_VR_CAM_VEIL_SCALE` | 1.75 | how much a camera veil is magnified about the middle in the eyes (round 18); 1 as drawn |
| `SOTC_VR_CAM_VEIL_ONLY` | off | debugging: the eyes and the cinema draw only the camera veils |
| `SOTC_VR_LOG_2D` | off | every kind of screen-space draw once and where it went, and the world draws that nearly fill the game camera's view (`[vr-big]`) |
| `SOTC_VR_CULL`, `SOTC_VR_CULL_MARGIN` | head, 15 degrees | `game`: the game culls for its own camera (round 1) |
| `SOTC_VR_CULL_AB` | off | a forced run goes through its diag list with the game's culling and the head's in turn |
| `SOTC_VR_CULL_PAIR` | drawn | `turn`: a frame handed over with the newest wide camera, not the one its draws used (round 11's A/B) |
| `SOTC_VR_DIAG_SWAY` | off | `<deg>[,<Hz>]`: a forced run's head sways a little every display frame, like a worn head standing still |
| `SOTC_VR_DIAG_FOV_ALT` | off | `<deg>`: a forced run's fov shifts by +-deg on alternate display frames, as the worn runtime reports it |
| `SOTC_VR_DIAG_YAW_LIST` | | turns as `yaw[/pitch],...:seconds` |
| `SOTC_VR_DUMP_TURNS` | off | the eye pictures once per turn of the diag list, 3 s into it |
| `SOTC_VR_STEREO` | multiview | `twopass`: each eye its own render() (round 2) |
| `SOTC_VR_MV_FX` | 0 | 1: the effects' full-screen passes multiview too (measured slower) |
| `SOTC_VR_MV_FLUSH` | 1 | 0: no flush after each world pass |
| `SOTC_VR_STEREO_AB` | off | every gameplay frame drawn multiview, two-pass and two-pass again; pixel diffs and dumps at the dump frames |
| `SOTC_VR_MV_CHECK` | off | glGetError after every multiview pass, counts every 2000 |
| `SOTC_VK` | off | `1`: draw and present on Vulkan; test modes `shadow`, `check`, `timing` (Vulkan, round 4) |
| `SOTC_VK_CHECK_EVERY`, `SOTC_VK_DUMPS`, `SOTC_VK_SCOPE`, `SOTC_VK_CACHE` | 600, 48, frame, `~/.local/share/SotCFrameVR/vk-cache` | the check's spacing and dumps, `world` to replay only the world passes, the shader and pipeline caches' folder |
| `SOTC_VR_FOVEATION` | 0 | density maps on the world passes: 1 never below the middle's density, 2 down to half, 3 to a quarter (round 5: slower here) |
| `SOTC_VR_GAZE_FOVEATION` | 1 | the full region follows the eyes (`XR_EXT_eye_gaze_interaction`); 0 the fixed map |
| `SOTC_VR_GAZE_INNER`, `_RAMP`, `_LEASH`, `_HOLD`, `_EASE` | 8, 16, 2 degrees, 0.3, 0.5 s | the gaze region's shape and steering |
| `SOTC_VR_FIXED_INNER`, `_RAMP` | 30, 20 (25, 25 at level 3) | the fixed map's shape |
| `SOTC_VR_FOVEATION_REACH`, `_HYST`, `_MIN_DRAWS` | 192 px, 3 degrees, 16 | half a Turnip bin, the hysteresis, the passes that take the map |
| `SOTC_VR_FOVEATION_CYCLE` | off | the wear bench: off, fixed, gaze for that many seconds each, `[vr-bench]` per segment |
| `SOTC_VR_GAZE_TEST`, `_DROP` | off | forced runs: injected gaze (`x,y`, `wander`, `sweep`, `off`) and dropouts |
| `SOTC_VR_FOVEATION_EYES`, `SOTC_VR_SAME_EYES` | | the one-eye A/B: `left` foveates the left eye only; both eyes the left eye's view |
| `SOTC_VK_PASS_TIMES` | 0 | every rendering's GPU time by its place in the frame (`[vk-pass]`) |
| `SOTC_VR_FOG_FAST`, `SOTC_VR_FX_DISCARD` | 1, 1 | the zFog's direct slice (2: checked against the loop), the unchanged blends skipped |
| `SOTC_VK_SYSMEM` | 1 (launcher) | `TU_DEBUG=sysmem`: Turnip draws every pass straight into memory; 0 leaves it to its autotune (round 6) |
| `SOTC_VK_FOLD` | 1 | the per-layer clears of the eye targets taken as the next multiview pass's load ops (round 6) |
| `SOTC_VK_PASS_LOG` | 0 | every n-th stereo frame, each rendering: what it draws into, how it opens, its programs and the pictures it reads (`[vk-plog]`) |
| `SOTC_VR_SKY` | 1024 (launcher; 0 without it) | the sharper sky: `eye` the eyes' sky and fog from the background pass's own picture, `N` (512, 1024) the background drawn at N x N for it; 256 x 256 for the rest (round 7) |
| `SOTC_VR_SKY_CLEAR` | 0 | 1: the picture's colour cleared under the sky image anyway |
| `SOTC_VR_SHADOW_BOX` | 1 | the soft shadow's darkening only over the shadow volumes' square on the screen |
| `SOTC_VR_HUD_SKIP` | 1 | an empty HUD isn't drawn |
| `SOTC_VR_FOG_HALF` | 0 | 1: the fog's alpha at half size (measured slower) |
| `SOTC_VK_FOV_PASSES` | all | which world passes take the density map, a mask by turn (1 the background, 2 the picture) |
| `SOTC_VR_AB_EYE` | 0 | 1 with `SOTC_VR_SAME_EYES=1`: the sharper sky, the half-size fog, the shadow's square and the skipped clear in eye 0 only |
| `SOTC_RUNBUDGET118_KB`, `SOTC_RUNCOPY112_KB` | ~64 MB in VR (~7 MB flat), 1024 | the merged runs' copies: their room, and what a frame may copy (`[gl:runs]` every 600 frames) |

A test run (forced render, a synthetic head, an input script or a run length) stops itself if the session goes visible
or focused, and logs `[vr] SAFETY` three times. `[vr-perf]` every 10 s: eye frames a second, missed display frames,
the eye loop's CPU per frame, the GPU's span per frame (timestamps, read 3 frames later), the wait, the eye size, the
period, fresh game frames a second and the scenes.

## Measured (2026-11-28, Steam Frame, forced render in standby)

Unattended Steam launches of `SotCFrameVR` with a one-shot diag.env: forced render, the stage 1 route (the opening
cinematic, Wander at the altar, then the steering aid to Agro and the gallop), SteamVR/OpenXR 2.19.4, 72 Hz per-app
setting. In standby the runtime's `xrWaitFrame` comes about every 2 s here, so the eye loop paces its own 72 Hz
frames in between (`SOTC_VR_FORCE_HZ`); those frames do everything a worn frame does on our side except
`xrBeginFrame` / `xrEndFrame`. Forced runs never miss a display frame, so these numbers compare cost; they don't
qualify a rate.

The session: GLX binding on Zink took FBConfig 173 from the drawable, the session runs on the native renderer's own
context, swapchain formats offered `0x8c41 0x8c43 0x81a5 0x81a6 0x8cac` (sRGB 8-bit used), the Frame profile's 20
suggested bindings `XR_SUCCESS`, actions attached. The cinema bars read 0.26, 0.51, 0.77 as they come in and 0 in
play, and the scene switched to the cinema and back where the cutscenes start and end.

Timing in the ride and at the shrine (10 s `[vr-perf]` windows, gameplay only):

| Eye size | Eye frames a second (stand-in max about 68.5) | GPU span per frame (both eyes, HUD) | Eye loop CPU per frame | Game frames a second |
| --- | --- | --- | --- | --- |
| 1440 x 1440 (run ra) | 52.9 to 62.5 | 10.2 to 11.7 ms | 1.1 to 1.5 ms | 51 to 57 |
| 1024 x 1024 (run rb) | 57.1 to 68.4, mostly 68 | 6.8 to 9.5 ms | 0.9 to 1.6 ms | 51 to 58 |

The GPU span is a timestamp pair around the frame's work (first eye to the last copy), so it's an upper bound on busy
time. At 72 Hz the period is 13.9 ms and the usable GPU time is about 70% of it (performance-and-graphics.md): 1440
doesn't fit, 1024 fits in most windows with little room, and the ride's heaviest windows go over. The launcher
defaults the VR title to 1024 (`SOTC_VR_EYE_SIZE`). Foveation, or a cheaper effect set per eye (the bloom chain and
depth of field run twice per display frame), is where more room would come from. The cinema and the HUD are drawn
once per game frame, not per display frame.

CPU per thread at 1024 in the ride (top -H, 15 s): two celosia threads 38% and 25%, the game thread 17%, VREyes 7%,
the hook worker 3%. RSS about 400 MB.

### Steadiness

`SOTC_VR_F1 0.026 / 0.035 / 0.104, 0.029 / 0.062 / 0.408, 0.025 / 0.034 / 0.076; F2 0.024 / 0.032 / 0.093, 0.028 / 0.061 / 0.428, 0.024 / 0.033 / 0.084; F4 (1280) 0.024 / 0.033 / 0.095, 0.028 / 0.063 / 0.378, 0.024 / 0.034 / 0.101; X1 (1600) 0.027 / 0.039 / 0.128, 0.031 / 0.061 / 0.397, 0.028 / 0.039 / 0.101. Round 5's f1 (1024) was 0.024 / 0.031 / 0.091, 0.027 / 0.058 / 0.455, 0.024 / 0.030 / 0.083: the same.`, run rb (the scripted head, 30 s cycle: still, smooth turns at about 63 degrees a second, sharp
turns of 50 to 80 degrees in 0.3 s), 1024 eyes. Per displayed gameplay frame and eye, static points of the frame's
world (8 corners of each of up to 24 kept, unskinned, non-sky meshes) as the eye shows them, against where they belong
for the pose that eye goes out with, worked out on a different path (the frame camera's full 4x4 inverse and its view
matrix, not the eye path's intrinsics). "Repeated" is a display frame where no new game frame came.

| Head | Game frame | Eye frames | Error mean / 95th / max (deg) | The same picture made one eye frame earlier (deg) |
| --- | --- | --- | --- | --- |
| still | fresh | 4837 | 0.025 / 0.042 / 0.162 | 0.041 / 0.083 / 20.9 |
| still | repeated | 862 | 0.025 / 0.043 / 0.162 | 0.025 / 0.043 / 0.162 |
| turning | fresh | 4117 | 0.029 / 0.058 / 0.180 | 0.590 / 0.927 / 8.9 |
| turning | repeated | 712 | 0.029 / 0.058 / 0.179 | 0.574 / 0.884 / 1.5 |
| fast | fresh | 518 | 0.025 / 0.044 / 0.131 | 4.09 / 6.66 / 56.0 |
| fast | repeated | 91 | 0.025 / 0.044 / 0.103 | 3.70 / 6.09 / 7.3 |

- The error is a flat 0.025 to 0.029 degrees whatever the head does and whether a game frame came or not: that's the
  two paths' float rounding (a 0.03 degree floor is about a third of a pixel at 1024 over 110 degrees), not motion.
  Nothing in it follows the head's speed.
- The last column is what showing a picture made for the previous eye frame's pose would cost: it follows the head,
  0.6 degrees on smooth turns and 4 on sharp ones. That's the kind of error God Hand measured before its round 15 fix
  (1.15 mean and 4.7 at the 95th turning, 3.75 and 9.0 fast, at 2x and 60 FPS), and the measure sees it at once.
  God Hand's after-fix numbers were 0.000; this measure's floor is 0.03 because its reference takes a different
  route by design.
- Run ra (yaws stepped 45 degrees at a time, 1440 eyes) read the same: 0.025 mean still, 0.023 on the steps.

### Not measured

- Missed frames and real GPU load worn (forced runs can't show them). The wear test asks.
- The identity gate (`SOTC_VR_EYE=identity`, left against right pixel for pixel) is built but wasn't run this round.
- The HUD plane: the dumps' HUD pictures were empty in the ride (the game hides its gauges there); one at the shrine
  had a little content. Its alpha and placing are unchecked on a gauge.
- The controllers, the focus pause and recentring on a real head: all need the headset on.

## Measured, round 2 (2026-11-28, forced render in standby, 1024 eyes)

Same route and setup as round 1, the scripted head (still, smooth turns, sharp turns), the head's culling at the
default 15 degree margin (half angles 73.9 x 75.0 degrees against the game's 25.3 x 20.6). Two runs read the same.

| Culling | Eye frames a second (stand-in max about 68.5) | GPU span per frame | Eye loop CPU | World draws a game frame | Game thread CPU a frame |
| --- | --- | --- | --- | --- | --- |
| game's (round 1, run rb) | 57.1 to 68.4 | 6.8 to 9.5 ms | 0.9 to 1.6 ms | 350 to 1 000 | 2.1 to 2.4 ms |
| head's, margin 15 (runs rB, rB2) | 27.1 to 55.1 | 9.6 to 19.4 ms | 1.7 to 4.2 ms | 900 to 2 240 | 3.0 to 4.0 ms |
| head's, margin 5 (run rC) | 33.7 to 58.6 | 9.0 to 15.7 ms | 1.5 to 3.2 ms | 720 to 1 540 | 3.1 to 3.7 ms |
| head's, eyes' own fov per side, margin 15 (run rD) | 31.5 to 51.4 | 10.2 to 16.7 ms | 2.0 to 3.6 ms | 870 to 1 770 | 3.2 to 4.1 ms |
| head's, eyes' own fov per side, margin 5 (run rE) | 41.1 to 57.1 | 9.3 to 12.9 ms | 1.8 to 3.0 ms | 755 to 1 210 | 3.1 to 3.8 ms |

The eyes' own fov per side (left and right 73.9, up 64.5, down 75.0 degrees at margin 15) is the widest half angle
both ways everywhere but up, so it saves little. Steadiness in rD and rE: still 0.024 / 0.032 / 0.09, turning 0.030
to 0.031 / 0.076 to 0.078 / 0.42 to 0.44, fast 0.024 / 0.033 / 0.09 (mean / 95th / max, degrees).

The eye pictures now cost what the draws cost: the span grows with the draw count (about 8 ms a frame per 1 000
draws, both eyes). The heaviest windows are riding in the open field (2 200 draws, 19 ms). That fails 72 Hz at 1024
eyes; I didn't install it. Where the time goes per pass (a Turnip trace) and an invisible saving that would win this
back are still to do: the eye loop replays every draw twice, so draw count is the lever (a narrower margin, the eyes'
own asymmetric fov instead of the widest half angle both ways, a distance limit on small objects outside the game's
own view), and those change what pops in at the edge of a fast turn. Foveation (below) wouldn't touch a draw-bound
frame.

### Where the eye time goes (run rP: a Turnip trace and top -H, head culling, 1024 eyes, the scripted head)

`MESA_GPU_TRACES=print_json` over the whole run, summed in 10 s windows (`s/trace.py` in the round's scratch): the GPU
is busy 44 to 54% of the wall time in gameplay, about 11 ms of GPU work per eye frame at the 40 to 48 eye frames a
second the run made. Nearly all of it is eye-sized render passes: about 26 per eye frame at 1024 x 1024 (13 per eye:
the world pass and the effect chain's full-size passes), 0.33 to 0.50 ms each; the 256 x 256 reflection and effect
passes add about 1 ms a frame, the HUD's 1024 x 896 passes about 0.2 ms.

top -H in the field ride (15 s): the two Zink driver threads (the GL threaded context and the submit thread) at 58%
and 38% of a core, the game thread 16%, the eye loop's own thread (VREyes) 11%. None of them is pinned.

So it's both, in series. Each eye frame is the driver recording the draws (about 13 ms of the threaded context's time
at 45 frames a second), then the GPU executing them (about 11 ms), overlapped only per eye: eye 0 is flushed while
eye 1 is recorded, and the frame ends in one glFinish before the swapchain images go back. Roughly half the frame is
CPU submit (Zink's per-draw cost, doubled by drawing every draw once per eye) and half GPU execution; neither alone
fits 13.9 ms with the head's culling at 1024. The eye loop's own CPU (the per-draw eye matrix) is small.

What that points to, in order:
- Single-pass stereo: Zink on the Frame exposes `GL_OVR_multiview`, `GL_OVR_multiview2`, `GL_ARB_shader_viewport_layer_array`
  and `GL_AMD_vertex_shader_layer` (eglinfo). Drawing each recorded draw once into a two-layer target halves the
  driver's recording and the vertex work; the fill stays. It touches every pass of the eye pipeline (each picture-sized
  target becomes an array, each effect shader reads its layer), which is the size of a renderer round, not a tweak.
- The eye-sized passes: 13 per eye. Which of them could share a pass (Zink splits a render pass wherever a draw samples
  the target it renders to) needs the passes labelled per eye in the trace.
- Eye-independent work: none found yet; as in God Hand, every effect pass reads the eye's own picture.

Steadiness with the head's culling (run rB, the scripted head):

| Head | Eye frames | Error mean / 95th / max (deg) |
| --- | --- | --- |
| still | 4204 | 0.024 / 0.033 / 0.093 |
| turning | 3567 | 0.032 / 0.077 / 0.448 |
| fast | 429 | 0.024 / 0.033 / 0.083 |

Still and fast are round 1's floor. Turning reads a little higher (round 1: 0.029 / 0.058 / 0.180); the eye loop ran
at about 47 frames a second here, not 68, and the repeated frames (97 of them) carry most of it (0.066 mean). Nothing
follows head speed.

Foveation: eye-tracked foveation on the Frame is a Vulkan fragment density map. This renderer is GL 3.3 on Zink;
The Frame's Vulkan driver has it (`VK_EXT_fragment_density_map`, `VK_VALVE_fragment_density_map_layered`,
`VK_QCOM_fragment_density_map_offset`, `VK_KHR_fragment_shading_rate` in vulkaninfo), but the GL side doesn't pass it
on: eglinfo on the Frame lists no shading rate, density map or foveation GL extension. So it isn't reachable from this
renderer without a Vulkan renderer or new Zink work. And it would buy little here: the eye time is set by the draw count, not by pixels.

## Single-pass stereo (round 3, 2026-11-28)

Zink on the Frame has `GL_OVR_multiview`, `GL_OVR_multiview2` and `GL_ARB_texture_view` (the run log's `[vr-mv]` line;
the context reports GL 4.3 core). How the eye picture is made now:

- The stereo slot (`vrSlots[6]`) holds every eye-sized target as a two-layer array (`glTexStorage3D`), with a 2D view
  of each layer (`glTextureView`), a framebuffer on each view and a multiview one on both
  (`glFramebufferTextureMultiviewOVR`). Depth and stencil the same way. A `Target` carries both layers
  (`texture` / `fbo` / `depth` the eye in use, `tex2` / `fbo2` / `depth2` the other, `mvFbo`); `vrEye(e)` turns
  every target and the pictures render() keeps by name to eye e's layer.
- The world passes (mirror, background, the picture's scenes between effects, the glow layer) draw each recorded draw
  once into both layers: multiview copies of the 11 world programs (`vrBuildMv`) take both eyes' `uClip` and pick
  theirs by `gl_ViewID_OVR`, and read the eye pictures they sample (background, mirror, refraction) as arrays at the
  view's layer. The planning, the arena upload and the per-draw state work happen once a frame, not once per eye.
- The effects (bloom chain, fog, depth of field, the shadows' mask and darkening, glow, refraction copies, screen
  blur) run per eye on the layer views (`vrBoth`): eye 0, then eye 1 from the same state, render()'s own flags and
  picture names put back between them. Multiview effects are built too (`SOTC_VR_MV_FX=1`: a multiview copy of the
  full-screen program reading arrays, one pass for both eyes) but read slower, below.
- Each world pass is flushed as soon as it's recorded, so the GPU starts on the frame while Zink records the rest.
- In VR the shadows' darkening, the glow composite and the screen blur draw on the picture's colour alone
  (`colorPlain`): those passes test neither depth nor stencil, so they no longer load and store the eye's depth.
- What stayed per eye: the effects, the copy into each swapchain image, the HUD plane drawn into each eye. The HUD's
  two pictures and the cinema are once per game frame and stay two-pass.

Double-wide (both eyes side by side in one 2048 x 1024 image) would give the same thing as the multiview effects: one
full-screen pass covering both eyes, the same bytes through GMEM. Measured here as multiview, that didn't pay, and
double-wide would also need every blur, bloom tap and the screen blur's rotation clamped to its half and the fixed
256 / 128 / 64 bloom and mirror targets doubled. Layers keep each eye's sampling exactly as on the flat screen, so I
kept layered multiview.

### The pictures (A/B in the same frames)

`SOTC_VR_STEREO_AB=1` draws every gameplay frame three ways: multiview, two-pass, and two-pass again into its own
slots (the run-to-run floor), and compares them at the dump frames. Runs rAB (world multiview, effects per eye) and
rAB2 (effects multiview too), the stage 1 route, the scripted head, 1024 eyes:

| Run | Dump frames (both eyes) | Pixels differing, multiview vs two-pass | Two-pass vs two-pass | Draw calls |
| --- | --- | --- | --- | --- |
| rAB | 7: the shrine turning, Wander at the altar | 0 of 1 048 576 in every one | 0 | multiview exactly half (838 / 1 676 to 2 998 / 5 996) |
| rAB2 | 8: the same, and Wander running to Agro in the bright | 0 of 1 048 576 in every one | 0 | half (839 / 1 678 to 3 627 / 7 254) |

`SOTC_VR_MV_CHECK`: no GL error after any multiview pass in either run (28 000 passes in rAB), so no draw was dropped. I looked at the
dumps and 1:1 crops of the far pillars and the carved wall outside the shrine, multiview and two-pass side by side: the
same pixels. The `array misses` the check counts are bindings to units 1-4 of something that isn't an eye picture;
nothing samples them (the pictures are identical).

### Timing (forced render in standby, 1024 eyes, head culling at 15 degrees with the eyes' own fov per side)

Same route and scripted head as round 2. Gameplay windows with the head's camera (10 s `[vr-perf]`), top -H in the
ride (15 s):

| Run | Stereo | Eye frames a second (stand-in max about 68.5) | GPU span | World draws a game frame | Zink threads (% of a core) | Game thread a frame |
| --- | --- | --- | --- | --- | --- | --- |
| rb (round 1) | two-pass, the game's culling | 57.1 to 68.4 | 6.8 to 9.5 ms | 350 to 1 000 | 38, 25 | 2.1 to 2.4 ms |
| rD (round 2) | two-pass | 31.5 to 51.4 | 10.2 to 16.7 ms | 870 to 1 770 | 58, 38 (rP) | 3.2 to 4.1 ms |
| rT1 | world multiview, no flush | 37.2 to 59.7 | 6.9 to 11.1 ms | 850 to 1 650 | 40, 25 | 3.2 to 3.9 ms |
| rT4 | the same again | 36.6 to 50.6 | 9.3 to 11.6 ms | 870 to 1 710 | 42, 27 | 3.3 to 3.9 ms |
| rT2 | world multiview, flush per pass | 53.4 to 67.9 | 11.1 to 15.2 ms | 870 to 1 670 | 52, 32 | 3.4 to 3.9 ms |
| rT5 | the same again (the default) | 55.2 to 67.4 | 11.5 to 14.8 ms | 870 to 1 460 | 53, 34 | 3.3 to 3.9 ms |
| rT3 | effects multiview too, flush | 40.4 to 63.4 | 11.9 to 20.6 ms | 870 to 2 070 | 46, 29 | 3.4 to 3.9 ms |

At the same draw counts rT3 runs 2 to 3 eye frames a second under rT5 (1 140 draws 63 against 64, 1 390 draws 58
against 57 to 62, and it falls to 40 at 2 070), so the multiview effects stay off. The flush gave the most: without it
the GPU waited for the whole frame to be recorded. With it the GPU span is the frame (the GPU starts early and ends
last), so the span now reads as a busy-time upper bound again.

Where the time goes now (run rP3, `MESA_GPU_TRACES`, world multiview, effects per eye, flush): the GPU busy 53 to 56%
of the wall time at about 60 eye frames a second, about 9 ms a frame; about 28 render passes a frame at 1024 x 1024
taking 0.24 ms each (6.7 ms: the world's scenes once, the effects' full-size passes twice), about 38 at 256 x 256
(0.02 ms each), the HUD's 1024 x 896 ones and the 64 / 128 chain small. Round 2's trace had 26 passes at 0.33 to 0.50.
The Zink recording thread is at 53% of a core (about 8.5 ms a frame at 62), the submit thread 34%.

So single-pass stereo halved the draw calls and took the Zink threads from 58 / 38% down to 40 / 25% at the same
frame rate, and with the flush the eye loop gained 10 to 20 frames a second over round 2 in the same places. It
doesn't reach the stand-in's 68.5 in the field ride: 55 to 62 with 1 300 to 1 700 draws. I didn't install it.
What's left is GPU time in full-size passes (each 0.24 ms, about 20 of the 28 per frame are the effects run per eye)
and Zink's recording of 1 300 to 2 000 draws (8 ms). Fewer full-size passes in the effect chain (the darkening, the
bloom add, fog and depth of field each a pass on the picture; they could share one pass where nothing is drawn
between them), a smaller eye, or fewer draws at the edge of the head cull would close it; each changes the picture or
what pops in, so they're decisions, not tweaks. 1280 eyes weren't tried: there's no room at 1024.

Steadiness (rT5, the scripted head): still 0.025 / 0.032 / 0.097, turning 0.031 / 0.074 / 0.440, fast 0.025 / 0.031
/ 0.101 degrees (mean / 95th / max), round 2's level (rB: 0.024 / 0.033 / 0.093, 0.032 / 0.077 / 0.448, 0.024 /
0.033 / 0.083). The identity gate against the flat picture wasn't run this round.

### Round 3, second pass: fewer passes with the same pixels, and the edge cut (2026-11-28)

The frame's effects in gameplay (`SOTC_VR_EVENT_LOG`, every 600th stereo frame): fog at layer 4, the shadows and the
glow both at layer 8, the refraction copy at 9, bloom at 20, the heat haze's copy at 23 in the ride. Draws land on
layers 1 to 3 (most of them), 5 to 7, the glow layer 8 (drawn apart), 9 to 15. So the only effects with nothing
drawn into the picture between them are the shadows, the glow and the refraction copy. Two things changed, both in
the stereo eye pass only:

- The shadows' 4 x 4 reduction counts the picture's stencil itself, through a stencil view of the eye's depth layer
  (`GL_DEPTH_STENCIL_TEXTURE_MODE` = `GL_STENCIL_INDEX`), the same 0 or 1 a pixel the full-size mask held. The
  full-size mask pass goes. (That pass also zeroed the count; nothing tests the stencil after the shadows.)
- The glow layer and its chain are made before the darkening (they read the picture's depth only), so the darkening
  and the glow's two composites draw one after the other on the picture: one pass of it instead of two.
- Depth of field's 256 copy comes straight from the picture when no draw reads the full-size snapshot (no depth of
  field on this route, so unmeasured here).

Not fused: fog (layer 4), bloom (20) and the darkening each have draws between them and the next picture pass, so
merging them changes the order the picture is drawn in. Folding two blended full-screen quads into one shader
would need the blend unit's rounding reproduced in the shader, which I can't promise bit for bit, so I left those out.

The A/B now draws the two-pass way only at the dump frames, with the two-pass slots started from the stereo slot's
state (its targets' contents copied texel for texel, its flags), so the game keeps its pace. A blit or
`glCopyImageSubData` from a layer's view didn't take on Zink (the first tries compared against stale history);
drawing the copy with `texelFetch` did. Run rAB5, the route with the ride: 0 of 1 048 576 pixels differ in either
eye at all 10 dump frames (game frames 7 386 to 17 163, the shrine, the steps outside, the ride across the field),
two-pass against two-pass 0 too, no GL error after any of 124 000 multiview passes. Pictures:
`rAB5-ab-mv-eye0-014400.png` (Agro in the field) and the 1:1 crops beside it, multiview and two-pass.

The "array misses" were stale bindings: `vrMvBegin` rebound units 1 to 3 from what was last bound there, which the
HUD's and the cinema's own slots had left (their backgroundSmall, reflection and refraction), and before the fog
comes on the stale `bgSource`. Nothing sampled them (the pictures were identical). It now unbinds anything that
isn't an eye picture; what's left is `bgSource` while the fog is off, where no draw reads the background.

Measured (same route, scripted head, 1024 eyes, head culling at 15 degrees with per-side fov):

| Run | What | Eye frames a second | GPU span | Draws | Zink threads |
| --- | --- | --- | --- | --- | --- |
| rT5 | round 3's first pass (the default before) | 55.2 to 67.4 | 11.5 to 14.8 ms | 870 to 1 460 | 53 / 34 |
| rT6 | + the stencil reduction and the shadows-glow pass | 46.5 to 68.4 | 10.5 to 17.8 ms | 870 to 1 930 | 52 / 33 |
| rP4 | the same again, with a trace | 47.1 to 68.2 | 10.8 to 17.4 ms | 870 to 1 950 | 53 / 31 |

At matching draw counts that's 1 to 4 eye frames a second over rT5 (1 390 draws 66, against 57 to 62); windows over
1 700 draws still read 46 to 50. The trace (rP4 against rD1, the same build without the two changes, same windows):
the 1024 x 1024 passes went from about 16 800 to 14 200 per 10 s (15% fewer) but each takes 0.30 ms instead of 0.24,
and the GPU stays 53 to 54% busy. So the passes that went were cheap; the frame is still the serial chain of Zink
recording 1 300 to 2 000 draws (about 8.5 ms a frame) and the GPU's tail after it. Steadiness (rT6): still 0.024 /
0.032 / 0.092, turning 0.030 / 0.074 / 0.474, fast 0.024 / 0.033 / 0.077 degrees, round 2's level.

The edge cut (the user's call: outside the game's own view, small things only within a distance, or coarser LODs
there). `SOTC_VR_EDGE_SMALL` / `SOTC_VR_EDGE_DIST` skip, in the stereo eye pass, a kept unskinned mesh wholly outside
the game camera's own frustum whose bounding radius is under SMALL m and farther than DIST m; the game's own view is
untouched. `[vr-edge]` counts what lies outside the game's view by size and distance. In the ride, a frame:

| Radius \ distance | under 15 m | 15 to 30 | 30 to 60 | 60 to 120 | over 120 m |
| --- | --- | --- | --- | --- | --- |
| under 2 m | 0 to 3 | 0 to 3 | 0 to 1 | 0 to 2 | 0 to 3 |
| 2 to 5 m | 0 | 0 to 1 | 0 to 5 | 2 to 12 | 6 to 22 |
| 5 to 10 m | 0 | 0 to 2 | 0 to 9 | 1 to 14 | 8 to 30 |
| 10 to 20 m | 0 | 0 to 2 | 0 to 18 | 2 to 31 | 37 to 104 |
| 20 to 50 m | 0 | 0 to 2 | 0 to 19 | 4 to 67 | 136 to 350 |
| over 50 m | 0 | 0 | 0 to 1 | 3 to 16 | 598 to 860 |

About three quarters of what head culling adds are big pieces of the far landscape (over 20 m across, over 120 m
away); there are almost no small things out there. At 4 m / 25 m the cut skipped 16 to 34 draws a frame (rT7), at
15 m / 30 m 57 to 137 (rT8, rT9), worth 1 to 3 eye frames a second and still 55 to 68 in the ride. A coarser LOD
outside the game's view (the level choice's distance scaled 2x, tried in rT9 and taken out again) changed nothing
measurable: the far terrain pieces are one draw each whatever their level. Cutting them is holes in the landscape at
the edge of the view, which isn't the compromise that was approved. So the cut stays off by default and I didn't
take dumps of it.

`SotCFrameVR` stays on round 1.

### Round 3, third pass: the serial chain (2026-11-28)

The eye frame was Zink recording the frame's draws (about 8.5 ms of its thread), then the GPU's tail, then
`glFinish`, so the next frame's recording only started once the GPU was done. Three changes, the first two on by
default, all in the stereo eye pass:

- Drawn one ahead (`SOTC_VR_AHEAD`, default on). Each turn of the eye loop copies the pictures drawn last turn into
  the swapchain images (with the HUD placed for the views they were drawn for), fences that, records the next
  pictures, waits on the fence (the copies, and so everything before them) and releases. Zink records frame N+1
  while the GPU finishes N; the wait before the release fell to 0.1 to 0.2 ms a frame (it was most of the frame).
  The views are located for the display time after this one (`xrLocateViews` at `predictedDisplayTime` plus a
  period), and the layer goes out with exactly those views, so the compositor gets a consistent pose; but the pose is
  predicted one display period further ahead than before: 13.9 ms more latency at 72 Hz. Forced runs in standby
  can't measure display latency itself. `SOTC_VR_AHEAD=0` gives the old order.
- Per-draw values from one buffer (`SOTC_VR_DRAW_DATA`, default on). Both eyes' clips, the lights, the fog, debug and
  alpha-test values a draw needs go into a record of 24 vec4 in one persistently mapped buffer (three regions, one
  per stereo render, fenced). The multiview programs read their record through a buffer texture at the index an
  instanced attribute gets from the draw's base instance; the fragment stage's values arrive as flat varyings. No
  uniform goes to the driver between draws (7.7 values a draw before).
- Indirect multi-draws (`SOTC_VR_BATCH=1`, off): consecutive draws with no GL state change between them issued as one
  `glMultiDraw*Indirect`, any state change first issuing the batch. SotC changes texture nearly every draw, so it got
  1.1 to 1.5 draws a call, and it read slower (rT12: 53 to 68), so it stays off.

The pictures: A/B against two-pass with each change on (rAB6 with the first two, rAB7 with all three): 0 of 1 048 576
pixels differ in either eye at all 10 dump frames each, the shrine to the ride.

| Run | What | Eye frames a second | GPU span | Draws | Zink threads |
| --- | --- | --- | --- | --- | --- |
| rT6 | before (fusions) | 46.5 to 68.4 | 10.5 to 17.8 ms | 870 to 1 930 | 52 / 33 |
| rT10 | drawn ahead | 58.5 to 68.5 | 11.9 to 16.2 ms | 870 to 2 220 | 60 / 37 |
| rT11 | + draw data (the default) | 65.1 to 68.5 | 11.5 to 14.5 ms | 820 to 1 770 | 69 / 40 |
| rT13 | the same again | 54.0 to 68.5 | 12.8 to 17.5 ms | 870 to 2 030 | 63 / 35 |
| rT12 | + multi-draws | 53.1 to 67.9 | 13.1 to 17.9 ms | 870 to 1 770 | |

The shrine and the steps now sit at the stand-in's ceiling (68.3 to 68.5). The ride depends on how much of the
valley is in view: rT11's ride had up to 1 770 draws and held 67 to 68; rT13's reached 1 850 to 2 030 and read 54 to
59. The Zink recording thread is now the limit (60 to 69% of a core, about 9 to 10 ms a frame at those draw counts),
and draw-batching can't help with a texture change at almost every draw. Steadiness (rT13): still 0.025 / 0.033 /
0.091, turning 0.031 / 0.076 / 0.532, fast 0.025 / 0.033 / 0.088 degrees (rT10, rT11 the same).

Not shipped: the ride doesn't hold the ceiling at 2 000 draws.

### Round 3, fourth pass: what's left of the recording cost (2026-11-29)

- Bindless: Zink on the Frame lists `GL_ARB_bindless_texture` (glxinfo on both X displays). Measured first what it
  would buy (run rD2, the batches' end counted by cause): with the multi-draws on, 1.5 to 1.6 draws a driver call;
  with every texture change taken away, 1.7 to 2.0. Eight in ten batches end on other state (the program variant,
  blend, depth writes, the second alpha-test pass, buffers), so bindless can't make the batches long. Not built.
- The far landscape: the pieces outside the game's view over 20 m across and 120 m away are 730 to 1 590 draw visits
  a render, 45 to 53 vertices each, every one already in a shared pool (none in a buffer of its own), 72 to 92
  textures, and in draw order the texture changes every 3.6 pieces. The renderer's own merging (runs of neighbours
  with the same state and matrix, round 74) only joins neighbours with the same matrix. I built the next step, a run
  of neighbours alike but for their matrix drawn as one, each vertex finding its member's record by `gl_VertexID`
  (bit-identical: A/B rAB8, 0 pixels at all 11 dump frames). It found 18 to 24 such neighbour pairs a render in the
  ride (8 to 11 more differ in their lights): a few dozen draws out of 2 000, because neighbours in draw order rarely
  share a texture, and putting same-texture pieces together means reordering the draws, which changes pixels where
  they overlap. So I took it out again. Fewer draws for the far landscape would need the pieces merged per area at
  load (their vertices joined in one buffer per texture with their own matrices baked in), which changes the
  vertex arithmetic, and a draw order by texture: not bit-identical.
- Timing (the default: drawn ahead, draw data): rT14 58.9 to 68.5 eye frames a second (draws up to 1 800); rT15
  crashed at 110 s (below). Ride eye dumps of the default: `rAB8-ride-sheet.png` and the `rAB8-ride-eye*` pictures in
  the round's scratch (the steps, the opening to the field, the run across the field to Agro).
- Two runs ended in a heap corruption abort: rT12 (multi-draws on) at 255 s, "double free or corruption", and rT15
  (the default) at 110 s, "corrupted size vs. prev_size", in the hook worker's upload queue (rT15) and a free on the
  render thread (rT12). Neither was the culprit. The eye loop's pick-up (`vrPickUp`) called `trimRecording`, which
  gives back the room a bigger frame left in the recording: it reallocates `m_rec`'s arenas and swaps its draw list
  for an empty one. In VR that ran on the render thread while the game thread and the hook worker were recording into
  `m_rec` (the flat path trims on the game thread at the hand-over, where the recording is empty). It's been there
  since round 1; it only fires when a trim is due, once or twice a run, and on the route that lands at 105 to 110 s.

  Evidence, with a `[gl-trim]` count of the trims and what the recording held at each:

  | Run | Build | Trims | Recording in use at the trim | Result |
  | --- | --- | --- | --- | --- |
  | rN1 | old, defaults | 1, at about 107 s | 306 draws, 3 830 vertices | 315 s, no crash that time |
  | rS1 | old, `SOTC_TRIM_STRESS=1` (a trim every hand-over) | 3 logged | 721, 816, 1 987 draws | "double free or corruption (out)" at 85 s, render thread in `applyUploadList` |
  | rS2 | fixed, the same stress | 6 600 | 0 | 305 s, no crash |
  | rF1 to rF5 | fixed, defaults | 1 to 3 each | 0 | 302 to 305 s each, no crash |

  The fix: `endFrameVr` trims on the game thread under the lock, right after the swap, on the empty recording, with
  the handed-over frame's sizes (`trimRecording` takes them now; the flat path passes the render thread's as before).
  `SOTC_TRIM_STRESS=1` stays as a test switch. No sanitizer run: the stereo path needs an OpenXR session and the host
  build hasn't one, and the stress run reproduced it on the Frame in 85 s instead.

  The fixed build, same route, scripted head, 1024 eyes: rF1 to rF5 62.5 / 58.5 / 59.4 / 46.4 / 60.0 to 68.5 eye
  frames a second (rT14 before: 58.9 to 68.5; the low window is the most-draws stretch of the ride, as rT13's 54),
  steadiness still 0.024 to 0.026 / 0.032 to 0.037 / 0.10, turning 0.029 to 0.031 / 0.067 to 0.070 / 0.41 to 0.46.
  A/B rAB9: 0 of 1 048 576 pixels differ in either eye at all 9 dump frames (game frames 7 253 to 16 196), two-pass
  against two-pass 0, no GL error in 112 000 multiview passes.

## Vulkan (round 4, 2026-11-29)

The field ride's limit is Zink recording the world passes' 1 300 to 2 000 draws (about 8.5 to 10 ms of its thread a
frame), and batching can't help. So the VR title gets a Vulkan path. How it's cut:

- The boundary. The game side and the GL backend's recording, planning and hand-off don't change at all. What changes
  is the layer under the renderer's GL calls: `native_vkgl.{h,cpp}` wraps every GL entry point native_renderer_gl.cpp
  uses that touches state, resources or draws (about 60, by macro after the GL header, plus the six it takes from
  glXGetProcAddress, and the fences, queries and read-backs). Each wrapper keeps a shadow of the GL state. Every draw
  and clear is recorded into a Vulkan command buffer with the state it sees. So the Vulkan path draws exactly what GL
  is asked to draw, in the same order, with the same shaders, which is where "the same pictures" has to come from in
  a renderer this size (render() is 3 000 lines of passes and effects; a second hand-written copy would drift).
- `SOTC_VK=1` presents on Vulkan and doesn't call GL on the frame path at all. The shadow answers what the GL code
  asks: names, compile and link status, uniform locations (from what the compiled program really reads, so -1 where
  GL would say -1), `glMapBufferRange` (the Vulkan buffer's mapping), fences (a fence is the work submitted so far,
  waiting on it waits for that submission), timestamps (a Vulkan query pool), `glReadPixels` / `glGetTexImage` (the
  dumps), `glFlush` / `glFinish` (submit, submit and wait). The eye loop and render() are the same code for both.
- Shaders. The GL sources (with every variant the GL path makes at run time: multiview, the draw data, skinning) are
  compiled by glslang into SPIR-V (presenting: when the program is linked, so they're warm before the first frame): `#version 450`, `gl_ViewID_OVR` to
  `gl_ViewIndex`, loose uniforms into the default uniform block (glslang's relaxed Vulkan rules, offsets from its
  reflection), the samplers turned into indices into bindless arrays, the varyings given locations by name as GL links
  them, the byte colour read as `uvec4`, `gl_VertexID` as `gl_VertexIndex`. glslang 15.1.0 is built for the Frame by
  build.sh (static, libc++; the sysroot's own is built against libstdc++). It isn't build-time SPIR-V: the variants
  are made by string edits at run time, so compiling them where they're made was the honest way to keep them
  identical. The SPIR-V and each program's uniform layout go into a disk cache keyed by the two sources' hash
  (`SOTC_VK_CACHE`, default `~/.local/share/SotCFrameVR/vk-cache`): the 13 programs build in 119 ms from nothing and
  load in 22 ms from the cache.
- Pipelines: one per (program, attachment formats and view mask, vertex layout, blend, colour mask, depth clamp,
  topology), hashed and cached. Depth test, write and compare, stencil test, ops, masks and reference, cull mode,
  viewport and scissor are dynamic state, so a draw's depth or stencil change never makes a new pipeline. The driver's
  pipeline cache is saved in the same folder every 600 stereo frames that made a pipeline, and loaded at start.
- Descriptors: one bindless set that doesn't change per draw (`sampler2D[16384]`, `sampler2DArray[1024]`,
  `samplerBuffer[64]`, `usampler2D[256]`, update-after-bind, partially bound). A GL texture name with its sampler state
  gets a slot the first time it's drawn; the draw's slots go in push constants (8 words). The default uniform block
  goes into a ring per command buffer at a dynamic offset, copied only when the program's values changed.
- Per-draw data: the GL path's draw data ring (24 vec4 a draw, written on the CPU) is mirrored into a Vulkan buffer
  read through a texel buffer, at the same index from the instanced attribute and the draw's first instance. So the
  multiview programs don't need a uniform per draw on Vulkan either.
- Passes: dynamic rendering, multiview (view mask 3) on the two-layer eye targets, every image in `GENERAL`, a
  barrier at each rendering start, a clear that opens a pass done by its load op. GL's depth range through `VK_EXT_depth_clip_control` (-1..1, as Zink does it),
  the front face clockwise (Vulkan's area has the other sign for the same rows), no y flip (GL's row 0 is the bottom,
  and with the standard viewport Vulkan's row 0 is NDC -1 too, so the images are the same in memory).
- Resources: every GL texture and buffer has a Vulkan copy made at its first use; uploads go through a staging ring;
  `glBufferData` on a buffer the GPU may still read orphans it as GL does; deletes wait for the frames that used them.
- The XR binding (`SOTC_VK=1`): `XR_KHR_vulkan_enable2`. The session starts before the renderer's own setup, the
  runtime makes the Vulkan instance and device (`xrCreateVulkanInstanceKHR`, `xrCreateVulkanDeviceKHR`) from the
  renderer's create infos, and that one device draws everything. Swapchains are `R8G8B8A8_SRGB` with
  `MUTABLE_FORMAT`, drawn through RGBA8 views (the pictures are gamma-encoded already, as on GL). Each swapchain image
  gets a GL texture name of the shadow's, so the eye loop's copies and HUD composite draw into it as before; the
  draws into it are turned over (Vulkan's swapchain rows go top down, GL's bottom up), and it goes from
  `COLOR_ATTACHMENT_OPTIMAL` to `GENERAL` at acquire and back before release, submitted.
- Pacing: the eye loop's one-ahead order as it was. The copies into the swapchain images go out with a fence, the
  next eye pictures are recorded and submitted, then the wait on that fence, then the release. 16 command buffers in
  flight, so the eye loop's flushes never wait on the GPU mid-frame. The runtime without vulkan_enable2, or a device
  that can't be made: the GL path as before.

The test modes (`SOTC_VK`), with GL drawing and presenting:

- `shadow`: the stereo render (every pass, the effects too), the HUD's two pictures and the cinema's eyes replayed on
  Vulkan as well. Its own CPU and GPU per frame in `[vk]` lines. `SOTC_VK_SCOPE=world`: the world passes only.
- `check`: the same, and every `SOTC_VK_CHECK_EVERY`-th frame each pass starts on Vulkan from GL's pictures (every
  image drawn into so far that it draws into or reads, read back from GL just before) and the two results are
  compared pixel for pixel (`[vk-check]`, and GL, Vulkan and the difference x16 as dumps when it's over 1).
- `timing`: the world passes' draws go to Vulkan and not to GL, the effects stay on GL. The eyes show no world, so it
  only answers what the eye frame costs with the draws off Zink.

### Round 4 measured (2026-11-29, forced render in standby, 1024 eyes, head culling at 15 degrees, the scripted head)

Same route as rounds 2 and 3 (the shrine, the steps, the ride across the field to Agro).

The check (run rC1, `SOTC_VK=check`, every 900th stereo frame, 13 checked frames from the shrine to the ride, both
eyes each). The world passes come in order each frame; what differs, per pass, against GL from the same starting
pictures:

| Pass | Size | Draws | Pixels differing, each eye | Largest difference |
| --- | --- | --- | --- | --- |
| 1, the mirror | 256 x 256 | 132 to 190 | 1 360 to 36 313 of 65 536 | 250 |
| 2, the picture to the fog (sky, far scenery, ground) | 1024 x 1024 | 735 to 1 779 | 102 802 to 459 619 | 250 |
| 3, the picture after the fog | 1024 x 1024 | 1 614 to 3 802 | 5 160 to 104 449 | 255 |
| 4 | 1024 x 1024 | 122 to 177 | 0 to 8 | 1 |
| 5, 9, 10 | 1024 x 1024 | 1 to 4 | 0 | 0 |
| 8, the glow layer | 1024 x 1024 | 24 to 284 | 1 to 335 | 214 (one frame; else 1) |

So it isn't the same picture yet, and that's a bug to find, not a tolerance. I looked at the dumps of game frame
3 600's passes (`vk-003600-p*-sheet.png`, GL, Vulkan and the difference x16 side by side, and the 1:1 crops):

- Pass 3 at the shrine: the floor, the altar, the pillars and arches are the same; the differences are the far
  landscape seen through the arches (lighter and hazier on Vulkan) and the top right.
- Pass 2: the sky and the far ridge line match. Below the horizon GL has the flat fog colour where Vulkan has dark
  ground in vertical bands with the fog colour between them, and Vulkan has scenery GL doesn't (a tree at the top
  right, more of the cliffs on the left).
- Pass 1 (the mirror): the same but for a band at the horizon where GL has the far scenery and Vulkan has the clear
  colour.

Every difference was in or behind the far scenery. It wasn't layer 1's cut or depth reset: the renderer joins
neighbouring far landscape pieces into one buffer (its run copies) with `glCopyBufferSubData`, which the shadow didn't
see, so Vulkan drew those runs from stale vertices. The copy is mirrored now (below).

The cost (runs rT1 and rT2, `SOTC_VK=timing`: the world passes' draws on Vulkan only, the effects on GL, so the eyes
have no world in them and this is a cost model, not the picture): gameplay windows, 10 s each.

| Run | Eye frames a second (stand-in max about 68.5) | Draws a game frame | Vulkan's CPU a frame (the eye thread) | Vulkan's GPU a frame (world passes) | GL's GPU span | Zink threads (% of a core) | Eye thread |
| --- | --- | --- | --- | --- | --- | --- | --- |
| rT1 | 68.3 to 68.6 in all 18 windows | 874 to 1 979 | 2.5 to 5.7 ms (2 100 to 5 600 draws) | 2.5 to 4.7 ms | 9.8 to 13.7 ms | 11, 8 | 72% |
| rT2 | 67.7 to 68.6 in all 18 windows | 869 to 2 103 | 3.1 to 6.2 ms (3 000 to 6 000 draws) | 3.2 to 4.9 ms | 11.3 to 13.8 ms | 11 | 46% |
| rT13 (round 3, GL only) | 54.0 to 68.5 | 870 to 2 030 | | | 12.8 to 17.5 ms | 63, 35 | |

The Vulkan draw counts are per stereo frame and count every world pass (the mirror and the glow layer too), so
they're higher than `[vr-perf]`'s world draws a game frame. With the draws off Zink the ride's heaviest windows (1 900
to 2 100 draws) hold the ceiling (67.7 at the lowest), and Zink's two threads fall from 63 / 35% to about 11 / 8% of a core. The Vulkan
recording costs about 1 ms per 1 000 draws on the eye thread, against Zink's 8.5 to 10 ms for 2 000. What this
doesn't show: the effects on Vulkan, and the real frame with one device and no GL in it.

Steadiness doesn't move (GL still presents; the eye maths are the same): rT1 still 0.024 / 0.033 / 0.110, turning
0.028 / 0.067 / 0.448, fast 0.024 / 0.033 / 0.092 degrees (mean / 95th / max); rC1 the same within 0.002.

### Round 4, second pass: the whole picture on Vulkan, and Vulkan presenting (2026-11-29)

The check now covers every pass, not only the world's: the stereo render with its effect chain, the HUD's two
pictures and the cinema's eyes. Each pass starts on Vulkan from GL's pictures of everything it draws into or reads
(read back from GL just before it) and its result is compared with GL's. Run rC2 (`SOTC_VK=check`, every 1 200th
stereo frame, the HUD and cinema more often), the route:

| What | Frames checked | Passes | Over 1 LSB |
| --- | --- | --- | --- |
| Stereo eyes (world and effects, both layers) | 6 | 437 | none: 0 everywhere but the world passes, which are 0 or 1 (at most 225 pixels at 1) |
| HUD pictures | 52 | 616 | none: 0 in every pass |
| Cinema eyes | 2 | 671 | 18 passes of one kind: the bloom's 256 x 256 mask from depth, up to 448 pixels |

The cinema's mask is 0 or 1 where a pixel's GS depth is over or under the bloom threshold, and the differences ran
along depth contours (`vk-cinema-000488-p09-sheet.png`). It wasn't the threshold sum: four variants of it (fused,
`precise`, the division as a multiply) changed nothing, and nudging the texel row didn't fix it either. So I dumped
the pass's inputs from a check (GL's depth as seeded, the uniforms, both pictures, `SOTC_VK_DUMP_DEPTH`) and worked
the shader out in float32 offline. The texel is read at `(i + 0.5) x size / (512, 448)`; at the cinema's 896 rows
that's `2 i + 1`, exactly on a texel boundary. Vulkan gets the exact value. GL (Mesa's GLSL compiler, then Zink)
gets `((i + 0.5) x float(1 / 448)) x 896`, which comes out just over for many rows, and for the 122 rows from 192 on
`895 -` it then truncates to the row below. That reproduces GL's pictures pixel for pixel in all 8 dumps (two
cutscenes). Writing the line in GL's order with `precise` didn't take (Turnip still gave the exact value), so the
Vulkan copy of the shader corrects those rows from a table made the same way in float32. Gameplay's eyes are 1024
rows, where the same sum never lands on a boundary, which is why its mask always matched.

After the fix, run rC5 (the whole route, every pass seeded from GL and compared): 485 stereo passes (6 frames), 631
HUD passes (53 frames) and 673 cinema passes (2 cutscenes), every one 0 or 1 LSB.

With `SOTC_VK=1` Vulkan draws and presents everything (above: the shadow answers the GL calls, the session on
`XR_KHR_vulkan_enable2`, GL not called on the frame path). The dumps (`rP1` to `rP5`, the eye images as the headset
gets them): upright, both eyes, the shrine, the steps, Agro, bloom, light shafts and the HUD as on GL. There's no
seeded check of the presenting path itself (GL isn't there to compare with); what it draws is what the check above
compares, plus the eye loop's own copies into the swapchain and the HUD composite.

Timing, the route with the ride, 420 s, forced render, the scripted head, 1024 eyes, head culling at 15 degrees
(gameplay windows of 10 s):

| Run | Renderer | Eye frames a second (stand-in max about 68.5) | World draws a game frame | GPU span | Eye thread CPU a frame | Threads (% of a core) |
| --- | --- | --- | --- | --- | --- | --- |
| rM1 | Vulkan (`SOTC_VK=1`) | 66.6 to 68.7 (mean 68.3; 6 of 30 windows under 68, none under 65) | 543 to 1 987 | 7.9 to 13.8 ms | 4.8 to 9.8 ms | eye thread 34, game 18 |
| rM2 | Vulkan | 56.8 to 68.6 (mean 67.1; one window at 56.8, the rest 65.0 or more) | 874 to 1 987 | 12.1 to 15.2 ms | 6.3 to 10.7 ms | eye thread 60, game 22 |
| rG1 | GL, the shipped build (fffabfad) | 55.8 to 68.5 (mean 64.7; 13 of 30 windows under 65) | 867 to 2 362 | 12.6 to 17.0 ms | 1.5 to 2.8 ms (Zink records) | Zink 73 and 37, game 18, eye thread 14 |

Steadiness (the scripted head, mean / 95th / max in degrees): rM1 still 0.024 / 0.033 / 0.110, turning 0.027 / 0.051
/ 0.389, fast 0.024 / 0.034 / 0.128; rM2 0.025 / 0.032 / 0.096, 0.028 / 0.051 / 0.389, 0.025 / 0.033 / 0.100; rG1
(GL) 0.026 / 0.039 / 0.152, 0.029 / 0.056 / 0.479, 0.027 / 0.039 / 0.121. Round 3's level; nothing follows head speed.

With the cinema matching too, Vulkan is the VR title's default: the launcher sets `SOTC_VK=1` (`SOTC_VK=0` in the
environment or diag.env keeps GL). If the runtime has no `XR_KHR_vulkan_enable2` the session falls back to GL as
before; `SOTC_VR_NO_XR_VULKAN=1` pretends that for a test. Run rF1 (`SOTC_VK=1` with it): `the eyes on GL`, the
session on the GL context, the cinema and gameplay drawn (dumps at eye frames 4 000 and 8 000), gameplay windows
66.5 to 68.6 eye frames a second over its 150 s.

The then final package (celosia md5 ad98043a4b42f9a2fc9ca623cb17532d, built clean from 8d6e270, since replaced) as it
installs, no `SOTC_VK` in diag.env, run rFinal (the route, 420 s, 1024 eyes, head culling at 15, the scripted head):
the session on vulkan_enable2, 30 gameplay windows with 833 to 2 133 draws, 68.4 to 68.7 in 23 of them, 63.7 to 67.9
in 6, and one window at 31.0 (2 002 draws, GPU span 31.1 ms, the GPU clock at its usual 903 MHz and 60 C). Mean 66.9
(rG1, GL: 64.7). Steadiness still 0.025 / 0.034 / 0.105, turning 0.028 / 0.051 / 0.399, fast 0.026 / 0.034 / 0.094.

That one window is the thing to look at before it goes in: Vulkan has had a few of these GPU stretches on the route
(rP1 30 to 44 for a minute, rP3 one window at 41, rM2 one at 56.8, now this), always at 1 900 to 2 000 draws, while
GL's slowest window on the same route was 55.8. The GPU span doubles with the draw count unchanged, so it's work on
the GPU, not the recording. My first suspect is that every image stays in `GENERAL`, depth and stencil included, which
can cost Turnip its depth compression and low-resolution Z on overdraw-heavy views; a Turnip trace of such a stretch
would say.

What changed for the cost: Zink's recording thread (60 to 69% of a core in round 3) and its submit thread are gone;
the eye thread records the Vulkan commands itself, about 1 ms per 1 000 draws. The frame is now the GPU's (the span
12 to 14 ms in the heaviest windows against the 13.9 ms period). Measured on the way (the same route):

- A clear that opens a pass as its load op instead of a load and a clear (rP3), then the last pipeline and each
  texture's last bindless slot kept (rP4): the windows over 1 400 draws read 59.7 to 67.9 before (rP2), 64.1 to 68.4
  with the first (rP3, and one window at 41 that I can't place), 65.1 to 68.5 with both (rP4).
- Barriers only where a pass reads or draws into something written since the last one (rP5): no change in the GPU
  span at the same draws, so I took it out again (it trades a measured nothing for a hazard risk).

### Round 4, fourth pass: the dip (2026-11-29)

rFinal's window at 31 eye frames a second, and the shorter ones before it (rP1, rP3, rM2), were Vulkan only. Traced
the route on both renderers with `MESA_GPU_TRACES` (rTr1 Vulkan, rTr2 GL, the same package, `s/tr.py` sums Turnip's
render passes per 10 s by size, GMEM or system memory, LRZ and UBWC):

- The layouts weren't it. UBWC is on for our colour and depth images in `GENERAL` (`ubwc y|y`), and LRZ is off for
  every depth pass on both renderers alike (GL: the clears mid-pass and depth loaded from the pass before; Vulkan the
  same). So I left the images in `GENERAL`.
- Per pass the GPU time is GL's: the world passes 1.6 to 2.4 ms in GMEM against GL's 1.6 to 1.7, the eye-sized
  effect passes 0.29 ms against 0.27.
- Two things GL (Zink) does that the shadow didn't. Zink records uploads into a command buffer of their own ahead of
  the frame's, where the shadow ended the pass it was in for each texture and each new image's layout. And Zink keeps
  and reuses buffer memory, where the shadow made a new Vulkan buffer and allocation every time GL respecified a buffer
  with another size, which the frame's vertex and index arenas do every frame: device memory allocated and freed every
  frame, the kernel's work, and where it can stall when the Frame's memory is tight (SteamVR leaves it a few GB).

So: uploads and new images' layouts now go into an upload command buffer submitted ahead of each one (unless the
texture was already drawn with in it), and buffers are kept in power-of-two sizes, written in place when the GPU is
done with them and handed out again otherwise (`[vk] ... buffers made 0, reused 0` over each 600 gameplay frames
after the start: no allocation in play). The traced runs didn't show the 31 itself (rTr1's lowest window was 62.4), so
I can't put a trace of the collapse beside one without it; what's below is the route run again and again.

The picture check after it (run rC6): 453 stereo passes (6 frames), 643 HUD passes (54 frames) and 635 cinema passes (2 cutscenes),
every one 0 or 1 LSB.

The route as installed by default (no `SOTC_VK`), 420 s, forced render, the scripted head, 1024 eyes, head culling at
15 degrees, 30 gameplay windows each:

| Run | Build | Eye frames a second | Windows under 68 | Lowest window | Draws |
| --- | --- | --- | --- | --- | --- |
| rD1 | uploads ahead | 66.6 to 68.7 | 3 | 66.6 (2 191 draws) | 809 to 2 261 |
| rD2 | uploads ahead | 61.7 to 68.7 | 9 | 61.7 (2 021 draws) | 868 to 2 021 |
| rD3 | + buffers reused (final) | 67.1 to 68.7 | 2 | 67.1 | 869 to 1 973 |
| rD4 | final | 67.1 to 68.6 | 2 | 67.1 (2 249 draws) | 858 to 2 249 |
| rD5 | final | 63.3 to 68.7 | 2 | 63.3 (1 604 draws) | 771 to 1 659 |

rD4 rode across the field for most of its length (23 windows over 1 700 draws, all 67.1 to 68.6). No window under 60
in any of them. Steadiness (mean / 95th / max, degrees): rD3 still 0.024 / 0.033 / 0.123, turning 0.027 / 0.049 /
0.460, fast 0.024 / 0.033 / 0.107; rD4 0.026 / 0.037 / 0.148, 0.029 / 0.054 / 0.463, 0.026 / 0.038 / 0.132; rD5 0.027 /
0.040 / 0.127, 0.031 / 0.052 / 0.457, 0.027 / 0.040 / 0.130, as before.

The final package: `~/build/sotc-frame/package-vk1-final`, celosia md5 208d13035bc487688a37e485176e39a9, built clean
from c7e4bac, byte for byte the binary rD3 to rD5 and rC6 ran.

### What's next for the Vulkan path

1. The GPU: a Turnip trace of the Vulkan frame (which passes cost what), then the effect chain's full-size passes;
   foveation is the bigger lever now that the frame is the GPU's.
2. Foveation: done in round 5 (below), and it doesn't pay on these passes as they are.
3. The SPIR-V cache could be filled at build time (a host run that writes the sources out), so the first launch
   doesn't compile.

## Foveation and a bigger eye (round 5, 2026-11-29)

The goal was eye-tracked foveation on the Vulkan world passes and a bigger eye with what it frees. The foveation
works, but on this game it doesn't free GPU time: the world passes are draw-heavy and already run untiled, and a
density map forces them tiled. No eye size over 1024 holds the ride, with the map or without it. The fog got
cheaper on the way, and that ships.

### How it works

- Gaze: `XR_EXT_eye_gaze_interaction` and `XR_KHR_convert_timespec_time` are enabled when foveation is on (the
  runtime offers both and says the system supports eye gaze). The gaze has its own action set, attached in the same
  `xrAttachSessionActionSets` call as the controllers and synced with them. Each eye frame the gaze space is located
  in the same space and for the same display time as the views (one frame ahead, as the eyes are drawn), its -z turned
  into each eye's picture tangents. Light filtering (0.6 of the way to each sample, saccades over 4 degrees taken at
  once). `[vr-gaze]` logs validity, the action's activity and the sample age every 10 s.
- Steering (`steerFovea`, native_vr.cpp): the centre trails the gaze on a 2 degree leash, holds 0.3 s through a lost
  gaze, then eases back to the fixed map on the eye's axis over 0.5 s. Full within 8 degrees of the gaze, then down to
  the level's coarsest over 16 more; the fixed map is full within 30 and falls over 20 (25 and 25 at level 3). Level
  2 is half density at the coarsest, 3 a quarter. On top of that the planar picture's own excess toward its edges.
- Maps (`native_vkgl.cpp`): `VK_EXT_fragment_density_map` on non-subsampled targets, one linear R8G8 map with a
  layer per eye (a 2D-array view: multiview reads the layer of its view, so the VALVE layered extension isn't
  needed), 32-pixel texels, two images, rewritten on the CPU when the centre or shape changes (0.35 to 0.6 ms, 7 to 13
  times in 10 s with a wandering gaze). Each texel takes the finest value within half of Turnip's bin and turns
  coarser only once the full region plus 3 degrees no longer reaches it. Turnip's bins for the mapped passes are
  384 x 384 at 1024 (3 x 3) and 1440 (4 x 4), from `MESA_GPU_TRACES`. The offset extensions are offered too; not
  used (the playbook's reasons).
- Which passes: the multiview world passes at the eye size with depth and 16 draws or more the frame before (four a
  frame in the ride: the picture to the fog, the picture after it, and two shorter ones). The HUD, the cinema, the
  mirror and the effects never get it, and the pipelines drawn with a map are their own (the density map flag).
- `SOTC_VK_PASS_TIMES=1` puts a timestamp pair round every rendering and logs each one's GPU time by its place in the
  stereo frame, with its size, draws and first program (`[vk-pass]`). That's where the numbers below come from.

### The pictures

One-eye A/B (run p1, 1024, level 2, `SOTC_VR_SAME_EYES=1` so both eyes draw the left eye's view,
`SOTC_VR_FOVEATION_EYES=left`, injected gaze wandering with 20 s dwells, dumps every 1000 eye frames; `s/ab.py`).
Nine gameplay pairs:

- The full region is the 2 x 2 bins round the gaze (768 x 768 of 1024): every pixel there is the reference eye's,
  and the 1:1 crops at the gaze are the same picture. It sits where the injected gaze was (top right for 18 degrees
  right and 15 up, and so on), so the rows and the eyes' tangents are the right way round.
- Outside it the fragments are 2 x 2 (2 x 4 and 4 x 2 at the far corners where the planar excess allows). At 1:1 the
  floor's stone texture goes soft there. Resampled to the panel's 20 pixels a degree, nothing within 20 degrees of
  the gaze is off by more than 8 levels; 20 to 30 degrees 0 to 6% of pixels, 30 to 45 degrees 0 to 17%, past that 7
  to 19%, mostly texture detail on the floor and walls. I looked at the sheets, the gaze and corner crops and the
  panel-density pairs (`runs/p1/ab/ab-010000-*`).
- The HUD is composited after the eyes, so it never sees the map.
- Popping: the `[vk-fov]` line counts texels that change back within 0.2 s. With the wandering gaze (jumps every
  0.5 s) it was 0, 0 and 16 in three 10 s windows of 4 600 to 6 200 texel changes (run t2), the 16 being jumps back.
  I didn't get to a scripted smooth sweep with consecutive dumps.

### Measured (forced render, the scripted head, the route with the ride, 300 to 330 s)

Every run missed 0 frames (forced runs never do). Gameplay windows of 10 s; "ride" is the windows over 1 500 draws.

| Run | Eye | Foveation | Eye frames a second | Ride windows | GPU span | GPU temp |
| --- | --- | --- | --- | --- | --- | --- |
| p3 | 1440 | level 2, gaze wandering | 44.9 to 68, mean 61.9 | 3, mean 48.4 | 15.3 mean, 21.2 max | 50 to 68 C |
| t1 | 1440 | level 2, gaze wandering, skipped blends | 45.8 to 66, mean 59.2, all 22 under 68 | 1, 45.8 | 16.2, 20.8 | 46 to 73 C |
| t2 | 1280 | level 2, gaze wandering | 49.6 to 61, mean 54.4, all 20 under 65 | 15, mean 52.2 | 17.6, 19.1 | 51 to 71 C |
| t3 | 1280 | off | 51.2 to 68.7, mean 64.7, 12 under 68 | 6, mean 60.8 | 13.8, 18.5 | 50 to 73 C |
| t4 | 1280 | on, but no pass took the map | 55.9 to 68.7, mean 63.2, 16 under 68 | 9, mean 62.0 | 14.3, 17.0 | 49 to 73 C |
| f1 | 1024 | off (the final package as it installs) | 60.7 to 68.7, mean 67.6, 9 of 24 under 68, 1 under 65 | 15, mean 67.3 | 13.1, 15.4 | 49 to 69 C |

Where it goes, per rendering in the ride at 1280 (GPU ms a stereo frame; t2 with the map, t3 without):

| Pass | With the map | Without |
| --- | --- | --- |
| the picture to the fog (sky, far scenery, ground; 1 470 to 1 700 draws) | 3.32 | 4.01 |
| the picture after the fog (3 370 to 4 080 draws) | 7.10 | 3.90 |
| the next world pass (120 to 170 draws) | 1.57 | 0.39 |
| the last mapped one (180 to 240 draws) | 1.24 | 0.24 |

Only the first gained. Turnip runs the others untiled (its autotune: "too few draws to tune" or sysmem), drawing
straight into the two-layer targets; with a map they're tiled, and since each goes on from an earlier pass's picture
they load and store both layers of colour and depth in every bin, and the 3 000-draw pass is binned 16 ways. The
foveation itself does what it should (43 to 52% of the pixels shaded in the mapped passes with the gaze wandering),
but that isn't where this game's eye time is. The first pass also loads (the depth and colour clears run per layer
just before it), so even it pays a load.

I didn't measure the fixed fallback's cost: with every pass but one slower with any map, it can only be worse than
gaze steering here, which is already worse than none.

The fog: the zFog quad tested every one of up to 128 slices per pixel. It now works out the slice from the division
and tests it and its neighbours with the loop's own sum. `SOTC_VR_FOG_FAST=2` draws both and paints any pixel where
they differ magenta: 0 such pixels in 18 eye dumps at 1440, the cinema and gameplay (run p2). Per eye at 1440 it went
from 1.49 ms (both, so about the loop's cost) to 0.63. Then the full-size blends that leave a pixel unchanged (the fog
at alpha 0, the soft shadow at alpha 0, the GS bloom adding black; each keeps the picture's alpha) skip the pixel: the
fog 0.57. Both are on in the VR title (`SOTC_VR_FOG_FAST=0`, `SOTC_VR_FX_DISCARD=0` put them back).

Steadiness (mean / 95th / max, degrees): f1 still 0.024 / 0.031 / 0.091, turning 0.027 / 0.058 / 0.455, fast
0.024 / 0.030 / 0.083; t3 still 0.024 / 0.032 / 0.096, turning 0.028 / 0.064 / 0.459, fast 0.024 /
0.032 / 0.077; t2 0.025 / 0.035 / 0.099, 0.030 / 0.069 / 0.364, 0.026 / 0.036 / 0.106. As before; the turning 95th is
a little up where the frame rate is down.

### What's left for a sharper eye

- 1024 stays the default. The final package (`package-fov1-final`, celosia md5 159868d6c5e5a006356212f8bbc0e65b,
  built clean from a23bf81) has the cheaper fog and foveation available but off.
- 1024 is still the limit. 1280 without foveation reads 51 to 69 in the ride against the 68.5 ceiling, 1440 45 to 68.
- The eye-sized effects at 1280, per stereo frame: the fog 0.9, the soft shadow 1.0, the bloom composite 0.55,
  copies and clears about 0.6, the HUD and cinema renders 1.0. Each is a full-screen blend per eye, bandwidth-bound.
  Running them at half size would change the look (soft edges at depth contours for the fog and the shadow); not done.
- A map only on the first world pass, with its clears folded into it so it opens cleared, would keep the one gain
  without the losses (about 0.7 ms at 1280). And the world pass after the fog is draw-bound at 3 000 to 4 000 draws:
  fewer draws (more batching on Vulkan) is the bigger lever for a bigger eye.

## A sharper eye: 1440 (round 6, 2026-11-29)

1440 x 1440 eyes hold the stand-in's ceiling through the field ride now, so that's the default. The plan was one
merged, tiled world pass. The measurements said Turnip's binning was the problem rather than the fix: what paid was
the opposite of tiling (every pass drawn straight into memory) and a renderer bug that had stopped the far
landscape's merged runs.

### Where the eye time went (1280, the route with the ride)

The stereo frame's renderings in order (`SOTC_VK_PASS_LOG`): the mirror's two clears and its multiview pass; the
background's two clears and its multiview pass (sky and far scenery, 900 to 1 500 draws); two 256 x 256 copies of it
(bgEnd's reduction); per eye a clear of the picture with the sky image stretched over it (round 5's "full-size copy
with depth attached": it reads the 256 x 256 background, writes the picture and clears its depth and stencil); the
picture's multiview pass (1 400 to 3 300 draws); the fog per eye; the rest of the world (110 to 150 draws); then the
shadow's reduction from the picture's stencil, the glow layer, the darkening with the glow composite per eye, the
bloom chain and its composite per eye. Most of these renderings end at a flush (the renderer hands each world pass
to the GPU as soon as it's recorded).

A Turnip trace (run a1, `s/tr2.py` lists the render passes in order) showed what the pass times couldn't: Turnip's
autotune bins some of the big passes and not others, and not the same ones from run to run. Binned, a two-layer pass
at 1280 gets 14 bins of 192 x 640, and its draws are replayed in every bin. The same passes by how Turnip ran them
(`TU_DEBUG=gmem` forces binning, `sysmem` forbids it; runs b2 and b3, GPU ms a rendering, field windows):

| Pass | Draws | Binned (b2) | Straight into memory (b3) |
| --- | --- | --- | --- |
| the background | 1 000 to 1 500 | 2.7 to 3.4 | 1.7 to 2.0 |
| the picture | 1 900 to 3 100 | 4.3 to 5.7 | 2.3 to 3.2 |
| the rest of the world | 120 to 150 | 1.1 to 1.5 | 0.4 to 0.6 |
| the fog, per eye | 1 | 0.55 | 0.46 |

Left to itself (a1, b1, the same route and size) it binned the background every time and the picture some of the
time: the picture at 3 000 draws took 6.1 ms in a1 and 3.8 ms in b1. That's also the likeliest cause of round 4's
odd slow windows.

### Route 1: the merged, tiled world pass

The per-layer clears are folded in. A clear of one layer of a two-layer eye target that draws nothing is held back,
and the next rendering takes it as its load op, both layers alike for a multiview pass (`SOTC_VK_FOLD`; anything else
that comes first gets the held clears as clear commands). It takes the mirror's and the background's clears (the picture's
were already its sky renderings' load ops); in the field none were left over as commands. In the field (b1 against a1) that's the two clear renderings per target gone, and
when the background is binned, its load of both layers.

I didn't build the rest. The merged pass would hold the picture's 1 900 to 3 100 draws, and binned those cost 4.3 to
5.7 ms against 2.3 to 3.2 drawn straight into memory. What a tile-resident pass saves is the fog's, the sky image's
and the rest's own passes: about 0.9 + 0.35 + 0.4 ms at 1280 if all of it came free. So binned it'd be 0.4 to 1.5 ms
slower than what it replaces, and worse at 1440 (more bins). Drawn straight into memory a merged pass saves only the
boundaries, since the fog's and the sky's reads and writes go to memory either way. (The fog reads its own depth
texel, `texelFetch` at the fragment, so in a merged pass it could read it as an input attachment through
`VK_KHR_dynamic_rendering_local_read`.)

So instead, `TU_DEBUG=sysmem` for the Vulkan VR title (the launcher; `SOTC_VK_SYSMEM=0` leaves it to the autotune).
The `[vk] device` line logs it.

The density map on top of that: a map forces its passes binned, so it adds back the binning these passes just lost.
With far fewer draws binning costs less than it did, so the map came out about even
rather than a loss (forced runs, level 2, the final package):

| Run | Eye | Map | Eye frames a second | GPU mean / max | Mapped passes |
| --- | --- | --- | --- | --- | --- |
| F1, F2 | 1440 | none | 68.5 to 68.7 | 12.2 / 12.8, 11.2 / 12.5 | |
| V1 | 1440 | the fixed map (no gaze) | 68.5 to 68.7 | 11.5 / 12.3 | 65% of the pixels shaded |
| V2 | 1440 | gaze, injected and wandering | 68.5 to 68.7 | 11.8 / 12.9 | 43% |
| X1 | 1600 | none | 66.5 to 68.7, mean 68.4 | 12.6 / 14.3 | |
| X2 | 1600 | gaze, injected and wandering | 64.2 to 68.7, mean 67.2, 14 windows under 68 | 13.5 / 14.6 | 40% |

Per pass the map saves fill (V1's picture pass 1.9 ms at 660 draws against F1's 2.5 at 860), but the passes it
forces binned give it back. At 1440 it's within run to run noise, at 1600 a loss. So foveation stays off.

### Route 3: the far landscape's draws

`SOTC_GL_MERGE_STATS` (b3) said the draws weren't apart because of their matrices. Of the ~2 000 draws a frame that
weren't merged into the one before them, 1 350 had the same texture, state and matrix as it, and only 3 to 24 had a
different matrix. They should have been merged runs already. The renderer joins such runs from a copy of their
vertices, and a frame may copy 1 MB of them; that count starts again in hitch112Frame, which the VR title's eye loop
never calls. So once a session had copied 1 MB the copying stopped for good, and every run seen after that was drawn
piece by piece. In the VR title the count now starts again each frame, and the copies get ~64 MB of room instead of
~7 (they hold 20 to 33 MB in the field; `[gl:runs]` every 600 frames). Per-area buffers built at load weren't needed.

In the field a game frame's ~5 200 draws are now drawn as ~1 800 (3 500 to 3 800 of them in merged runs), and the
picture pass at 1440 went from 1 900 to 3 100 draws to 650 to 860.

A merged run draws the same vertices in the same order, with the same state and matrix, as its pieces did one by
one. On the same frame (run A1, `SOTC_VR_STEREO_AB=merge`: at each dump frame the eyes drawn two-pass as set and
again with every merge off, from the same history, 1440): 0 to 106 pixels of 2 073 600 differ an eye (0 to 53 by
more than 2, at most 25 levels), in five dump frames from the shrine to the field; the two-pass draw calls for both
eyes 1 590 to 2 418 merged against 4 874 to 6 650 unmerged. The differing pixels are single pixels on the edges of
alpha-tested grass tufts (`runs/pics/ab-009000-crop.png` in the round's scratch: merged, unmerged and the
difference x16 at 1:1). The multiview picture against the two-pass one stayed 0 pixels in all of them.

The field pictures: `runs/pics/before-after-*.png` (left P1, the runs drawn piece by piece with
`SOTC_GL_MERGE_MODE=5`; right F2, the final package; the same eye frames, a few seconds apart on the route) and
`runs/pics/F2-015000.png`, `F2-018000.png` (both eyes in the ride). The far landscape, the cliffs and the trees on the
horizon are all there in both.

### Route 2: half-size fog and soft shadow

Not built. The soft shadow's inputs are already 320 x 320 (360 at 1440), and its full-size cost is the darkening blend
itself (0.17 to 0.35 ms an eye), which half size can't remove. The fog's full-size blend would stay too; working the
slice out at half size would save at most the difference between the fog (0.58 ms an eye at 1440) and a full-size
composite of a small picture (the bloom's, 0.25 to 0.33): about 0.3 to 0.4 ms a stereo frame. With 1440 holding
without it, the look stays.

### Measured (forced render, the scripted head, the route with the ride, 330 s)

Gameplay windows of 10 s; "ride" is the windows with over 1 500 world draws a game frame (`[vr-perf]`'s count, before
merging). Stand-in ceiling about 68.5. GPU is `[vr-perf]`'s span a frame.

| Run | Build | Eye | Eye frames a second (21 or 22 windows) | Ride windows | GPU mean / max | GPU temp |
| --- | --- | --- | --- | --- | --- | --- |
| a1 | round 5's package (autotune, runs stopped) | 1280 | 51.1 to 68.7, mean 64.5, 9 under 68 | 2, mean 54.2 | 13.4 / 18.6 | 42 to 68 C |
| b3 | + `TU_DEBUG=sysmem` (runs stopped) | 1280 | 68.4 to 68.7, mean 68.6 | 4, mean 68.5 | 11.6 / 13.7 | 50 to 68 C |
| c3 | the same | 1440 | 64.3 to 68.7, mean 67.6, 8 under 68 | 10, mean 66.4, min 64.3 | 13.4 / 14.7 | 49 to 77 C |
| P1 | final, runs drawn piece by piece (`SOTC_GL_MERGE_MODE=5`) | 1440 | 67.7 to 68.7, mean 68.3, 2 under 68 | 8, mean 68.0 | 13.5 / 14.0 | 51 to 75 C |
| F1 | final | 1440 | 68.6 to 68.7, mean 68.6 | 17, mean 68.6 | 12.2 / 12.8 | 47 to 77 C |
| F2 | final (dumps every 3 000 eye frames) | 1440 | 68.5 to 68.7, mean 68.7 | 7, mean 68.7 | 11.2 / 12.5 | 51 to 72 C |
| F3 | final | 1280 | 68.6 to 68.7, mean 68.7 | 3, mean 68.6 | 9.0 / 10.7 | 51 to 66 C |
| F4 | final | 1280 | 68.6 to 68.8, mean 68.7 | 6, mean 68.6 | 8.8 / 10.5 | 49 to 64 C |
| X1 | final | 1600 | 66.5 to 68.7, mean 68.4, 2 at 66.5 and 2 at 68.0 | 3, mean 68.4 | 12.6 / 14.3 | 50 to 73 C |
| V1 | final, foveation level 2, the fixed map | 1440 | 68.5 to 68.7, mean 68.7 | 9, mean 68.6 | 11.5 / 12.3 | 50 to 73 C |

Every run missed 0 frames (forced runs never do). Per rendering at 1440 in the field (F1, GPU ms): the background 2.1
(650 draws), the sky image per eye 0.22, the picture 2.5 (860 draws), the fog per eye 0.58, the rest of the world
0.48, the darkening with the glow composite per eye 0.65, the bloom composite per eye 0.31 to 0.34; renderings 10.3 ms
a stereo frame in all.

Steadiness (mean / 95th / max in degrees, still, turning, fast): F1 0.026 / 0.035 / 0.104, 0.029 / 0.062 / 0.408, 0.025 / 0.034 / 0.076; F2 0.024 / 0.032 / 0.093, 0.028 / 0.061 / 0.428, 0.024 / 0.033 / 0.084; F4 (1280) 0.024 / 0.033 / 0.095, 0.028 / 0.063 / 0.378, 0.024 / 0.034 / 0.101; X1 (1600) 0.027 / 0.039 / 0.128, 0.031 / 0.061 / 0.397, 0.028 / 0.039 / 0.101. Round 5's f1 (1024) was 0.024 / 0.031 / 0.091, 0.027 / 0.058 / 0.455, 0.024 / 0.030 / 0.083: the same.

The pixel check (run K1, `SOTC_VK=check` every 900th stereo frame, the final package at 1440, the merged runs on both
sides): 2 487 passes checked (717 stereo passes in 9 frames from the shrine to the field,
864 HUD, 906 cinema), each one's layers 0 (2 405) or 1 LSB (151), none over. The merged runs were on throughout
(`[gl:runs]`: 2 143 of 2 804 draws in merged runs at frame 13 200), so the shadow's copy of the run copies holds up
too.

`TU_DEBUG` on the Frame: SteamOS sets `TU_DEBUG_FILE`, and with `TU_DEBUG` set as well Turnip warns that the options
it reads from that file at run time can't change while the title runs. `sysmem` is read at start, so it isn't one of
those (b3 and the final runs show it working).

### What's left

- 1600 (run X1), the next size up: 66.5 to 68.7, two windows at 66.5 at the shrine and the steps (GPU 13.9 to 14.3 ms there) and two at 68.0 in the field. Not with headroom; the effects' full-size passes are what grow with it (the fog 0.72 ms an eye, the darkening 0.79).
- The fog per eye is the biggest single effect pass at 1440 (0.58 ms); half size would take 0.3 to 0.4 ms a stereo
  frame off, with the look change that was already agreed.
- The background pass draws the sky and far scenery at the eye size only to reduce it to 256 x 256 (the sky image and
  the fog both read the reduction). 2.1 ms at 1440. Drawing it at 512 x 512 would cost a fraction and change the
  256 x 256 picture slightly (an even 2 x 2 average of what's drawn instead of 2 x 2 samples out of every 5 x 5 or so). That's a look question, so not done.
- The density map: about even at 1440 now, a loss at 1600 (above). It'd want the background pass (the one that
  gained in round 5) mapped on its own, which a per-pass choice could do.

## Sharper than 1440 (round 7, 2026-11-30)

I tried to free GPU time at 1440 and 1600 with changes that don't change the picture (or that the user already
okayed), then built a sharper sky as an option. The free GPU came to a few tenths of a millisecond, not enough for
1600 to hold on its own. The sharper sky is the bigger news: drawn from a 1024 x 1024 background it's much sharper
on the far cliffs and also cheaper, and 1600 holds with it on. The user took that: 1600 eyes with `SOTC_VR_SKY=1024`
are the launcher's defaults now.

### What I tried for free GPU (forced runs at 1440 and 1600, `SOTC_VK_PASS_TIMES`)

- The colour clear under the sky image is gone. The sky image is an opaque full-screen copy, so clearing first was a
  write nobody saw. The sky image's rendering went from 0.22 to 0.165 ms an eye at 1440 (F1 against T1) and from
  0.27 to 0.20 at 1600 (X1 against T2). A same-frame A/B (run A1, `SOTC_VR_AB_EYE=1` with `SOTC_VR_SAME_EYES=1`, eye 0
  without the clear, eye 1 with it): 0 pixels differ in every gameplay dump (frames 9 000 to 21 000; the two cinema
  dumps differ because the cinema's eyes are its own).
- The soft shadow's darkening only covers the square the shadow volumes can reach. Only the volumes leave the
  picture's stencil other than 0, so the darkening can't reach past their outline on the screen plus the blur's
  spread. The square is worked out on the CPU from the volumes' vertices for each eye (indexed and plain dynamic
  meshes; a vertex at or behind the eye falls back to the whole picture). In the field it covers 13 to 47% of the
  picture and falls back in 0 to 20% of frames (`[vr-shadow]`). Same-frame A/B (A1b): at most 1 level in 0 to 0.06%
  of the pixels (the mask read from the pixel's position instead of the interpolated UV). It saves less than I hoped,
  0.1 to 0.15 ms an eye, because the glow composite shares that rendering and stays full size.
- An empty HUD isn't drawn (`[vr-hud]`). In the field the HUD is almost never empty (a few faint 2D pixels near the
  middle, in every dump I looked at), so it only pays at the shrine and in transitions: up to half the HUD frames
  there, about 0.3 ms a stereo frame in those windows.
- Half-size fog (the user had okayed the softer depth edges): built (`SOTC_VR_FOG_HALF=1`) and slower. The alpha at
  720 x 720 took 0.29 ms an eye and the full-size blend with it 0.57, against 0.58 for the whole fog before. The
  fog's cost is the blend's writes over the far half of the picture, not its depth reads. Off.
- The density map on the background pass only (`SOTC_VK_FOV_PASSES=1`, level 2, the fixed map as forced runs have no
  gaze, run V1 at 1600): the background took 2.17 ms with the map (680 draws, 63% of its pixels shaded) against 2.17
  without (T2, 550 draws). Even, so foveation stays off.

Per rendering at 1600 in the field (GPU ms a stereo frame for the world passes, an eye for the rest; X1 is round 6's
package, T2 this round's defaults, E2 this round's with `SOTC_VR_SKY=1024`):

| Rendering | X1 | T2 | E2 |
| --- | --- | --- | --- |
| the background (500 to 600 draws) | 2.15 | 2.17 | 1.06 (at 1024) |
| the sky image, an eye | 0.27 | 0.20 | 0.21 |
| the picture (650 to 730 draws) | 2.04 | 2.52 | 2.71 |
| the fog, an eye | 0.72 | 0.87 | 0.87 |
| the rest of the world | 0.54 | 0.61 | 0.68 |
| the darkening with the glow composite, an eye | 0.67 | 0.54 | 0.55 |
| the bloom composite, an eye | 0.35 to 0.38 | 0.38 | 0.38 |
| renderings in all | 10.71 | 11.42 | 10.57 |

The same pass with the same code moves by up to 20% from run to run (the fog 0.72 in X1 and 0.87 in T2, both at 903
MHz most of the run), so a saving under about 0.2 ms only shows as the pass's own number across several runs.

### The sharper sky (`SOTC_VR_SKY`, 1024 by default in the launcher)

The eyes see the sky and the far scenery through the background pass: it's drawn at the eye size, reduced to
256 x 256 (bgEnd's copy), and that's stretched back under the picture as the sky image and read by the fog, which
paints every pixel with no depth and blends far geometry toward it. With `SOTC_VR_SKY` the sky image, the fog and
the fogged draws read the background pass's own picture instead; the 256 x 256 copy is still made from it for
everything else that reads it (the background pass's own fogged draws next frame among them). `eye` keeps the background at the eye
size; `1024` or `512` draws it at that size, which costs less than the eye size and also changes the 256 copy
slightly (reduced from that size instead).

Same-frame A/B crops (eye 0 the option, eye 1 as today, 1:1 shown 2x) in the round's scratch:
`runs/pics/sky-sizes.png`, and per run `runs/A2/ab` (eye), `runs/A3/ab` (1024), `runs/A4/ab` (512). The far cliffs,
the trees on the horizon and the shrine's distant arches go from a smear of 256 x 256 blocks to sharp at the eye size
and at 1024; at 512 they're sharper than today but blocky along the horizon. The clouds are soft textures either way
and change little. The near world doesn't change.

The background pass at 1440 in the field: 1.63 to 2.1 ms at the eye size, 0.92 at 1024, 0.57 at 512 (A2, A3, A4).
Reading the eye-sized picture instead of the 256 x 256 one costs nothing I could measure (the sky image 0.17 to 0.19
ms an eye either way, the fog 0.70). So `eye` is free at any eye size and 1024 saves 0.7 ms at 1440 and 1.1 ms at
1600.

### Eye sizes (forced runs, the scripted head, the route with the ride, 330 s)

Stand-in ceiling about 68.5. GPU is `[vr-perf]`'s span a frame. Every run missed 0 frames.

| Run | Eye | Sky | Eye frames a second (21 windows) | Ride windows | GPU mean / max | GPU temp |
| --- | --- | --- | --- | --- | --- | --- |
| T1 | 1440 | as today (half-size fog on in this one) | 68.5 to 68.7, mean 68.6 | 15, mean 68.6 | 12.1 / 12.6 | 41 to 74 C |
| T2 | 1600 | as today | 66.8 to 68.7, mean 67.9, 11 under 68 | 5, mean 67.7, min 67.5 | 13.1 / 13.8 | 47 to 78 C |
| E1 | 1600 | as today | 67.7 to 68.7, mean 68.5, 1 under 68 | 8, mean 68.4, min 68.0 | 12.8 / 13.9 | 50 to 79 C |
| V1 | 1600 | as today, the map on the background | 67.5 to 68.7, mean 68.6, 1 under 68 | 5, mean 68.3, min 67.5 | 12.1 / 13.7 | 49 to 70 C |
| E2 | 1600 | 1024 | 68.4 to 68.7, mean 68.6 | 9, mean 68.6 | 12.6 / 13.0 | 48 to 73 C |
| E3 | 1600 | 1024 | 68.2 to 68.7, mean 68.6 | 4, mean 68.5, min 68.2 | 11.0 / 12.9 | 50 to 74 C |
| E4 | 1728 | 1024 | 67.0 to 68.7, mean 68.6, 1 under 68 | 3, mean 68.1, min 67.0 | 12.4 / 13.8 | 50 to 72 C |

So without the sharper sky 1440 is still the largest that holds: 1600 dipped to 66.8 and 67.7 in two runs (and to
66.5 in round 6's X1), with the GPU at 13.8 to 13.9 ms at its worst against a 14.6 ms period. With `SOTC_VR_SKY=1024`
1600 held in both runs (worst windows 68.4 and 68.2, GPU max 13.0 and 12.9), and 1728 dipped to 67.0 once. `eye`
costs what today's sky costs, so with it the sizes are today's: 1440. 512 would leave a little more room than 1024
(0.35 ms less at 1440) but its horizon is blocky; I didn't time eye sizes with it.

Steadiness (mean / 95th / max in degrees, still, turning, fast) is the same as round 6's at every size: still 0.024 to 0.025 / 0.033 to 0.037 / 0.095 to 0.121, turning 0.028 to
0.029 / 0.060 to 0.064 / 0.380 to 0.439, fast 0.025 to 0.026 / 0.033 to 0.037 / 0.081 to 0.118 (T1, T2, E1, V1, E2,
E3, E4).

### What's left

- The launcher's defaults are 1600 eyes and `SOTC_VR_SKY=1024` (`SOTC_VR_EYE_SIZE`, `SOTC_VR_SKY=0` in diag.env bring
  back the old ones). The cheaper sky clear and the shadow's square are in, with the empty-HUD skip; the half-size
  fog and the map are built and off. The final package (`package-sharp1-final`, celosia md5
  71cf1185ac86277d75afaad357f05ece, built clean from dff2459) as it installs, no settings in diag.env: F1 68.5 to 68.7
  eye frames a second, mean 68.7, ride windows 68.5 to 68.7, GPU 11.1 / 13.1 ms; F2 68.4 to 68.7, mean 68.7, ride
  68.6, GPU 10.5 / 12.6. Steadiness in F2 0.024 / 0.033 / 0.094 still, 0.028 / 0.063 / 0.423 turning, 0.024 / 0.033 /
  0.082 fast, as before; F1 read higher everywhere, repeated frames and a still head included (0.029 / 0.046 / 0.160
  still, 0.033 / 0.067 / 0.408 turning, 0.030 / 0.047 / 0.195 fast), which points at the static points it sampled
  on that run rather than the timing. The pixel check (K1, `SOTC_VK=check` every 900th stereo frame with those defaults): 2 078
  passes in 59 frames (619 stereo passes in 8 frames, 591 HUD, 868 cinema), each layer 0 (1 997) or 1 LSB (142),
  none over.
- `SOTC_VR_SKY=eye` is the sharpest sky and costs nothing over today's, at 1440.
- At 1600 the effects' full-size passes are what's left: the fog 0.87 ms an eye, the darkening with the glow composite
  0.55, the bloom composite 0.38, the sky image 0.21, the swapchain copies 0.23. They're blends and copies over most
  of the picture, bound by their writes; none of them has an obvious cut left that keeps the pixels.
- The HUD is re-drawn every game frame at 1024 x 896 twice (over black and white), 0.7 to 1.0 ms a stereo frame,
  for a few faint pixels in the field. Drawing it only when its draws change would need a reliable way to tell a
  texture's contents changed; not done.

## The game paced to the display (round 8, 2026-11-30)

Worn at 72 Hz (the round 7 package): "a constant judder during gameplay, cutscenes are fine, like 1 degree sideways,
head turning is fine". The worn log had 71.8 to 72.0 eye frames a second, nothing missed, and 59.5 to 59.9 new game
frames a second. The eye loop redraws the newest game frame every display frame with a fresh head pose, so at 72 Hz
five game frames in six are shown once and one twice. SotC's third-person camera is moving nearly all the time, so
the world it carries stepped forward unevenly at 12 Hz against a still head. The steadiness measure couldn't see it:
it scores static points against the camera each frame was drawn with, and that's right in every frame. What's wrong
is when the camera's motion is shown.

### The measure

Each displayed gameplay frame writes a C line beside its S line in the steadiness file: the head (the eyes' middle)
and the levelled game camera in the game's world as the eyes show it (the head's play-space pose taken back through
the levelling, the camera's sense and its view), the game frame shown and the game's step. `tools/steam_frame/vr_cadence.py`
takes three consecutive display frames at a time: the shown pose's speed in each step, how much it changes from one
step to the next, and the middle frame's distance from halfway between its neighbours (the judder, also given as how
far a point 3 m away jumps). It splits them by head speed (from the S lines) and by the camera's speed. A camera
that moves smoothly and is shown evenly has the same speed every display frame and no judder. It also checks the
game camera at its own rate (one sample per new game frame, over the game's step), to tell game camera noise from
the cadence.

Forced runs, the route with the ride, the scripted head (30 s: still, smooth turns, sharp turns), 1600 eyes and the
1024 sky as worn. A forced run's own clock gives 68.6 eye frames a second here, not 72, so A0's beat is 60 on 68.6:
one repeat in seven or eight instead of one in six. Head still:

| Run | Camera | Display frames | Speed change frame to frame (turn, move) | A point 3 m off jumps, mean / 95th (deg) | Repeated frames while it moves |
| --- | --- | --- | --- | --- | --- |
| A0, `SOTC_VR_PACE=0` (as worn) | moving (27 deg/s, 3.9 m/s) | 1 485 | 78%, 70% | 0.37 / 0.98 | 13.5% |
| A0 | slow | 2 840 | 116%, 64% | 0.03 / 0.12 | 8.7% |
| B2, paced | moving (24 deg/s, 2.2 m/s) | 4 479 | 27%, 20% | 0.15 / 0.09 | 0.4% |
| B2 | slow | 1 876 | 66%, 25% | 0.02 / 0.04 | 0.1% |

The means carry a few cuts, where the camera jumps to a new spot (45 degrees in both), so read the 95th. Turning the
head with the camera moving: A0 0.33 / 0.98, B2 0.12 / 0.23. The 0.98 degrees at the 95th as worn is the "1 degree
sideways" the wearer saw. Most of it is the camera's sideways travel (41 mm at the 95th in A0, 3 mm in B2), the rest
its turn.

The game camera at its own rate is fairly smooth in both: its speed changes 5 to 6% from one game frame to the next
while it moves, 15 to 20% while it turns (the game's step goes 13.5 / 14.0 ms paced and 15.7 to 17.0 ms flat, as the
EE clock catches up with the host's). So it wasn't camera shake the flat game hid, and nothing points at the head
pose or the levelling: the judder followed the repeated frames and went with them.

### The fix

The game makes a frame per guest VBlank at most: its GP thread releases the next frame at a VBlank once the last one
has ended, and its step is the EE clock between frame starts (decomp.md, round 10). So the VR title gives it a VBlank
per display frame:

- `native_vr::beginFrame` posts a guest VBlank right after the frame's wait (`EeScheduler::postEvent`, a
  `VBlankStart` marked as the display's). The game frame it releases has the whole display period to be made and is
  picked up at the next display frame. The 60 Hz VBlank keeps its time and stands by while display VBlanks come
  (one within 50 ms, and only while the display runs faster than 60 Hz). It fires again when they stop (no session,
  a stall).
- The VBlank thread (t8) turns at every VBlank, but its 60 Hz work stays at 60 a second. One 60 Hz grid over every
  VBlank says how many 60 Hz ticks each owes (each tick goes to the display VBlank nearest it). `tickProcSound`'s hook
  skips the sound engine's tick and takes back the turn's VBlank counts (`*0x1e1314`, the count getVIntrCnt and the
  cutscenes run on, and `*0x1e133c`) on a turn that owes none, and does two after a long display frame. The pads'
  tick runs every turn, so there are as many pad reads as frames or more, as on the PS2.
- Everything else is the game's own. Its step is the time between frame starts, as at 60.

In B0 the grid allowed one tick per VBlank, and the counts came out at 57.7 a second: a forced run's eye loop stalls
about 100 ms every couple of seconds when the runtime's real frame comes round in standby. Owing the ticks and paying
two a turn (B2) gives 59.94 to 60.07 a second in every 10 s window, and the sound ticks the same.

Regression checks (A0 the old 60, B2 paced, the same route; the paced runs' input script scaled to their VBlank rate):

| Check | A0 | B2 |
| --- | --- | --- |
| A new game frame in the display frames (gameplay) | 84.4% | 99.4% |
| Eye frames a second, 21 / 22 windows (ride windows) | 68.6 to 68.7 (68.6) | 68.6 to 68.7 (68.6) |
| GPU span mean / max | 11.7 / 12.7 ms | 11.8 / 13.4 ms |
| Game thread a frame | 4.47 ms | 4.22 ms |
| Game time over wall time in gameplay | 0.9831 | 0.9830 |
| The VBlank count and the sound ticks | 60.0/s | 59.94 to 60.07/s |
| The opening cutscene's bars going, gameplay (wall time from boot) | 32.65 s, 33.81 s | 32.62 s, 33.74 s |
| The second cutscene's bars going, gameplay | 107.46 s, 108.78 s | 107.34 s, 108.62 s |
| Steadiness still / turning / fast (mean / 95th / max, deg) | 0.026 / 0.034 / 0.121, 0.029 / 0.061 / 0.409, 0.026 / 0.036 / 0.096 | 0.024 / 0.033 / 0.108, 0.029 / 0.063 / 0.371, 0.025 / 0.034 / 0.101 |

The route reaches Agro and rides in both. The paths differ in the details, as they do between any two runs (round
10: the walk is chaotic in frame timing). The game time against wall time is the same 0.983 in both: that's the EE
clock's catch-up lag, flat or paced. The HUD and the cinema are drawn once per game frame as before, so now once per
display frame; the GPU's worst window went from 12.7 to 13.4 ms, under the 14.6 ms period, and every ride window
held. Recentring, the pause menu and the focus hold don't touch the pace: while the game holds unfocused it waits in
its hand-over and the VBlank thread ticks on at 60 as before.

The pixel check, paced (K1, `SOTC_VK=check` every 900th stereo frame with the launcher's defaults): 2 273 passes in
61 frames (623 stereo passes, 631 HUD, 1 019 cinema), each 0 (2 145) or 1 LSB (128), none over.

The final package (`package-judder1-final`, celosia md5 257bc99c3e15d01fddecfa2ea1fe27c3, built clean from ad9e865)
as it installs, no settings in diag.env (F1): 68.1 to 68.7 eye frames a second, mean 68.7, GPU 12.2 / 13.5 ms, a new
game frame in 99.5% of display frames, head still with the camera moving 0.10 degrees at the 95th, the VBlank count
59.9 to 60.1 a second, steadiness 0.024 / 0.031 / 0.101 still, 0.029 / 0.063 / 0.430 turning, 0.024 / 0.032 / 0.094
fast. The route only reached one 1 500-draw ride window in this run (68.6); B2 had six, all at 68.6.

What's left: the forced runs pace at 68.6, not 72. At 72 it's the same mechanism (one game frame per display frame),
but the wear test is the check that the vibration is gone. Characters still move at the game's rate, which is now the
display's.


## The vibration that only shows worn (round 9, 2026-11-30)

Worn twice at 72 Hz, before and after the pace (round 8): a constant sideways vibration in gameplay, about a degree,
"like 30 times a second, maybe more". Head turns, the cinema and the HUD are fine, and pacing didn't change it. The
first worn log had 72 eye frames a second, nothing missed and 59.9 new game frames a second; the second (paced) had
about 65 new frames a second, 36 to 63 missed display frames per 10 s in the heavy windows, the GPU at 14 to 15 ms at
1600 (forced runs say 11 to 12) and SteamVR halving the rate (`period=27.77ms`) for a few windows. Those misses are
a second problem (jolts, the eye size). The steady vibration was there in the first log without them. Forced runs
never showed it: their cadence C lines don't alternate.

### The ring log

Every display frame keeps a record (`native_vr::RingRec`, filled by `beginFrame`, the eye loop and `endFrame`):

- when the wait came back (steady clock) and the XR time then (`XR_KHR_convert_timespec_time`, now on whenever it's
  offered), xrWaitFrame's display time and period;
- the display time the views were located for and the head there;
- the newest game frame the eye loop holds, and what the submitted picture shows: its game frame, that frame's step,
  the game time, the levelled game camera as the eyes show it (`shownPose`), the head pose and the display time it
  was drawn for;
- what xrEndFrame got (display time, the views' head), the swapchain images, the release and end times and the XR
  time after xrEndFrame, the eye loop's wait before the release, and (Vulkan) whether the submission that released
  the images was done on the GPU by the next frame's wait.

It costs a struct copy a frame. A writer thread prints `[vr-ring]` every 720 frames (10 s at 72 Hz): for each series,
its mean, spread and period-2 part (the series against (-1)^frame: a steady +-a alternation reads a, noise reads about
its spread over the square root of the count), the shown camera's jump off the middle of its neighbours (mm, and as a
point 3 m away), the submitted head's, the game step and the shown game time's step against the display's, the held
frame minus the shown one, repeats and skips, drawn against submitted (pose and time), and the GPU check. Camera cuts
(over 20 cm or 5 degrees) are counted apart. The records go to `SOTC_VR_RING` (default
`~/.local/share/SotCFrameVR/vr-ring.txt`, 0 for none, capped at 64 MB, about 50 minutes) and
`tools/steam_frame/vr_ring.py vr-ring.txt` reads them by bench segment or 10 s windows, flagging any period-2 part over
four times its noise floor.

A forced run's XR times are meaningless (standby), so the margins only read on worn frames, and its drawn-against-
submitted time is off by the own clock's 0.7 ms (68.6 Hz realised against a 72 Hz prediction).

### Reading the loop against Trespasser, God Hand and the playbook

Trespasser (RenderVR.cpp) locates the views at predictedDisplayTime, draws, releases and ends the frame with that time
and those views, with nothing queued in between. God Hand (StereoXR.cpp) locates at predictedDisplayTime too, but its
pictures are made on the GS thread at the game's rate, which copies, submits and releases at the field's end; the eye
thread ends every display frame with the newest finished pair and its own poses. What SotC does differently, and what
each could do worn:

1. Render-ahead (`SOTC_VR_AHEAD`). Frame N goes out with the pictures and views of turn N-1, located for turn N-1's
   display time plus a period, two periods ahead of the wait. If the display grid ever shifts (a wait that comes back
   for another slot), the submitted time and the time the views were for differ. The ring checks it frame by frame.
2. The Vulkan queue order. In render-ahead, turn N records and submits frame N+1's whole render before releasing
   frame N's images, and the runtime's own work for frame N (the release, xrEndFrame) lands on the same in-order queue
   behind it. So frame N is only done, as the compositor sees it, when N+1's render is: one GPU frame later than the
   copies. Neither Trespasser nor God Hand queue the next picture before the release. At 5 ms of GPU that's on time;
   at 14 to 15 ms (worn at 1600) it isn't, which fits the second log's misses and SteamVR's half rate. The ring's GPU
   check sees it.
3. The pace's VBlank is posted when the wait returns, so worn the game's step follows xrWaitFrame's return times;
   forced, the own clock is even. An alternating return would alternate the game's step and the camera's travel while
   the display steps evenly. The ring has the wait intervals, the game step and the shown game time against the
   display's.
4. The HUD is drawn into the same eye image with the drawn pose and was fine worn, so whatever vibrates moves the
   world inside the picture rather than the whole layer: a wrong reprojection of the layer would have taken the HUD
   with it. That makes 2 and 3 likelier than a pose that alternates at submission, but doesn't prove either.
5. SteamVR's client log (`xrclient_celosia.txt`) has `Enable advanced image processing of scene textures` in both
   worn sessions (13 s and 63 s in) and in none of the forced runs, today's included. It comes from SteamVR's
   `CVRCompositorSharedTextures::UpdateTextureSet`; what it does to the picture isn't known. Its `fdm_injection layer
   found` line is in every session, forced or worn. If no bench segment is free of the vibration, this is the next
   suspect, and it's SteamVR's.

Nothing in the code reading proves one of these is the vibration, so the default is unchanged.

### The bench (`SOTC_VR_VIB_BENCH=<seconds>`)

Five ways of sending the frame in turn, each for that long, each opening with as many short black blinks (0.12 s, every
0.4 s) as its number:

| Segment | Blinks | What |
| --- | --- | --- |
| 0 | 1 | as shipped |
| 1 | 2 | render-ahead off: drawn for this frame's display time, finished (`glFinish`) and released |
| 2 | 3 | the layer with this turn's newest views over last turn's pictures (head turns should feel wrong here) |
| 3 | 4 | the pace off: the game's own 60 Hz VBlanks (round 8's 12 Hz beat comes back) |
| 4 | 5 | render-ahead with the copies submitted, the images released and the frame ended before the next pictures are recorded, no wait (Vulkan; `SOTC_VR_EARLY_RELEASE=1` alone) |

`[vr-bench]` gives the ring summary of each finished segment. For a worn bench, `SOTC_VR_EYE_SIZE=1280` in the same
diag.env, so missed frames don't get mixed into it (8.4 ms of GPU forced, against 11 to 12 at 1600).

Forced at 1280 (R3, 25 s segments, the route with the ride): 68.3 to 68.7 eye frames a second in every window, nothing
missed, GPU 8.4 ms mean, 11.0 at most. In every segment the shown camera's period-2 part was 0.15 mm or less (0.003
degrees for a point 3 m away), the pose drawn was the pose submitted to the last digit (0.000 degrees) except in
segment 2 (5.6 degrees at most, as designed), the pace off brought back the repeats (148 in 25 s) and early release
held the same rates with no repeats. So the bench switches cleanly and the ring sees the 60 on 72 beat. Whether any
segment is free of the vibration is the wear test's to say.

The final package as it installs (F1, 1600 eyes, 300 s): 67.7 to 68.6 eye frames a second (mean 68.5, one window under
68), nothing missed, GPU 12.7 ms mean and 13.9 at most, a new game frame in 99% of display frames, no period-2 part
over 0.7 mm anywhere, drawn and submitted poses identical. Its GPU check backs up point 2 above: at 1600 the submission
that released a frame's images was done by the next frame's wait in only 76 to 81% of frames (95 to 100% at 1280), so
even forced, a quarter of the frames would reach a compositor late. Round 8's final package read 68.1 to 68.7 and
12.2 / 13.5 ms on the same route; the ring log costs the eye loop a struct copy, so the gap is run to run (the GPU ran
up to 73 C here).

### The GPU worn

At 1600 the worn GPU span was 14 to 15 ms against 11 to 12 forced on the same route. The difference is the session
being live (the compositor composing, SteamVR's layer and image processing above); 1600 doesn't fit 72 Hz worn. The eye
size is the user's call; the default stays 1600.

## The vibration on video (round 10, 2026-11-30)

The user's Steam recording of the worn bench (the compositor's mirror, 60 fps) has the whole world jumping between
two places every display frame: about 8 to 10 recorder pixels, x and y alike, in every bench segment and with the
camera and head nearly still. Phase correlation on a 6 x 4 grid of 256-pixel tiles gives the same shift on the far
cliffs and the near ground, so it's an angle, not parallax. The sky tiles and the sword light's marker (a 2D sprite)
don't move while the world under them does.

### The measure (`SOTC_VR_VIB_MEASURE=<s>[,<s>...]`, `tools/steam_frame/vr_vib.py`)

A forced run reads back a centred crop (`SOTC_VR_VIB_CROP`, 384) of the left eye image as it goes out, for
`SOTC_VR_VIB_FRAMES` (144) display frames in a row from each listed time, with the game frame it shows, and writes
`vib-<k>.raw` and `vib-<k>.txt` to the dump directory. `vr_vib.py <dir>` phase-correlates consecutive crops and fits
the shifts, smooth motion taken out, against +-1 by the game frame's parity and by the display frame's: the jump from
one place to the other in eye pixels and degrees, with its noise. Per game frame it also logs the frame's camera and
where up to 48 static draws land in the world through it (`P` lines), which would show draws and camera disagreeing
on alternate frames, and the game thread logs the camera context each frame ended with (`[vr-vib-cam]`). In the
identity gate (`SOTC_VR_EYE=identity`) the crop is the game's own picture.

| Run | Head, scene | Period-2 jump |
| --- | --- | --- |
| R1 | still, Wander at the altar, 1280 | 0.002 eye px or less in 3 windows |
| R2 | still, turned 25 deg and down 12 (the wide camera's turn not identity) | 0.005 px or less |
| R4 | the scripted head, the ride | 0.26 +- 0.27, 0.01 +- 0.01, 0.15 +- 0.35 px (0.03 deg at most) |
| R6 | still, `FDM_DEBUG=1 FOVE_LEVEL=3` | 0.001 px or less |

The worn recording's jump is about 0.8 degrees, some 6 eye pixels at 1280 (7.7 arcmin a pixel). Nothing near that is
in our own picture in any forced run: the eye loop, the wide camera and every pass draw the same place every frame.
The context index never changed and every frame was wide in the windows logged.

### SteamVR's FDM injection layer

SteamVR on the Frame loads an implicit OpenXR API layer, `XR_APILAYER_VALVE_fdm_injection`
(`/usr/share/openxr/1/api_layers/implicit.d/`, the library `libVkLayer_VALVE_fdm_injection.so`), into every OpenXR
app. With `FDM_DEBUG=1` our run.log says `fdm_injection: XR layer loaded` and `added swapchain size 1280 (1 total
sizes)`. Its strings show what it does: it hooks `vkCmdBeginRendering` and render pass creation, adds a fragment
density map to passes the size of a swapchain, takes the foveation centres from SteamVR
(`fdm_injection_SetFoveationCenters`), works out per-frame offsets (`calc_offset[%d] %d, %d (renderarea %dx%d)`,
with a `disable_offsets` switch), and looks for a depth target to go with the colour (`GetDepthForColor`) for
SteamVR's "advanced image processing of scene textures", which xrclient turns on only in worn sessions.

Our picture-sized passes are the eye size, which is the swapchain size, so the layer can't tell them from the copy
into the swapchain. A density map with an offset on a pass we then read with an ordinary sampler moves what that pass
drew; passes at other sizes (the 1024 sky, the HUD at 1024 x 896) aren't touched, which fits the sky and the 2D
marker staying put. Forced runs never get foveation centres, so the layer never injects anything there (R6: no
`CmdBeginRendering` lines even with its debug on), which fits forced runs never showing it.

Correction (round 11, 2026-11-30): the FDM layer wasn't the cause. The user still felt the vibration with it off, and
round 11 found it in our own culling path (below). I couldn't make it inject without a wearer either way. The launcher now
sets `DISABLE_VULKAN_FDM_INJECTION_LAYER=1` (the manifest's own disable switch) for the VR title; `SOTC_VR_STEAM_FDM=1`
in diag.env keeps the layer for an A/B. We don't use SteamVR's foveation (our own, `SOTC_VR_FOVEATION`, is off by
default) and we don't submit depth, so nothing we rely on goes with it, and it stays off.

The final package as it installs (F1, 1600 eyes, the scripted head, the route with the ride, 330 s, `FDM_DEBUG=1`):
no `fdm_injection` line in run.log, 68.6 to 68.7 eye frames a second in every window (the ride's 5 included), nothing
missed, GPU 11.9 ms mean and 12.4 at most, steadiness 0.024 / 0.029 / 0.024 degrees mean still, turning and fast
(round 9's final package read 0.025 to 0.029), and the picture's period-2 jump 0.001 px standing and 0.62 +- 0.46 and
0.66 +- 0.37 px on the ride (0.07 degrees: the scripted head's motion, inside the noise).

## The vibration was our wide camera's pairing (round 11, 2026-11-30)

Two worn launches the same day settled where it was: by default the picture measure read our own left eye jumping
period-2 by 0.4 to 0.53 degrees in every window and the static draws landing 1 to 9 m apart on alternate frames;
with `SOTC_VR_CULL=game` (head culling off) 0.03 to 0.08 degrees, static draws still, and the user felt nothing. So it
was the head-following culling (round 2).

### What happened

The game's frame runs its draws first and the camera manager after them (`doit_cameraman_manager`, where vrwide turns
the camera context for the head). So the turn made in frame N is what frame N+1's draws get; frame N's draws were
made with frame N-1's. The frame was handed over with the newest turn's `Wm^-1`, so the eye path undid each frame's
draws with the next frame's turn, and the picture moved by however much the turn changed from one frame to the next.

In forced runs the turn never changes, so nothing showed. Worn it changes every frame for two reasons:

- the head moves a little all the time;
- the runtime reports the views' fov in two sets on alternate display frames. I split each worn frame's wide camera
  (the x, y, w block of `Wm = D x P x B x P^-1`) by RQ into the widening and the head's turn:
  the turn is smooth, but the widening's offsets flip between two values every frame (x -0.00979
  and -0.00889, y +0.28004 and +0.27917), a fov shift of about 0.008 degrees. Through the cull fov's 74-degree
  tangents that's a big change in the asymmetric offset, and mapped back through the widening's 0.156 scale it's
  about 0.25 degrees in the game camera.

Every worn window says the same: mapping each frame's draws back with the inverse handed over one frame earlier
holds the static draws still to 3 or 4 x 10^-6 in game clip, against 0.012 to 0.018 with the frame's own (the new
line in `vr_vib.py`'s output). The game log agrees: the frame's first model is drawn with the previous turn, and the
turn comes about 2 950 draws into the frame (`[vr-vib-apply]`, `[vr-vib-draw]` while the measure captures).

### The fix

Each turn now records what the context holds after it: the game's own clip and view, and `Wm^-1` if it's wide.
When the camera manager turns the context after some of the frame's world draws were already made, the frame keeps
the record from before that turn, and `frameEnd` hands over that one: the draws, their wide camera's inverse and the
game camera it was made from go together. A frame whose turn came before any draw (a pause, the first frame) hands
over the current one, as before. The 10 s `[vr-cull]` line counts the turns that came after the frame's draws and the
world draws made after a turn (flush2D's screen draws, which use no camera, aren't counted). Head culling stays on by
default and culls exactly what it culled before: only the inverse the eyes undo it with changed.

### Evidence (forced, Wander at the altar, 1600 eyes)

`SOTC_VR_DIAG_SWAY=0.5` sways the head every frame; `SOTC_VR_DIAG_FOV_ALT=0.03` alternates the fov like the worn
runtime (four times its size, to make it plain). `SOTC_VR_CULL_PAIR=turn` puts the old pairing back in the same build.
Two windows of 144 display frames each.

| Run | Pairing, head, fov | Period-2 jump (deg) | Static draws' period-2 (median, m) | Step with the frame's own inverse / the one before |
| --- | --- | --- | --- | --- |
| A1 | old, sway | 0.005, 0.007 | 0.009, 0.023 | 0.0013 / 0.00001 |
| A2 | old, sway, fov alternating | 2.18, 2.30 | 6.4, 6.3 | 0.083 / 0.00001 |
| A3 | new, sway, fov alternating | 0.27, 0.30 | 0.003, 0.007 | 0.000007 / 0.083 |
| A4 | head culling off, sway, fov alternating | 0.27, 0.30 | 0 | (not wide) |
| A5 | new, sway | 0.003, 0.002 | 0.006, 0.004 | 0.000007 / 0.0011 |

A2 is the worn picture again, bigger because the forced fov alternation is bigger. A3's 0.27 to 0.30 degrees is the
same as A4's with head culling off: it's the alternating fov in our own eye image, which the compositor undoes worn
since it gets that fov with the frame (the user's head-culling-off launch read 0.03 to 0.08). The static draws, which
don't depend on the eye's fov, go from metres to millimetres (float precision over 200 to 500 m).

Culling on turns (H1, round 2's turns 0, 45, 90, 135, 180, 0 down 55 and 0 up 50, a dump 3 s into each, head culling):
floor, walls and pillars complete at every turn, nothing missing. What's culled didn't change, only the inverse.

The final package as it installs (F1, 1600 eyes, the scripted head, the route with the ride, 330 s): 68.6 eye frames
a second mean and 68.3 at the lowest over 21 windows (the ride's 8 at 68.6), nothing missed, GPU 12.2 ms mean and
12.5 at most (vib2's F1: 11.9 and 12.4), steadiness 0.025 / 0.029 / 0.025 degrees mean still, turning and fast
(vib2: 0.024 / 0.029 / 0.024), the picture's period-2 jump 0.001, 0.029 and 0.015 degrees, and no world draws after a
turn in 19 843 late turns.

## True scale and a calmer camera (round 12, cam1, 2026-11-30)

The user asked for two gameplay changes: Wander should look human sized (worn, he read small; "about 3x" was the
user's guess), and the game's camera kept but with its jumps no longer snapping the world round the wearer.

### Wander's height

`SOTC_VR_BODY=<n>` logs, every n game frames, the posed extent of every draw near the player in the levelled game
camera's frame: skinned meshes posed on the CPU with the frame's own palettes, the frame's own meshes, kept meshes by
their boxes. The player's position is the object at `*0x21B900[index]` + 0x170, as `SOTC_POS_LOG` reads it.
`tools/steam_frame/vr_body.py` takes the skinned draws whose middle is within 0.6 units of him across the floor.

Run R1 (the route with the ride, 482 measured frames): 35 skinned draws make a figure from 0.75 units under his
position (the soles, small separate pieces) to 0.49 over it (the hair), 0.46 units wide. Standing, he's 1.245 to 1.27
units tall (median 1.249); riding, crouched, 1.04 to 1.15. The other cluster near him at the altar is Mono, lying
flat. So a game unit isn't a metre: at scale 1 Wander is 1.25 m, a child's height. `world_scale` 1.36 makes him
1.70 m, and the launcher sets it. That's far from the 3x guess: 3 would make him 3.7 m, a giant in a world built round
him.

What scale changes, and what it doesn't:

- Stereo depth and head motion: the play space is the levelled camera space times the scale, so the eyes' separation
  and the head's movement are 1 / 1.36 of a game unit per metre. Angular sizes from the camera don't change, only
  how big and far things read.
- Depth for the renderer: G is divided by the scale (The eye maths), so fog, texture LOD, layer 1's near cut and the
  near plane see the game's own depth as at 1. Without that, fog would thicken by the scale and layer 1's 170-unit
  cut would move in. The near plane is 0.1 units, 13.6 cm in the play space.
- The culling: angles only (the head's turn and the eyes' fov); scale doesn't enter it.
- The HUD (1.5 m) and the cinema (3 m, 3.6 m wide, its own 32 mm baseline) are in play-space metres: unchanged.
- Recentring still puts the head at the game camera. The camera is 2.2 to 5.3 units from Wander and 0.06 to 2.5
  over his position (0.8 to 3.2 over his feet), so at 1.36 the wearer's eyes are 1.1 to 4.4 m over the ground he
  stands on, against 0.8 to 3.2 m at 1. When the camera is up high the wearer floats more; when it's low it's close
  to standing height. It's still a third-person camera, not the wearer's own eye height.

### The calmer camera (`SOTC_VR_CAMERA`, calm by default)

`native_vr::smoothCamera` runs once a game frame on the game thread, right after the camera manager (vrwide's apply),
on the game camera's levelled pose (`levelledPose`: position and heading in the world). It hands back the shown
camera; the frame carries both (`FrameCamera::shownPos`, `rawPos`) and the eye path moves the levelled frame to the
shown one (`Intrinsics::shR`, `shT`) before the scale and the head. Only the game camera goes through it; the head
pose never does.

- A cut is a jump off the camera's own motion: the position more than 0.2 units, or the heading more than 4 degrees,
  off where the last step's velocity would have put it. Fast travel (the ride) and long game steps don't trip it,
  because the prediction carries the velocity over the step's own length.
- A small cut (up to 1 unit and 20 degrees) glides in over `SOTC_VR_CUT_GLIDE` (0.25 s, smoothstep) as an offset that
  bleeds away while the camera keeps its own motion.
- A big cut fades: the shown camera snaps under black and the world picture comes up over `SOTC_VR_CUT_FADE`
  (0.25 s, smoothstep). The HUD isn't faded. Gliding a large turn would be a forced 100 to 300 degree a second
  rotation round the wearer, the classic sickness trigger, so those go dark instead.
- The camera's own motion goes through a speed-adaptive low-pass (a "one euro" filter, cutoff 4 Hz + 3 per unit a
  second, and 4 Hz + 0.15 per degree a second for the heading), so slow small swings are damped and travel isn't
  held back.
- Not in the cinema: the bars or a frame with no camera let it go, and the next gameplay frame starts from the game's
  camera.

The culling follows the shown camera's turn: B (Culling) is `R^T x shR x level`, so the wide camera is turned to
where the eyes look from. It doesn't follow the shown camera's move (`shT`): a translation in Wm would give wideInv a z
column, and the eye path folds only wideInv's x, y and w rows into the intrinsics. A glide's move is under a unit and
the low-pass's lag is under 0.1 unit (R1: 0.024 at the 95th), inside the 15 degree margin for anything more than a
few units away. To cull for the move as well, the eye path would have to take the whole 4 x 4 wideInv per draw
(`inv x (wideInv's x, y, w rows) x clip`, a 3 x 4 instead of the 3 x 3 fold) and B would get the column
`sign x R^T x shT`; the first build of this round did that and was put back to keep the change off the wide camera.

The culling check (R2a, R2b, 1024 eyes, the shrine, head turns 0 to 300 degrees in 60s, 4 s each): the shown camera
held 0.7 units right, 0.7 units back and turned 15 degrees off the game's (`SOTC_VR_CAMERA_OFFSET=0.7,0,0.7,15`).
Culled for the shown camera, all 17 gameplay dumps are whole: floor, walls and arches at every turn, behind included.
The control, culled for the game's camera (`SOTC_VR_CAMERA_CULL_RAW=1`), was also whole bar slight differences at the
right edge: at the shrine the 15 degree margin alone covers an offset this size, so the check shows no holes with the
shown camera's culling, and that the turn is what needs following.

### Where the cuts are, and the numbers

On the forced route (R1: the opening, the altar, the steering aid to Agro, the ride), the game camera has one real cut
in gameplay: 3.9 units and 86.7 degrees in one frame at 186.5 s (vib2's F1 had one at the same point on the
route, 51.6 units and 134 degrees). It faded. Three more fades came at boot and while the cinema was up (bars at 0 between
cutscenes), with nothing shown. No small cut came up at all.

Every other "jump" the ring log counts is a stall: the eye loop showing the same game frame for several display
frames and then one several game frames on (169.4 s in R1: game frames 11656 to 11667 in one display frame). The
game camera moves smoothly through those frames in game time; the picture skips them. Smoothing can't fix that (all
of the world skips, not just the camera), and the calmer camera, stepping per game frame, doesn't treat it as a cut.
The user's own worn ring logs read the same way: the jumps I looked at in round 9's worn session (61) and in the one
saved this round (82) are stalls, the ride's fast travel, and in round 9's six of the levelling's 90 degree flips
(The eye maths); one, at 374.6 s in round 9's, looks like a real cut (89 degrees).

Per display frame in gameplay, R1, the game's camera against the shown one (`tools/steam_frame/vr_camera.py`, cuts
and stalls in the max):

| Camera | Step 95th / 99th / max (units) | Turn 95th / 99th / max (deg) | Step jerk 95th / 99th (mm) | Turn jerk 95th / 99th (deg) |
| --- | --- | --- | --- | --- |
| The game's | 0.027 / 0.046 / 3.89 | 0.22 / 0.50 / 86.7 | 1.7 / 6.5 | 0.011 / 0.041 |
| Shown | 0.027 / 0.044 / 0.47 | 0.22 / 0.50 / 6.5 | 1.5 / 7.2 | 0.013 / 0.050 |

The one big jump went under black; what's left over 0.2 units or 5 degrees is the stall at 169.4 s and two frames of
the ride's own travel. The route's game camera has very little of its own to damp: its frame-to-frame change is a
millimetre or so and a hundredth of a degree, and the low-pass moves those by about as much either way. I tried a
fixed 2 to 6 Hz cutoff and a second-order version offline on R1's own game camera: none brought the heading's jerk
under the game's, and the stronger ones held the camera 5 to 15 cm back. So the low-pass stays light.

The added latency, on the camera's motion only: the shown camera sits 0.024 units behind the game's at the 95th
(0.082 at most) and 0.29 degrees (1.2 at most); as time at the camera's speed, 13 ms mean and 20 ms at the 95th
moving, 14 and 21 ms turning, 30 ms at most. A glide adds its 0.25 s to the jump it smooths, nothing else.

Steadiness (R1, the scripted head, 1600 eyes): 0.024 / 0.032 / 0.098 degrees still, 0.028 / 0.061 / 0.383 turning,
0.024 / 0.030 / 0.085 fast (round 10's final package 0.024 / 0.029 / 0.024 means). 21 windows at 68.6 to 68.7 eye
frames a second, nothing missed, GPU 11.6 ms mean, 13.3 at most, mute untouched.

The final package as it installs (`package-cam1-final`, celosia md5 c754ca2619ce14875d65d5a141d8902a, built clean
from 5abd6a6, the tree of 3a4577a before a commit message fix; F1, the route with the ride, the scripted head, 330 s): world_scale 1.36 and the calmer camera from the
launcher, the world's up locked at once. This run's route didn't reach the camera cut R1 had (the walk differs run to
run); its jumps are all stalls, the same 11 or 12 for both cameras. Per display frame, the game's against the shown:
step jerk 1.9 / 9.1 mm at the 95th / 99th against 1.3 / 7.8, turn jerk 0.042 / 0.070 degrees against 0.010 / 0.046,
step and turn otherwise the same (0.024 units and 0.18 degrees at the 95th). Lag 11 ms mean and 19 ms at the 95th
moving, 13 and 18 ms turning, 28 ms at most. Steadiness 0.025 / 0.032 / 0.098 still, 0.029 / 0.061 / 0.386 turning,
0.025 / 0.031 / 0.089 fast; 21 windows at 68.6 to 68.7 eye frames a second (the heaviest, 1 466 draws, at 68.6),
nothing missed, GPU 11.9 ms mean and 12.7 at most. (The settings line prints world_scale 1.35: the game thread's
rounding mode, I think; the value is 1.36 read with it.)

## Merging the calmer camera onto the handover, and a live world scale (round 13, int1, 2026-11-30)

### The merge

vib3 (round 11) and cam1 (round 12) both changed vrwide's turn. vib3 records the camera each turn leaves in the context
(clip, view, `Wm^-1`) and hands a frame over with the record from before the camera manager's turn, the one its draws
were made with. cam1 steps the calmer camera in the same turn and culls for the shown camera, so B and `Wm^-1` carry
the shown camera's turn. Merged, the record carries that step too: the shown camera and the levelled game camera it
came from go with the clip, view and inverse, and the frame hands over all of them together. That's the rule both
rounds need: the inverse handed over with a frame is the wide camera its draws were built with, including the calmer
camera's turn, and the eyes stand at the shown camera that turn was culled for. When the camera manager doesn't run
after a frame's draws (a pause, the A/B `SOTC_VR_CULL_PAIR=turn`), the frame goes out with the newest step, as cam1 did.

vib3's repro on the merge (still at the altar, `SOTC_VR_DIAG_SWAY=0.5 SOTC_VR_DIAG_FOV_ALT=0.03`, 1600 eyes, world
scale 1.36, two windows of 144 display frames):

| Run | Camera | Period-2 jump (deg) | Static draws' period-2 (median, m) | Step with the frame's own inverse / the one before |
| --- | --- | --- | --- | --- |
| A3 (vib3, scale 1) | the game's | 0.27, 0.30 | 0.003, 0.007 | 0.000007 / 0.083 |
| M1 | calm | 0.269, 0.296 | 0.0029, 0.0060 | 0.000007 / 0.082 |
| M2 | `SOTC_VR_CAMERA=game` | 0.272, 0.297 | 0.0094, 0.0021 | 0.000007 / 0.082 |
| M3 | calm, the shown camera held 0.99 units and 15 degrees off (cam1's R2a offset) | 0.274, 0.298 | 0.0067, 0.0014 | 0.000007 / 0.081 |

The same as vib3's fixed run in every column; the jump left is the forced fov's own alternation, as with head culling
off. No world draws came after a turn in any run.

### The live world scale

The user wore scale 1 and felt under a metre tall with the camera about a metre behind Wander; they'd like to pick
the scale by feel. Left grip held with the right stick up or down steps it by 0.1 between 1.0 and 4.0 (Controls). The
step happens about the eyes: the play space becomes `scale x (shown camera frame) + offset`, and the offset is set so
the game point between the eyes stays put, so the view grows or shrinks round the wearer without a jump. The value
shows on the HUD plane while it changes and goes a second after; every change is logged. It's for the session only,
and the launcher's 1.36 stays the default.

Checked in a forced run (S1, 1024 eyes, a still head at the altar in four poses 4 s each, `SOTC_VR_DIAG_SCALE` taking
it to 2.0, 4.0, 1.0 and back): the label shows in the dump after each change; the head's place in the game's world
moves only at the synthetic head's own turns (0.01 to 0.09 units, its neck) and when the game camera moves, never at
a change (every other step under 0.011 units). At 4.0 against 1.36 the same pose's pictures differ by about as much
as two frames at the same scale do (7 to 10 levels mean, the light shafts and the grass moving): the eye clip is
divided by the scale, so w is the game's depth at any scale, and the fog, texture LOD, layer 1's near cut and the near
plane (0.1 game units, 0.4 m at 4.0) don't move. Looking 40 degrees down at 4.0 the floor reaches the bottom of the
picture whole. Steadiness through the run 0.028 / 0.044 / 0.174 degrees still.

H1 (vib3's holes check on the merge: the turns 0, 45, 90, 135, 180, 0 down 55 and 0 up 50 at the shrine, a dump 3 s
into each, 1600 eyes): floor, walls and pillars complete at every turn, as vib3's; no world draws after a turn in
10 845 late turns. Its last two turns took the scale to 1.5 and back, and the dumps show `1.5x` and `1.36x`.

The final package as it installs (`package-int1-final`, celosia md5 b2fc0601633da2fec1b3a6f76055b718, built clean
from 59d0bcf; F1, the route with the ride, the scripted head, 330 s, the picture measure at 120, 200 and 280 s):
68.5 eye frames a second mean over 18 windows, the ride's 7 at 68.5 to 68.7, nothing missed. The two windows at 68.0
are the ones holding the measure's read-backs (vib3's F1 had the same, 68.3 at its lowest); without them the lowest is
68.4. GPU 12.4 ms mean and 13.7 at most (the first window, before the ride). Steadiness 0.025 / 0.030 / 0.025 degrees
mean still, turning and fast (vib3 0.025 / 0.029 / 0.025, cam1 0.025 / 0.029 / 0.025). The picture's period-2 jump
0.000, 0.005 and 0.029 degrees (vib3: 0.001, 0.029, 0.015). The calmer camera faded the route's cut, lagged the game's
12 ms mean and 19 to 21 ms at the 95th, and no world draws came after a turn in 19 850 late turns.

Forced runs can't press the grip, so the control's own input path is checked only as far as the Frame profile taking
the binding (`21 bindings, with the stick clicks and the left grip: XR_SUCCESS` in every run); `SOTC_VR_DIAG_SCALE`
goes through the same step code.

## Standing near Wander (round 14, near1, 2026-11-30)

The user: Wander looks tiny, so the colossi do too; they want them to feel like five-storey giants from where they
stand. Round 13's scale works about the eyes, which can't change how big anything looks from where you are, and you
were at the game camera, 2 to 5 units behind Wander and up to 3 over his feet: a small figure down there. So the eyes
now stand near him instead, at your own eye height, and the game camera only gives the heading.

### Where the view stands (`native_vr::nearView`)

- The anchor: each camera turn (vrwide's apply, right after the camera manager) reads the player's object
  (`*0x21B900[index]`, +0x170). While he rides, his class's +0x950 names the horse and his own +0x170 reads 0, so the
  anchor is Agro's +0x170. It goes in the turn's record with the clip, view, `Wm^-1` and the calmer camera's step, so
  a frame is handed over with the anchor its view was placed from (vib3's rule). The opening's frames read 0 0 0 and
  don't count. A value over 3 units off its last is held for up to 8 frames (the place reads near the world's origin
  now and then); one that stays is taken under a fade. No anchor for half a second, or one over 40 units from the
  game camera, and the view goes back to the camera under a fade.
- The floor: his soles, 0.75 units under his place (cam1's body measure); riding, 1.9 units under Agro's (his place
  over Wander's soles next to him at the shrine, and over the flat ground draws under him in the body measure).
  Across the ground the anchor goes through a one-euro low-pass (3 Hz + 1 per unit a second); the floor through a
  plain 1.2 Hz one, so a jump barely lifts you and slopes and stairs still carry you. Mounting, dismounting and a
  short jump of the anchor glide over 0.5 s.
- The view: D metres (2 to start with) over the world scale behind the anchor along the calmer camera's levelled
  heading, your eye height over the floor. So at 1.36 Wander is 1.7 m tall, 2 m in front of you, his head at your eye
  line, and a colossus its own height over you. The calmer camera's fades and glides stay; a heading swing carries
  you round him. Riding, the view stands 1.2 units further back (half of Agro), eased over about half a second, so
  you're behind the horse and not in him.
- Your eye height: the headset over the STAGE floor at a recentre when that reads 0.9 to 2.2 m, else 1.6 m;
  `SOTC_VR_EYE_HEIGHT` sets it (`[vr-near] eye height 1.62 m (...)`). Forced runs take the synthetic head's 1.6 m.
- The scale: the view is placed for the scale every frame and the frame carries the scale it was placed with, so in
  the near view the scale control scales about the floor under you: Wander stays D metres off and grows or shrinks.
- Walls: never further back than the game camera is behind the anchor along the heading. The game keeps its camera
  out of walls, so the line between them is clear. Pulled in at 8 Hz, let out at 1.5 Hz.
- Climbing: the anchor follows him (the floor at his soles through the slow floor low-pass), so a colossus' sway
  reaches you through his place, damped across the ground and more so up and down. The forced route has no colossus,
  so that's unchecked.
- The distance is live: right grip held with the right stick up (closer) or down (further) steps it by 0.25 m between
  0.5 and 8 m, with the scale control's timing and buzz; the value shows where the scale's does ("2.0 m") and each
  change is logged (`[vr-near] 2.00`). Session only. The left grip still does the scale; the game has no use for
  either grip, and the Frame profile takes both (`22 bindings, with the stick clicks and both grips: XR_SUCCESS`).
- Cutscenes on the cinema screen, the HUD and menus are as before.

### Culling from the near view

Turned about the game camera, the head's frustum leaves out what lies between you and the camera when you look back,
and that's units now. So the culling camera moves too: each context matrix M becomes `Wm x M x T`, T the move in M's
own space (the camera's for a projection on its own, the world's for one with the view in it; told apart by the x, y,
w rows' translation column and logged once: +0x5A0 and +0x5E0 carry the view, the rest are projections), and the
screen products the same way. `Wm^-1` stays the turn's alone; the frame carries the move (`wideT`) and the eye path
adds it back after its x, y, w fold, so the inverse, the move and the view all come from the record the draws were
made with. The steadiness measure, the body measure and the picture measure's static draws take it too. Levels of
detail and depth keys stay the game camera's.

The culling place is on the line from the anchor through the view, at least 1.2 units back on foot and at the game
camera's own distance while he rides. I moved it back for riding because Agro's body was missing in the first ride
run and I took it for the culling camera standing in his bounding sphere; R4, the same ride with
`SOTC_VR_VIEW=camera`, misses it too, so that wasn't it (Known limits). The riding place still covers everything
ahead; looking back from a galloping horse may miss near ground.

### Evidence (forced, 1600 eyes, world scale 1.36)

- N1, still at the altar, the turns 0, 45, 90, 135, 180, 0 down 55 and 0 up 50, a dump 3 s into each: Wander 2 m
  ahead with his head at the eye line, about 30% of the picture's height (what 1.7 m at 2 m is in the Frame's
  view). Floor, walls and pillars whole at every turn, behind and up and down included. 68.5 to 68.6 eye frames a
  second in every window, as int1's H1 at the same turns, steadiness 0.027 degrees mean still.
- M1, vib3's repro (swaying head, fov alternating, still at the altar): period-2 0.272 and 0.296 degrees, static draws
  1.5 and 9.0 mm, the step 0.000002 with the frame's own inverse against 0.082 with the one before. int1's M1:
  0.269 / 0.296, 2.9 / 6.0 mm, 0.000007 / 0.082.
- R2 and R3, the route with the ride and a still head turned in steps: the distance at 4, 0.5 and 2 m shows on the
  HUD and in the log; the ride windows 68.5 to 68.6 mean, nothing missed.
- F2, the final package as it installs (the route, the scripted head, 330 s): 68.6 eye frames a second mean over 18
  windows, the lowest 67.9, nothing missed, GPU 12.6 ms mean. F3, the same package with `SOTC_VR_VIEW=camera` the
  same day: 68.5 mean, the lowest 67.3. Steadiness 0.029 / 0.034 / 0.031 degrees mean still, turning and fast
  against F3's 0.024 / 0.029 / 0.025; I think that's the world being nearer (the same small error in game units is a
  bigger angle closer up), but I haven't shown it.
- `vr_camera.py`'s lag and offset lines compare the shown camera with the game's, so in the near view they measure
  how far the view stands from the camera, not a lag.

## Every full-screen overlay over the whole eye (round 16, tint1, 2026-12-01)

Round 17 found the real tint: it isn't 2D, and this round's rule never touched it. What's below about the tint's
shape and where it went is a guess that turned out wrong; the rule itself still stands for near-full see-through 2D.

The user replayed the first colossus in Reminiscence and saw a sepia box in the middle of the view, about the size of
the flat screen, with the world untinted round it; on the cinema screen it covered all but a strip down the right.
Their recording (83 s of the compositor mirror) has the box head-locked where the HUD plane sits, so the tint was
going to the HUD.

### Why

The renderer sorts flat 2D two ways in VR (`vrSkip`, `vrVeil`): a draw whose square reaches every edge of the screen
(within 1%) is a veil and stays in the eyes, everything else goes to the HUD plane. The tint stops short of the right
edge and the top, so it went to the HUD. The cinema screen draws the game's 2D as it is, which is the strip.

`SOTC_VR_LOG_2D=1` (new) logs each kind of flat 2D draw once with its pass, layer, vertices, square, how much of the
square its triangles fill, its colour, and where it went. On the New Game route the game draws that shape too: a
textured sprite in layer 26 at alpha 0x1a, square -1.10 -1.39 to 0.90 0.90, which went to the HUD as well. I couldn't
get a forced run into Reminiscence (below), so I haven't logged the tint itself; the cinema strip and the thin
untinted line along the top match that square.

### The rule now

- A see-through flat 2D draw (every vertex alpha under 0x80) whose square covers at least 90% of the screen's width
  and height, and whose triangles fill that square (90% or more, so a spread of gauges or a menu doesn't count), is a
  veil too. Opaque near-full pictures (the title's picture, the map, the card's file list) stay where they were: the
  HUD plane in gameplay, the cinema screen otherwise.
- Such a veil is drawn out to the picture's edges in the eyes and on the cinema screen (`vrVeilStretch`): an axis
  that falls short is stretched so it reaches -1 and 1, an axis that already reaches both is left alone. For a flat
  tint that's the same colour everywhere; for a textured one it's a few percent bigger.
- A veil that already reaches every edge keeps its own matrix, so the fades, the pause dim and the front fog are drawn
  exactly as before.
- `SOTC_VR_VEIL_WIDE=0` goes back to the old test.

### The overlays, and what each does now

From the code (sotc_native.cpp's 2D ranges, graphFrameFinish's screen effects, the renderer's VR rules) and the
`[vr-2d]` logs of R2, T1 and B1:

| Overlay | What it is | In VR now |
| --- | --- | --- |
| Reminiscence's tint | (wrong: it's geometry, see round 17) | (round 17) |
| The layer 26 sprite on the opening (alpha 0x1a, to 0.90 right and top) | the same shape | the eyes, stretched |
| Fades to black or white (fadeScreen, layer 27), the flash when a colossus falls | full-screen 2D | the eyes, as before |
| The pause dim, the front fog (drawFrontFog, layer 20, every frame outdoors) | full-screen 2D | the eyes, as before |
| Cinema bars (drawDemoBar) | 2D | they start the cinema screen and are drawn on it as the game does |
| The dying blur, impact zooms (cameraBlur, the screen blur) | native screen effects | each eye, its own picture |
| The fall glow (bossDeathEffect), depth of field, bloom | native screen effects | each eye, its own picture and history |
| Under water (refractionEnd's strips) | a screen copy | each eye |
| The heat haze behind the eagle | 2D tested against depth | the eye's clip |
| The motion trail (feedbackBlur, feedbackBlur2) | the last picture shown laid over the new one | left out, as since round 1: in VR the last picture was drawn for another head pose, so it would smear every head turn |
| screenBrightness (the brightness option) | gsReg writes outside the 2D ranges | not drawn natively, flat or VR (unchanged) |
| HUD gauges, subtitles, menus, windows, the map | 2D | the HUD plane, as before |

There's no letterboxing in gameplay (the bars mean a cutscene, which goes to the cinema screen), and no damage or
near-death tint as 2D: Wander's state shows in his pose and the gauges. Dormin's sequences are cutscenes with fades.

### Getting to Reminiscence

I loaded a copy of the user's memory card (`PS2X_MEMCARD_DIR` in diag.env; their card untouched) with START, CROSS,
CROSS, as their run.log's pad lines read: the file is "Shrine of Worship, 1 defeated" and lands in the shrine after
the long Dormin scene (R2). The user then rode out on Agro and picked the colossus; their pad log has stick moves and
CROSS presses I can't turn into a reliable script, so no forced run reached it. To show where a tint of that shape
goes, `SOTC_VR_TEST_TINT=0.9` (new, testing) draws a translucent sepia sprite from the left edge to x 0.9 in layer 26
every frame.

### Forced runs on a desk headset

The headset sat awake on the desk all session. An awake headset gives a scene app focus by itself, and the first run
(R1) stopped itself at FOCUSED. `SOTC_VR_TEST_DESK=1` (new) lets a forced run go on while the session's visible or
focused and stops it at the first controller button or stick instead (`[vr] SAFETY: controller input ...`); the
booking and other-app checks are as before. In that state the runtime ran the first minute at half rate (27.8 ms
periods) in every run, and the route's walk to Agro didn't happen, so neither run rode.

### Evidence (forced, 1600 eyes, world scale 1.65, the game camera, the final package)

- T1, the New Game route with the test sprite and the scripted head: the sepia covers the whole eye at every head
  turn from -40 to +50 degrees at the shrine, never as a box, and the HUD plane is clear
  (`[vr-2d] hud order 26 ... box -1.000 -1.000 0.899 1.000 ... -> veil, stretched`). The game's own layer 26 sprite
  logged as `veil, stretched`.
- B1, the same route with `SOTC_VR_VEIL_WIDE=0` and no test sprite, for the pace: past the half-rate minute 71.0 to
  71.4 eye frames a second (6 to 9 missed a window, GPU 11.5 to 12.1 ms); T1 66.7 to 70.9 (7 to 32 missed, GPU 12.7
  to 14.0 ms). Wander walked off differently in the two runs, so they stood in different places with B1 drawing twice
  as much, and I can't split the scene from the sprite. The sprite is one see-through quad over each eye, what the
  front fog already costs every frame outdoors. Neither rode, so the ride's 68.5 isn't re-measured this round.
- Steadiness, still / turning / fast, mean: 0.025 / 0.029 / 0.025 degrees in T1, 0.025 / 0.029 / 0.024 in B1.
- Some of T1's dumps looking 40 to 50 degrees right show a flat light patch low on the left; B1 never looked there
  from that spot, so I don't know yet whether that's new.

## Reminiscence's sepia is geometry, not 2D (round 17, tint2, 2026-12-01)

Round 16's fix didn't touch the real tint. Worn, the sepia was still a 4:3 square over the view and over the cinema
screen, and it looked like three layers at different depths that didn't line up.

### Getting there

The user played into Reminiscence with `SOTC_INPUT_RECORD` on: load, ride out from the shrine, "Begin Reminiscence
Mode?" at colossus 1, the teleport scene, the fight, pause, quit (worn2, 18 781 ticks). I replayed that recording on
the Frame with `SOTC_INPUT_REPLAY` and the card's copy it made (`PS2X_MEMCARD_DIR` at a folder with the `.mcd` as
`Mcd001.ps2`). The replay follows the worn run's scenes to the frame (cinema at 12 518, the fight from 13 217, the
pause at 18 505, against 12 517, 13 216 and 18 504 worn) with the scripted head and the head's culling, so there was
no need for `SOTC_VR_CULL=game`. It takes about four minutes a run to get to the fight. For my own walk in round 16 and
early this round: the pause menu at the shrine only has Options and Quit Game; Reminiscence is offered out at the
colossus' arena (`gameflowStartMenuKaisou`, `ReplayInScript`).

### What the tint is

The 2D log (`SOTC_VR_LOG_2D`, now every screen-space draw and where it went) shows nothing new in the fight: the
front fog, the fades, the sword's light strips, the heat haze copies, the pause dim. So it isn't 2D, and round 16's
rule (see-through 2D over 90% of the screen) was never going to catch it; round 16's account of it was wrong.

Then:

- With `SOTC_NATIVE_IDCOLOR=1` (every model its own flat colour, 2D dropped) the box stayed, in model colours, and with
  `=8` (only layers 8 and up coloured) too: geometry, layer 8 or later.
- A new log of world draws that nearly fill the game camera's view (`[vr-big]`, run with `SOTC_VR_CULL=game`) found
  two, from the fight's first frame: layer 18, a 30-vertex flat model at 0.175 units from the camera at opacity 0.80,
  and a 96-vertex one at 0.184 units, additive at 0.11. Both reach about 1.26 of the screen past every edge.

That's the game's sepia: flat models hung a hand's width in front of its camera, covering its screen. On the PS2 they
are a full-screen overlay. In the eyes they were drawn as the world, so they were a small square floating at the game
camera's place, two squares at slightly different depths, seen with each eye's parallax that close up: the user's
three layers that don't line up. On the cinema screen they covered the game camera's 4:3 view of a wider picture.

### The rule now

A world draw from layer 8 on whose vertices, through the game camera's own clip (the wide camera's taken back with
`wideInv`), are all in front, flat (nearest and farthest within 10%), nearer than 0.3 units, centred on the screen and
reaching every edge, is a camera veil (`vrCamVeil`). In the eyes and on the cinema screen it's drawn with the game
camera's clip instead of the eye's, and with no depth test, so the game's screen edges become the eye's: the sepia
covers the whole eye, the same in both eyes, the same as a 2D veil. `[vr-camveil]` logs each kind once.
`SOTC_VR_CAM_VEIL=0` draws it as the world again. In the 250 s replay and the ride the only camera veils were the two
sepia models; a dust sprite at 0.42 units, off to one side, matched an earlier looser test and is left alone now.

### Evidence (forced, 1600 eyes, world scale 1.65, the game camera)

- F1, the replay with the final rule and turns of 0, -60, +60, up 40, -45 / up 25, +45 / down 20 degrees: the sepia
  covers the whole eye at every turn and looking up, one even layer with no edge, in both eyes; the teleport scene's
  cinema picture is tinted edge to edge (`D:\code\sotc-vr\.claude\scratch\tint2\tint2-final-sheet.png`). P2 is the same
  replay before the fix: the square at every turn.
- The fight's pace, the same replay before and after (P2, P6, both with the 2D log on): 69.8 eye frames a second mean (65.3 lowest window, 107
  missed, GPU 11.8 ms) before, 67.2 (64.2, 166 missed, GPU 14.0 ms) after. The two planes now cover both 1600 eyes
  instead of a square of them: about 2 ms of GPU fill a frame. That's the cost of having the tint at all, while it's up.
- The ride (the stage 1 route, the scripted head): F3 with the final package and B2 with the shipped one, back to back, on a headset awake on the desk. Both ran their first stretch at half rate again (seven windows in F3, eleven in B2). Past it, F3 held 66.0 eye frames a second mean (lowest window 63.9, 29 missed a window, GPU 13.6 ms) and B2 66.1 (57.3, 32, 14.3 ms): no change from the fix, and neither reached the 68.5 the ride held in tile1. No camera veil matched on the route (F2). Steadiness, still / turning / fast, mean: 0.026 / 0.031 / 0.026 degrees in F3, 0.025 / 0.030 / 0.025 in B2.
- The other overlays, from the worn and replay logs: fades (layer 27) and the pause dim (layer 25) full-screen 2D, in
  the eyes and on the cinema as before; the front fog (layer 20) the same; bloom, the glow composite, depth of field and
  the screen blur per eye as before; the heat haze and the sword's light strips as before. None of them changed.

### The overlays, corrected

| Overlay | What it is | In VR now |
| --- | --- | --- |
| Reminiscence's sepia | two flat layer 18 models hung 0.18 units in front of the game camera | the whole eye and the whole cinema picture (camera veil) |
| Fades to black or white, the colossus-fall flash, the pause dim, the front fog | full-screen 2D | the eyes and the cinema, as before |
| The layer 26 sprite on the opening | near-full see-through 2D | stretched to the edges (round 16) |
| Dying blur, impact zooms, the fall glow, depth of field, bloom | native screen effects | each eye, as before |
| The motion trail | the last picture shown | left out, as before |

## Reminiscence's flicker frame scaled out of the eye (round 18, tint3, 2026-12-01)

Worn after round 17: "much better but there is still a square frame in the middle, a holdover from the shifting
grain effect". The two sepia planes did cover the whole eye, but not evenly.

### What the frame is

`SOTC_VR_CAM_VEIL_ONLY=1` (new, debugging) draws only the camera veils into the eyes and the cinema, over black; with
the bloom, the glow, depth of field, the screen blur and the zFog off as well (R3, the worn2 replay) what's left is the
two planes alone. Their middle is even, to within one 8-bit level, but only inside 0.66 to 0.74 of the screen
horizontally and 0.62 to 0.69 vertically. Past that the vertex alpha falls off to the edge in rings with cut corners,
one or two levels a ring. Both the even middle and the rings zoom and brighten a little from frame to frame: the
middle measured 26 to 35 over black, and the larger it is the dimmer. That's Reminiscence's old-film flicker. On a TV
it's a vignette round the picture. In the eye the game's screen is the whole eye, so the vignette sat about 35 degrees
out from the middle of the view: a square frame round the middle, jumping with the flicker. There's no visible grain
texture: the additive plane (opacity 0.09 to 0.11) changes the middle by less than a level.

The log now names the pass and the draws' texture wrap, UV offset and clamp:
`[vr-camveil] game frame 13217 eye: layer 18 blend 1 tex 63975e77937fe39 (wrap 0) verts 96 opacity 0.09 uv offset
0.0000 0.0000 clamp 0 at 0.184..0.184 units, screen -1.27 -1.08 1.28 1.08` and the same for the 30-vertex plane at
opacity 0.80 (screen -1.26 -1.18 1.26 1.19). Neither scrolls its texture; the flicker is the planes themselves.

### The rule now

In the eyes a camera veil is drawn magnified about the middle by `SOTC_VR_CAM_VEIL_SCALE` (1.75, so the smallest
even middle measured, 0.62 of the screen, reaches past the eye's edge). The rings land outside the eye and the flicker
stays as an even change of brightness over the whole view. The cinema is left as it was: its camera makes the planes
ten screens wide, so the rings never reach the picture. `SOTC_VR_CAM_VEIL_SCALE=1` goes back to round 17.

### Evidence

- The planes alone (`SOTC_VR_CAM_VEIL_ONLY=1`, the bloom, the glow, depth of field, the screen blur and the zFog off),
  the worn2 replay with the scripted turns (0, -60, +60, up 40 degrees): 72 gameplay eye pictures each, both eyes.
  Before (R3, round 17's rule), 52% of each eye on average (59% at most) is off the middle's level, in the stepped
  rings; after (R4, 1.75), 0% of any picture. The middle's level still changes from picture to picture (25 to 35 over
  black), the flicker. Sheets: `veil-only-before-after.png`, `veil-only-crops-right-edge.png` and
  `veil-only-crops-top-edge.png` in `D:\code\sotc-vr\.claude\scratch	int3\`, crops where the frame's right and
  top edges ran, at 0 and -60 degrees, in both eyes.
- The full picture (R1 before, R5 after, the same replay and turns): crops where the frame's edges ran at 0, +-45 and
  +-60 degrees (`crops-before-after.png`). There the scene's own detail is tens of levels and the rings one to three,
  so they don't show in a still; worn, the frame was visible because it held still on the screen and jumped with the
  flicker while the world turned behind it.
- Both camera veils still match in the eyes and on the cinema (`[vr-camveil]` with the pass, R5).
- The fight's pace, the same replay before and after with the 2D log on: 63.8 eye frames a second mean (lowest window
  56.8, 185 missed, GPU 13.5 ms) before, 66.0 (59.1, 167 missed, GPU 13.2 ms) after. The planes were already drawn
  over the whole eye; magnifying them costs nothing.

## The cinema fitted to each shot (round 19, cine, 2026-12-02)

Worn: "too much parallax in cutscenes too". The cinema drew every cutscene from 32 mm either side (0.032 game units),
converged at 3 units, fixed. Ninja Gaiden Black's close-ups had the same problem with the same setup, and the fix here
follows its maths. SotC has two things of its own. Its cutscene lens is long (fx 2.1, up to 2.9 and 3.3, against 1 for
a 90 degree view), which magnifies disparity, so even wide shots put the sky 1.5 to 2.1 degrees behind the screen, past
where a 64 mm eye pair starts to diverge on a 3 m screen. And it had no cut detector for the cinema.

### How it works

- The depth: after the left cinema eye is drawn, `vkgl::depthGrid` copies a 48 x 32 grid of single texels of its
  depth target (`vrSlots[3].color.depth`) into a host buffer, in the same submission, tagged with the shot. The eye
  loop picks up the newest finished grid on a later frame (`vkgl::depthGridDone`, a fence status check, never a
  wait). Depth is `1 - 0.1 / w`, so `w = 0.1 / (1 - d)` in game units; a cleared 1.0 is the sky. The rows under the
  cinema bars (15% of the picture each, measured from the dumps) are left out. `cinemaDepthFrom` takes the 2nd
  percentile as the nearest content, the median of the picture's middle as the subject and the 98th percentile (or
  the sky, when over 2% of the grid is sky) as the furthest.
- The target (`native_vr_cinema.h`): converge on the subject, never further than 3 units, so a wide shot keeps the old
  convergence; then cut the half separation from 0.032 until the nearest content is at most 0.4 degrees in front of
  the screen and the furthest at most 1.0 degree behind it, measured at the viewer. A point at depth z sits
  `atan(1.2 h fx (1/C - 1/z))` off the screen (the picture spans the 3.6 m screen at 3 m). That's NGB's budget. The
  1.0 is the usual comfort limit and stays under the divergence point. The crossed side is smaller because SotC's
  subtitles and bars are drawn into the picture at screen depth, and the playbook's rule is to keep the scene behind
  the screen or the 2D in front of the nearest content.
- Over time (`CinemaStereo`): within a shot it eases toward the target over about 0.4 s, but never holds more
  separation than the depth it has now allows (a dolly in cuts it at once). A new shot is flat until its own depth
  comes back, then snaps to it; that's one or two display frames.
- The cut detector: the cinema opening, or the game camera off its own motion (its last step carried on) by more than
  half a unit plus three of its steps, 8 degrees plus three of its turns, or its zoom by more than 10%. The scaling
  matters: the opening's eagle flies half a unit a display frame, and every 32 game frames one game step takes 37 ms
  instead of 13.5, so the camera moves nearly three steps at once. A fixed half unit called that a cut 940 times in
  C1; the scaled test finds the route's 15 shots in C2 (and one false one, straight after a real cut, when there's
  no motion to judge by yet).
- `SOTC_VR_CINEMA_ADAPT=0` gives the fixed stereo back. On GL there's no depth read, so the cinema stays fixed.
  `[vr-cine]` logs each shot and once a second the depth, the separation and convergence, and the nearest, subject and
  furthest content in degrees now and with the fixed stereo.

### Evidence (forced runs on the shrine route, my own test title, the same frames drawn both ways)

`SOTC_VR_CINE_DUMP=30 SOTC_VR_CINE_AB=1` dumps both cinema pictures 30 frames into each shot and the fixed stereo's
pair of the same frame. `disparity.py` (scratch) block-matches each pair along the rows between the bars and turns
the right minus left shift into degrees at the viewer. Negative is in front of the screen.

| Shot (C2) | Depth from the grid: near, subject, far | Pictures, fixed: near, far | Pictures, now: near, far | Now |
| --- | --- | --- | --- | --- |
| Close: the stairs into the shrine, walls beside the camera | 1.5, 7.0, 11 units and sky | +0.64, +1.17 | +0.13, +0.28 | 8.0 mm at 3 |
| Wide: the valley with sky | 46, 62, 139 units and sky | +1.44, +1.50 | +0.94, +0.99 | 20.7 mm at 3 |
| Long lens (fx 2.9) | 78, 84, 88 units and sky | +2.07, +2.08 | +0.95, +0.99 | 14.9 mm at 3 |
| Mid shot | 2.1, 11.9, 21 units | -0.21, +1.20 | -0.14, +0.69 | 18.8 mm at 3 |

Over every pair measured in C1 and C2, the fixed stereo ran from -1.41 to +2.08 degrees and the fitted one from
-0.21 to +1.01. The stairs' nearest wall sits at the picture's edge where the matcher finds little texture; the grid
puts it at -1.50 degrees fixed and -0.38 now. As seen (both eyes side by side and as red-cyan, 4:3):
`review/C2/cine-013-006299-{fixed,now}-{sbs,anaglyph}.png` and `cine-010-003861-*` in
`D:\code\sotc-vr\.claude\scratch\cine\`. No shot on this route reaches a face close-up; the nearest content any shot
had was a flat plane 0.33 units off filling the picture (the title's backdrop), fitted to 0 degrees against -12.

The wide shots changed too: with SotC's long lens the fixed 32 mm put the sky past the 1.0 degree limit in nearly
every outdoor shot, so those now run at 15 to 24 mm. That's the budget doing its job; `SOTC_VR_CINEMA_UNCROSSED`
raises it if wide shots read flat worn.

### The cadence

The playbook's other NGB lesson was a cinema drawn once per game frame juddering at 60 on 72 Hz. SotC doesn't have
that: since round 8 the game makes a frame per display frame, and its cutscene camera moves with the game's step.
From the K lines (`tools/steam_frame/vr_cine.py`, C2, 7 307 display frames over 110 s of cinema, 15 shots):

| Cinema cadence | C2 |
| --- | --- |
| Display frames without a new picture | 101 (1.4%) |
| Moving: repeated steps | 21 of 7 167 (0.3%) |
| Moving: steps over 1.5 times their neighbours | 65 (0.9%) |
| Step spread (median CV over 12 frames) | 0.069 |
| Game step | median 13.54 ms, 38 of 6 835 over 1.5 times it |

NGB's cinema measured 0.45 to 0.71 spread and about 20% repeated steps before its blend. The jumps that are left are
the 37 ms game steps (above), a stall in the game, not the cadence, so I didn't add a blend. I didn't measure the
characters' animation separately: it isn't in the K lines.

### Cost and gameplay

The gameplay eyes, timing and pace aren't touched: the change is in the cinema branch of the eye loop only.
Gameplay windows on the same route: before (B0, the shipped build) 68.5 eye frames a second mean, lowest 55.4, 400
missed, GPU 13.0 / 15.1 ms; after (C1) 69.2, 58.6, 480, 12.8 / 15.3. C2 had a 37.4 window where the runtime went to
half rate (period 27.8 ms) with the headset awake on the desk. The cinema's windows: before 71.8 eye frames a second,
GPU 3.83 / 4.95 ms, 3 missed; after 71.7, 4.38 / 5.58 ms, 15 missed, both after runs with a dump pair (and the fixed
pair drawn again) in every shot, so the cost of the depth read alone isn't separated. The GPU ran at 81 to 83 C in
these runs.

## Known limits

- Head culling costs the GPU about half again to double (Measured, round 2): at 1024 eyes it misses 72 Hz. With
  single-pass stereo (round 3) the field ride reads 55 to 62 eye frames a second against the stand-in's 68.5.
- Billboards (particles, the light shafts) face the game camera, not each eye.
- Reflections and the characters' off-screen update rate (ViewIntervalClip) still follow the game camera: game logic.
- The motion trail is off in VR, and the screen blur (impact zooms) runs in each eye as on the flat screen.
- The game's own camera moves the world: riding and the camera's follow swing are game camera motion the wearer sees,
  through the calmer camera's light low-pass (cam1). Comfort with that is for the wear test. In the near view (near1)
  a heading swing carries you round Wander at the view's distance.
- Agro's body isn't drawn while he's ridden, only his mane and tail, in the near view and with `SOTC_VR_VIEW=camera`
  alike (near1's R3 and R4); not looked into yet.
- Climbing a colossus isn't on the forced route, so the near view while climbing isn't checked.
- The culling follows the calmer camera's turn, not its move (cam1): a glide's move is kept under a unit.
- No VR settings page; every setting is an environment variable.
- The cinema's stereo fit reads depth on the Vulkan path only; on GL (`SOTC_VK=0`, or a runtime without
  vulkan_enable2) the cinema keeps the fixed 32 mm at 3 m.
- The game's rumble goes to both controllers (scePadSetActDirect), unchecked on a real head: forced runs never buzz.
- The `[vr-perf]` line's last field (`thread cpu`) is always 0; read the eye loop's `cpu`.
- `celosia` exits when the session ends (SteamVR quits the app), rather than going back to a flat window.
## Feature evidence

| Feature | Build | Unattended evidence | Wearer evidence |
| --- | --- | --- | --- |
| OpenXR session on the GL renderer (GLX on Zink) | vr1, 2026-11-28 | session, swapchains, a projection layer every real frame in runs ra and rb | |
| Per-eye replay at display rate from the newest frame | vr1 | eye frames 57 to 68 a second at 1024 while the game made 51 to 58 | |
| Eye maths from the game's intrinsics, level horizon | vr1 | dumps at yaw 0, 45, 90, 180, -90 (ra): upright, level, parallax in the eye pair | |
| Steadiness | vr1 | 0.025 to 0.029 degrees, flat with head speed, fresh and repeated frames alike (rb) | |
| HUD plane | vr1 | HUD pictures solved from black and white (ra, rb) | |
| Cinema screen with fades | vr1 | switches at the cutscenes' bars, screen dumps (ra) | |
| Controllers as the pad, recentre on View | vr1 | bindings accepted, actions attached | |
| Focus pause | vr1 | not exercised (forced runs never hold) | |
| The game culls for the head | vr2 | dumps at 0 to 180 degrees and up / down at the shrine and in the field, game's and head's culling in turn (rA, rB) | |
| Rumble on the controllers | vr2 | built; forced runs never buzz | |
| Single-pass stereo (multiview world passes) | vr3 | 0 pixels differ from two-pass in 15 dump frames, half the draw calls, no GL errors (rAB, rAB2) | |
| Vulkan replay of the world passes (test modes) | vk1 | 13 checked frames: passes with near geometry match to 0 or 1, the far scenery's passes don't (rC1); the draws off Zink hold 68.3 to 68.6 eye frames a second in the ride (rT1, rT2) | |
| Vulkan draws and presents (`SOTC_VK=1`, vulkan_enable2), the default | vk1 | every stereo, HUD and cinema pass 0 or 1 LSB from GL (rC5); 66.6 to 68.7 and 56.8 to 68.6 eye frames a second against GL's 55.8 to 68.5 on the same route (rM1, rM2, rG1); the final package as installed by default (rFinal: 66.9 mean, one window at 31.0); the fall back to GL (rF1) | |
| Eye-tracked foveation (density maps, gaze steering) | fov1, off by default | the full region identical to the reference eye in 9 one-eye A/B pairs, periphery 2 x 2 (p1); slower than none at 1280 in the ride (t2 against t3) | |
| The zFog's direct slice, unchanged blends skipped | fov1 | 0 differing pixels in 18 checked dumps (p2); the fog 1.5 to 0.57 ms per eye at 1440 | |
| Per-layer clears as the multiview passes' load ops | tile1 | every held clear in the field taken as a load op, none left as commands (b1) | |
| Turnip in sysmem for the VR title (`TU_DEBUG=sysmem`) | tile1 | the big world passes 1.6 to 2 times cheaper than binned at 1280 (b2 against b3) | |
| The far landscape's merged runs in VR | tile1 | ~5 200 draws a frame drawn as ~1 800 in the field, run copies 20 to 33 MB (c4) | |
| The sky image without the colour clear under it | sharp1 | 0 pixels differ in the gameplay A/B dumps (A1, A1b) | |
| The soft shadow's darkening over the volumes' square | sharp1 | at most 1 level in up to 0.06% of pixels (A1b) | |
| The sharper sky (`SOTC_VR_SKY`, off) | sharp1 | A/B crops at the eye size, 1024 and 512 (A2, A3, A4); 1600 holds the ride with 1024 (E2, E3) | |
| The game paced to the display (`SOTC_VR_PACE`, on) | judder1 | 99.4% of display frames a new game frame, the 95th percentile jump with the camera moving 0.98 to 0.09 degrees, the 60 Hz work at 60.0/s, cutscenes at the same times (A0, B2) | |
| The display-frame ring log (`[vr-ring]`, vr-ring.txt) and the vibration bench | vib1 | every segment switched in a forced run, the pace off brought its repeats back, drawn and submitted poses identical outside segment 2 (R1, R3) | |
| The picture measure (`SOTC_VR_VIB_MEASURE`, vr_vib.py) | vib2 | finds a 3-pixel alternation in made-up frames; our eye picture's period-2 jump 0.005 px or less still and 0.03 degrees at most on the ride (R1, R2, R4) | |
| SteamVR's FDM injection layer off (`DISABLE_VULKAN_FDM_INJECTION_LAYER`) | vib2 | the layer's `XR layer loaded` line gone from run.log, the ride at the default eye size (F1) | the vibration stayed with it off: not the cause |
| A frame's wide camera handed over with its draws (round 11) | vib3 | the worn period-2 reproduced with a swaying head and alternating fov (A2: 2.2 degrees, static draws 6 m) and gone with the fix (A3: static draws 3 to 7 mm, the picture as with head culling off) | |
| True scale (`SOTC_VR_WORLD_SCALE` 1.36 in the launcher) | cam1 | Wander 1.249 units standing over 482 measured frames (R1) |  |
| The world's up locked, the heading at any pitch | cam1 | `the world's up: axis 1 (locked)` in every run; the worn logs' 90 degree flips are the case it removes |  |
| The calmer camera (`SOTC_VR_CAMERA`) | cam1 | the route's one cut faded, lag 13 ms mean / 20 ms 95th, steadiness and the ride unchanged (R1); whole pictures at every head turn with the shown camera held 0.7 units and 15 degrees off (R2a) |  |
| The live world scale (left grip + right stick) | int1 | each change logged and shown, the head's place in the world kept, the picture at 4.0 with the same fog and nothing clipped (S1); the grip binding accepted with the Frame profile (every run) | |
| The calmer camera on the handover (the merge) | int1 | vib3's repro reads as its fixed run with the calmer camera on, off and held off the game's (M1, M2, M3) | |
| The near view (`SOTC_VR_VIEW=near`, the right grip's distance) | near1 | Wander 2 m ahead at the eye line, whole pictures at every head turn at the shrine (N1); vib3's repro as int1's (M1); the route at 68.6 mean, nothing missed (F2); the distance's label and log (R2, R3) | |
| Near-full see-through 2D over the whole eye (`SOTC_VR_VEIL_WIDE`) | tint1 | the test sprite over the whole eye at every head turn, the game's layer 26 sprite stretched (T1); the old rule's run for the pace (B1) | |
| Geometry hung in front of the game camera as a full-screen veil (`SOTC_VR_CAM_VEIL`), Reminiscence's sepia | tint2 | the replayed worn recording: the sepia over the whole eye at every turn and looking up, the teleport scene's cinema picture tinted edge to edge (F1), the square before (P2); only the two sepia models matched in the replay and the shrine route (F1, F2) | |
| Camera veils magnified so Reminiscence's flicker vignette sits outside the eye (`SOTC_VR_CAM_VEIL_SCALE`) | tint3 | the planes alone even over the whole eye in all 72 gameplay pictures (R4), against 52% of the eye in rings before (R3); the full picture before and after (R1, R5) | |
| The cinema's stereo fitted to each shot (`SOTC_VR_CINEMA_ADAPT`) | cine | from the pictures, -0.21 to +1.01 degrees against -1.41 to +2.08 with the fixed stereo, the same frames (C1, C2); the cadence even, 0.3% repeated steps (C2) | |
| 1440 eyes by default | tile1 | the route with the ride at 68.5 to 68.7 eye frames a second in every window (F1, F2) | |
