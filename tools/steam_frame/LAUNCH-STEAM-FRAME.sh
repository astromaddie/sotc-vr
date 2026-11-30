#!/bin/sh
# Steam Frame launcher for celosia (Shadow of the Colossus). Steam runs it inside Steam Linux Runtime 4 (arm64). The
# play folder ($XDG_DATA_HOME/<title>: settings, memory cards, logs, shots and the extracted disc in disc/) is outside
# the install folder, so a reinstall keeps it. tools/steam_frame/frame.sh disc puts the disc there.
here=$(cd "$(dirname "$0")" && pwd)
: "${XDG_DATA_HOME:=$HOME/.local/share}"
export XDG_DATA_HOME
state="$XDG_DATA_HOME/$(basename "$here")"
mkdir -p "$state/logs" "$state/memcards"
[ -f "$state/logs/run.log" ] && mv -f "$state/logs/run.log" "$state/logs/run.previous.log"
# The native renderer, sound and IOP, as ./celosia run plays (SOTC_NATIVE=0 in diag.env: the emulated PS2).
: "${SOTC_NATIVE:=1}"
export SOTC_NATIVE
[ "$SOTC_NATIVE" = 0 ] && unset SOTC_NATIVE
export PS2X_MEMCARD_DIR="$state/memcards"
# One-shot diagnostics armed by tools/steam_frame/frame.sh: read, then deleted.
if [ -f "$state/diag.env" ]; then
    . "$state/diag.env"
    rm -f "$state/diag.env"
fi
# The VR title (SotCFrameVR, the same package): stereo on unless diag.env said otherwise, and the flat title's disc
# when it has none of its own (tools/steam_frame/frame.sh disc fills either).
disc="$state/disc"
case "$(basename "$here")" in
*VR)
    : "${SOTC_VR:=1}"
    # 1600 x 1600 eyes with the sky and far scenery from a 1024 x 1024 background (instead of its 256 x 256 copy):
    # sharper near and far, and the ride holds (docs/VR_ARCHITECTURE.md, round 7). SOTC_VR_SKY=0: the 256 x 256 sky.
    : "${SOTC_VR_EYE_SIZE:=1600}"
    : "${SOTC_VR_SKY:=1024}"
    # the eyes drawn and presented on Vulkan (SOTC_VK=0: the GL renderer as before)
    : "${SOTC_VK:=1}"
    [ "$SOTC_VK" = 0 ] && unset SOTC_VK
    # a game frame for every display frame (the game's VBlank from the eye loop), so the game camera's motion isn't
    # shown 5 frames in 6 at 72 Hz (docs/VR_ARCHITECTURE.md, round 8). SOTC_VR_PACE=0: the game's own 60 Hz.
    : "${SOTC_VR_PACE:=1}"
    # True scale: Wander stands 1.25 game units tall (measured, docs/VR_ARCHITECTURE.md, cam1), so 1.36 makes him 1.7 m
    # and everything else as big against him. SOTC_VR_WORLD_SCALE=1: a game unit a metre, as before.
    : "${SOTC_VR_WORLD_SCALE:=1.36}"
    # The calmer camera: the game's camera with its jumps glided or faded and a light low-pass on its own motion (never
    # the head's). SOTC_VR_CAMERA=game: the eyes at the game's camera exactly, as before.
    : "${SOTC_VR_CAMERA:=calm}"
    # Stand near Wander: the eyes 2 m behind him at your own eye height, his ground your floor, so he's life size and
    # the colossi their real height over you (docs/VR_ARCHITECTURE.md, near1). SOTC_VR_VIEW=camera: at the game camera.
    : "${SOTC_VR_VIEW:=near}"
    export SOTC_VR SOTC_VR_EYE_SIZE SOTC_VR_SKY SOTC_VR_PACE SOTC_VR_WORLD_SCALE SOTC_VR_CAMERA SOTC_VR_VIEW
    [ -n "${SOTC_VK:-}" ] && export SOTC_VK
    # Turnip draws every pass straight into memory (sysmem), never binned: its autotune bins the draw-heavy two-layer
    # world passes, which costs them 1.6 to 2 times as much (docs/VR_ARCHITECTURE.md, round 6). SOTC_VK_SYSMEM=0: its choice.
    : "${SOTC_VK_SYSMEM:=1}"
    if [ -n "${SOTC_VK:-}" ] && [ "$SOTC_VK_SYSMEM" = 1 ]; then
        export TU_DEBUG="${TU_DEBUG:+$TU_DEBUG,}sysmem"
    fi
    # SteamVR's implicit FDM injection layer (XrApiLayer_VALVE_fdm_injection) off: it puts a fragment density map with
    # gaze offsets on every Vulkan pass the size of the swapchain, and our own eye-sized passes are that size: the likely
    # cause of the worn world picture jumping between two places every frame (docs/VR_ARCHITECTURE.md, round 10). SOTC_VR_STEAM_FDM=1
    # keeps it.
    if [ "${SOTC_VR_STEAM_FDM:-0}" != 1 ]; then
        export DISABLE_VULKAN_FDM_INJECTION_LAYER=1
    fi
    [ -f "$disc/SCUS_974.72" ] || disc="$XDG_DATA_HOME/$(basename "$here" VR)/disc"
    ;;
esac
# celosia_settings.cfg, logs/ and shots/ are relative to the working directory.
cd "$state" || exit 1
if [ ! -f "$disc/SCUS_974.72" ]; then
    echo "no disc in $disc (tools/steam_frame/frame.sh disc)" >"$state/logs/run.log"
    exit 1
fi
# An unattended run (diag.env) stops on its own even if its driver goes away.
if [ -n "${SOTC_RUN_SECONDS:-}" ]; then
    exec timeout -k 10 "$SOTC_RUN_SECONDS" "$here/celosia" "$disc/SCUS_974.72" >"$state/logs/run.log" 2>&1
fi
exec "$here/celosia" "$disc/SCUS_974.72" >"$state/logs/run.log" 2>&1
