# Shadow of the Colossus VR: architecture

2026-11-28, round 1. Celosia as a VR title on the Steam Frame: `SotCFrameVR`, the same package as the flat
`SotCFrame` (docs/STEAM_FRAME.md), with the launcher turning VR on by the folder's name. This is the current state;
chronology and the run notes go in docs/STEAM_FRAME.md.

## The probe facts

- Simulation: the game's own variable-step loop, released on guest VBlanks up to 60 Hz. The host loop runs at 60.
  Nothing here changes that: the game doesn't know about the headset.
- Units: metres (the decomp notes measure 0.01 units as a centimetre, and Wander is "from behind at a metre").
  `world_scale` 1 is life size.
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
- Per eye, the whole picture pipeline runs again (`Renderer::vrRender`): the world passes, the shadow volumes, the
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
levelled (pitch and roll out, `level_pitch`), scaled by `world_scale`, then into the eye's frame at its pose in the
recentred play space. The draw's eye clip is `G * CM`, made on the CPU per draw and sent as the draw's `uClip`
(`VR_CLIP`). The backend's shaders take depth from w as before (near plane at w = 0.1 m).

- Third person: the game camera stays the game's. The play space's origin is the game camera, levelled; recentring
  puts the head there, facing the camera's heading. So the wearer stands where the game camera is and looks around
  from it; the game's own camera moves the world as on the flat screen.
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
| 2D over the whole screen (fades, the pause dim, the front fog) | full-screen veils | in the eyes as drawn (a uniform veil has no depth to get wrong) |
| Other 2D (HUD gauges, subtitles, menus, windows) | flat overlays | the HUD plane, below |
| Every draw while the cinema bars are up, or a frame with no 3D at all | cutscenes, logos, title, loading | the cinema, below |

## Culling

The game culls models to its own frustum before they ever reach the renderer (the clip test at camera context
+0x5E0, modelDisp's walk and the lane's out-of-view test), and its camera is narrow: 50.6 by 41.2 degrees from the
frame's intrinsics (`[vr] game camera: fx 2.1124 fy 2.6556`). The eyes see about 110 degrees, so a replay can't draw
what the game never sent. The eye dumps from a fixed head at several yaws (run ra, at the shrine):

- yaw 0: the whole picture is there, the edges included (the shrine's big pieces are a few large models).
- yaw 45: the floor to the left is gone (white sky through it) and walls end in mid-air.
- yaw 90 and 180: large terrain pieces are there, smaller ones and parts of pillars aren't.

So the view holds to about 30 degrees of head turn either way and shows holes from about 45. Widening the game's
cull frustum (the +0x5E0 clip test, scaled out in VR before the display walk reads it) is the next round's job; the
draws themselves need nothing more, since each is taken to the eye from its own camera.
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
  game's own camera and projection from 32 mm either side, shifted so what's 3 m off sits on the screen, at 2x. That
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

Actions: one set, 15 actions, the Frame profile only; the suggest result, `controller actions attached` and the active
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
| `SOTC_VR_WORLD_SCALE` | 1.0 | apparent size |
| `SOTC_VR_HEAD_TRANSLATION` | 1.0 | head centre movement |
| `SOTC_VR_LEVEL_PITCH` | 1 | the game camera's pitch and roll taken out |
| `SOTC_VR_HUD_DISTANCE`, `SOTC_VR_HUD_FOV` | 1.5 m, 50 degrees | the HUD plane |
| `SOTC_VR_CINEMA_DISTANCE`, `SOTC_VR_CINEMA_WIDTH` | 3 m, 3.6 m | the cinema screen |
| `SOTC_VR_CUTSCENES` | cinema | `immersive` keeps cutscenes in the eyes |
| `SOTC_VR_EYE_SIZE` | 1024 (launcher) | square eye images |
| `SOTC_VR_FORCE_RENDER` | 0 | eyes in standby from a synthetic head, the game running |
| `SOTC_VR_FORCE_HZ` | 72 | a forced run's own-clock eye rate between the runtime's standby frames |
| `SOTC_VR_HEAD_PATH` | 0 | the scripted head (30 s cycle: still, smooth turns, sharp turns) |
| `SOTC_VR_DIAG_YAW`, `_PITCH`, `_YAW_LIST` | 0 | a fixed synthetic head, or yaws in turn (`0,45,90:6` six seconds each) |
| `SOTC_VR_DUMP_EVERY`, `SOTC_VR_DUMP_DIR` | off | both eye images and the HUD as PPMs every n eye frames |
| `SOTC_VR_STEADY` | off | the steadiness measure, a line per displayed frame |
| `SOTC_VR_EYE` | gameplay | `identity`: both eyes the game's own view (the replay purity gate) |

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

`SOTC_VR_STEADY`, run rb (the scripted head, 30 s cycle: still, smooth turns at about 63 degrees a second, sharp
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
## Known limits

- Culling: holes from about 45 degrees of head turn (Culling, above).
- Billboards (particles, the light shafts) face the game camera, not each eye.
- The motion trail is off in VR, and the screen blur (impact zooms) runs in each eye as on the flat screen.
- The game's own camera moves the world: riding and the camera's follow swing are game camera motion the wearer sees
  as it is. Comfort with that is for the wear test.
- No VR settings page; every setting is an environment variable.
- No rumble on the controllers yet (only the recentre buzz).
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