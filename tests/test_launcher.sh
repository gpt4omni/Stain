#!/usr/bin/env bash
# Exercise the launcher without using the network, native engine, or user's data.
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
export XDG_DATA_HOME="$tmp/data with spaces" HOME=$tmp
export STAIN_BOOT_TRACE=1 STAIN_JNI_TRACE=1 STAIN_METER=/wrong
cp "${1:-build/stain}" "$tmp/stain"
cd "$tmp"
printf 'raise SystemExit(13)\n' > packages.py
cat >stain-runtime <<'TEST'
#!/bin/bash
set -eu
root="$HOME/data with spaces/stain"
[[ ! -v STAIN_JNI_TRACE && ! -v STAIN_BOOT_TRACE ]]
[[ $1 == "--package" && $2 == "$root/packages/builds/123" && $3 == "--profile" ]]
if [[ ${5:-} == "--smoke" ]]; then
    [[ $# == 5 && $4 == "$root/smoke" && -d $4 ]]
    [[ $STAIN_METER == "$4/frames.json" && ! -e $STAIN_METER ]]
    echo '{"phase":"startup"}' > "$STAIN_METER"
else
    [[ $# == 4 && $4 == "$root/player" ]]
    if [[ -v STAIN_METER ]]; then
        [[ $STAIN_METER == "$root/frames.json" && ! -e $STAIN_METER ]]
        echo '{"phase":"menu"}' > "$STAIN_METER"
    fi
fi
echo started
TEST
chmod +x stain-runtime
root="$XDG_DATA_HOME/stain"
[[ $(./stain --help) == *"stain report game"* ]]
if ./stain report game 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No gameplay sample' message
if ./stain report unknown 2>message; then exit 1; else [[ $? == 2 ]]; fi
[[ ! -e $root ]]
packages="$root/packages"
dir="$packages/builds/123"
mkdir -p "$dir"
ln -s builds/123 "$packages/current"
date +%s%N | tr -d '\n' >"$root/last-check"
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
[[ $(./stain play) == started ]]
[[ ! -e "$root/frames.json" ]]
if ./stain play '1818&something' 2>/dev/null; then exit 1; fi

# A smoke run cannot create or replace player reports.
./stain smoke >/dev/null
[[ $(cat "$root/smoke/frames.json") == '{"phase":"startup"}' ]]
if ./stain report 2>message; then exit 1; else [[ $? == 1 ]]; fi
grep -q 'No frame sample' message

# A failed join could leave an older game.json. Keep it but never display it.
old='{"phase":"game","frames":300}'
echo "$old" >"$root/game.json"
if ./stain report game >output 2>message; then exit 1; else [[ $? == 1 ]]; fi
[[ ! -s output && $(cat "$root/game.json") == "$old" ]]
grep -q 'wait for a game to load' message
echo '{"phase":"joining","game_loaded":false}' >"$root/game.json"
if ./stain report game >output 2>message; then exit 1; else [[ $? == 1 ]]; fi
[[ ! -s output ]]

game='{"phase":"game","game_loaded":true,"frames":100,"fps":59.8}'
echo "$game" >"$root/game.json"
echo stale >"$root/frames.json"
./stain meter >/dev/null
[[ $(./stain report) == '{"phase":"menu"}' ]]
[[ $(./stain report game) == "$game" ]]
./stain smoke >/dev/null
[[ $(./stain report) == '{"phase":"menu"}' ]]
[[ $(./stain report game) == "$game" ]]
mv "$root/smoke" "$root/previous-smoke"
ln -s . "$root/smoke"
if ./stain smoke >/dev/null 2>&1; then exit 1; fi
[[ $(./stain report) == '{"phase":"menu"}' ]]

echo changed >>"$dir/libroblox.so"
if ./stain doctor >/dev/null; then exit 1; fi
if ./stain play; then exit 1; fi
echo "Launcher checks passed"
