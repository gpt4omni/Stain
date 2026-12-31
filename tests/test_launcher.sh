#!/usr/bin/env bash
# Exercise the launcher without using the network, native engine, or user's data.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
case $(uname -m) in
    aarch64|arm64) export PACKAGE_SUFFIX=-arm64 ;;
    x86_64|amd64) export PACKAGE_SUFFIX= ;;
    *) echo "Unsupported test host" >&2; exit 1 ;;
esac
export XDG_DATA_HOME="$tmp/data with spaces" HOME=$tmp
# Strip inherited Stain variables even when an old value is not valid UTF-8.
export STAIN_BOOT_TRACE=$'\xff' STAIN_JNI_TRACE=1 STAIN_METER=/wrong STAIN_RENDER_SCALE=62
export STAIN_FPS_TARGET=600 STAIN_ARROW_KEYS=game STAIN_RESOLUTION=logical STAIN_TRACE_FILE=/wrong
unset EXPECTED_SCALE EXPECTED_FPS EXPECTED_ARROWS EXPECTED_RESOLUTION EXPECTED_TRACE EXIT_BEFORE_SAMPLE HOLD_PROFILE
mkdir -p "$tmp"/{bin,build,packaging}
cp "$repo/bin/install" "$tmp/bin/"
cp "$repo"/packaging/{stain.desktop,stain-meter.desktop,stain.svg} "$tmp/packaging/"
cp "${1:-$repo/build/stain}" "$tmp/build/stain"
cd "$tmp"
printf 'raise SystemExit(13)\n' > build/packages.py
printf 'raise AssertionError("unexpected webview")\n' > build/webview.py
cp packaging/stain.svg build/launcher.svg
cat >build/launcher.py <<'TEST'
import pathlib, sys
assert sys.flags.isolated
assert sys.argv[1:] == [str(pathlib.Path(__file__).with_name("stain"))]
assert pathlib.Path(__file__).with_name("webview.py").is_file()
print("launcher")
TEST
cat >build/analyze.py <<'TEST'
import os, sys
assert sys.flags.isolated
assert sys.argv[1] == os.environ["XDG_DATA_HOME"] + "/stain/profiles"
print(*sys.argv[2:])
TEST
cat >build/stain-runtime <<'TEST'
#!/bin/bash
set -eu
root="$HOME/data with spaces/stain"
[[ ! -v STAIN_JNI_TRACE && ! -v STAIN_BOOT_TRACE ]]
[[ ${STAIN_RENDER_SCALE-unset} == "${EXPECTED_SCALE-unset}" ]]
[[ ${STAIN_RESOLUTION-unset} == "${EXPECTED_RESOLUTION-unset}" ]]
[[ ${STAIN_FPS_TARGET-unset} == "${EXPECTED_FPS-unset}" ]]
[[ ${STAIN_ARROW_KEYS-unset} == "${EXPECTED_ARROWS-unset}" ]]
if [[ -v EXPECTED_TRACE ]]; then
    [[ $STAIN_TRACE_FILE == "$root/profiles/"*.jsonl && ! -e $STAIN_TRACE_FILE ]]
    [[ -v STAIN_METER ]]
    touch "$STAIN_TRACE_FILE"
else
    [[ ! -v STAIN_TRACE_FILE ]]
fi
if [[ $1 == --assets ]]; then
    [[ $2 == "$root/packages$PACKAGE_SUFFIX/builds/123/base.apk" ]]
    exit 0
