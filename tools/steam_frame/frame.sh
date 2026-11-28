#!/usr/bin/env bash
# Install and drive celosia (Shadow of the Colossus) on the Steam Frame over SSH, following the shared-Frame protocol
# (steam-frame-porting, sharing-frame.md): book it, check nothing else is running, stop only our own process,
# release after. Adapted from the God Hand port's tools/steam_frame/frame.sh.
#
#   frame.sh install PACKAGE_DIR    claim, copy, register the Steam shortcut, hash-check, release
#   frame.sh disc DISC_DIR          copy your extracted disc (./celosia extract) to the play folder's disc/ (once; no
#                                   booking: nothing is launched)
#   frame.sh claim [MINUTES]        book the Frame for a run (default 20)
#   frame.sh start                  launch through Steam with a one-shot diag.env: screenshots every
#                                   FRAME_SHOT_SECONDS (default 10) into the test folder, stop after
#                                   FRAME_RUN_SECONDS (default 300), FRAME_INPUT_SCRIPT as PS2X_INPUT_SCRIPT
#   frame.sh pad STEP ...           scripted controller input: a virtual gamepad through uinput (vpad.c)
#   frame.sh sample SECONDS         per-thread CPU (top -H), CPU placement, audio streams and the log so far
#   frame.sh shots                  fetch the screenshots so far
#   frame.sh alive                  exit 0 while our game runs
#   frame.sh stop                   stop our game, fetch the log and screenshots, clean the test files
#   frame.sh release                give the booking back
#
# Everything after claim checks the booking is still ours first. The play folder is ~/.local/share/SotCFrame
# (celosia_settings.cfg, memcards/, logs/, disc/); the test files live in its test/ folder.
#
# FRAME_HOST (default frame), FRAME_LOCK (default ~/.local/bin/frame-lock.sh), FRAME_SESSION (booking name),
# FRAME_PURPOSE, FRAME_OUT (default ./frame-run), FRAME_TOOLS (where build.sh put vpad, ~/build/sotc-frame),
# FRAME_DIAG_EXTRA (more diag.env lines), FRAME_TITLE (default SotCFrame).
set -euo pipefail

host="${FRAME_HOST:-frame}"
lock="${FRAME_LOCK:-$HOME/.local/bin/frame-lock.sh}"
me="${FRAME_SESSION:-sotc-frame}"
purpose="${FRAME_PURPOSE:-SotC Frame port (flat): install and unattended run}"
title="${FRAME_TITLE:-SotCFrame}"
dir="/home/steamos/devkit-game/$title"
state=".local/share/$title"
test="$state/test"
binary="[d]evkit-game/$title/celosia"
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
out="${FRAME_OUT:-$PWD/frame-run}"
tools="${FRAME_TOOLS:-$HOME/build/sotc-frame}"
# vpad's mapping line for GLFW (see vpad.c).
vpad_mapping="03000000091200000100000001000000,SotC test pad (vpad),a:b0,b:b1,x:b3,y:b2,leftshoulder:b4,rightshoulder:b5,back:b6,start:b7,guide:b8,leftstick:b9,rightstick:b10,leftx:a0,lefty:a1,lefttrigger:a2,rightx:a3,righty:a4,righttrigger:a5,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,platform:Linux,"

remote() { ssh -n -o ConnectTimeout=10 "$host" "$@"; }

claim() {
    local result
    if ! result=$("$lock" claim "$me" "$purpose" "${1:-20}"); then
        printf '%s\n' "$result" >&2
        exit 1
    fi
    case "$result" in
        "CLAIMED by $me for"*) printf '%s\n' "$result" ;;
        *) printf '%s\n' "$result" >&2; exit 1 ;;
    esac
}

ours() {
    local status
    status=$("$lock" status)
    case "$status" in
        "HELD by $me for"*) ;;
        *) echo "the Frame isn't booked by $me: $status" >&2; exit 1 ;;
    esac
}

guard() {
    # Exit non-zero if any other title or VR app is running.
    local busy
    busy=$(remote "ps -eo args | grep -E '[S]teamLaunch|[t]respasser-frame|[l]epton-steamlaunch|[d]evkit-game/|[S]M3DL|[G]HR|[G]odHand|[S]otC' | grep -v 'devkit-game/$title/' | grep -v '^/usr/bin/pacman' || true")
    if [[ -n "$busy" ]]; then
        echo "Something else is running on the Frame:" >&2
        printf '%s\n' "$busy" >&2
        return 1
    fi
}

appid() {
    ssh -o ConnectTimeout=10 "$host" "python3 - $title" < "$here/frame_appid.py"
}

pid_of() {
    remote "pgrep -f '^/home/steamos/$binary' | head -1"
}

stop_own() {
    local pids
    pids=$(remote "pgrep -f '$binary' || true" | tr '\n' ' ')
    if [[ -n "${pids// /}" ]]; then
        remote "kill $pids; sleep 3; pgrep -f '$binary' >/dev/null && kill -9 $pids || true"
        echo "stopped our own process: $pids"
    fi
}

