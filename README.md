# Stain 0.3.0

Stain runs the unmodified Android x86-64 build of Roblox on Linux x86-64.
The [Blood launcher](src/main.blood) starts an experimental compatibility
host with a [Blood event loop](runtime/lib.blood) and [C/C++ adapters](host/).
The client supplies the game engine. This repository contains no Roblox
APK or game assets.

Run `stain` for the launch screen. **Open** starts the player. **Settings**
lets you save an FPS target, render scale and recording mode. Ordinary
launches use the game's frame limit, 100% resolution and no recording.
For a direct launch, use `stain play`. For a [performance breakdown](#profile-a-game),
use `stain profile` and then `stain analyze`.

To address error 524 during public joins, the [startup sequence](host/activity.cc)
now supplies the Android production channel, release settings and app policy. The
[Java adapter](host/java.cc) reports the signed-in account to the client.
[Roblox also returns 524 for server or account restrictions](https://en.help.roblox.com/hc/en-us/articles/41933144508180-Error-Code-524-You-do-not-have-permission-to-join-this-game).

The host implements a subset of Android and JNI. Android media codecs and
image capture are unavailable. A successful startup test checks the app-ready
signal and presentation activity. It runs without a player sign-in.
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
- The desktop launch screen uses PyGObject and GTK 4 (`python-gobject`
  and `gtk4` on Arch Linux). Direct launches work without GTK.
- SDL3, Vulkan, EGL, OpenGL ES 2, `wayland-egl`, libelf, libzip, libdeflate,
  libsecret, json-c, zlib and zlib-ng with its native API. The build requires `wayland-egl`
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
| `stain` or `stain launcher` | Open the launch screen without starting the game or checking for updates. |
| `stain play` | Start the player directly. |
| `stain smoke` | Run a 15-second startup test in a separate profile. |
| `stain meter` | Launch with [frame timing](meter/README.md) enabled. |
| `stain profile` | Record both frame timing and per-interval performance data. |
| `stain analyze [FILE [FILE]]` | Summarize the newest profile, open a specific run or compare two runs. |
| `stain report` | Print the latest timing window as JSON, including menus. |
| `stain report game` | Print the last archived game sample as JSON. |
| `stain assets` | Time the mapped asset reader and verify every asset. |
| `stain assets zip` | Repeat with the ZIP reader as a baseline. |
| `stain doctor` | Check for the runtime, installer and current package receipt. |

The launch screen saves preferences in `$XDG_CONFIG_HOME/stain/launcher.json`
(normally `~/.config/stain/launcher.json`). The **Open** button applies
them on every launch. Direct commands and desktop shortcuts use their own
arguments. You can pass `--fps N` and `--scale N` in either order to
`play`, `meter`, `profile` or `smoke`.

With no valid installation, starting the player triggers a sync. After a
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

### Stay signed in

Sign in once in Stain after upgrading. Stain and Stain Meter share one
**Stain sign-in** entry in your desktop keyring. The [session adapter](host/session.cc)
saves the client's sign-in cookie and account fields together. It never
saves your password. An empty `.remember-sign-in` file in the player
profile lets Stain know it can look up the entry. Smoke runs skip the keyring.

This requires a running Secret Service provider, such as GNOME Keyring,
with its default collection unlocked. If the keyring is unavailable, Stain
can run without saving a sign-in. There is no plaintext fallback. Unlock
the keyring and relaunch Stain to use an existing saved session.

Sign out in Roblox to disable restoration and delete the saved entry. If
the keyring is locked during sign-out, Stain disables restoration and
the old item may remain in the keyring. You can remove it with your
desktop's keyring manager. Expired or revoked sessions require a new sign-in.

The startup and session handling follow the Android interfaces documented
by [Cordial](https://github.com/luohoa97/cordial/tree/aed936215a3ecad9306f4157f82af21d83410e8b/crates/cordial-runtime/src)
and [Mocktail](https://github.com/komaruworld/mocktail/blob/8423a4c43c4cfdce14510408c77b5239ebc49417/src/jnivm/jnivm.cc).
Stain uses its own keyring entries. The keyring integration test runs on
a temporary D-Bus session when `dbus-run-session`, `gdbus` and
`gnome-keyring-daemon` are installed.

## Camera and frame rate

Hold the right mouse button to turn past the window edge. Release it to
return the pointer to the start of the drag. In first person and Shift
Lock, Stain follows the game's request to keep the pointer centered.
Switching away from the game releases the pointer.

In a game, press **Esc** and open **Settings → Display & Graphics**.
Scroll past **Reduce motion** to **Maximum Frame Rate**. On build 24086
you can select **Default** or a limit from 60 to 240 FPS. Stain asks the
player to leave a loaded game on normal window close so it can save your
camera sensitivity and frame limit. A crash or forced exit can lose changes.

For a higher limit, choose **Settings → FPS target** in the launcher or
run `stain play --fps 2000`. A direct request accepts 30–2000 FPS for
one launch. Stain supplies the requested value through the player's
`FramerateCap` preference and preserves the previous in-game limit on
save unless you change it in the game. Select **In-game** to use your saved
in-game limit on future launches. Higher
targets can increase heat and power consumption. A target of 2,000 FPS
requires each frame to finish in 0.5 ms.

## Try a lower render resolution

On Wayland, run `stain play --scale 75` or choose **Play at 75% render scale**
from Stain's desktop menu. Stain keeps the same window size and adjusts
Android display density so controls keep their apparent size, subject to
pixel rounding. At 1920×1080, 75% requests a 1440×810 render target,
about 44% fewer pixels. Text and fine details may look softer. The setting
doesn't change the client's frame limit.

`--scale` accepts a whole percentage from 25 to 100 for one launch.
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
At 2,000 FPS its 1,024 intervals cover only 0.512 seconds. Use a detailed
profile to measure sustained throughput and catch stalls outside this window.

## Profile a game

Choose **Settings → Performance data → Detailed profile** or run
`stain profile --fps 2000`. Play for at least a minute. Leave the game,
then run `stain analyze`. Each run writes a private, timestamped JSONL
file under `$XDG_DATA_HOME/stain/profiles` (normally
`~/.local/share/stain/profiles`). The terminal prints its path on launch.
Profile files accumulate until you remove them.

For a comparison, run the same scene with one change, then pass the first
and second filenames to `stain analyze`. Keep the scene, camera, window size
and player count as similar as possible. Alternate the order on repeat runs.

```sh
stain profile --fps 2000 --scale 100
stain profile --fps 2000 --scale 75
stain analyze /path/to/first.jsonl /path/to/second.jsonl
```

- Gameplay FPS divides successful presents by elapsed time across intervals
  that start and end in a loaded game. The launch, menu and join still
  appear in the raw data. Frame-time percentiles are medians of individual
  intervals' percentiles. Lower p99 means fewer long gaps in a typical interval.
- The budget counts show how often a frame took longer than the requested
  interval or 16.67 ms. They include samples omitted from percentiles.
  The main thread's CPU time is part of the process total. GPU activity is optional.
  A device-wide reading includes other applications. If GPU activity is high,
  try reducing the scale and check both frame times and readability.
- Stage timings include waits and may overlap. For example, the activity tick
  includes the message callback. Driver calls measure host time. The
  `fence_wait` row excludes Vulkan calls with a zero timeout. The worker
  wait deliberately sleeps until a command arrives or its deadline expires.
  A sampled row counts every call but reports durations only for timed calls.
- Detailed measurement has overhead. Confirm changes with the lighter
  `stain meter`. Ordinary play disables both recorders. The profile format
  records aggregate counts and timings without account IDs, game names,
  typed text, session contents or GPU identifiers.

For a synthetic event-loop test, run
`cmake --build build/standalone --target stain-latency`, then
`SDL_VIDEO_DRIVER=dummy build/standalone/stain-latency --stress`.

### Test rendering without a client

After `bin/build`, run `tests/test_display_wayland.sh` to check EGL resizing
at 100%, 75%, 50% and 25% with headless Weston 15, Pixman and Mesa software rendering.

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

The [input adapter](host/input.cc) maps each physical SDL key to a Linux
scan code and an Android key code. The engine expects those two codes in
that order for gameplay. Text entry uses the active keyboard layout.

The [Blood APK index](depot/lib.blood) locates ZIP entries in a read-only
mapping. The [asset reader](host/assets.cc) returns views of stored entries
directly from the APK. For DEFLATE entries the updater prepares a separate
`deflated.bin` cache. On first use the reader checks the cached bytes against
the entry's CRC. If the cache is missing or invalid, it decodes the entry
from the APK. Subsequent lookups reuse the result.

On Vulkan devices with BC compression and no ETC2 support, the
[texture converter](host/texture.cc) converts bundled ETC1 textures to
BC1 in memory on first use. This restores reflections and surface details
on affected GPUs. The APK, mapped cache and asset benchmark retain the
original bytes.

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
