#!/usr/bin/env bash
# Exercise the installer with dummy programs, without building or starting Roblox.
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
scratch=$(mktemp -d)
trap 'rm -r -- "$scratch"' EXIT
export HOME="$scratch/test user"
unset XDG_DATA_HOME
cd "$scratch"
mkdir -p bin build packaging "$HOME"
cp "$root/bin/install" bin/
cp "$root"/packaging/{stain.desktop,stain-meter.desktop,stain.svg} packaging/
printf '#!/bin/sh\necho "test launcher $*"\n' > build/stain
printf 'runtime\n' > build/stain-runtime
printf 'helper\n' > build/packages.py
printf 'open\n' > build/launcher.py
printf 'analyze\n' > build/analyze.py
printf 'webview\n' > build/webview.py
updaters=(updates.py updates_ui.py update_portal.py installer.py)
helpers=(fastflags.py flags_ui.py shaders.py diagnostics.py "${updaters[@]}")
for file in "${helpers[@]}"; do printf 'helper %s\n' "$file" > "build/$file"; done
cp packaging/stain.svg build/launcher.svg

app="$HOME/.local/lib/stain"
link="$HOME/.local/bin/stain"
desktop="$HOME/.local/share/applications/stain.desktop"
meter="$HOME/.local/share/applications/stain-meter.desktop"
icon="$HOME/.local/share/icons/hicolor/scalable/apps/stain.svg"
expect_refusal() {
    if bin/install --no-build 2>"$scratch/error"; then
        echo "Unexpectedly accepted conflicting installation" >&2
        exit 1
    fi
    grep -Eq 'Refusing|Unrecognized' "$scratch/error"
}

mkdir -p "$(dirname "$link")"
echo existing > "$link"
expect_refusal
[[ $(cat "$link") == existing && ! -e "$app" ]]
rm "$link"

bin/install --no-build
[[ $(readlink "$link") == "$app/stain" && -x "$app/stain-runtime" ]]
[[ $("$link" --help) == 'test launcher --help' ]]
cmp "$app/packages.py" build/packages.py
for file in launcher.py launcher.svg analyze.py webview.py "${helpers[@]}"; do
    cmp "$app/$file" "build/$file"
    [[ ! -x "$app/$file" ]]
done
cmp "$icon" packaging/stain.svg
if command -v desktop-file-validate >/dev/null; then
    desktop-file-validate "$desktop" "$meter"
fi
grep -Fxq "Exec=\"$app/stain\"" "$desktop"
grep -Fxq 'Actions=scale75;meter;sync;' "$desktop"
grep -Fxq '[Desktop Action scale75]' "$desktop"
grep -Fxq 'Name=Play at 75% render scale' "$desktop"
grep -Fxq "Exec=\"$app/stain\" play --scale 75" "$desktop"
grep -Fxq "Exec=\"$app/stain\" meter" "$desktop"
grep -Fxq "Exec=xdg-terminal-exec --hold -- \"$app/stain\" sync" "$desktop"
grep -Fxq 'StartupWMClass=stain' "$desktop"
grep -Fxq 'Name=Stain Meter' "$meter"
grep -Fxq "Exec=\"$app/stain\" meter" "$meter"
grep -Fxq 'Icon=stain' "$meter"
grep -Fxq 'Terminal=false' "$meter"
grep -Fxq 'StartupWMClass=stain' "$meter"

# Runtime timestamps are used to check for stale reports.
touch -d '@10' "$app/stain-runtime"
bin/install --no-build
[[ $(stat -c %Y "$app/stain-runtime") == 10 ]]

previous_layout() {
    python3 - "$app/.stain-install.json" "$@" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
receipt = json.loads(path.read_text())
for file in sys.argv[2:]:
    del receipt[file]
    (path.parent / file).unlink()
path.write_text(json.dumps(receipt))
PY
}
# Upgrade a 0.6.0 receipt without overwriting unrelated update helpers.
previous_layout "${updaters[@]}"
echo existing > "$app/installer.py"
expect_refusal
[[ $(cat "$app/installer.py") == existing ]]
rm "$app/installer.py"
bin/install --no-build
for file in "${updaters[@]}"; do cmp "$app/$file" "build/$file"; done

# A 0.5.2 installation has the web viewer, but none of the advanced helpers.
previous_layout "${helpers[@]}"
ln -s missing "$app/fastflags.py"
expect_refusal
[[ -L "$app/fastflags.py" ]]
rm "$app/fastflags.py"
bin/install --no-build
for file in "${helpers[@]}"; do cmp "$app/$file" "build/$file"; done
[[ $(stat -c %Y "$app/stain-runtime") == 10 ]]
previous_layout "${helpers[@]}"

