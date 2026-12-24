#!/usr/bin/env bash
# Exercise the launcher without using the network, native engine, or user's data.
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
export XDG_DATA_HOME="$tmp/data with spaces" HOME=$tmp
export CORDIAL_PROFILE_ROOT=/wrong STAIN_ASSET_BENCH=/wrong CORDIAL_DEV_CONTROL=1
cp build/stain "$tmp/"
cd "$tmp"
printf 'raise SystemExit(13)\n' > packages.py
cat >stain-runtime <<'TEST'
#!/bin/bash
set -eu
[[ $CORDIAL_PROFILE_ROOT == "$HOME/data with spaces/stain/profiles" ]]
[[ ! -v CORDIAL_DEV_CONTROL && ! -v STAIN_ASSET_BENCH ]]
[[ $2 == "$HOME/data with spaces/stain/packages/builds/123" ]]
[[ $4 == "$2/base.apk" ]]
[[ ${!#} == "roblox://experiences/start?placeId=1818" ]]
echo started
TEST
chmod +x stain-runtime
root="$XDG_DATA_HOME/stain"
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
[[ $(./stain play 1818) == started ]]
if ./stain play '1818&something' 2>/dev/null; then exit 1; fi
echo changed >>"$dir/libroblox.so"
if ./stain doctor >/dev/null; then exit 1; fi
if ./stain play 1818; then exit 1; fi
echo "Launcher checks passed"
