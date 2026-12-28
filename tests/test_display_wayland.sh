#!/usr/bin/env bash
# Optional Weston 15 + Mesa check after bin/build. No desktop session needed.
set -euo pipefail
display=${1:-"$(dirname "$0")/../build/standalone/display"}
[[ -x "$display" ]] || { echo "Missing display test executable: $display" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
for scale in 100 75 50 25; do
    # Weston can exit successfully even if its child failed. Check the
    # child's success line.
    if ! env -i PATH="$PATH" HOME="$tmp" XDG_RUNTIME_DIR="$tmp" \
        DBUS_SYSTEM_BUS_ADDRESS="unix:path=$tmp/no-bus" DBUS_SESSION_BUS_ADDRESS="unix:path=$tmp/no-bus" \
        SDL_VIDEO_DRIVER=wayland SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR=0 \
        LIBGL_ALWAYS_SOFTWARE=1 STAIN_RENDER_SCALE="$scale" \
        timeout 20 weston --no-config --backend=headless --renderer=pixman \
            --fake-seat --width=1920 --height=1080 -- "$display" --egl --expect-scale "$scale" >"$tmp/log" 2>&1 ||
        ! grep -qx 'display tests passed' "$tmp/log"; then
        cat "$tmp/log" >&2
        exit 1
    fi
    echo "Wayland EGL resize passed at $scale%"
done
