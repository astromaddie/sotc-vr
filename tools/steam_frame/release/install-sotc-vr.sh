#!/usr/bin/env bash
# Installs Shadow of the Colossus VR on a Steam Frame as two ordinary Steam library entries,
# "Shadow of the Colossus VR" and the flat "Shadow of the Colossus".
#
#   bash install-sotc-vr.sh [--package DIR] [--disc DIR]
#                         on the Frame itself (Desktop Mode terminal or SSH)
#   bash install-sotc-vr.sh --frame steamos@frame.local [--package DIR] [--disc DIR]
#                         from a computer that can SSH to the Frame: copies the package (and your
#                         extracted disc, if you give it) over and runs the install there
#   bash install-sotc-vr.sh [--frame ...] --uninstall
#                         takes both library entries and their folders in ~/Games away again
#                         (your saves, settings and disc stay)
#
#   --package DIR   the SotC package build-sotc-vr.sh made (default: the SotC folder next to this)
#   --disc DIR      your extracted disc (the folder with SCUS_974.72 in it)
#
# What it does on the Frame:
#   - puts the game in ~/Games/SotC and ~/Games/SotCVR (running it again upgrades both in place;
#     the second is hard links to the first, so it takes no extra space)
#   - copies your extracted disc to ~/.local/share/SotC/disc, which both entries play from
#   - adds both to the Steam library, run in Steam Linux Runtime 4 (arm64), the VR one at 72 Hz.
#     Steam restarts once for this, so don't run it while you're playing.
#
# Nothing from the game is in the package. It reads your extracted disc when it runs.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# The flat folder's name must not end in VR, and the VR one is the same name with VR on the end:
# the launcher turns stereo on from the folder's name, and the VR title plays from the flat one's disc.
folder="${SOTC_FOLDER:-SotC}"
name="${SOTC_NAME:-Shadow of the Colossus}"
vr_folder="${folder}VR"
vr_name="$name VR"
install_dir="$HOME/Games/$folder"
vr_install_dir="$HOME/Games/$vr_folder"
play_dir="$HOME/.local/share/$folder"
steam_root="$HOME/.local/share/Steam"
compat=SteamLinuxRuntime_4-arm64
# SHA-256 of SCUS_974.72 from the USA disc (SCUS-97472)
boot_sha256="d16ad76ba8cdf87695d94b1316d51c1f248959ec0749814c31bb7a2d55d9a2e1"

say() { printf '%s\n' "$*"; }
die() { printf 'install-sotc-vr: %s\n' "$*" >&2; exit 1; }

check_disc() {
    [[ -f "$1/SCUS_974.72" ]] || die "there's no SCUS_974.72 in $1: --disc wants the extracted disc folder"
    if [[ "$(sha256sum "$1/SCUS_974.72" | cut -d' ' -f1)" == "$boot_sha256" ]]; then
        say "It's the USA disc (SCUS-97472)."
    else
        say "Heads up: that SCUS_974.72 doesn't match the USA disc's. The game only runs the USA release, SCUS-97472."
    fi
}

package="$here/SotC"
disc=""
mode="install"
target=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --frame) target="${2:-}"; [[ -n "$target" ]] || die "--frame needs the Frame's SSH address, like steamos@frame.local"; shift 2 ;;
        --package) package="${2:-}"; [[ -d "$package" ]] || die "--package needs the package folder"; shift 2 ;;
        --disc) disc="${2:-}"; [[ -d "$disc" ]] || die "--disc needs your extracted disc folder, and $disc isn't one"; shift 2 ;;
        --uninstall) mode="uninstall"; shift ;;
        -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
        *) die "I don't know $1 (try --help)" ;;
    esac
done
package="$(cd "$package" 2>/dev/null && pwd || echo "$package")"

# ---- from a computer: run it on the Frame ------------------------------------
if [[ -n "$target" ]]; then
    command -v rsync >/dev/null || die "this needs rsync on this computer (sudo apt install rsync)"
    tty=(-n)
    [[ -t 0 ]] && tty=(-t)
    tmp=".cache/sotc-vr-install"
    args=""
    ssh -n "$target" "rm -rf $tmp && mkdir -p $tmp"
    say "Copying the installer to $target ..."
    rsync -a "$here/install-sotc-vr.sh" "$here/steam" "$target:$tmp/"
    if [[ "$mode" == "install" ]]; then
        [[ -f "$package/celosia" && -f "$package/BUILD-METADATA.json" ]] || die "no SotC package in $package"
        say "Copying the game (about 200 MB) ..."
        rsync -a "$package/" "$target:$tmp/SotC/"
        if [[ -n "$disc" ]]; then
            check_disc "$disc"
            say "Copying your extracted disc (2.5 GB the first time; later runs only copy what changed) ..."
            ssh -n "$target" "mkdir -p '.local/share/$folder/disc'"
            rsync -a --info=progress2 "$disc/" "$target:.local/share/$folder/disc/"
        fi
    else
        args="--uninstall"
    fi
    status=0
    ssh "${tty[@]}" "$target" "SOTC_FOLDER=$(printf %q "$folder") SOTC_NAME=$(printf %q "$name") bash $tmp/install-sotc-vr.sh $args" || status=$?
    ssh -n "$target" "rm -rf $tmp"
    exit $status
fi

[[ "$(uname -m)" == "aarch64" && -d "$steam_root" ]] \
    || die "run this on the Steam Frame (or use --frame steamos@<your Frame> from a computer)"
[[ "$folder" != *VR ]] || die "the flat folder's name can't end in VR"

game_running() { pgrep -f '[r]eaper SteamLaunch' >/dev/null 2>&1; }

