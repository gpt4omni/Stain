#!/usr/bin/env bash
# Optional Weston 15 + Mesa check after bin/build. No desktop session needed.
set -euo pipefail
display=${1:-"$(dirname "$0")/../build/standalone/display"}
[[ -x "$display" ]] || { echo "Missing display test executable: $display" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
machine=$(uname -m)
run_case() {
    local scale=$1 resolution=${2:-} density=${3:-1}
    local output_scale=$density
    case "$machine:$resolution" in
        *:native) ;;
        *:logical|aarch64:*|arm64:*) output_scale=1 ;;
    esac
    local -a client=("$display" --egl --expect-scale "$scale" --expect-output-scale "$output_scale")
    if [[ "$resolution" == *x* ]]; then
        client=(env WAYLAND_DEBUG=client "${client[@]}" --expect-resolution
            "${resolution%x*}" "${resolution#*x}")
    fi
    # Weston can exit successfully even if its child failed. Check the
    # child's success line.
    if ! env -i PATH="$PATH" HOME="$tmp" XDG_RUNTIME_DIR="$tmp" \
        DBUS_SYSTEM_BUS_ADDRESS="unix:path=$tmp/no-bus" DBUS_SESSION_BUS_ADDRESS="unix:path=$tmp/no-bus" \
        SDL_VIDEO_DRIVER=wayland SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR=0 \
        LP_NUM_THREADS=1 LIBGL_ALWAYS_SOFTWARE=1 STAIN_RENDER_SCALE="$scale" STAIN_RESOLUTION="$resolution" \
        timeout 20 weston --no-config --backend=headless --renderer=pixman \
            --fake-seat --width=1920 --height=1080 --scale="$density" -- "${client[@]}" >"$tmp/log" 2>&1 ||
        ! grep -qx 'display tests passed' "$tmp/log"; then
        cat "$tmp/log" >&2
        exit 1
    fi
    # EGL checks the buffer size. Wayland should map the whole buffer to
    # the split, fullscreen and restored window on the same viewport.
    if [[ "$resolution" == *x* ]] && ! awk -v scale="$scale" -v resolution="$resolution" '
        BEGIN {
            split(resolution, base, "x")
            w = int((base[1] * scale + 50) / 100)
            h = int((base[2] * scale + 50) / 100)
        }
        /wp_viewport.*\.set_(source|destination)\(/ {
            sub(/^.*wp_viewport/, "")
            gsub(/[(),]/, " ")
            split($1, method, /\./)
            id = method[1]
            if (method[2] == "set_source") {
                # A negative source resets the viewport to the full buffer.
                if ($2 >= 0 && ($2 || $3 || $4 != w || $5 != h)) cropped[id] = 1
            } else if ($2 == 503 && $3 == 901) {
                if (full[id] && !cropped[id]) restored = 1
                narrow[id] = 1
            } else if ($2 == 1920 && $3 == 1080 && narrow[id]) full[id] = 1
        }
        END { exit !restored }
    ' "$tmp/log"; then
        grep 'wp_viewport' "$tmp/log" >&2 || true
        echo "Missing full-buffer stretch for $resolution at $scale%" >&2
        exit 1
    fi
    echo "Wayland EGL resize passed at $scale% (${resolution:-dynamic}, ${density}x output)"
}

for scale in 100 75 50 25; do run_case "$scale"; done
run_case 100 "" 2
run_case 75 logical 2
run_case 75 native 2
run_case 100 640x360  # Initial buffer and window match, then diverge.
run_case 100 1024x768
run_case 89 1279x719 2
run_case 75 642x1009
run_case 25 320x180
run_case 25 7680x4320
