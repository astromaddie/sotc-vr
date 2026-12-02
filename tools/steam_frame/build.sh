#!/usr/bin/env bash
# Cross-build celosia for the Steam Frame (Linux AArch64) from an x86-64 Linux host (WSL2 Ubuntu works), check the ELF
# and put the package folder together. docs/STEAM_FRAME.md has the whole path.
#
#   tools/steam_frame/build.sh [work-dir]          default ~/build/sotc-frame
#
# The game code has to be generated first, on the same x86-64 host: ./celosia setup with CELOSIA_BUILD=<work>/host
# (it recompiles the boot ELF, captures the three code modules by running the game, recompiles them and the VU1
# microcode). Only the CMake build here is cross-compiled, with zig (0.16, on PATH or SOTC_ZIG) for
# aarch64-linux-gnu.2.31 and the Steam Runtime sniper ARM64 sysroot's headers (tools/steam_frame/linux-arm64-frame.cmake).
# The FetchContent sources come from the host build when it has them, so nothing is downloaded twice.
#
# Needs cmake 3.21+, ninja, python3, curl, aarch64-linux-gnu-readelf (or llvm-readelf).
#
# The package holds nothing from the disc: the game reads its extracted files at run time. Never put the disc, or
# anything made from it (the recompiled code, captures, dumps), into the package or the repository.
set -euo pipefail

src="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
work="${1:-${SOTC_FRAME_WORK:-$HOME/build/sotc-frame}}"
jobs="${SOTC_FRAME_JOBS:-12}"
mkdir -p -- "$work/cache"
work="$(cd -- "$work" && pwd)"
cache="$work/cache"
host="$work/host"
build="$work/frame"
title=SotCFrame

[[ -n "$(find "$host/runner" -maxdepth 1 -name '*.cpp' -print -quit 2>/dev/null)" ]] || {
    echo "no recompiled game code in $host/runner: run ./celosia setup with CELOSIA_BUILD=$host first" >&2; exit 2; }

if [[ -n "${SOTC_ZIG:-}" ]]; then
    export PATH="$(dirname -- "$SOTC_ZIG"):$PATH"
fi
command -v zig >/dev/null || { echo "zig 0.16 is not on PATH (or set SOTC_ZIG)" >&2; exit 2; }

sysroot_url="https://repo.steampowered.com/steamrt-images-sniper/snapshots/3.0.20260415.224995/com.valvesoftware.SteamRuntime.Sdk-arm64-sniper-sysroot.tar.gz"
sysroot_sha="8e162d235aeb1e6d283ab028e2c7b933061abc1d59830829c9e311cc73b3dd20"
if [[ ! -f "$cache/sniper-arm64-sysroot.tar.gz" ]]; then
    curl --fail --location --retry 3 --output "$cache/sniper-arm64-sysroot.tar.gz.part" "$sysroot_url"
    mv -- "$cache/sniper-arm64-sysroot.tar.gz.part" "$cache/sniper-arm64-sysroot.tar.gz"
fi
sysroot="$work/sysroot"
if [[ ! -f "$sysroot/.sha256" || "$(cat -- "$sysroot/.sha256")" != "$sysroot_sha" ]]; then
    echo "$sysroot_sha  $cache/sniper-arm64-sysroot.tar.gz" | sha256sum --check --quiet ||
        { echo "SHA-256 mismatch: sysroot" >&2; exit 2; }
    rm -rf -- "$sysroot"
    mkdir -p -- "$sysroot"
    tar -xzf "$cache/sniper-arm64-sysroot.tar.gz" -C "$sysroot"
    python3 "$src/tools/steam_frame/prepare_sysroot.py" "$sysroot"
    printf '%s\n' "$sysroot_sha" > "$sysroot/.sha256"
fi
export SOTC_FRAME_SYSROOT="$sysroot"
export ZIG_GLOBAL_CACHE_DIR="$work/zig-cache" ZIG_LOCAL_CACHE_DIR="$work/zig-cache"