# Steam reads its shortcuts only when it starts, so it's stopped once for both entries.
steam_was_service=0
steam_stopped=0
stop_steam() {
    pgrep -x steam >/dev/null 2>&1 || return 0
    say "Stopping Steam for a moment ..."
    if systemctl --user is-active -q steam.service; then
        steam_was_service=1
        systemctl --user stop steam.service
    else
        steam -shutdown >/dev/null 2>&1 || true
    fi
    for _ in $(seq 1 60); do
        pgrep -x steam >/dev/null 2>&1 || { steam_stopped=1; return 0; }
        sleep 1
    done
    die "Steam didn't stop"
}
start_steam() {
    [[ "$steam_stopped" == 1 ]] || return 0
    steam_stopped=0
    if [[ "$steam_was_service" == 1 ]]; then
        systemctl --user start steam.service && say "Steam started again."
    else
        say "Start Steam again to see the change."
    fi
}
trap start_steam EXIT

# ---- uninstall ---------------------------------------------------------------
if [[ "$mode" == "uninstall" ]]; then
    game_running && die "a game is running; quit it first (Steam restarts to drop the entries)"
    shortcut="$install_dir/steam/steam_shortcut.py"
    [[ -f "$shortcut" ]] || shortcut="$here/steam/steam_shortcut.py"
    stop_steam
    python3 "$shortcut" remove "$vr_name" --keep-steam
    python3 "$shortcut" remove "$name" --keep-steam
    start_steam
    rm -rf "$install_dir" "$vr_install_dir"
    say "Shadow of the Colossus is gone from the library. Your saves, settings and disc are still in"
    say "$play_dir and $HOME/.local/share/$vr_folder."
    exit 0
fi

[[ -f "$package/celosia" && -f "$package/BUILD-METADATA.json" ]] || die "no SotC package in $package"
game_running && die "a game is running; quit it first (Steam restarts once during the install)"
[[ -d "$steam_root/steamapps/common/$compat" ]] \
    || say "Heads up: Steam Linux Runtime 4 (arm64) isn't in steamapps/common yet. Steam fetches it the first time you start the game."

# ---- files -------------------------------------------------------------------
say "Installing to $install_dir and $vr_install_dir ..."
mkdir -p "$HOME/Games"
rm -rf "$install_dir.new"
cp -r "$package" "$install_dir.new"
mkdir -p "$install_dir.new/steam"
cp "$here/steam/steam_shortcut.py" "$install_dir.new/steam/"
chmod +x "$install_dir.new/celosia" "$install_dir.new/LAUNCH-STEAM-FRAME.sh"
(cd "$install_dir.new" && python3 - <<'EOF'
import hashlib, json, sys
m = json.load(open("BUILD-METADATA.json"))
bad = [f for f, h in m["files"].items() if hashlib.sha256(open(f, "rb").read()).hexdigest() != h]
if bad:
    sys.exit("these files didn't copy right: " + ", ".join(bad))
print("Checked %d files." % len(m["files"]))
EOF
)
rm -rf "$install_dir" "$vr_install_dir"
mv "$install_dir.new" "$install_dir"
cp -al "$install_dir" "$vr_install_dir"

# ---- the play folder: your disc, saves and settings ------------------------------
mkdir -p "$play_dir"
if [[ -n "$disc" ]]; then
    check_disc "$disc"
    if [[ "$(readlink -f "$disc")" != "$(readlink -f "$play_dir/disc")" ]]; then
        say "Copying your extracted disc ..."
        mkdir -p "$play_dir/disc"
        cp -a "$disc/." "$play_dir/disc/"
    fi
fi

# ---- the library entries ---------------------------------------------------------
shortcut="$install_dir/steam/steam_shortcut.py"
# Both entries there already with the app ids these folders give (an upgrade): Steam needn't stop.
expected() { python3 -c 'import binascii,sys; print((binascii.crc32(("\"%s\"" % sys.argv[1] + sys.argv[2]).encode()) & 0xFFFFFFFF) | 0x80000000)' "$1" "$2"; }
if [[ "$(python3 "$shortcut" appid "$name" 2>/dev/null)" == "$(expected "$install_dir/LAUNCH-STEAM-FRAME.sh" "$name")" &&
      "$(python3 "$shortcut" appid "$vr_name" 2>/dev/null)" == "$(expected "$vr_install_dir/LAUNCH-STEAM-FRAME.sh" "$vr_name")" ]]; then
    say "$vr_name and $name are in the Steam library already."
else
    say "Adding $vr_name and $name to the Steam library (Steam restarts for a moment) ..."
    stop_steam
fi
python3 "$shortcut" add "$name" "$install_dir/LAUNCH-STEAM-FRAME.sh" "$install_dir" --compat "$compat" --keep-steam
python3 "$shortcut" add "$vr_name" "$vr_install_dir/LAUNCH-STEAM-FRAME.sh" "$vr_install_dir" --compat "$compat" \
    --refresh 72 --keep-steam
start_steam

say ""
say "Done. Start $vr_name (or $name, on a flat screen) from your Steam library."
if [[ -f "$play_dir/disc/SCUS_974.72" ]]; then
    say "Your disc is in place."
else
    cat <<EOF

One more thing: the game needs your extracted disc (Shadow of the Colossus, USA, SCUS-97472) in

    $play_dir/disc

so that SCUS_974.72 is right inside it. build-sotc-vr.sh copies it there for you, or run this
again with --disc /path/to/the/extracted/disc.
EOF
fi
say ""
say "Saves, settings and logs: $HOME/.local/share/$vr_folder (VR) and $play_dir (flat)"
