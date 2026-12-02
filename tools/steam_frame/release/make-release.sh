#!/usr/bin/env bash
# Puts the Steam Frame release together: the install ZIP (the source at one commit, the build and
# install scripts, and the prebuilt OpenXR loader and glslang), SHA256SUMS and RELEASE-METADATA.json.
#
#   tools/steam_frame/release/make-release.sh VERSION OUT_DIR [PREBUILT_WORK_DIR]
#
# PREBUILT_WORK_DIR is a build.sh work folder whose openxr/ and glslang/ go in as prebuilt/ (they're
# built from the pinned Khronos sources with the same toolchain). Without it the ZIP has none, and
# build-sotc-vr.sh builds them on the player's PC.
#
# Nothing from the disc goes in: no extracted files, no recompiled code, no package. The source is
# `git archive` of HEAD, so commit first.
set -euo pipefail

version="${1:?version, like 0.1.0}"
out="${2:?output folder}"
prebuilt="${3:-}"
src="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)"
here="$src/tools/steam_frame/release"
name="SotCVR-v$version-SteamFrame"
revision="$(git -C "$src" rev-parse HEAD)"
[[ -z "$(git -C "$src" status --porcelain)" ]] || echo "note: the worktree has changes; the ZIP has HEAD ($revision) only" >&2

mkdir -p "$out"
out="$(cd "$out" && pwd)"
stage="$out/$name"
rm -rf "$stage"
mkdir -p "$stage/steam"
git -C "$src" archive --format=tar HEAD | gzip -n -9 > "$stage/sotc-vr-source.tar.gz"
printf '%s\n' "$revision" > "$stage/SOURCE-REVISION"
cp "$here/build-sotc-vr.sh" "$here/install-sotc-vr.sh" "$stage/"
cp "$here/steam/steam_shortcut.py" "$stage/steam/"
cp "$src/LICENSE" "$stage/LICENSE.txt"
sed -e "s/@VERSION@/$version/g" -e "s/@REVISION@/$revision/g" "$here/README.txt.in" > "$stage/README.txt"
if [[ -n "$prebuilt" ]]; then
    mkdir -p "$stage/prebuilt/openxr/lib" "$stage/prebuilt/glslang"
    cp -L "$prebuilt/openxr/lib/libopenxr_loader.so.1.1.63" "$stage/prebuilt/openxr/lib/"
    cp "$src/PS2Recomp/ps2xRuntime/thirdparty/openxr/LICENSE" "$stage/prebuilt/openxr/LICENSE"
    cp -a "$prebuilt/glslang/include" "$prebuilt/glslang/lib" "$stage/prebuilt/glslang/"
    if [[ -f "$prebuilt/glslang/LICENSE.txt" ]]; then
        cp "$prebuilt/glslang/LICENSE.txt" "$stage/prebuilt/glslang/"
    else
        cp "$prebuilt/glslang-src/LICENSE.txt" "$stage/prebuilt/glslang/"
    fi
fi
chmod +x "$stage/build-sotc-vr.sh" "$stage/install-sotc-vr.sh"

# A ZIP with fixed dates and Unix modes (so the scripts stay executable once unzipped).
python3 - "$out" "$name" <<'EOF'
import os, sys, zipfile
out, name = sys.argv[1], sys.argv[2]
zpath = os.path.join(out, name + "-install.zip")
with zipfile.ZipFile(zpath + ".part", "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for root, dirs, files in os.walk(os.path.join(out, name)):
        dirs.sort()
        for f in sorted(files):
            full = os.path.join(root, f)
            info = zipfile.ZipInfo(os.path.relpath(full, out), (2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = (0o100755 if os.access(full, os.X_OK) else 0o100644) << 16
            z.writestr(info, open(full, "rb").read())
os.replace(zpath + ".part", zpath)
EOF
rm -rf "$stage"

zip="$name-install.zip"
(cd "$out" && sha256sum "$zip" > SHA256SUMS)
python3 - "$out" "$version" "$revision" "$zip" <<'EOF'
import hashlib, json, os, sys
out, version, revision, zip_name = sys.argv[1:]
meta = {
    "name": "Shadow of the Colossus VR",
    "version": version,
    "source_commit": revision,
    "zip_sha256": hashlib.sha256(open(os.path.join(out, zip_name), "rb").read()).hexdigest(),
    "contents": "source, build and install scripts, prebuilt OpenXR loader and glslang; no game code or data",
    "game": "Shadow of the Colossus, USA (SCUS-97472), from the player's own disc",
    "target": "Valve Steam Frame (Linux arm64, Steam Linux Runtime 4, OpenXR)",
}
json.dump(meta, open(os.path.join(out, "RELEASE-METADATA.json"), "w"), indent=2)
open(os.path.join(out, "RELEASE-METADATA.json"), "a").write("\n")
EOF
ls -la "$out"
