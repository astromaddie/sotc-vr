#!/usr/bin/env bash
# Builds Shadow of the Colossus VR for the Steam Frame from your own disc and installs it on the
# headset. Run it on an x86-64 Linux PC, or in WSL on Windows 11.
#
#   ./build-sotc-vr.sh ISO --frame steamos@frame.local    build, then install over SSH
#   ./build-sotc-vr.sh ISO                                 build only
#
#   ISO            your Shadow of the Colossus disc image, the USA release (SCUS-97472), .iso or .zip
#   --frame HOST   the headset's SSH address; the install restarts Steam on it once
#   --work DIR     where the build goes (default ~/sotc-vr-build, needs about 12 GB)
#   --jobs N       compile jobs (default: one per 2 GB of free memory, at most one per core)
#
# It unpacks the pinned source next to this script, extracts your disc, recompiles the game's
# code from it with Celosia's ./celosia setup (which runs the game for a few seconds to find its
# code modules, so it opens a window: WSL on Windows 11 shows it), then cross-compiles it for the
# Frame with the pinned zig and Steam Runtime sysroot and makes the package. The first run
# downloads the pinned pieces and checks each one's SHA-256. Running it again reuses what's done,
# so an upgrade only redoes the Frame build. The package it makes has the game's code in it, so
# it's for your own headset only.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
iso=
frame=
jobs=
work="$HOME/sotc-vr-build"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --frame) frame="${2:?--frame needs an SSH address like steamos@frame.local}"; shift 2 ;;
        --work) work="${2:?--work needs a folder}"; shift 2 ;;
        --jobs) jobs="${2:?--jobs needs a number}"; shift 2 ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        -*) echo "build-sotc-vr: unknown option $1" >&2; exit 2 ;;
        *) iso="$1"; shift ;;
    esac
done

say() { printf '\n==> %s\n' "$*"; }
die() { printf 'build-sotc-vr: %s\n' "$*" >&2; exit 1; }

[[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]] \
    || die "this needs an x86-64 Linux PC or WSL (the recompile runs the game's code on x86-64)"
mkdir -p "$work"
work="$(cd "$work" && pwd)"
disc="$work/disc"
host="$work/host"
if [[ ! -f "$disc/SCUS_974.72" ]]; then
    [[ -n "$iso" ]] || { sed -n '2,20p' "$0"; exit 2; }
    [[ -f "$iso" ]] || die "can't find the disc image: $iso"
    iso="$(cd "$(dirname "$iso")" && pwd)/$(basename "$iso")"
fi

# ---- the build tools -----------------------------------------------------------
need=()
have() { command -v "$1" >/dev/null 2>&1; }
have cmake || need+=(cmake)
have ninja || need+=(ninja-build)
have pkg-config || need+=(pkg-config)
{ have cc && have c++; } || need+=(build-essential)
have curl || need+=(curl)
have xz || need+=(xz-utils)
[[ "${iso,,}" != *.zip ]] || have unzip || need+=(unzip)
have rsync || need+=(rsync)
have ssh || need+=(openssh-client)
have python3 || need+=(python3)
{ have aarch64-linux-gnu-readelf || have llvm-readelf; } || need+=(binutils-aarch64-linux-gnu)
# the libraries the x86-64 build of the game links (raylib's window, sound)
if have dpkg-query; then
    for p in libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libgl-dev libasound2-dev \
             libwayland-dev libxkbcommon-dev; do
        dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'ok installed' || need+=("$p")
    done
