# Stain 0.2.0

Stain runs the unmodified Android x86-64 build of Roblox on Linux x86-64.
The [Blood launcher](src/main.blood) starts an experimental compatibility
host with a [Blood event loop](runtime/lib.blood) and [C/C++ adapters](host/).
The client supplies the game engine. This repository contains no Roblox
APK or game assets.

The current goal is steadier frame times on high-refresh displays. With a
client installed, run [`stain meter --scale 75`](#try-a-lower-render-resolution)
on Wayland to test a smaller render target. Ordinary launches use 100%.

**Gameplay FPS is unverified.** Roblox for Android 2.749.1427 (24086)
reached the menus. Earlier attempts to join public experiences returned
error 524 before the client confirmed a game load.

Those attempts predate a change to [Stain's startup sequence](host/activity.cc).
Following [Cordial's published example](https://github.com/luohoa97/cordial/commit/8311c22fae512fbcae9c8be567898d4ab7f9763e),
Stain now passes the web origin (`www.roblox.com`) and API origin
(`api.roblox.com`) to `nativeSetBaseUrl` when available, before configuring
Android data directories. The effect on signed-in joins remains unverified.

The host implements a subset of Android and JNI. Android media codecs and
image capture are unavailable. A successful startup test checks the app-ready
signal and presentation activity. Sign-in still needs separate validation.
Client updates can change compatibility.

Some Android text fields show what you typed only after you click away.
On Wayland, Stain may show dots and a caret in the lower left as you type.
On X11, Stain omits this indicator to keep keyboard focus in the client.

## Build and install

Use a Linux x86-64 system with glibc, Wayland or X11 and working graphics
drivers. Install the following tools and development files.

- [Blood](https://github.com/anomalyco/blood) 0.0.22, Clang and Clang++ with
  C++20 support, CMake 3.22+, Ninja, Git, pkg-config and a C compiler at `cc`.
- Bash, `flock`, GNU coreutils with `mv --exchange`, and Python 3.11+ at
  `/usr/bin/python3`.
- SDL3, Vulkan, EGL, OpenGL ES 2, `wayland-egl`, libelf, libzip, libdeflate,
  zlib and zlib-ng with its native API. The build requires `wayland-egl`
  even if you use X11.
- JDK 17+ with JNI headers. Set `JAVA_HOME` if CMake cannot find the JDK.
  Package verification uses `aapt` and `apksigner` from Android SDK Build
  Tools. Set `ANDROID_HOME` to the SDK, use `~/Android/Sdk`, or put both
  tools on `PATH`.

Run from the [Blood workspace](workspace.blood) root. For a quick offline
check of the Blood packages, use `blood test`. For the full build and
synthetic tests, run the commands below. `bin/build` builds the launcher and
generates `build/runtime.h` and `build/libstain_runtime.a` before running
CMake. It downloads the pinned Android linker, its two submodules and
OpenSL ES headers.

```sh
bin/build
bin/test
bin/install --no-build
```

The installer puts the programs in `~/.local/lib/stain`, links
`~/.local/bin/stain` and adds **Stain** and **Stain Meter** to the app menu.
Choose **Stain** for ordinary play. **Stain Meter** uses the same player
profile and records local frame statistics for `stain report`.
Run `bin/install` to build and install in one step. After changing Blood
code, rerun `bin/build` to refresh the generated files and host binary.
The examples below assume `~/.local/bin` is on `PATH`.

## Install the client and launch

Choose one package source. Use `stain sync` to check the third-party APKPure
mirror, or import an official APK from disk.

```sh
stain import base.apk
```

If the native engine comes in a separate APK, use
`stain import base.apk split_config.x86_64.apk` instead. Both files must
belong to the same release. Run `stain doctor` to check the local installation,
then open **Stain** or run `stain` in a terminal.

| Command | Purpose |
| --- | --- |
| `stain` or `stain play [--scale N]` | Launch with the player profile. |
| `stain smoke [--scale N]` | Run a 15-second startup test in a separate profile. |
| `stain meter [--scale N]` | Launch with [frame timing](meter/README.md) enabled. |
| `stain report` | Print the latest timing window as JSON, including menus. |
| `stain report game` | Print the last archived game sample as JSON. |
| `stain assets` | Time the mapped asset reader and verify every asset. |
| `stain assets zip` | Repeat with the ZIP reader as a baseline. |
| `stain doctor` | Check for the runtime, installer and current package receipt. |

With no valid installation, launching Stain triggers a sync. After a
successful sync or import, normal launches wait 24 hours before checking
again. If an automatic update check fails, Stain can use the previous
installation while its receipt still matches.

The [Python updater](tools/packages.py) uses Android SDK tools to check APK
signatures against pinned signing certificates, the package name, version
and split. It verifies the native library's x86-64 ELF header and rejects
downgrades. On launch, the [Blood launcher](src/main.blood) checks the size,
modification time and inode of the base APK and extracted library against
the installation receipt. That fast check cannot authenticate local edits.

Stain stores packages, the `player/` and `smoke/` profiles and timing reports
under `$XDG_DATA_HOME/stain`, defaulting to `~/.local/share/stain`. Only one
process can run each profile at a time. **Stain** and **Stain Meter** share
the player profile. Smoke tests use separate XDG directories for data,
cache, configuration and state. The native client runs with your user
permissions. Keep profiles and logs private.

Ordinary settings persist across launches. Roblox sign-in currently does
not survive a full exit. The profile lock prevents simultaneous writes
and cannot restore sign-in.

## Try a lower render resolution

On Wayland, run `stain play --scale 75` or choose **Play at 75% render scale**
from Stain's desktop menu. Stain keeps the same window size and adjusts
Android display density so controls keep their apparent size, subject to
pixel rounding. At 1920×1080, 75% requests a 1440×810 render target,
about 44% fewer pixels. Text and fine details may look softer. The setting
doesn't change the client's frame limit.

`--scale` accepts a whole percentage from 50 to 100 for one launch.
Omit it to return to 100%. Scaling requires SDL3 to obtain a viewport from
a Wayland compositor with `wp_viewporter` support. If you request scaling on
X11 or Stain cannot set up the scaled surface, it warns and uses native
resolution.

To check scaling from a menu, run `stain meter --scale 75`, then
`stain report` in another terminal. Look for `sample_current` set to `true`.
The `render_width` and `render_height` should be roughly 75% of
`output_width` and `output_height`. Equal dimensions indicate native resolution.
After resizing, wait for the new output dimensions and `sample_current` set
to `true`. The previous dimensions and FPS can remain visible until the
meter records two frames at the new size.

### Compare frame timing

Run `stain meter` in the foreground with both output streams attached to
a terminal to see one live line showing phase, FPS, requested render size
and join status. There is no in-game overlay. For desktop launches or
redirected output, use `stain report`.

Match the report's `build_code` to the Android build printed at launch.
The same Android build can appear in reports from different sessions
and Stain revisions.

1. Run `stain meter` and wait for a game to load. In another terminal,
   run `stain report`. Look for `"phase":"game"`, `"join_status":"loaded"`
   and `"sample_current":true`. After the scene settles, wait for 1,024 more
   presentations in `total_frames` to fill the timing window.
2. Save the sample with `stain report game > native.json`. Close Stain and
   repeat with `stain meter --scale 75` in the same scene, window size and
   display mode. Check the current report again before saving `scaled.json`.
3. Confirm the dimensions and `"frames":1024` in both files. Compare
   `fps` with `low_1pct_fps`, the rate over the 11 slowest intervals in a
   full window. Check `p99_ms` for delays. When SDL reports a refresh rate,
   `within_budget_pct` shows the share of intervals no longer than one
   refresh period (`budget_us`).

The meter accepts a load callback only during a pending join with a positive
place ID. It ignores the menu's zero ID and never saves the ID.
`stain report game` can return an older session's sample, including menu
frames recorded before this check. Use `stain report` for the latest attempt.
`join_outcome` gives the first result and `join_status` tracks later changes.
The meter cannot identify an error code or verify that the game was playable.

The [meter](meter/README.md) measures intervals between successful presentation
calls. It cannot measure scanout or the engine's internal rendering resolution.

### Test rendering without a client

After `bin/build`, run `tests/test_display_wayland.sh` to check EGL resizing
at 100%, 75% and 50% with headless Weston 15, Pixman and Mesa software rendering.

For GPU timings, run the optional [OpenGL ES 2 benchmark](tests/gpu.cc).
This example uses headless Weston 15 with its OpenGL renderer and kiosk shell.
It needs GPU acceleration and `highp` fragment shader support.

```sh
(
  set -eu
  cmake --build build/standalone --target stain-gpu
  tmp=$(mktemp -d)
  trap 'rm -r -- "$tmp"' EXIT
  for scale in 100 75 50; do
    env -i PATH="$PATH" HOME="$tmp" XDG_RUNTIME_DIR="$tmp" \
      SDL_VIDEO_DRIVER=wayland STAIN_RENDER_SCALE="$scale" \
      timeout 45 weston --no-config --backend=headless --renderer=gl \
      --shell=kiosk --fake-seat --width=1920 --height=1080 --refresh-rate=240000 \
      -- "$PWD/build/standalone/stain-gpu" --draws 12 --seconds 5
  done
)
```

Check that `output` stays at 1920×1080 and `extent` shrinks. This example
requests a virtual 240 Hz display and 12 draws per frame. Each full-screen
draw contributes one lighting sample to the frame. The benchmark accepts
1 to 16 draws and defaults to 1. For repeated trials, rotate the order to
`75 50 100`, then `50 100 75`. Keep the draw count and refresh rate fixed.

With `--seconds N` (1 to 30), each run warms up for 76 frames and repeats
the same 61-frame lighting cycle for at least N seconds. Omit the option
for 15 warm-up frames and 61 timed frames. `samples` counts timed frames.
`presents` also includes warm-up and one final verification frame.

`draw_finish_ms_p50` and `p95` measure milliseconds for all draws in one
frame through `glFinish`.
`swaps_per_second` also includes event handling, clearing the buffer and
waiting for swaps. It measures synthetic throughput and can be limited by
the virtual display's refresh rate.

## How the host works

The [native host](host/main.cc) loads the client through an
[Android linker](host/linker.cmake) and handles startup, shutdown, JNI
and SDL3 calls. The [Blood event loop](runtime/lib.blood) tracks refresh
changes, processes early input without advancing a frame, requests meter
updates and checks smoke test completion. Blood also calculates
[render dimensions, pointer scale and Android display metrics](surface/lib.blood) and
[frame timing summaries](meter/lib.blood). The build links these packages
and the APK index into the host through [one C interface](runtime/abi.blood).

The [Blood APK index](depot/lib.blood) locates ZIP entries in a read-only
mapping. The [asset reader](host/assets.cc) returns views of stored entries
directly from the APK. For DEFLATE entries the updater prepares a separate
`deflated.bin` cache. On first use the reader checks the cached bytes against
the entry's CRC. If the cache is missing or invalid, it decodes the entry
from the APK. Subsequent lookups reuse the result.

## Reproduce the asset benchmark

After `bin/build` and package installation, run `bin/benchmark`. It warms
both paths, then alternates their order across 11 pairs of fresh processes.
Each run checks all bytes against a separate libzip decode. The timers
exclude installation, process startup, indexing and verification.

One warm-cache run covered 605 assets totaling 94,194,517 bytes. All bytes
used mapped storage on the mapped path. Median elapsed times were as follows.

| Workload | ZIP reader | Mapped reader |
| --- | ---: | ---: |
| Obtain a view of every asset | 43.511 ms | 1.131 ms |
| Obtain views and read every byte for CRC32 | 47.567 ms | 6.581 ms |
| Repeat cached lookups 64 times | 0.612 ms | 0.612 ms |

The second row includes the first pass. Requesting a view alone can defer
page faults. These timings describe local asset access only. They provide
no evidence of a gameplay FPS advantage.

## License

Stain is distributed under the [GNU GPL v3](LICENSE). See the
[third-party notices](host/THIRD-PARTY-NOTICES.md) for the linker and
Android headers. Roblox is a trademark of Roblox Corporation. This is an
independent, unofficial project.