case "${1:-}" in
install)
    package="${2:?package dir}"
    [[ -f "$package/celosia" && -f "$package/BUILD-METADATA.json" ]] || { echo "not a package: $package" >&2; exit 2; }
    claim 15
    trap '"$lock" release "$me"' EXIT INT TERM
    guard
    remote "pgrep -f '$binary'" && { echo "our game is still running" >&2; exit 1; }
    rsync -a --delete "$package/" "$host:$dir/"
    if ! appid >/dev/null 2>&1; then
        parms=$(printf '{"gameid":"%s","directory":"%s","force_appid":"","argv":["LAUNCH-STEAM-FRAME.sh"],"env":{},"settings":{"steam_play":"0","compat_tool":"SteamLinuxRuntime_4-arm64"},"lepton_args":""}' "$title" "$dir")
        remote "python3 ~/devkit-utils/steam-client-create-shortcut --parms '$parms'"
    fi
    read -r id gameid < <(appid)
    echo "app id $id (game id $gameid)"
    remote "cd $dir && python3 -c 'import hashlib,json;m=json.load(open(\"BUILD-METADATA.json\"));bad=[f for f,h in m[\"files\"].items() if hashlib.sha256(open(f,\"rb\").read()).hexdigest()!=h];print(\"installed copy:\", \"ok\" if not bad else bad, len(m[\"files\"]), \"files\", m[\"source_revision\"][:12], m[\"source_state\"])'"
    ;;
disc)
    disc="${2:?extracted disc folder (SCUS_974.72, the XFFs, NICO.DAT...)}"
    [[ -f "$disc/SCUS_974.72" ]] || { echo "no SCUS_974.72 in $disc" >&2; exit 2; }
    remote "mkdir -p ~/$state/disc"
    rsync -a --info=progress2 "$disc/" "$host:$state/disc/"
    remote "cd ~/$state/disc && ls -la && sha256sum SCUS_974.72"
    ;;
claim)
    claim "${2:-20}"
    ;;
start)
    ours
    guard
    remote "pgrep -f '$binary'" && { echo "our previous run is still alive" >&2; exit 1; }
    # (the VR title, SotCFrameVR, falls back to the flat title's disc: LAUNCH-STEAM-FRAME.sh)
    remote "test -f ~/$state/disc/SCUS_974.72 || test -f ~/.local/share/${title%VR}/disc/SCUS_974.72" ||
        { echo "no disc on the Frame: frame.sh disc DIR first" >&2; exit 1; }
    remote "rm -rf ~/$test && mkdir -p ~/$test/shots"
    [[ -f "$tools/vpad" ]] && scp -q "$tools/vpad" "$host:$test/vpad"
    # One-shot: the launcher sources this and deletes it. Values go in single quotes (the input script has ; and :).
    {
        printf "export SOTC_RUN_SECONDS='%s'\n" "${FRAME_RUN_SECONDS:-300}"
        printf "export PS2X_SNAPSHOT_DIR=\"\$HOME/%s/shots\"\n" "$test"
        printf "export PS2X_SNAPSHOT_SECONDS='%s'\n" "${FRAME_SHOT_SECONDS:-10}"
        printf "export PS2X_STATS=1\n"
        printf "export PS2X_GAMEPAD_MAPPING='%s'\n" "$vpad_mapping"
        [[ -n "${FRAME_INPUT_SCRIPT:-}" ]] && printf "export PS2X_INPUT_SCRIPT='%s'\n" "$FRAME_INPUT_SCRIPT"
        [[ -n "${FRAME_DIAG_EXTRA:-}" ]] && printf '%s\n' "$FRAME_DIAG_EXTRA"
        true
    } | ssh -o ConnectTimeout=10 "$host" "cat > ~/$state/diag.env"
    read -r id gameid < <(appid)
    remote "printf 'steam://rungameid/%s\n' $gameid > ~/.steam/steam.pipe"
    for _ in $(seq 1 30); do
        sleep 2
        remote "test -f ~/$state/diag.env" || break
    done
    if remote "test -f ~/$state/diag.env"; then
        remote "rm -f ~/$state/diag.env"
        echo "the launcher never read diag.env: the launch didn't start" >&2
        exit 1
    fi
    echo "launched $title ($id)"
    ;;
pad)
    ours
    shift
    remote "pgrep -f '$binary' >/dev/null" || { echo "the game isn't running" >&2; exit 1; }
    remote "~/$test/vpad $*"
    ;;
alive)
    remote "pgrep -f '$binary' >/dev/null"
    ;;
sample)
    ours
    seconds="${2:-10}"
    mkdir -p "$out"
    pid=$(pid_of)
    [[ -n "$pid" ]] || { echo "the game isn't running" >&2; exit 1; }
    remote "top -H -b -d $seconds -n 2 -p $pid | awk '/^top -/{n++} n==2' | head -45" > "$out/threads.txt"
    remote "grep -E 'VmRSS|Threads' /proc/$pid/status; cat /proc/$pid/task/*/stat | awk '{print \$39}' | sort | uniq -c; taskset -pc $pid" > "$out/placement.txt" || true
    remote "pactl list sink-inputs | grep -E 'Sink Input|application.name|application.process.binary|Corked|Mute|Volume: front' ; pactl get-sink-mute @DEFAULT_SINK@; pactl get-sink-mute frame-speaker-eq-sink" > "$out/audio.txt" 2>&1 || true
    scp -q "$host:$state/logs/run.log" "$out/run.log" || true
    cat "$out/threads.txt"
    ;;
shots)
    ours
    mkdir -p "$out/shots"
    rsync -a "$host:$test/shots/" "$out/shots/"
    ls "$out/shots" | tail -5
    ;;
stop)
    ours
    stop_own || true
    mkdir -p "$out/shots"
    scp -q "$host:$state/logs/run.log" "$out/run.log" || true
    rsync -a "$host:$test/shots/" "$out/shots/" 2>/dev/null || true
    remote "rm -rf ~/$test ~/$state/diag.env"
    echo "log: $out/run.log"
    ;;
release)
    "$lock" release "$me"
    ;;
*)
    sed -n '2,25p' "$0"
    exit 2
    ;;
esac
