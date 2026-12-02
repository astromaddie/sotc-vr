# Shadow of the Colossus VR for the Steam Frame

This is Shadow of the Colossus (PS2, USA) running natively on the Valve Steam Frame, in VR. It's built on [Celosia](https://github.com/HenryKun55/celosia) by HenryKun55, a native port of the game that statically recompiles the PS2 code with [PS2Recomp](https://github.com/ran-j/PS2Recomp). All the hard work of getting the game running without an emulator is theirs. I added the Frame build and the VR layer on top.

It's a personal project. I'm putting it up in case it's useful to someone, but I'm not promising support.

No game data is in this repo. You need your own copy of the game.

## Install

Grab `SotCVR-v0.1.0-SteamFrame-install.zip` from the [latest release](https://github.com/astromaddie/sotc-vr/releases/latest). It's experimental. The zip has the source and two scripts, not the game: the script builds the game from your own disc, so you need your own USA disc image (`SCUS-97472`), an x86-64 Linux PC or WSL (Ubuntu 24.04 works) with about 12 GB free, and SSH access to your Frame. Unzip it on the PC and run this from WSL or Linux:

```sh
./build-sotc-vr.sh "Shadow of the Colossus (USA).iso" --frame steamos@frame.local
```

It recompiles the game from your disc on the PC (about 80 minutes on my i9-9900K, plus about 25 for the Frame build), copies it to the Frame and adds Shadow of the Colossus VR and a flat Shadow of the Colossus to your Steam library. The release notes have the rest.

## What it does on the Frame

The game runs as an AArch64 Linux binary on the Frame, with no PC. Celosia's OpenGL renderer draws it, and an OpenXR loop shows it in the headset.

- The eye loop redraws the newest game frame for every display frame, with that frame's predicted head pose. Head turns follow the display rate, not the game's.
- Both eyes are drawn in one pass, and the world is drawn through Vulkan on the Frame. Eyes are 1440 square by default.
- The game is paced to the display, so it makes one frame per display frame (72 Hz here).
- The game's own camera culls for where your head points.
- The HUD sits on a plane in front of you. Cutscenes play on a cinema screen with fades.
- The world is scaled so Wander is about his real height. A calmer camera takes the edge off the game's own camera motion.
- Reminiscence's sepia and other full-screen overlays are rebuilt as geometry so they cover the whole eye.

The controllers act as one ordinary pad:

| Frame | PS2 |
| --- | --- |
| A, B, X, Y | Cross, Circle, Square, Triangle |
| Bumpers | L1, R1 |
| Triggers | L2, R2 |
| Sticks, Stick Clicks | Sticks, L3, R3 |
| D-Pad (Left) | D-Pad |
| Menu (Right) | Start |
| View (Left) | Select. Hold for a second to recenter |
| Left Grip + Right Stick Up / Down | World scale, 1.0 to 4.0 |
| Right Grip + Right Stick Up / Down | How far behind Wander the near view sits |

## What you need

- Your own copy of Shadow of the Colossus, the USA release (`SCUS_974.72`), as an ISO.
- A Steam Frame, and an x86-64 Linux machine to build on (I use WSL2 Ubuntu).
- zig 0.16 for the cross build.

## Building by hand

The install ZIP above does all of this for you, and its scripts are in `tools/steam_frame/release/`. To build by hand instead, the short version, all of it in [docs/STEAM_FRAME.md](docs/STEAM_FRAME.md):

```sh
export CELOSIA_DISC=~/build/sotc-frame/disc CELOSIA_BUILD=~/build/sotc-frame/host
export CELOSIA_CMAKE_ARGS="-DPS2X_ENABLE_FFMPEG=OFF -DPS2X_ENABLE_LTO=OFF"
./celosia extract "/path/to/Shadow of the Colossus (USA).iso"
./celosia setup                                                   # recompiles the game on the host
SOTC_ZIG=/path/to/zig-0.16.0/zig tools/steam_frame/build.sh      # the Frame package
tools/steam_frame/frame.sh install ~/build/sotc-frame/package/SotCFrame
tools/steam_frame/frame.sh disc ~/build/sotc-frame/disc
```

`setup` runs the game briefly to capture its modules, so it opens a window. It took about 80 minutes on my i9-9900K, and the cross build about 25. The recompiled code and the extracted disc stay in the build folder, never in the repo.

`frame.sh` registers a Steam shortcut called `SotCFrame` that runs flat. Installing with `FRAME_TITLE=SotCFrameVR` makes a second shortcut that starts the VR mode. The VR title also wants a per-app SteamVR refresh rate of 72 Hz, set once with `vrcmd`; the commands are in the doc.

`frame.sh` is written around my own setup, where the Frame is shared and booked through a small lock script. Read it before you point it at your Frame.

For how the VR side works, with the measurements and the settings (all environment variables for now), see [docs/VR_ARCHITECTURE.md](docs/VR_ARCHITECTURE.md).

## What doesn't work yet

- Billboards (particles, light shafts) face the game's camera, not each eye.
- Reflections and how often distant characters update still follow the game's camera.
- The motion trail is off in VR.
- Agro's body isn't drawn while you ride him, only his mane and tail.
- The game's own camera still moves the world while you ride and fight.
- There's no VR settings page. Everything is an environment variable.
- Rumble goes to both controllers.
- The game quits when the SteamVR session ends.

The full list is the "Known Limits" section in the VR doc.

## Where the rest is

The Mac and PS Vita builds, the decompilation work and the progress tracking are all Celosia's. Its README is kept in [docs/UPSTREAM_README.md](docs/UPSTREAM_README.md), and [docs/STATUS.md](docs/STATUS.md) says where the base port stands.

## Credits

- [HenryKun55/celosia](https://github.com/HenryKun55/celosia) for the native port this is built on.
- [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp) and its contributors for the recompiler and runtime.
- Shadow of the Colossus is by Sony Interactive Entertainment and Team Ico. This project isn't affiliated with or endorsed by them.
- The OpenXR headers in `PS2Recomp/ps2xRuntime/thirdparty/openxr` are Khronos' (Apache-2.0).

## License

GPL-3.0, the same as Celosia and PS2Recomp. See [LICENSE](LICENSE).