fi
[[ $1 == "--package" && $2 == "$root/packages$PACKAGE_SUFFIX/builds/123" && $3 == "--profile" ]]
if [[ ${5:-} == "--smoke" ]]; then
    [[ $# == 5 && $4 == "$root/smoke" && -d $4 ]]
    xdg="$4/xdg"
    [[ $STAIN_METER == "$4/frames.json" && ! -e $STAIN_METER ]]
    echo '{"phase":"startup"}' > "$STAIN_METER"
else
    [[ $# == 4 && $4 == "$root/player" ]]
    xdg=$root
    if [[ -v STAIN_METER ]]; then
        [[ $STAIN_METER == "$root/frames.json" && ! -e $STAIN_METER ]]
        if [[ -v EXIT_BEFORE_SAMPLE ]]; then exit 7; fi
        echo '{"phase":"menu"}' > "$STAIN_METER"
    fi
fi
[[ $XDG_DATA_HOME == "$xdg/data" && $XDG_CACHE_HOME == "$xdg/cache" ]]
[[ $XDG_CONFIG_HOME == "$xdg/config" && $XDG_STATE_HOME == "$xdg/state" ]]
if [[ -v HOLD_PROFILE ]]; then
    echo ready >&2
    read -r _
fi
echo started
TEST
# Exercise the installed symlink. The runtime and updater live next to its target.
bin/install --no-build >/dev/null
cd "$HOME/.local/bin"
[[ -L stain ]]
root="$XDG_DATA_HOME/stain"
[[ $(./stain --help) == *"stain report game"* ]]
[[ $(./stain --help) == *"reports persist after exit"* ]]
[[ $(./stain --help) == *"--scale N"* ]]
[[ $(./stain --help) == *"--resolution logical|native"* ]]
[[ $(./stain --help) == *"--arrows camera|game"* ]]
[[ $(./stain) == launcher && $(./stain launcher) == launcher ]]
[[ $(./stain analyze before after) == "before after" ]]
for bad in 24 101 75.5 "75 --other" 18446744073709551691; do
    if ./stain meter --scale "$bad" >output 2>message; then exit 1; else [[ $? == 2 ]]; fi
    [[ ! -s output ]]
    grep -q 'whole number from 25 to 100' message
done
if ./stain smoke --scale 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q 'stain play --scale 75' message
if ./stain play --arrows raw 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q 'camera or game' message
if ./stain play --resolution auto 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q 'logical or native' message
if ./stain smoke --resolution logical --resolution native 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q 'Use each option once' message
if ./stain report game 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No gameplay sample' message
if ./stain report unknown 2>message; then exit 1; else [[ $? == 2 ]]; fi
[[ ! -e $root ]]
packages="$root/packages$PACKAGE_SUFFIX"
dir="$packages/builds/123"
mkdir -p "$dir"
ln -s builds/123 "$packages/current"
date +%s%N | tr -d '\n' >"$root/last-check$PACKAGE_SUFFIX"
echo example >"$dir/base.apk"
echo example >"$dir/libroblox.so"
if ./stain doctor >/dev/null; then exit 1; fi
python3 - "$dir" <<'PY'
import os, sys
os.chdir(sys.argv[1])
with open("verified.txt", "w") as receipt:
    for f in ["base.apk", "libroblox.so"]:
        st = os.stat(f)
        print(f, st.st_size, st.st_mtime_ns, st.st_ino, file=receipt)
PY
./stain doctor >/dev/null
[[ $(./stain) == launcher ]]
[[ $(EXPECTED_FPS=2000 EXPECTED_SCALE=25 ./stain play --scale 25 --fps 2000) == started ]]
[[ $(EXPECTED_FPS=4000 ./stain play --fps 4000) == started ]]
[[ $(EXPECTED_FPS=240 EXPECTED_ARROWS=game EXPECTED_SCALE=75 ./stain play --scale 75 --fps 240 --arrows game) == started ]]
[[ $(./stain play --arrows camera) == started ]]
[[ $(EXPECTED_RESOLUTION=native ./stain play --resolution native) == started ]]
[[ $(EXPECTED_RESOLUTION=logical EXPECTED_SCALE=75 EXPECTED_FPS=240 EXPECTED_ARROWS=game \
    ./stain play --resolution logical --scale 75 --fps 240 --arrows game) == started ]]
[[ $(./stain play) == started ]]
[[ $(EXPECTED_SCALE=75 ./stain play --scale 75) == started ]]
[[ $(./stain play --scale 100) == started ]]
[[ ! -e "$root/frames.json" ]]
if ./stain play '1818&something' 2>/dev/null; then exit 1; fi

# A smoke run cannot create or replace player reports.
EXPECTED_SCALE=50 EXPECTED_RESOLUTION=logical ./stain smoke --scale 50 --resolution logical >/dev/null
[[ $(cat "$root/smoke/frames.json") == '{"phase":"startup"}' ]]
if ./stain report 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No frame sample' message

# Keep a real launcher process alive after exec. A rejected second launch
# must leave its reports intact, and the other profile remains available.
echo '{"phase":"menu"}' >"$root/frames.json"
for mode in play smoke; do
    coproc ACTIVE { HOLD_PROFILE=1 ./stain "$mode" 2>&1 >/dev/null; }
    pid=$ACTIVE_PID
    read -r -t 5 ready <&"${ACTIVE[0]}"
    [[ $ready == ready ]]
    if [[ $mode == play ]]; then
        blocked=meter
        ./stain smoke >/dev/null
        ./stain doctor >/dev/null
        ./stain assets
    else
        blocked=smoke
        ./stain play >/dev/null
    fi
    if timeout 5 ./stain "$blocked" >output 2>message; then exit 1; else [[ $? == 1 && ! -s output ]]; fi
    grep -q 'already using this profile' message
    [[ $(./stain report) == '{"phase":"menu"}' ]]
    [[ $(cat "$root/smoke/frames.json") == '{"phase":"startup"}' ]]
    echo done >&"${ACTIVE[1]}"
    wait "$pid"
    ./stain "$blocked" >/dev/null
done

# A failed join could leave an older game.json. Keep it but never display it.
old='{"phase":"game","frames":300}'
echo "$old" >"$root/game.json"
echo '{"phase":"joining","game_loaded":false,"join_status":"failed"}' >"$root/frames.json"
if ./stain report game >output 2>message; then exit 1; else [[ $? == 1 ]]; fi
[[ ! -s output && $(cat "$root/game.json") == "$old" ]]
grep -q 'join_status=failed' message
grep -q 'No gameplay sample' message
echo '{"phase":"joining","game_loaded":false}' >"$root/game.json"
if ./stain report game >output 2>message; then exit 1; else [[ $? == 1 ]]; fi
[[ ! -s output ]]

# A load callback can precede the first complete interval in the game.
rm "$root/game.json"
echo '{"phase":"joining","game_loaded":false,"join_status":"loaded","sample_current":false}' >"$root/frames.json"
if ./stain report game >output 2>message; then exit 1; else [[ $? == 1 ]]; fi
[[ ! -s output ]]
grep -q 'recorded a game load' message
grep -q 'wait for two frames' message

game='{"phase":"game","game_loaded":true,"frames":100,"fps":59.8}'
echo "$game" >"$root/game.json"
echo '{"phase":"joining","game_loaded":false,"join_status":"failed"}' >"$root/frames.json"
./stain report game >output 2>message
cmp output "$root/game.json"
grep -q 'join_status=failed' message
grep -q 'last confirmed gameplay sample' message
echo '{"phase":"joining","game_loaded":false,"join_status":"left"}' >"$root/frames.json"
./stain report game >output 2>message
cmp output "$root/game.json"
grep -q 'join_status=left' message
echo '{"phase":"game","game_loaded":true,"join_status":"loaded","sample_current":false}' >"$root/frames.json"
./stain report game >output 2>message
cmp output "$root/game.json"
grep -q 'sample_current=false' message
echo '{"phase":"menu","game_loaded":false,"join_status":"failed","join_outcome":"loaded"}' >"$root/frames.json"
./stain report game >output 2>message
cmp output "$root/game.json"
grep -q 'loaded, then exited' message

# The game loaded and ended while the latest timing window still covered joining.
echo '{"phase":"joining","game_loaded":false,"join_status":"left","join_outcome":"loaded","sample_current":false}' >"$root/frames.json"
./stain report game >output 2>message
cmp output "$root/game.json"
[[ $(cat output) == "$game" ]]
grep -q 'before a gameplay sample' message
grep -q 'last confirmed gameplay sample' message

# The latest game ended too quickly to replace an earlier game archive.
# Keep the JSON output consumable and report the mismatched attempt on stderr.
for saved in false true; do
    printf '{"phase":"menu","game_loaded":false,"join_status":"left","join_outcome":"loaded","sample_current":true,"join_saved":%s}\n' "$saved" >"$root/frames.json"
    ./stain report game >output 2>message
    cmp output "$root/game.json"
    if [[ $saved == true ]]; then
        [[ ! -s message ]]
    else
        grep -q 'no up-to-date saved timing sample' message
        grep -q 'last confirmed gameplay sample' message
    fi
    ./stain report >output 2>message
    cmp output "$root/frames.json"
    [[ ! -s message ]]
done

# Interrupt a new run before any interval completes. The old live report
# disappears, and the archived sample is identified on stderr only.
echo '{"phase":"game","game_loaded":true,"join_status":"loaded","sample_current":true}' >"$root/frames.json"
if EXIT_BEFORE_SAMPLE=1 ./stain meter >/dev/null; then exit 1; else [[ $? == 7 ]]; fi
[[ ! -e "$root/frames.json" ]]
if ./stain report >output 2>message; then exit 1; else [[ $? == 1 && ! -s output ]]; fi
./stain report game >output 2>message
cmp output "$root/game.json"
grep -q 'last confirmed gameplay sample' message
for latest in '' '{"phase":"menu","game_loaded":false,"join_status":"unknown","sample_current":true}' \
              '{"phase":"game","game_loaded":true,"join_status":"joining","sample_current":false}' \
              '{"phase":"joining","game_loaded":false,"join_status":"joining","sample_current":true}'; do
    printf '%s' "$latest" >"$root/frames.json"
    ./stain report game >output 2>message
    cmp output "$root/game.json"
    grep -q 'last confirmed gameplay sample' message
done

# Current samples, an ordinary leave, legacy reports and malformed data stay quiet.
for latest in '{"phase":"menu","game_loaded":false,"join_status":"left"}' \
              '{"phase":"game","game_loaded":true,"join_status":"left","join_outcome":"loaded","sample_current":false}' \
              '{"phase":"menu","game_loaded":false,"join_status":"left","join_outcome":"loaded","sample_current":true}' \
              '{"phase":"joining","game_loaded":false,"join_status":"joining"}' \
              '{"phase":"joining","game_loaded":false,"join_status":"left","join_outcome":"loaded"}' \
              '{"phase":"game","game_loaded":true,"join_status":"loaded","sample_current":true}' \
              '{"phase":"game","game_loaded":true,"join_status":"loaded"}' \
              '{"phase":"joining","game_loaded":false}' 'invalid'; do
    echo "$latest" >"$root/frames.json"
    ./stain report game >output 2>message
    cmp output "$root/game.json"
    [[ ! -s message ]]
done
echo stale >"$root/frames.json"
if ./stain meter --scale 75 --scale 80 2>message; then exit 1; else [[ $? == 2 ]]; fi
[[ $(cat "$root/frames.json") == stale ]]
EXPECTED_SCALE=99 EXPECTED_RESOLUTION=logical ./stain meter --scale 99 --resolution logical >/dev/null
EXPECTED_TRACE=1 EXPECTED_FPS=360 EXPECTED_SCALE=75 EXPECTED_RESOLUTION=logical \
    ./stain profile --fps 360 --resolution logical --scale 75 >/dev/null
EXPECTED_TRACE=1 ./stain profile >/dev/null
[[ $(find "$root/profiles" -name '*.jsonl' | wc -l) == 2 ]]
[[ $(./stain report) == '{"phase":"menu"}' ]]
./stain meter >output
grep -q 'Android build 123' output
grep -q 'No FPS overlay' output
grep -q 'stain report in another terminal' output
[[ $(./stain report) == '{"phase":"menu"}' ]]
[[ $(./stain report game) == "$game" ]]
./stain smoke >/dev/null
[[ $(./stain report) == '{"phase":"menu"}' ]]
[[ $(./stain report game) == "$game" ]]
mv "$root/smoke" "$root/previous-smoke"
ln -s . "$root/smoke"
if ./stain smoke >/dev/null 2>&1; then exit 1; fi
[[ $(./stain report) == '{"phase":"menu"}' ]]

# A package change or runtime update can leave older reports behind.
echo '{"phase":"game","game_loaded":true,"build_code":123}' >"$root/frames.json"
echo '{"phase":"game","game_loaded":true,"build_code":122}' >"$root/game.json"
./stain report >output 2>message
cmp output "$root/frames.json"
[[ ! -s message ]]
touch -d '@1' "$root/game.json"
./stain report game >output 2>message
cmp output "$root/game.json"
[[ $(wc -l <message) == 1 && $(cat message) == *"build 122"*"123"* ]]
echo '{"phase":"menu"}' >"$root/frames.json"
touch -d '@1' "$root/frames.json"
./stain report >output 2>message
cmp output "$root/frames.json"
grep -q 'predates the installed Stain runtime' message
echo '{"build_code":122}' >"$root/frames.json"
./stain report >output 2>message
cmp output "$root/frames.json"
[[ $(cat message) == *"build 122"*"123"* ]]

echo changed >>"$dir/libroblox.so"
if ./stain doctor >/dev/null; then exit 1; fi
./stain report >output 2>message
cmp output "$root/frames.json"
[[ ! -s message ]]
if ./stain play; then exit 1; fi
echo "Launcher checks passed"