# The OpenXR loader for the VR title (SotCFrameVR is the same package): Khronos' loader from the pinned SDK, built as a
# shared library with the same toolchain and shipped in lib/ (the Steam Linux Runtime container has none on the library
# path). celosia opens it with dlopen only when SOTC_VR=1 (native_vr.cpp). The same pin as the God Hand port.
openxr_url="https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-1.1.63.tar.gz"
openxr_sha="5b8dac0608f49498fe8e95f562fe6bcf0bc781e561f137348a8c251d06a88b6f"
openxr_lib="$work/openxr/lib/libopenxr_loader.so.1.1.63"
if [[ ! -f "$openxr_lib" ]]; then
    if [[ ! -f "$cache/OpenXR-SDK-release-1.1.63.tar.gz" ]]; then
        curl --fail --location --retry 3 --output "$cache/OpenXR-SDK-release-1.1.63.tar.gz.part" "$openxr_url"
        mv -- "$cache/OpenXR-SDK-release-1.1.63.tar.gz.part" "$cache/OpenXR-SDK-release-1.1.63.tar.gz"
    fi
    echo "$openxr_sha  $cache/OpenXR-SDK-release-1.1.63.tar.gz" | sha256sum --check --quiet ||
        { echo "SHA-256 mismatch: OpenXR SDK" >&2; exit 2; }
    rm -rf -- "$work/openxr-src" "$work/openxr-build" "$work/openxr"
    mkdir -p -- "$work/openxr-src"
    tar -xzf "$cache/OpenXR-SDK-release-1.1.63.tar.gz" -C "$work/openxr-src" --strip-components=1
    cmake -S "$work/openxr-src" -B "$work/openxr-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        "-DCMAKE_TOOLCHAIN_FILE=$src/tools/steam_frame/linux-arm64-frame.cmake" -DDYNAMIC_LOADER=ON -DBUILD_TESTS=OFF \
        -DBUILD_API_LAYERS=OFF -DBUILD_WITH_WAYLAND_HEADERS=OFF -DBUILD_WITH_XCB_HEADERS=OFF \
        -DBUILD_WITH_SYSTEM_JSONCPP=OFF "-DCMAKE_INSTALL_PREFIX=$work/openxr" -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build "$work/openxr-build" --parallel "$jobs"
    cmake --install "$work/openxr-build"
fi
# glslang for the VR title's Vulkan renderer (SOTC_VK): the renderer's GLSL turned into SPIR-V in the game, static,
# built with the same toolchain (the sysroot's own glslang is built against libstdc++).
glslang_url="https://github.com/KhronosGroup/glslang/archive/refs/tags/15.1.0.tar.gz"
glslang_sha="4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc"
if [[ ! -f "$work/glslang/lib/libglslang.a" ]]; then
    if [[ ! -f "$cache/glslang-15.1.0.tar.gz" ]]; then
        curl --fail --location --retry 3 --output "$cache/glslang-15.1.0.tar.gz.part" "$glslang_url"
        mv -- "$cache/glslang-15.1.0.tar.gz.part" "$cache/glslang-15.1.0.tar.gz"
    fi
    echo "$glslang_sha  $cache/glslang-15.1.0.tar.gz" | sha256sum --check --quiet ||
        { echo "SHA-256 mismatch: glslang" >&2; exit 2; }
    rm -rf -- "$work/glslang-src" "$work/glslang-build" "$work/glslang"
    mkdir -p -- "$work/glslang-src"
    tar -xzf "$cache/glslang-15.1.0.tar.gz" -C "$work/glslang-src" --strip-components=1
    cmake -S "$work/glslang-src" -B "$work/glslang-build" -G Ninja -DCMAKE_BUILD_TYPE=Release         "-DCMAKE_TOOLCHAIN_FILE=$src/tools/steam_frame/linux-arm64-frame.cmake" -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF         -DENABLE_GLSLANG_BINARIES=OFF -DENABLE_HLSL=OFF -DBUILD_SHARED_LIBS=OFF -DENABLE_SPVREMAPPER=OFF         -DGLSLANG_ENABLE_INSTALL=ON "-DCMAKE_INSTALL_PREFIX=$work/glslang" -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build "$work/glslang-build" --parallel "$jobs"
    cmake --install "$work/glslang-build"
    cp -- "$work/glslang-src/LICENSE.txt" "$work/glslang/LICENSE.txt"
fi
deps=()
for name in raylib imgui rlimgui sse2neon; do
    [[ -d "$host/cmake/_deps/$name-src" ]] && deps+=("-DFETCHCONTENT_SOURCE_DIR_${name^^}=$host/cmake/_deps/$name-src")
