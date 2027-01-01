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
export STAIN_BACKGROUND_FPS=180 STAIN_VOLUME=50 STAIN_REJOIN=1 STAIN_ARROW_SPEED=123
unset EXPECTED_SCALE EXPECTED_FPS EXPECTED_ARROWS EXPECTED_RESOLUTION EXPECTED_TRACE EXIT_BEFORE_SAMPLE HOLD_PROFILE
unset EXPECTED_BACKGROUND_FPS EXPECTED_VOLUME EXPECTED_REJOIN EXPECTED_ARROW_SPEED EXPECTED_SYNC
mkdir -p "$tmp"/{bin,build,packaging}
cp "$repo/bin/install" "$tmp/bin/"
cp "$repo"/packaging/{stain.desktop,stain-meter.desktop,stain.svg} "$tmp/packaging/"
cp "${1:-$repo/build/stain}" "$tmp/build/stain"
cd "$tmp"
cat >build/packages.py <<'TEST'
import os, sys
assert sys.flags.isolated and sys.dont_write_bytecode and sys.flags.no_site
root = os.environ["XDG_DATA_HOME"] + "/stain"
with open(root + "/attempts", "a") as attempts:
    print(sys.argv[1], file=attempts)
if "EXPECTED_SYNC" not in os.environ:
    raise SystemExit(13)
expected = os.environ["XDG_DATA_HOME"] + "/stain/packages" + os.environ["PACKAGE_SUFFIX"]
assert sys.argv[1:] == ["sync", "--root", expected]
if os.environ["EXPECTED_SYNC"] == "invalidate":
    os.unlink(sys.argv[3] + "/current/verified.txt")
