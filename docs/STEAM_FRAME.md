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
  - `readback` (the default): the Mac's `SOTC_NATIVE_GL=1` path. The render thread reads each picture back into
    memory and the host loop uploads it into a raylib texture.
  - `shared`: the renderer's context shares objects with the window's, the render thread hands over the finished
    picture as a texture and a fence, and the host loop waits on the fence on the GPU and draws the texture without
    blending (the display ignores alpha). No copies through memory.
- A `[gpu]` line every 120 frames: `GL_TIME_ELAPSED` around the render thread's frame, read back a few frames later so
  nothing waits on it (`SOTC_GPU_TIMER=0` turns it off).
- `PS2X_GAMEPAD_MAPPING`: extra SDL-style mapping lines for GLFW. GLFW only treats a joystick as a gamepad when it
  knows its mapping; the scripted test pad (`vpad`) needs one.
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

TIMES_AND_SIZE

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

- install folder `~/devkit-game/SotCFrame`, Steam shortcut `SotCFrame` (APPID), compat tool
  `SteamLinuxRuntime_4-arm64`, started by `LAUNCH-STEAM-FRAME.sh`;
- play folder `~/.local/share/SotCFrame`: `celosia_settings.cfg`, `memcards/`, `logs/run.log`, and the extracted
  disc in `disc/` (a copy, 2.5 GB). The launcher runs the game from there with `SOTC_NATIVE=1`, as `./celosia run`
  does.

RESULTS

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
