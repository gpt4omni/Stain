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
cp "$root"/packaging/stain.{desktop,svg} packaging/
printf '#!/bin/sh\necho "test launcher $*"\n' > build/stain
printf 'runtime\n' > build/stain-runtime
printf 'helper\n' > build/packages.py

app="$HOME/.local/lib/stain"
link="$HOME/.local/bin/stain"
desktop="$HOME/.local/share/applications/stain.desktop"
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
cmp "$icon" packaging/stain.svg
if command -v desktop-file-validate >/dev/null; then
    desktop-file-validate "$desktop"
fi
grep -Fxq "Exec=\"$app/stain\"" "$desktop"
grep -Fxq 'Actions=scale75;meter;sync;' "$desktop"
grep -Fxq '[Desktop Action scale75]' "$desktop"
grep -Fxq 'Name=Play at 75% render scale' "$desktop"
grep -Fxq "Exec=\"$app/stain\" play --scale 75" "$desktop"
grep -Fxq "Exec=\"$app/stain\" meter" "$desktop"
grep -Fxq "Exec=xdg-terminal-exec --hold -- \"$app/stain\" sync" "$desktop"
grep -Fxq 'StartupWMClass=stain' "$desktop"

echo replacement > build/stain-runtime
bin/install --no-build
cmp "$app/stain-runtime" build/stain-runtime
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
echo "Installer tests passed"