print("updated")
TEST
printf 'raise AssertionError("unexpected webview")\n' > build/webview.py
printf 'READY = True\n' > build/flags_ui.py
cp packaging/stain.svg build/launcher.svg
cat >build/launcher.py <<'TEST'
import importlib.util, pathlib, sys
assert sys.flags.isolated and sys.dont_write_bytecode
assert sys.argv[1:] == [str(pathlib.Path(__file__).with_name("stain"))]
assert pathlib.Path(__file__).with_name("webview.py").is_file()
spec = importlib.util.spec_from_file_location("flags_ui", pathlib.Path(__file__).with_name("flags_ui.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
assert module.READY
print("launcher")
TEST
cat >build/analyze.py <<'TEST'
import os, sys
assert sys.flags.isolated and sys.dont_write_bytecode
assert sys.argv[1] == os.environ["XDG_DATA_HOME"] + "/stain/profiles"
print(*sys.argv[2:])
TEST
cat >build/fastflags.py <<'TEST'
import json, pathlib, sys
assert sys.flags.isolated and sys.dont_write_bytecode
if sys.argv[1:] == ["check", "-"]:
    raise SystemExit(14)
print(json.dumps([pathlib.Path(__file__).name, *sys.argv[1:]]))
TEST
cp build/fastflags.py build/shaders.py
cp build/fastflags.py build/diagnostics.py
cp build/fastflags.py build/updates_ui.py
cp build/fastflags.py build/update_portal.py
cp bin/install build/installer.py
cat >build/updates.py <<'TEST'
import os, sys
assert sys.flags.isolated and sys.dont_write_bytecode
assert os.environ["STAIN_FPS_TARGET"] == "600"
assert os.environ["XDG_DATA_HOME"] == os.environ["HOME"] + "/data with spaces"
assert sys.argv[1:] in ([], ["--check"])
print("check" if sys.argv[1:] else "update")
if os.environ.get("MOCK_UPDATE_ERROR") == "1":
    raise SystemExit(17)
TEST
cat >build/stain-runtime <<'TEST'
#!/bin/bash
set -eu
root="$HOME/data with spaces/stain"
[[ ! -v STAIN_JNI_TRACE && ! -v STAIN_BOOT_TRACE ]]
[[ ${STAIN_RENDER_SCALE-unset} == "${EXPECTED_SCALE-unset}" ]]
[[ ${STAIN_RESOLUTION-unset} == "${EXPECTED_RESOLUTION-unset}" ]]
[[ ${STAIN_FPS_TARGET-unset} == "${EXPECTED_FPS-unset}" ]]
[[ ${STAIN_BACKGROUND_FPS-unset} == "${EXPECTED_BACKGROUND_FPS-unset}" ]]
[[ ${STAIN_VOLUME-unset} == "${EXPECTED_VOLUME-unset}" ]]
[[ ${STAIN_REJOIN-unset} == "${EXPECTED_REJOIN-unset}" ]]
[[ ${STAIN_ARROW_KEYS-unset} == "${EXPECTED_ARROWS-unset}" ]]
[[ ${STAIN_ARROW_SPEED-unset} == "${EXPECTED_ARROW_SPEED-unset}" ]]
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
help=$(./stain --help)
for term in "Stain 0.7.0" "stain report game" "reports persist after exit" "stain rejoin" "stain flags" \
    "stain shaders" "experimental Gamescope effects" "stain diagnostics [--json]" \
    "--scale N" "--resolution logical|native|WIDTHxHEIGHT" "--arrows camera|game" "--arrow-speed N" "default 200%" \
    "--background-fps off|N" "--volume N"; do
    [[ $help == *"$term"* ]]
done
[[ $(./stain) == launcher && $(./stain launcher) == launcher ]]
[[ $(./stain analyze before after) == "before after" ]]
# Standalone helpers retain their exit status and need no game installation.
unset MOCK_UPDATE_ERROR
[[ $help == *"stain update [--check]"* ]]
[[ $(./stain update) == update && $(./stain update --check) == check ]]
if MOCK_UPDATE_ERROR=1 ./stain update --check >output; then exit 1; else [[ $? == 17 ]]; fi
if ./stain update --check --check >output 2>message; then exit 1; else [[ $? == 2 && ! -s output ]]; fi
[[ $(./stain flags) == '["fastflags.py"]' ]]
[[ $(./stain flags --help) == '["fastflags.py", "--help"]' ]]
[[ $(./stain flags import -- '-my flags.json') == '["fastflags.py", "import", "--", "-my flags.json"]' ]]
if ./stain flags check -; then exit 1; else [[ $? == 14 ]]; fi
[[ $(./stain diagnostics --json) == '["diagnostics.py", "--json"]' ]]
[[ $(./stain shaders list) == '["shaders.py", "list"]' ]]
[[ $(./stain shaders rejoin effect --volume 0) == '["shaders.py", "rejoin", "effect", "--volume", "0"]' ]]
# Importing sibling tools must leave the installed bundle safe to replace.
[[ ! -e "$HOME/.local/lib/stain/__pycache__" ]]
"$HOME/bin/install" --no-build >/dev/null
if ./stain rejoin 12345 2>message; then exit 1; else [[ $? == 2 ]]; fi
if ./stain rejoin >output 2>message; then exit 1; else [[ $? == 1 && ! -s output ]]; fi
grep -q 'No saved server.*Servers' message
for bad in 24 101 75.5 "75 --other" 18446744073709551691; do
    if ./stain meter --scale "$bad" >output 2>message; then exit 1; else [[ $? == 2 ]]; fi
    [[ ! -s output ]]
    grep -q 'whole number from 25 to 100' message
done
if ./stain smoke --scale 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q 'stain play --scale 75' message
if ./stain play --arrows raw 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q 'camera or game' message
if ./stain play --arrow-speed 501 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q -- '--arrow-speed takes 25 to 500' message
for bad in auto 319x180 7680x4321 0320x180 320x0180 320X180 320×180 '320x180 '; do
    if ./stain play --resolution "$bad" >output 2>message; then exit 1; else [[ $? == 2 ]]; fi
    [[ ! -s output ]]
    grep -q 'logical, native or WIDTHxHEIGHT' message
done
if ./stain rejoin --volume 101 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q -- '--volume takes 0 to 100' message
if ./stain profile --background-fps 14 2>message; then exit 1; else [[ $? == 2 ]]; fi
grep -q -- '--background-fps takes off or 15 to 240' message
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
stamp="$root/last-check$PACKAGE_SUFFIX"
date +%s%N | tr -d '\n' >"$stamp"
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
[[ $(EXPECTED_SYNC=1 ./stain sync) == updated ]]
# A fresh receipt needs no helper. Assets can use it even when a check is due.
rm "$root/attempts"
[[ $(./stain play) == started ]]
printf 0 >"$stamp"
./stain assets
[[ ! -e "$root/attempts" ]]
# Automatic fallback must keep the old check time and retry next launch.
./stain play >output 2>message
grep -q 'Using the last verified installation' message
[[ $(cat output) == started && $(cat "$stamp") == 0 ]]
[[ $(EXPECTED_SYNC=1 ./stain play) == $'updated\nstarted' ]]
[[ $(cat "$root/attempts") == $'sync\nsync' && $(cat "$stamp") != 0 ]]
# Even a successful helper must leave a valid build before recording success.
cp "$dir/verified.txt" receipt
printf 0 >"$stamp"
if EXPECTED_SYNC=invalidate ./stain play >output 2>message; then exit 1; fi
[[ $(cat output) == updated && $(cat "$stamp") == 0 ]]
grep -q 'Game files missing' message
mv receipt "$dir/verified.txt"
[[ $(EXPECTED_SYNC=1 ./stain sync) == updated ]]
[[ $(./stain) == launcher ]]
[[ $(EXPECTED_FPS=2000 EXPECTED_SCALE=25 ./stain play --scale 25 --fps 2000) == started ]]
[[ $(EXPECTED_FPS=4000 ./stain play --fps 4000) == started ]]
[[ $(EXPECTED_FPS=240 EXPECTED_ARROWS=game EXPECTED_SCALE=75 ./stain play --scale 75 --fps 240 --arrows game) == started ]]
[[ $(./stain play --arrows camera) == started ]]
[[ $(./stain play --arrow-speed 200) == started ]]
[[ $(EXPECTED_ARROW_SPEED=100 ./stain play --arrow-speed 100) == started ]]
[[ $(EXPECTED_ARROW_SPEED=25 ./stain play --arrow-speed 25 --arrows camera) == started ]]
[[ $(EXPECTED_ARROWS=game ./stain play --arrow-speed 500 --arrows game) == started ]]
[[ $(EXPECTED_ARROWS=game ./stain play --arrows game --arrow-speed 25) == started ]]
[[ $(EXPECTED_RESOLUTION=native ./stain play --resolution native) == started ]]
[[ $(EXPECTED_RESOLUTION=logical EXPECTED_SCALE=75 EXPECTED_FPS=240 EXPECTED_ARROWS=game \
    ./stain play --resolution logical --scale 75 --fps 240 --arrows game) == started ]]
[[ $(EXPECTED_RESOLUTION=320x180 EXPECTED_VOLUME=0 EXPECTED_BACKGROUND_FPS=15 \
    ./stain play --resolution 320x180 --volume 0 --background-fps 15) == started ]]
# A missing, empty or linked record is never sent to the runtime. It validates
# the contents of a real record while the launcher holds the profile lock.
record="$root/player/last-server"
mkdir "$record"
if ./stain rejoin 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No saved server' message
rmdir "$record"
touch "$record"
if ./stain rejoin 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No saved server' message
ln -sf "../last-check$PACKAGE_SUFFIX" "$record"
if ./stain rejoin 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No saved server' message
rm "$record"
printf 'placeId=1&gameInstanceId=11111111-1111-4111-8111-111111111111\n' >"$record"
chmod 600 "$record"
[[ $(EXPECTED_REJOIN=1 ./stain rejoin) == started ]]
[[ $(EXPECTED_REJOIN=1 EXPECTED_RESOLUTION=1920x1080 EXPECTED_FPS=144 EXPECTED_ARROW_SPEED=500 \
    EXPECTED_SCALE=75 EXPECTED_BACKGROUND_FPS=240 EXPECTED_VOLUME=55 \
    ./stain rejoin --fps 144 --scale 75 --resolution 1920x1080 --arrows camera --background-fps 240 --volume 55 \
    --arrow-speed 500) == started ]]
[[ $(./stain play --background-fps off --volume 100) == started ]]
[[ $(./stain play) == started ]]
[[ $(EXPECTED_SCALE=75 ./stain play --scale 75) == started ]]
[[ $(./stain play --scale 100) == started ]]
[[ ! -e "$root/frames.json" ]]
if ./stain play '1818&something' 2>/dev/null; then exit 1; fi

# A smoke run cannot create or replace player reports.
EXPECTED_SCALE=50 EXPECTED_RESOLUTION=7680x4320 EXPECTED_VOLUME=0 \
    ./stain smoke --scale 50 --resolution 7680x4320 --volume 0 >/dev/null
[[ $(cat "$root/smoke/frames.json") == '{"phase":"startup"}' ]]
if ./stain report 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No frame sample' message

# A brief update commit can overlap Open. The launcher should see the
# profile become available without requiring the user to click again.
python3 -IB - "$root/player" <<'TEST'
import fcntl, os, subprocess, sys, time

fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY)
fcntl.flock(fd, fcntl.LOCK_EX)
with subprocess.Popen(["./stain", "play"], stdout=subprocess.DEVNULL) as child:
    time.sleep(.035)
    os.close(fd)
    assert child.wait(timeout=5) == 0
TEST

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
        if timeout 5 ./stain rejoin >output 2>message; then exit 1; else [[ $? == 1 && ! -s output ]]; fi
        grep -q 'already using this profile' message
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
if ./stain meter --resolution 320x179 2>message; then exit 1; else [[ $? == 2 ]]; fi
[[ $(EXPECTED_REJOIN=1 ./stain rejoin) == started ]]
[[ $(cat "$root/game.json") == "$game" ]]
[[ $(cat "$root/frames.json") == stale ]]
EXPECTED_SCALE=99 EXPECTED_RESOLUTION=853x481 EXPECTED_BACKGROUND_FPS=60 \
    ./stain meter --scale 99 --resolution 853x481 --background-fps 60 >/dev/null
EXPECTED_TRACE=1 EXPECTED_FPS=360 EXPECTED_SCALE=75 EXPECTED_RESOLUTION=1080x1920 \
    ./stain profile --fps 360 --resolution 1080x1920 --scale 75 >/dev/null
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
rm "$root/attempts"
if ./stain play; then exit 1; fi
[[ $(cat "$root/attempts") == sync ]]
echo "Launcher checks passed"