done

# The same switches as ./celosia's configure, for AArch64: no recompiler (it ran on the host), no FFmpeg (SotC has no
# movies; the Vita build has it off too), no LTO (the whole recompiled game in one link is slow and memory hungry).
cmake -S "$src/PS2Recomp" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    "-DCMAKE_TOOLCHAIN_FILE=$src/tools/steam_frame/linux-arm64-frame.cmake" \
    -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_ANALYZER=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_FFMPEG=OFF -DPS2X_ENABLE_LTO=OFF -DPS2X_ENABLE_CCACHE=OFF \
    -DPS2X_ENABLE_SCCACHE=OFF -DCMAKE_EXE_LINKER_FLAGS= \
    "-DPS2X_RUNNER_DIRS=$host/runner;$host/vu1rec;$src/game/overrides" "-DPS2X_GLSLANG_DIR=$work/glslang" "${deps[@]}"
cmake --build "$build" --target ps2EntryRunner --parallel "$jobs"

package="$work/package/$title"
rm -rf -- "$package"
mkdir -p -- "$package/licenses"
# Debug info goes into $work/debug (for reading crash addresses), not the package.
strip=$(command -v aarch64-linux-gnu-strip || command -v llvm-strip || true)
objcopy=$(command -v aarch64-linux-gnu-objcopy || command -v llvm-objcopy || true)
mkdir -p -- "$work/debug"
cp -L -- "$build/ps2xRuntime/ps2EntryRunner" "$package/celosia"
if [[ -n "$strip" && -n "$objcopy" ]]; then
    "$objcopy" --only-keep-debug "$package/celosia" "$work/debug/celosia.debug"
    "$strip" --strip-debug "$package/celosia"
    "$objcopy" --add-gnu-debuglink="$work/debug/celosia.debug" "$package/celosia"
fi
mkdir -p -- "$package/lib"
cp -L -- "$openxr_lib" "$package/lib/libopenxr_loader.so.1"
[[ -n "$strip" ]] && "$strip" --strip-debug "$package/lib/libopenxr_loader.so.1"
cp -- "$src/tools/steam_frame/LAUNCH-STEAM-FRAME.sh" "$package/"
chmod +x "$package/LAUNCH-STEAM-FRAME.sh" "$package/celosia"
bash -n "$package/LAUNCH-STEAM-FRAME.sh"
cp -- "$src/LICENSE" "$package/licenses/celosia.txt"
cp -- "$src/PS2Recomp/ps2xRuntime/thirdparty/openxr/LICENSE" "$package/licenses/OpenXR.txt"
for f in "$work/glslang/LICENSE.txt" "$work/glslang-src/LICENSE.txt"; do
    [[ -f "$f" ]] && { cp -- "$f" "$package/licenses/glslang.txt"; break; }
done
[[ -f "$host/cmake/_deps/raylib-src/LICENSE" ]] && cp -- "$host/cmake/_deps/raylib-src/LICENSE" "$package/licenses/raylib.txt"
[[ -f "$host/cmake/_deps/imgui-src/LICENSE.txt" ]] && cp -- "$host/cmake/_deps/imgui-src/LICENSE.txt" "$package/licenses/imgui.txt"
[[ -f "$host/cmake/_deps/sse2neon-src/LICENSE" ]] && cp -- "$host/cmake/_deps/sse2neon-src/LICENSE" "$package/licenses/sse2neon.txt"

python3 "$src/tools/steam_frame/validate_elf.py" --sysroot "$sysroot" --output "$work/ELF-CHECK.json" \
    "celosia=$package/celosia" "libopenxr_loader.so.1=$package/lib/libopenxr_loader.so.1"
python3 "$src/tools/steam_frame/write_metadata.py" --source "$src" --package "$package" \
    --pin "sysroot=$sysroot_sha" --pin "zig=$(zig version)" --pin "openxr-sdk-1.1.63=$openxr_sha" --pin "glslang-15.1.0=$glslang_sha"
# The test tool frame.sh's scripted runs use (not part of the package): a controller through uinput (vpad).
"$src/tools/steam_frame/zig-cc" -O2 -o "$work/vpad" "$src/tools/steam_frame/vpad.c"
echo "Package: $package"