fi
if [[ ${#need[@]} -gt 0 ]]; then
    printf 'These Ubuntu packages are missing: %s\n' "${need[*]}"
    if have apt-get && [[ -t 0 ]]; then
        read -r -p "Install them now with sudo apt-get? [Y/n] " answer
        [[ "$answer" =~ ^[Nn] ]] && die "install them and run this again"
        sudo apt-get update
        sudo apt-get install -y "${need[@]}"
    else
        die "install them (sudo apt install ${need[*]}) and run this again"
    fi
fi
python3 -c 'import sys; sys.exit(sys.version_info < (3, 9))' || die "this needs Python 3.9 or newer"
cmake_version=$(cmake --version | sed -n '1s/[^0-9]*\([0-9][0-9.]*\).*/\1/p')
printf '3.21\n%s\n' "$cmake_version" | sort -V -C || die "this needs CMake 3.21 or newer (yours is $cmake_version)"

if [[ -z "$jobs" ]]; then
    mem_gb=$(awk '/MemAvailable/ {print int($2 / 1048576)}' /proc/meminfo)
    jobs=$(( mem_gb / 2 ))
    (( jobs > $(nproc) )) && jobs=$(nproc)
    (( jobs < 1 )) && jobs=1
fi

# zig 0.16.0 for the cross build, pinned
mkdir -p "$work/cache" "$work/tools"
zig="$work/tools/zig-x86_64-linux-0.16.0/zig"
if [[ ! -x "$zig" ]]; then
    tarball="$work/cache/zig-x86_64-linux-0.16.0.tar.xz"
    if [[ ! -f "$tarball" ]]; then
        say "Fetching zig 0.16.0 ..."
        curl --fail --location --retry 3 -o "$tarball.part" https://ziglang.org/download/0.16.0/zig-x86_64-linux-0.16.0.tar.xz
        mv "$tarball.part" "$tarball"
    fi
    echo "70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00  $tarball" | sha256sum --check --quiet \
        || { rm -f "$tarball"; die "SHA-256 mismatch: zig"; }
    tar -xJf "$tarball" -C "$work/tools"
fi

# ---- the source ------------------------------------------------------------------
if [[ -f "$here/sotc-vr-source.tar.gz" ]]; then
    revision="$(cat "$here/SOURCE-REVISION")"
    src="$work/src"
    if [[ "$(cat "$src/.sotc-vr-revision" 2>/dev/null)" != "$revision" ]]; then
        say "Unpacking the source ($revision) ..."
        rm -rf "$src"
        mkdir -p "$src"
        tar -xzf "$here/sotc-vr-source.tar.gz" -C "$src"
        printf '%s\n' "$revision" > "$src/.sotc-vr-revision"
    fi
    export SOTC_SOURCE_REVISION="$revision" SOTC_SOURCE_STATE=release
elif [[ -f "$here/../build.sh" && -f "$here/../../../celosia" ]]; then
    src="$(cd "$here/../../.." && pwd)"   # run from a checkout of the repo
else
    die "no sotc-vr-source.tar.gz next to this script"
fi
installer="$here/install-sotc-vr.sh"
[[ -f "$installer" ]] || installer="$src/tools/steam_frame/release/install-sotc-vr.sh"

# ---- the disc ----------------------------------------------------------------------
export CELOSIA_DISC="$disc" CELOSIA_BUILD="$host" CELOSIA_JOBS="$jobs"
export CELOSIA_CMAKE_ARGS="-DPS2X_ENABLE_FFMPEG=OFF -DPS2X_ENABLE_LTO=OFF"
if [[ ! -f "$disc/SCUS_974.72" ]]; then
    say "Extracting your disc to $disc ..."
    (cd "$work" && "$src/celosia" extract "$iso")
fi
if [[ "$(sha256sum "$disc/SCUS_974.72" | cut -d' ' -f1)" != d16ad76ba8cdf87695d94b1316d51c1f248959ec0749814c31bb7a2d55d9a2e1 ]]; then
    printf 'Heads up: SCUS_974.72 doesn'\''t match the USA disc'\''s. The game only runs the USA release, SCUS-97472.\n'
fi

# ---- the game's code, recompiled on this PC ---------------------------------------------
if [[ -n "$(find "$host/runner" -maxdepth 1 -name '*.cpp' -print -quit 2>/dev/null)" &&
      -n "$(find "$host/vu1rec" -maxdepth 1 -name '*.cpp' -print -quit 2>/dev/null)" ]]; then
    say "Reusing the recompiled game in $host"
else
    [[ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]] \
        || die "the recompile runs the game for a few seconds, so it needs a display (WSL on Windows 11 has one; on Linux run this from your desktop)"
    say "Recompiling the game from your disc with $jobs jobs (this is the long part: about 80 minutes on an i9-9900K) ..."
    (cd "$work" && "$src/celosia" setup)
fi

# ---- the Frame build -----------------------------------------------------------------
# The OpenXR loader and glslang come prebuilt in this download, made with the same pins; build.sh
# builds them itself when they aren't there.
if [[ -d "$here/prebuilt" ]]; then
    [[ -f "$work/openxr/lib/libopenxr_loader.so.1.1.63" ]] || { mkdir -p "$work/openxr"; cp -a "$here/prebuilt/openxr/." "$work/openxr/"; }
    [[ -f "$work/glslang/lib/libglslang.a" ]] || { mkdir -p "$work/glslang"; cp -a "$here/prebuilt/glslang/." "$work/glslang/"; }
fi
say "Building for the Frame with $jobs jobs (about 25 minutes the first time) ..."
SOTC_ZIG="$zig" SOTC_FRAME_JOBS="$jobs" bash "$src/tools/steam_frame/build.sh" "$work"
package="$work/package/SotCFrame"
[[ -f "$package/celosia" ]] || die "the build didn't make a package"

# ---- install -------------------------------------------------------------------------
if [[ -n "$frame" ]]; then
    say "Installing on $frame ..."
    bash "$installer" --frame "$frame" --package "$package" --disc "$disc"
else
    cat <<EOF

Built: $package
To put it on your Frame:
    bash "$installer" --frame steamos@<your headset> --package "$package" --disc "$disc"
EOF
fi