# A 0.5.1 receipt predates webview.py. Even a matching copy at that path
# belongs to someone else until the installer adds it to the receipt.
python3 - "$app/.stain-install.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
receipt = json.loads(path.read_text())
del receipt["webview.py"]
path.write_text(json.dumps(receipt))
PY
expect_refusal
cmp "$app/webview.py" build/webview.py
rm "$app/webview.py"
ln -s missing "$app/webview.py"
expect_refusal
[[ -L "$app/webview.py" ]]
rm "$app/webview.py"
bin/install --no-build
cmp "$app/webview.py" build/webview.py
[[ $(stat -c %Y "$app/stain-runtime") == 10 ]]
echo custom >> "$app/webview.py"
expect_refusal
grep -q custom "$app/webview.py"
cp build/webview.py "$app/webview.py"

# Simulate an older receipt. Even an identical unowned shortcut is a conflict.
previous_layout "${helpers[@]}"
python3 - "$app/.stain-install.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
receipt = json.loads(path.read_text())
del receipt["stain-meter.desktop"]
for file in ("launcher.py", "launcher.svg", "analyze.py", "webview.py"):
    del receipt[file]
    (path.parent / file).unlink()
path.write_text(json.dumps(receipt))
PY
cp "$meter" expected.desktop
echo upgrade > build/stain-runtime
expect_refusal
[[ $(cat "$app/stain-runtime") == runtime ]]
cmp "$meter" expected.desktop
rm "$meter"
ln -s missing "$meter"
expect_refusal
[[ -L "$meter" ]]
rm "$meter"
bin/install --no-build
cmp "$meter" expected.desktop
cmp "$app/stain-runtime" build/stain-runtime
[[ $(stat -c %Y "$app/stain-runtime") != 10 ]]
cmp "$app/launcher.py" build/launcher.py
cmp "$app/webview.py" build/webview.py
echo custom >> "$app/launcher.py"
expect_refusal
grep -q custom "$app/launcher.py"
cp build/launcher.py "$app/launcher.py"

# A failed publication must leave the old bundle and shortcuts usable. Change
# both shortcuts to exercise the receipt check on the next installation.
echo replacement > build/stain-runtime
echo '# next release' >> packaging/stain.desktop
echo '# next release' >> packaging/stain-meter.desktop
python3 - "$meter" <<'PY'
from pathlib import Path
import runpy
import sys
from unittest.mock import patch

meter = Path(sys.argv[1])
replace = Path.replace

def fail_meter(source, target):
    if target == meter:
        raise OSError("simulated publication failure")
    return replace(source, target)

sys.argv = ["bin/install", "--no-build"]
with patch.object(Path, "replace", fail_meter):
    try:
        runpy.run_path("bin/install")["install"]()
    except OSError as error:
        assert str(error) == "simulated publication failure"
    else:
        raise AssertionError("expected a publication failure")
PY
[[ $(cat "$app/stain-runtime") == upgrade ]]
if grep -q '# next release' "$desktop"; then exit 1; fi
cmp expected.desktop "$meter"
bin/install --no-build
grep -Fxq '# next release' "$desktop"
grep -Fxq '# next release' "$meter"
cp "$meter" expected.desktop
cmp "$app/stain-runtime" build/stain-runtime
echo '# edited meter' >> "$meter"
expect_refusal
grep -q 'edited meter' "$meter"
cp expected.desktop "$meter"
touch "$app/user-file"
expect_refusal
[[ -f "$app/user-file" ]]
rm "$app/user-file"

echo changed > build/packages.py
echo '# local edit' >> "$desktop"
expect_refusal
grep -q 'local edit' "$desktop"
[[ $(cat "$app/packages.py") == helper ]]
rm "$desktop" "$icon"
ln -s "$app/packages.py" "$icon"
expect_refusal
[[ $(cat "$app/packages.py") == helper && -L "$icon" ]]
# GIO checks the executable before expanding literal percent signs in Exec.
export HOME="$scratch/50% user"
bin/install --no-build
python3 - <<'PY'
import shlex
import subprocess
from pathlib import Path

for stem, arg in (("stain", ""), ("stain-meter", "meter")):
    desktop = Path.home() / f".local/share/applications/{stem}.desktop"
    line = next(s for s in desktop.read_text().splitlines() if s.startswith("Exec="))
    command = shlex.split(line.removeprefix("Exec="))
    assert Path(command[0]).is_file()
    argv = [word.replace("%%", "%") for word in command]
    assert subprocess.check_output(argv, text=True).strip() == ("test launcher " + arg).strip()
PY
echo "Installer tests passed"
