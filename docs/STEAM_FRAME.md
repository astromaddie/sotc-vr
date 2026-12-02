# Shadow of the Colossus on the Steam Frame

2026-11-28. Celosia built natively for the Frame (AArch64 Linux, SteamOS), installed as a Steam shortcut called
`SotCFrame` and run flat on the Frame's virtual screen. This is the base the VR work builds on.

## What it is

The same celosia as on the Mac, with the OpenGL native renderer instead of Metal, cross-compiled from x86-64 Linux
(WSL2 Ubuntu here) with zig 0.16 for `aarch64-linux-gnu.2.31`. libc++ is static, so the binary needs glibc 2.31 or
newer, libGL (Mesa's Zink on the Frame), libz, and the X11 and sound libraries GLFW and miniaudio open at run time.
Steam Linux Runtime 4 has all of them.

Everything Linux-specific sits behind `__linux__` / `PS2X_STEAM_FRAME` / an x86-64 check, so the Mac and Vita builds
are unchanged.

- `tools/steam_frame/linux-arm64-frame.cmake` plus `zig-cc` / `zig-c++` / `zig-ar` / `zig-ranlib`: zig against glibc
  2.31 with the Steam Runtime sniper ARM64 sysroot's headers and link stubs, `-mcpu=cortex_a76`, and
  `-ffp-contract=off` (clang fuses `a*b+c` into FMA on AArch64 by default, which the x86 build never does). Taken from
  the God Hand port.
- The OpenGL native renderer (`native_renderer_gl.cpp`) builds on Linux as desktop GL 3.3 core, entry points linked
  from libGL. Linux has no Metal, so OpenGL is always the renderer there. It runs on a hidden GLFW context of its own,
  threaded the way the Vita runs it (render thread, async texture and mesh builds, the model hooks' host work on a
  worker, shaders compiled at start); each has its `SOTC_*` variable to turn it off.
- Two ways to get the picture onto the window (`SOTC_LINUX_PRESENT`):
  - `shared` (the default): the renderer's context shares objects with the window's, the render thread hands over the
    finished picture as a texture and a fence, and the host loop waits on the fence on the GPU and draws the texture
    without blending (the display ignores alpha), flipped (it's a GL render target). No copies through memory. With
    a present hook the GS backend no longer snapshots and converts local memory every refresh either
    (`native_renderer::hasPresentHook`, as the Vita already did); before that it cost about half a core here.
  - `readback`: the Mac's `SOTC_NATIVE_GL=1` path. The render thread reads each picture back into memory and the host
    loop uploads it into a raylib texture.
- The game reads the first joystick with four axes or more. On the Frame GLFW lists a light sensor (`als31300`, one
  axis) as joystick 0. `[pad] reading gamepad N: <name>` in the log says which one it took.
- `PS2X_GAMEPAD_MAPPING`: extra SDL-style mapping lines for GLFW, which only treats a joystick as a gamepad when it
  knows its mapping (the scripted test pad, `vpad`, needs one).
- `SOTC_SCALE_CYCLE_LIST=1,2,3` with `SOTC_SCALE_CYCLE=<frames>` steps the render scale live through that list, for
  measuring several scales in one run (`[scale-cycle]` lines).
- `decomp_lines67.cpp` reads the executable's base with `dladdr` on Linux (it used `mach-o/dyld.h`).

## Building

### 1. The game code, on an x86-64 Linux host

`./celosia setup` runs on x86-64 Linux now, so no Mac is needed. It recompiles the boot ELF, then captures KERNEL,
MANAGER and GAMECORE by running the game until it jumps into code that isn't recompiled yet, recompiles those, and
collects and recompiles the VU1 microcode. The capture runs open the game window briefly (WSLg's display works).

```sh
export CELOSIA_DISC=~/build/sotc-frame/disc CELOSIA_BUILD=~/build/sotc-frame/host
export CELOSIA_CMAKE_ARGS="-DPS2X_ENABLE_FFMPEG=OFF -DPS2X_ENABLE_LTO=OFF"
./celosia extract "/path/to/Shadow of the Colossus (USA).iso"
./celosia setup
```

What it took on Linux:

- `celosia extract` falls back to `tools/iso9660.py` (stdlib only) when bsdtar isn't there.
- `-msse4.1` on x86-64 Linux: the runtime and the recompiled code use SSE4.1 intrinsics.
- On an x86-64 host `celosia` leaves `game/overrides/` out of every stage (`CELOSIA_EXCLUDE` overrides that). The hand
  written natives there use NEON directly, since every shipping target is ARM, and the recompiled game alone is all
  setup needs to reach the module entries and collect the VU1 images. The Frame build has them all.
- `PS2X_ENABLE_LTO=OFF`: whole-program LTO over the recompiled game is slow and memory hungry, as on the Vita.
- FFmpeg off: SotC has no movies, and the Vita build has it off too.

Everything setup makes (the extracted disc, the recompiled code, the captures) stays in the build directory, never in
the repository.

### 2. The Frame build

```sh
SOTC_ZIG=/path/to/zig-0.16.0/zig tools/steam_frame/build.sh      # work dir: ~/build/sotc-frame
```

`build.sh` fetches and pins the sniper ARM64 sysroot, reuses the host build's FetchContent sources, builds Release
with the recompiled code from `~/build/sotc-frame/host`, strips the debug info into `~/build/sotc-frame/debug/`,
checks the ELF (`validate_elf.py`: AArch64, glibc at most 2.31, no libstdc++, only libGL and libz beyond libc) and
writes `~/build/sotc-frame/package/SotCFrame/` with `BUILD-METADATA.json`. It also builds `vpad`, which stays out of
the package.

Times on an i9-9900K, sharing the machine with other builds: setup about 80 minutes (four runner builds of growing
size, the three captures take a few seconds each), the cross build about 25 minutes from scratch at `-j8` (396 steps,
most of them the recompiled game's unity batches), a relink about a minute. The package is 201 MB, nearly all of it
the one executable.

I built in a copy of the tree on WSL's own filesystem (`rsync` without `.git`), not in the Windows checkout. It's
faster than `/mnt/d`, and the Windows checkout comes out with CRLF line endings unless the worktree has
`core.autocrlf=false`; `.gitattributes` pins `tools/steam_frame/` and `celosia` to LF now.

## Deploying and running

`tools/steam_frame/frame.sh` follows the shared-Frame booking (`frame-lock.sh`): it claims, checks nothing else
runs, stops only its own process and releases.

```sh
F=tools/steam_frame/frame.sh
$F install ~/build/sotc-frame/package/SotCFrame   # copy, register the SotCFrame shortcut, hash-check
$F disc ~/build/sotc-frame/disc                    # once: the extracted disc to ~/.local/share/SotCFrame/disc
$F claim 15
FRAME_INPUT_SCRIPT='...' $F start   # Steam launch, one-shot diag.env: screenshots, stats, stop after FRAME_RUN_SECONDS
$F pad start wait:3000 a            # controller input through a virtual pad (vpad)
$F sample 20                        # per-thread CPU, placement, audio streams
$F stop; $F release
```

On the Frame:

- install folder `~/devkit-game/SotCFrame`, Steam shortcut `SotCFrame` (app id 2946808110), compat tool
  `SteamLinuxRuntime_4-arm64`, started by `LAUNCH-STEAM-FRAME.sh`;
- play folder `~/.local/share/SotCFrame`: `celosia_settings.cfg`, `memcards/`, `logs/run.log`, and the extracted
  disc in `disc/` (a copy, 2.5 GB). The launcher runs the game from there with `SOTC_NATIVE=1`, as `./celosia run`
  does.

The unattended route is the runtime's own input script (`FRAME_INPUT_SCRIPT` becomes `PS2X_INPUT_SCRIPT`), the
same one `tools/gameplay_fps.sh` uses: START at 35 and 45 s, CROSS every 2 s from 56 to 90 s, START at 110 s. For the
ride I add `SOTC_RIDE_FLAG=1 SOTC_RIDE_STEER=7600` (the steering aid walks Wander to Agro and presses TRIANGLE; it
mounted at game frame 9 284 and 11 466 in two runs, and not at all in a third) and a gallop block after
`@f0=1:WAIT`.

## Measured on the Frame (2026-11-28)

All from Steam launches, flat on the Frame's virtual screen, the High preset (the Mac's: 3x by default), the native
renderer on Zink/Turnip (Adreno 750). Frame rates are the renderer's 60-frame windows (`SOTC_FRAME_LOG=1`), gameplay
only (from game frame 7 600: Wander on foot in the shrine, then riding Agro out of it). The scale changed live every
1 500 frames; windows that straddle a change are left out.

Evidence I looked at: the SCEA logo (r4 shot 0), the opening cinematic (the eagle, the ride over the bridge, the
stairs into the shrine), Wander at the altar in gameplay (r1), Wander riding Agro by the shrine at 1x and on the
terrace at 2x (r2, readback), riding at 3x with the shared texture (r3), all at the right way up and the right
colours. The game's sound played: `celosia`'s PulseAudio stream was up and uncorked in every sample, and neither sink
was muted before or after.

The game runs at 60 frames a second at 1x, 2x and 3x either way, while riding:

| Present | Scale | Median fps | Lowest window | Slowest frame (median / worst) | Render thread a frame |
| --- | --- | --- | --- | --- | --- |
| readback | 1x | 59.9 | 59.8 | 18.1 / 18.8 ms | 7.8 ms |
| readback | 2x | 59.9 | 59.0 | 18.0 / 30.1 ms | 8.7 ms |
| readback | 3x | 59.9 | 59.0 | 17.9 / 33.7 ms | 11.1 ms |
| shared | 1x | 59.9 | 59.9 | 17.8 / 18.9 ms | 0.8 ms |
| shared | 2x | 60.0 | 59.9 | 17.8 / 19.0 ms | 0.9 ms |
| shared | 3x | 59.9 | 59.9 | 17.8 / 19.0 ms | 0.9 ms |

(r2 and r3; a second shared run, r4, on foot, read the same: 59.9 fps at every scale, render thread 0.4 to 0.6 ms.)

The GPU's clock, sampled every 5 s through those windows (`/sys/class/devfreq/3d00000.gpu/cur_freq`): 231 MHz (its
lowest) at 1x, 366 to 578 MHz at 2x, 834 to 903 MHz (its highest) at 3x. In the opening cinematic (r6, no ride) 4x
also held 59.9 fps at the median with the lowest window at 58.0 and one 50 ms frame, the GPU at its top clock.
The GPU stayed at 44 to 56 C.

Per-thread CPU (`top -H`, 15 s, % of one core) at 2x: readback (r2, riding) a celosia thread 26%, the game thread
24%, the render thread 21%, another celosia thread 10%, the GS raster thread 8%; shared (r4, on foot) the busiest
thread 30%, the next 14%, the game thread 10%, the render thread 5%. RSS about 380 MB, 43 threads, spread over cores
3 to 7.

Boot: the first picture 0.19 s after start, GAMECORE entered 0.34 s, the SCEA logo within the first 5 s.

What limits it: the host loop. The game is variable-step and released on guest VBlanks up to 60 Hz, and the host
loop runs at `SetTargetFPS(60)`, so it never goes past 60. Nothing on the CPU is close to a core, and the GPU still
has room at 3x but not much: the clock governor runs it flat out there, and 4x is where the first slow windows show.
I didn't measure GPU busy time directly: a `GL_TIME_ELAPSED` pair around the render thread's frame read the whole
frame period on Zink (the begin and end span the thread's waits), so it isn't a GPU-busy number and I took it out.
A Turnip trace (`MESA_GPU_TRACES`) is the next step for real per-pass times.

Not proven yet:

- Controllers from a Steam launch. The scripted pad (`vpad`, uinput) never reaches the game: its event node is
  `root:input 0660` with no ACL, and from inside the runtime container the game only sees the nodes Steam gives the
  user an ACL on (the light sensor and the controllers' own). So the unattended runs drive the game with the runtime's
  input script, which feeds the same pad state the game reads. The Frame's own controllers come through Steam Input's
  virtual pad, which should show up the same way the sensor does; that needs a run with someone holding them.
- Saves across a container reset, and the rest of the game past the first ride.
- `shownFps` in the `[stats]` line reads 0 with the shared texture (it counts the read-back uploads); the frame log's
  numbers are the ones to read.

## What the OpenGL renderer doesn't have that Metal does

From the settings table (`native_renderer::tuningItems`, the items marked Metal-only) and the code:

- MSAA and the "effect detail" item are Metal-only, and so is the Max preset's anisotropic 16x filtering.
- The bloom is a different implementation: Metal draws the GS's own chain at its fixed sizes, OpenGL has its own blur
  with the GL-only `bloom_rounds` / `bloom_spread` items. STATUS.md's bloom shape issue is about that look.
- Everything else in the High preset draws on OpenGL (it's what the Vita runs). The pictures I looked at had the
  fog, bloom, shadows, depth of field and the characters right.

## What VR will need from the renderer

- Every 3D draw reaches the backend as `draw(mesh, clip[16], DrawState)` with one model-to-clip matrix
  (`include/runtime/native_renderer.h`). The camera comes from the game's camera context
  (`iosgluGetCameraContext`, `sotc_native.cpp`): the projection at +0x40, the camera matrix at +0x5a0. So an eye's
  matrix is `P_eye * D_eye * P_game^-1 * clip` per draw, with the game's projection known each frame.
- 2D draws (`DrawState::screen`) are already in clip space: sprites, fades, subtitles, the HUD and menus. They go on
  a HUD plane, not re-projected.
- The GL backend records each frame (draws, per-frame vertices, palettes, effects) and the render thread replays it,
  so drawing it twice means replaying the recorded list once per eye into each eye's targets. The screen-space
  effects (bloom, depth of field, screen blur, the glow, reflections and refraction, which read the picture at its
  own screen position) need checking per eye; some read the previous frame's picture (the motion trail).
- The game is variable-step, so it doesn't care about the display rate; the eyes would be paced by `xrWaitFrame` with
  the game's frames replayed when they don't arrive in time.
- The shared-texture present is already the shape an eye swapchain needs: the render thread finishes a picture, fences
  it, and someone else consumes it. Two eyes at 3x would be about the GPU's whole budget going by the clock here, so
  plan for 2x or foveation.

## The VR title (2026-11-28)

The same package installs a second time as `SotCFrameVR` (app id 2994949721 on this Frame, per-app SteamVR refresh
72 Hz). Its launcher turns VR on by the folder's name (`SOTC_VR=1`, 1440 x 1440 eyes since round 6) and plays from the flat title's
disc when its own play folder has none. docs/VR_ARCHITECTURE.md has the design and the numbers.

```sh
FRAME_TITLE=SotCFrameVR tools/steam_frame/frame.sh install ~/build/sotc-frame/package/SotCFrame
ssh frame /opt/steamvr/bin/linuxarm64/vrcmd --set-settings-float steam.app.<appid>.preferredRefreshRate 72   # once, booked
```

- build.sh also builds Khronos' OpenXR loader (SDK 1.1.63, the God Hand pin) into `lib/libopenxr_loader.so.1`; celosia
  opens it with dlopen only in the VR title, so `SotCFrame` runs exactly as before.
- Unattended VR runs go through frame.sh with `FRAME_TITLE=SotCFrameVR` and a diag.env carrying
  `SOTC_VR_FORCE_RENDER=1` and the other test keys (VR_ARCHITECTURE.md, Settings and diagnostics). A test run quits by
  itself if the session goes visible or focused.
- `tools/steam_frame/vr_steady.py steady.txt` makes the steadiness table from a run's `SOTC_VR_STEADY` file.
## VR round 2 (2026-11-28)

The game culls for where the head looks (docs/VR_ARCHITECTURE.md, Culling): no more holes when you turn, but at 1024
eyes the eye loop runs 27 to 55 frames a second in forced runs (GPU span 9.6 to 19.4 ms, the draws two to three times
round 1's), so `SotCFrameVR` stays on round 1's build. `SOTC_VR_CULL=game` in diag.env gives round 1's culling.

Test builds go under my title only inside one booking, with the shipped package put back and hash-checked before
the release (`vrun.sh`); `SOTC_VR_CULL_AB=1` with a diag list gets before and after dumps in one run.
## VR round 3 (2026-11-28)

Both eyes in one pass with `GL_OVR_multiview` (docs/VR_ARCHITECTURE.md, Single-pass stereo): the same pixels as
two-pass, half the draw calls, and with a flush after each world pass the eye loop reads 55 to 67 frames a second in
forced runs with the head's culling (round 2: 31 to 51). The field ride still misses the stand-in's 68.5, so
`SotCFrameVR` stays on round 1's build.

Run scripts now refuse to put a test build under my title unless `~/build/sotc-frame/package-shipped` is there
with the shipped md5, and put that copy back and check its md5 before they release the booking.

Second pass the same day: two full-size passes per eye fewer with the same pixels (the shadows' mask read from the
stencil, the glow composited in the darkening's pass), checked against two-pass at 10 frames including the ride, and
an edge cut for small far things outside the game's view (off: there are almost none, the extra draws are big far
terrain). The field ride still reads 46 to 68 eye frames a second, so round 1 stays installed.

Third pass: the eyes are drawn one display frame ahead (the pose predicted one period further, 13.9 ms) and the
multiview draws read their per-draw values from one mapped buffer, both with the same pixels as two-pass. The shrine
holds the stand-in's ceiling; the ride holds it up to about 1 770 draws and reads 54 to 59 at 2 000, so round 1 stays
installed.

Fourth pass (2026-11-29): bindless textures and merging the far landscape's draws were measured and wouldn't buy
enough without changing pixels or draw order (docs/VR_ARCHITECTURE.md). Two runs of builds with the eyes drawn
ahead and the draw data aborted on a heap corruption, cause not found yet. Round 1 stays installed.

Heap corruption found (2026-11-29): the eye loop trimmed the game thread's recording (`trimRecording`) at its pick-up
while the game thread and the hook worker were writing into it. It's been in the VR path since round 1 and only fires
when a trim is due, which on the route lands at 105 to 110 s. The trim now runs at the hand-over on the game thread.
`SOTC_TRIM_STRESS=1` (a trim at every hand-over, test only) crashed the old build at 85 s and ran clean for 305 s on
the fixed one; five 300 s runs of the route with the defaults didn't crash (docs/VR_ARCHITECTURE.md).
## VR round 4: a Vulkan path (2026-11-29)

The VR title now has the start of a Vulkan renderer, behind `SOTC_VK` (docs/VR_ARCHITECTURE.md, Vulkan). It sits
under the renderer's GL calls: every GL call is shadowed, and the stereo world passes, where the 2 000 draws are, are
replayed on a Vulkan device of their own with the same shaders through glslang. GL still draws the eyes and presents;
the Vulkan path only runs in test modes so far, so nothing changes for the installed title.

- build.sh builds glslang 15.1.0 (pinned) with the Frame toolchain into `~/build/sotc-frame/glslang` and links it
  statically; libvulkan is opened with dlopen at run time, so the ELF check's library list is unchanged. The package
  gets `licenses/glslang.txt`.
- `PS2X_VK` is set only when build.sh passes `PS2X_GLSLANG_DIR`, so the flat x86-64 host build, the Mac and the Vita
  don't see any of it. It's a public define on the runtime, so turning it on rebuilds the whole recompiled game once
  (about 25 minutes here).

What it showed in forced runs: with the world passes' draws on Vulkan instead of Zink, the ride's heaviest windows
hold the stand-in's 68.5 eye frames a second, and Zink's threads drop to about a tenth of a core each. But the
picture check still finds the far scenery's passes different from GL's (the near geometry matches), so this is a
bug hunt before anything ships. `SotCFrameVR` keeps fffabfad.

Second pass the same day: the far scenery's difference was the renderer's run copies (`glCopyBufferSubData`, which
the shadow didn't see). With that mirrored, the check covers the whole stereo render, the HUD and the cinema, and
every gameplay pass reads 0 or 1 LSB against GL; one cinema pass (the bloom's mask from depth) still differs along
depth contours. `SOTC_VK=1` now draws and presents everything on Vulkan (`XR_KHR_vulkan_enable2`, the runtime's one
device, GL not called on the frame path), with a SPIR-V disk cache and a pipeline cache in
`~/.local/share/SotCFrameVR/vk-cache`. Forced runs hold 66.6 to 68.7 eye frames a second through the route, the
heaviest windows a little under the ceiling.

Third pass: the cinema's bloom mask matches GL too (its texel row at 896 rows rounds differently on GL; worked out
from GL's own pictures and corrected, docs/VR_ARCHITECTURE.md), so every pass of the stereo eyes, the HUD and the
cinema reads 0 or 1 LSB against GL. The launcher now sets `SOTC_VK=1` for the VR title; `SOTC_VK=0` in diag.env or the
environment keeps GL, and a runtime without vulkan_enable2 falls back to GL by itself. That package (celosia md5
ad98043a4b42f9a2fc9ca623cb17532d, built from 8d6e270) averaged 66.9 eye frames a second through the route against
GL's 64.7, but had one 10 s window at 31.0 that GL doesn't, so it wasn't installed.

Fourth pass: the dip. Traced on both renderers, the layouts weren't it (UBWC on, LRZ off for both alike). The shadow
cut passes for uploads and allocated new device memory for the frame's vertex buffers every frame, where Zink uploads
ahead of the frame and reuses its memory; both now do the same here. Five full-route runs as the default since, none
under 60 eye frames a second (docs/VR_ARCHITECTURE.md). The final package is `~/build/sotc-frame/package-vk1-final`, celosia md5
208d13035bc487688a37e485176e39a9, built clean from c7e4bac.

## VR round 5: foveation and a bigger eye (2026-11-29)

Eye-tracked foveation is in: `XR_EXT_eye_gaze_interaction` steers a fragment density map (a layer per eye) on the
multiview world passes, with a fixed map when there's no gaze, a one-eye A/B, injected gaze for unattended runs and
a headset bench (`SOTC_VR_FOVEATION_CYCLE`). The pictures check out: the full region is the reference eye's pixel for
pixel and the periphery is 2 x 2. But it costs more than it saves here. Most of the world passes run untiled on
Turnip and a map forces them tiled, where they load and store both layers every bin; only the first pass gained. With
the map 1280 rode at 49.6 to 61 eye frames a second, without it 51 to 69, and 1440 doesn't hold either way. So
foveation stays off by default (`SOTC_VR_FOVEATION=2` turns it on) and the eye stays 1024.

What did help: the zFog quad finds its slice directly instead of testing up to 128 (0 differing pixels in a checked
run), and full-size blends that leave a pixel as it is skip it. At 1440 that took the fog from about 1.5 ms per eye to
0.57. At 1024 the final package rode the route at 60.7 to 68.7 eye frames a second (mean 67.6, one window at 60.7),
in the same range as round 4's runs. Details and the per-pass numbers are in docs/VR_ARCHITECTURE.md. The final
package is `~/build/sotc-frame/package-fov1-final`, celosia md5 159868d6c5e5a006356212f8bbc0e65b, built clean from
a23bf81.

## VR round 6: 1440 eyes (2026-11-29)

The eye is 1440 x 1440 now (was 1024), and it holds the stand-in's 68.5 eye frames a second through the field ride.
Two things paid for it, neither the merged tiled pass I set out to build:

- Turnip's autotune bins some of the draw-heavy two-layer world passes, and binned they cost 1.6 to 2 times as much
  as drawn straight into memory (the picture pass at 1280: 4.3 to 6.1 ms against 2.3 to 3.8). The launcher sets
  `TU_DEBUG=sysmem` for the Vulkan VR title (`SOTC_VK_SYSMEM=0` in diag.env leaves it to the autotune). For the same
  reason a merged tile-resident world pass would cost more than the passes it replaces, so it isn't built; the
  per-layer clears are folded into the multiview passes' load ops, which is the part of it that pays either way.
- The far landscape's merged runs had stopped: the renderer's per-frame copy count was only reset by the flat
  render loop, so in the VR title the copies stopped after the first 1 MB and the field was drawn piece by piece.
  Fixed for the VR title, with ~64 MB of room for the copies. The field's picture pass went from 1 900 to 3 100 draws
  to 650 to 860.

The numbers, the passes and the pictures are in docs/VR_ARCHITECTURE.md (round 6). The final package is
`~/build/sotc-frame/package-tile1-final`, celosia md5 282353b76ce508e2dd0fee1cd8e752ac, built clean from 7cc7a18.

## VR round 7: a sharper sky (2026-11-30)

The eye is 1600 x 1600 now, with the sky from a 1024 x 1024 background (below). The changes that keep the picture freed a few tenths of a millisecond (the sky image's colour
clear dropped, the soft shadow's darkening limited to the shadow volumes' square on the screen, an empty HUD not
drawn), and 1600 still dipped to 66.8 and 67.7 in the ride. Half-size fog and the density map on the background pass
were built and measured no better, so they're off.

The sky and far scenery reached the eyes as a 256 x 256 copy stretched to the eye. `SOTC_VR_SKY` (off) reads the
background pass's own picture instead: `eye` at no cost, or `1024`, which draws the background at 1024 x 1024 and is
0.7 to 1.1 ms cheaper than today. With `SOTC_VR_SKY=1024` and `SOTC_VR_EYE_SIZE=1600` the ride held in both runs, and
those are the launcher's defaults now (`SOTC_VR_SKY=0` and `SOTC_VR_EYE_SIZE=1440` in diag.env for the old look).
The final package is `~/build/sotc-frame/package-sharp1-final`, celosia md5 71cf1185ac86277d75afaad357f05ece,
built clean from dff2459. Pictures and numbers: docs/VR_ARCHITECTURE.md (round 7).

## VR round 8: the judder in gameplay (2026-11-30)

In the headset at 72 Hz there was a constant small sideways vibration in gameplay, not in cutscenes, with head turns fine. The
game makes 60 frames a second and the eyes redraw the newest one every display frame with a fresh head pose, so at
72 Hz five game frames in six are shown once and one twice. The game camera almost never stops in SotC, so its motion
stepped unevenly at 12 Hz against the head. A new measure (the steadiness file's C lines, `tools/steam_frame/vr_cadence.py`)
sees it at once: with the head still and the camera moving, 13.5% of display frames repeated and a point 3 m off
jumped 0.98 degrees at the 95th percentile.

The fix paces the game to the display. The eye loop posts a guest VBlank every display frame (`SOTC_VR_PACE`, on in
the launcher, 0 in diag.env for the old 60), so the game releases a frame per display frame, and the VBlank thread's
60 Hz work (the cutscenes' clock, the sound engine's tick) stays at 60 a second. Paced, 99.4% of display frames show
a new game frame and the 95th percentile jump is 0.09 degrees. The ride still holds the ceiling at 1600. The final package is
`~/build/sotc-frame/package-judder1-final`, celosia md5 257bc99c3e15d01fddecfa2ea1fe27c3, built clean from ad9e865.
Numbers and checks: docs/VR_ARCHITECTURE.md (round 8).

## VR round 9: the vibration that only shows in the headset (2026-11-30)

The vibration was still there in the headset after the pace, so it isn't only the 60 on 72 beat, and forced runs can't see it.
Every display frame now keeps a record (when the wait came back, the display time, what the views were located for,
the game frame shown with its camera, the pose and time it was drawn for, what xrEndFrame got, the release, and the
GPU check), summarised in the log as `[vr-ring]` every 10 s and kept in `~/.local/share/SotCFrameVR/vr-ring.txt`
(`tools/steam_frame/vr_ring.py` reads it). Forced runs show no frame-to-frame alternation anywhere in it.

Reading the loop against Trespasser's and God Hand's turned up three things headset timing could make alternate: the
render-ahead submits the next frame's whole render before releasing this frame's images, so on Vulkan's one queue the
compositor gets each frame a GPU frame late; the views are located two periods ahead; and the pace's VBlank follows
xrWaitFrame's return. SteamVR also logs `Enable advanced image processing of scene textures` in both headset sessions and
in no forced run. None of that proves the cause, so there's a headset bench (`SOTC_VR_VIB_BENCH=<seconds>` in diag.env,
with `SOTC_VR_EYE_SIZE=1280`) that cycles as shipped, render-ahead off, the newest views, the pace off and an early
release, each opened by 1 to 5 black blinks. Details: docs/VR_ARCHITECTURE.md (round 9).

## VR round 10: the vibration on video (2026-11-30)

My Steam recording of the headset bench finally shows it: the world jumps between two places every display
frame, about 0.8 degrees diagonally, in every bench segment, with the head and camera still. The sky and a 2D sprite
over it stay put. I added a picture measure (`SOTC_VR_VIB_MEASURE`, `tools/steam_frame/vr_vib.py`): a forced run reads
back the left eye image for a run of consecutive display frames and phase-correlates them. Our own picture doesn't
alternate in any forced run, still head, turned head or the scripted head on the ride (0.03 degrees at most, inside
the noise).

What's left is SteamVR's implicit FDM injection layer (`XR_APILAYER_VALVE_fdm_injection`), which every OpenXR app on
the Frame gets. In the headset, it puts a fragment density map with gaze offsets on every Vulkan pass the size of the swapchain,
and our eye-sized passes are that size. The launcher now turns it off for the VR title
(`DISABLE_VULKAN_FDM_INJECTION_LAYER=1`, `SOTC_VR_STEAM_FDM=1` in diag.env keeps it). I couldn't make the layer inject
without a head in the headset, so it's the likely cause, not a proven one. Details: docs/VR_ARCHITECTURE.md (round 10).

It wasn't the cause: I still felt it with the layer off. Round 11 found it (below). The layer stays off.

## VR round 11: the vibration was our wide camera (2026-11-30)

Two headset launches pinned it on the head-following culling: with it on, our own eye picture jumped 0.4 to 0.5 degrees
every frame and the static draws landed metres apart on alternate frames; with `SOTC_VR_CULL=game` neither, and no
vibration. The game draws a frame and runs its camera manager after, so the camera we turn for the head there is the
next frame's. We handed each frame over with that newest turn's inverse while its draws used the one before, so the
eyes undid the draws with the wrong turn. Forced runs turn the same way every frame and never showed it. In the headset, the
head moves and the runtime reports the eyes' fov in two sets on alternate frames, so consecutive turns differ and the
world jumped back and forth. Now each frame keeps the turn its draws were made with, and hands that over.

`SOTC_VR_DIAG_SWAY` and `SOTC_VR_DIAG_FOV_ALT` make a forced run's head and fov move like that. With the old pairing
(`SOTC_VR_CULL_PAIR=turn`) the measure reads a 2.2-degree jump and the static draws 6 m apart; with the fix, the
static draws hold to a few millimetres and the picture moves only by the forced fov's own alternation, the same as
with head culling off. Head culling stays on by default and culls what it did. Details: docs/VR_ARCHITECTURE.md
(round 11).

## VR round 12: true scale and a calmer camera (cam1, 2026-11-30)

Wander read small in the headset. I measured him from the drawn frames (`SOTC_VR_BODY`, `tools/steam_frame/vr_body.py`): the
skinned meshes posed with the frame's own palettes come to 1.25 game units standing, so a unit isn't a metre. The
launcher now sets `SOTC_VR_WORLD_SCALE=1.36`, which makes him 1.7 m. I'd guessed about 3x; 3 would make him 3.7 m.
The eye clip is divided by the scale so the renderer's fog, LOD and near cuts still read the game's own depth.

The calmer camera (`SOTC_VR_CAMERA=calm`, `game` turns it off) keeps the game's camera but glides small jumps in over
0.25 s, hides big ones under a quick fade, and runs the camera's own motion through a light low-pass (13 ms mean, 20 ms
at the 95th). The head never goes through it. On the forced route the game camera has one real cut in gameplay; the
rest of what the ring log counted as jumps is stalls, where the whole world skips. While reading the headset ring logs I
found the levelling could flip the world 90 degrees when the game camera looked steeply up or down (it picked another
world axis as up); the up axis is now locked once seen. Details: docs/VR_ARCHITECTURE.md (round 12).

## VR round 13: the calmer camera on the handover, and a live world scale (int1, 2026-11-30)

I merged cam1 onto vib3. Both changed the same turn: vib3 hands each frame over with the camera its draws were made
with, and cam1 steps the calmer camera in that turn and culls for it. The record vib3 keeps now holds the calmer
camera's step too, so a frame goes out with the inverse, the game camera and the shown camera its draws were built
with. vib3's repro (swaying head, alternating fov, still at the altar) reads the same as its fixed run with the calmer
camera on (0.27 / 0.30 degrees, the static draws 1 to 9 mm), off, and held a unit and 15 degrees off the game's.

The scale is live now: hold the left grip and push the right stick up or down to step it by 0.1 between 1.0 and 4.0.
It scales about your eyes, so the view doesn't jump, shows the value on the HUD for a second, and logs each change
(`[vr-scale] 1.80`). It lasts the session; the launcher still starts at 1.36. At 1.0 I felt under a metre
tall, so this is for picking the value by feel, standing and riding. Details: docs/VR_ARCHITECTURE.md (round 13).

## VR round 14: standing near Wander (near1, 2026-11-30)

Wander looked tiny in the headset, and so the colossi did too. Scaling about the eyes can't fix that from the game camera, so
the eyes now stand 2 m behind him at your own eye height, his ground as your floor, facing the calmer camera's
heading. At 1.36 he's 1.7 m tall right in front of you. Riding, you stand behind Agro. The view never goes further
back than the game camera (that's the walls), and the game culls from the view's place too, so looking back at the
shrine is whole. Right grip with the right stick moves you closer or further (0.25 m steps, 0.5 to 8 m), shown like
the scale. vib3's repro reads as before, and the route holds 68.6 eye frames a second with nothing missed. Agro's
body isn't drawn while he's ridden, in the old camera view too; I haven't looked into that yet. `SOTC_VR_VIEW=camera`
goes back to the camera. Details: docs/VR_ARCHITECTURE.md (round 14).

## VR round 16: full-screen overlays over the whole eye (tint1, 2026-12-01)

In the headset in Reminiscence, the sepia tint showed as a box in the middle of the view. The renderer only kept a 2D draw in
the eyes when it reached every edge of the screen; the tint stops short of the right edge and the top, so it went to
the HUD plane. Now a see-through 2D draw that covers 90% of the screen both ways and fills its square is a veil too,
and an edge it falls short of is stretched out, in the eyes and on the cinema screen. The fades, the front fog and the
pause dim are drawn as before. I couldn't script my way into Reminiscence, so the proof is a test sprite of the same
shape (`SOTC_VR_TEST_TINT=0.9`) covering the whole eye at every head turn, plus the game's own sprite of that shape on
the opening going the same way. `SOTC_VR_LOG_2D=1` lists every kind of 2D draw and where it went, and
`SOTC_VR_TEST_DESK=1` lets a forced run go on with the headset awake on the desk. The ride wasn't re-measured: with
the headset awake the runtime ran the first minute at half rate and the route never reached Agro. Details and the
list of overlays: docs/VR_ARCHITECTURE.md (round 16).

## VR round 17: Reminiscence's sepia over the whole eye, for real (tint2, 2026-12-01)

Round 16 didn't fix the headset tint: it was still a 4:3 square, in layers that didn't line up, in gameplay and on the
cinema screen. This time I recorded a play into Reminiscence (`SOTC_INPUT_RECORD`) and I replayed it on the
Frame (`SOTC_INPUT_REPLAY` with the recording's card copy), which reaches the fight in about four minutes and follows
the headset run's scenes to the frame. The tint turned out not to be 2D at all: it's two flat layer 18 models the game
hangs 0.18 units in front of its camera, one at 0.80 opacity and one additive at 0.11, reaching past every screen
edge. Drawn as the world they were a little square floating at the game camera, a different one per layer and per eye.
Now a world draw from layer 8 on that's flat, nearer than 0.3 units, centred and edge to edge through the game
camera's clip is drawn with that clip and no depth test (`SOTC_VR_CAM_VEIL=0` turns it off), so it covers the whole
eye and the whole cinema picture. The replay shows the sepia over the whole eye at every head turn and looking up, and
the teleport scene tinted edge to edge. The planes now cover both eyes instead of a square, about 2 ms of GPU while
the tint is up (the fight's replay 69.8 eye frames a second before, 67.2 after). The ride is unchanged against the shipped build on the same route (66.0 and 66.1 eye frames a second past the desk headset's half-rate start). `SOTC_VR_LOG_2D` now lists
every screen-space draw and where it went, plus world draws that nearly fill the game camera's view. Details:
docs/VR_ARCHITECTURE.md (round 17), which corrects round 16's account of the tint.

## VR round 18: Reminiscence's flicker frame scaled out of view (tint3, 2026-12-01)

In the headset after round 17 there was still a square frame round the middle of the view. Drawing only the two sepia planes
over black (`SOTC_VR_CAM_VEIL_ONLY=1`, a new debugging switch, on the worn2 replay) showed why: they're only even
inside 0.62 to 0.74 of the screen, then their alpha falls off to the edge in stepped rings, and the whole thing zooms
and brightens a little every frame. That's Reminiscence's old-film flicker and vignette. On a TV it frames the picture;
in the eye the game's screen is the whole eye, so it was a square about 35 degrees out, jumping with the flicker. There
isn't a visible grain texture: the additive plane changes the middle by less than a level. In the eyes the planes are
now drawn 1.75 times bigger about the middle (`SOTC_VR_CAM_VEIL_SCALE`, 1 for round 17), so the rings sit outside the
eye and the flicker is an even change of brightness. The planes alone go from 52% of each eye off the middle's level
to 0% in all 72 pictures, at 0, +-60 degrees and looking up, in both eyes. The cinema needed nothing (its camera puts
the rings ten screens out). The fight's GPU time is the same, 13.5 ms before and 13.2 after on the replay. Details:
docs/VR_ARCHITECTURE.md (round 18).

## VR round 19: cutscene depth fitted to each shot (cine, 2026-12-02)

In the headset, cutscenes had too much parallax. The cinema used 32 mm either side converged at 3 units for every shot, and
SotC's long cutscene lens magnifies that: near content popped out, and most outdoor shots put the sky 1.5 to 2.1
degrees behind the screen. Now the left cinema eye's depth comes back as a 48 x 32 grid after its submission is done,
and each shot gets its own separation and convergence: the subject on the screen (never further than 3 units), the
nearest content within 0.4 degrees in front and the furthest within 1.0 degree behind, eased within a shot and
snapped at cuts. Measured from the same frames drawn both ways, the fixed stereo ran -1.41 to +2.08 degrees and the
fitted one -0.21 to +1.01. The cadence was already even (0.3% repeated steps, since the game is paced to the display),
so there's no blend. Test runs used my own title, `SotCCineVR`, playing from the flat title's disc through a link,
removed after. `SOTC_VR_CINEMA_ADAPT=0` gives the fixed stereo back. Details: docs/VR_ARCHITECTURE.md (round 19).
