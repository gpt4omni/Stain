# Building Stain

For ready-to-run packages, see the [install guide](../README.md#install).

## Build and install

Use a Linux x86-64 system with glibc, Wayland or X11 and working graphics
drivers. Install the following tools and development files.

- [Blood](https://github.com/anomalyco/blood) 0.0.22, Clang and Clang++ with
  C++20 support, CMake 3.22+, Ninja, Git, pkg-config and a C compiler at `cc`.
- Bash, `flock`, GNU coreutils with `mv --exchange`, and Python 3.11+ at
  `/usr/bin/python3`.
- GnuPG with `gpgv` for [signed Stain updates](guide.md#update-stain).
- The desktop launch screen uses PyGObject and GTK 4 (`python-gobject`
  and `gtk4` on Arch Linux). Direct launches work without GTK.
- The optional in-app page viewer uses PyGObject with Soup 3 and WebKitGTK
  2.42 or newer. It supports the WebKit 6.0 and WebKit2 4.1 bindings.
- SDL3, Vulkan, EGL, OpenGL ES 2, `wayland-egl`, libelf, libzip, libdeflate,
  libsecret and json-c. The build requires `wayland-egl` even if you use X11.
- JDK 17+ with JNI headers. Set `JAVA_HOME` if CMake cannot find the JDK.
  Package verification uses `aapt` and `apksigner` from Android SDK Build
  Tools. Set `ANDROID_HOME` to the SDK, use `~/Android/Sdk`, or put both
  tools on `PATH`.

Run from the [Blood workspace](../workspace.blood) root. For a quick offline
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
The commands in the player guide assume `~/.local/bin` is on `PATH`.
Running `build/stain` from a checkout leaves updates to the developer.
An installation made by `bin/install` follows signed releases by default.
For local changes, switch off **Install automatically** via the download
arrow in the launcher or run the build in place.

## Build the release packages

These commands target an Arch Linux x86-64 build machine. For 0.7.0
we built the native host with Clang 23.1.3, GNU ld 2.47 and the JNI
headers from Eclipse Temurin 21.0.12.1+1. JDK 17 headers also pass the
test suite, but produce a different binary. CMake caches its choice of
headers. To match the release, use a clean source directory and set
`JAVA_HOME` to the JDK 21 installation before running `bin/build`.

For `bin/build-verifier`, set `JAVA_HOME` to Eclipse Temurin 17.0.21.1+2
with `jlink` and `javac`. The verifier builder fetches a pinned Android
apksig library and creates a small Java image for it. The AppImage runs Java
from its compressed filesystem. The Flatpak unpacks Java into a private
temporary directory for package verification and removes it afterward.
Allow about 34 MiB of temporary space during this check. Neither package
requires a system JDK or Android SDK.

Install Flatpak, GNOME Platform 51, desktop-file-utils and AppStream with
`appstreamcli compose` for the Flatpak. For the AppImage, install curl,
binutils, tar, xz, gzip, and development files for the SDL Wayland, X11
and audio backends. See [package sources](../packaging/SOURCES.md).

```sh
bin/build
bin/test
bin/build-verifier
bin/build-flatpak
bin/build-appimage --no-build
bin/build-native
(cd dist && sha256sum Stain-0.7.0-x86_64.{AppImage,flatpak} Stain-0.7.0-x86_64-native.tar.gz > SHA256SUMS)
```

The builders write to `dist/`. Run `bin/build-appimage` without arguments
to rebuild the binaries and verifier first. The Flatpak builder uses the
installed platform and runs a dependency check inside it. The AppImage
builder checks the versioned glibc symbols and tests the extracted image.
`bin/build-native` packages the x86-64 binaries and desktop files for the
installed native updater. It requires the same system libraries as a local build.

### Release signing

The official builders use a dedicated signing key. The public key is
embedded in [the updater](../tools/updates.py). Forks should use their
own key, application ID and repository URLs. Keep the signing directory
outside the source tree and the distributed packages.

Set `STAIN_FLATPAK_GNUPGHOME` to the signing directory and
`STAIN_FLATPAK_SIGN` to the full fingerprint before running
`bin/build-flatpak`. This signs the Flatpak commit and repository summaries,
embeds the public certificate and origin in the bundle and emits
`dist/io.github.gpt4omni.Stain.flatpakref` and `dist/flatpak-repo-0.7.0/`.
Publish the public repository files on the `flatpak` branch. Verify the new
commit with a fresh Flatpak installation before announcing the release.
With neither variable set the builder produces a standalone local bundle.

Stage the x86-64 packages under `dist/v0.7.0/` and the ARM64 AppImage
under `dist/v0.7.0-arm64.1/`. Keep the two signing variables set.

```sh
bin/sign-updates dist/v0.7.0 dist/v0.7.0-arm64.1
```

The signer verifies its output against the embedded key. Upload both
`Stain-updates.json` and `Stain-updates.json.sig` with the stable release.
Both architectures use this manifest. Make the matching ARM64 prerelease
available first, then publish the x86-64 tag as the latest stable release.
If a package changes, rebuild the manifest and the release checksums.

## Test the event loop

For a synthetic event-loop test, run
`cmake --build build/standalone --target stain-latency`, then
`SDL_VIDEO_DRIVER=dummy build/standalone/stain-latency --stress`.

Run `build/standalone/stain-latency --input` to compare empty polls and
bursts of 1 to 256 mouse motions with profiling counters off and on.
Each case warms up for 64 pumps and reports p50, p95 and p99 wall time
in nanoseconds over the next 2,048 pumps. The timer covers the SDL pump
and counting callback. It excludes enqueue time, OS input delivery and
rendering. Compare repeated runs on the same idle machine. The `display`
test checks input order and wakeups using a frozen clock.

To measure how long a queued message waits for the main thread, compare
two FPS targets on an idle machine.

```sh
STAIN_FPS_TARGET=500 build/standalone/stain-latency --dispatch
STAIN_FPS_TARGET=2000 build/standalone/stain-latency --dispatch
```

The test simulates foreground gameplay with and without a blocking callback.
It measures dispatch latency and CPU time. Use a loaded game and
`stain profile` to measure rendering performance.

To check focus changes without opening Roblox, run

```sh
STAIN_BACKGROUND_FPS=30 build/standalone/stain-latency --background
STAIN_FPS_TARGET=4000 build/standalone/stain-latency --pacing
```

The first test simulates Vulkan submissions. While the window is
unfocused, the renderer should average about 33,333 µs per call. Regaining
focus or closing the window should release a waiting renderer. The second
test compares message delays on Home and in a game with a simulated
renderer. `bin/test` checks the scheduling rules without relying on timings.

### Test key holds and playback

```sh
ctest --test-dir build/standalone --output-on-failure -R '^(input|ime|audio|java_adapter)$'
```

The input tests hold E while moving, inject keyboard repeats and check
release on focus loss. They also time arrow turns at different polling
rates and check short taps, opposing keys and text entry.
The audio tests feed synthetic samples through
the Java and OpenSL ES adapters and verify SDL mixing, including mute and
shutdown while a writer is blocked. They use a dummy output device.

### Check first-person zoom

Run `ctest --test-dir build/standalone -R '^(input|display)$' --output-on-failure`
to check wheel and key triggers and frame timing. At very high frame rates the
avatar can stay opaque in first person or transparent after zooming out.
For explicit targets above 500 FPS, Stain briefly paces successful Vulkan
and EGL window presents at up to 240 FPS. The window ends 550 ms after the
last qualifying zoom action. Slower frames incur no extra wait.

To verify in a loaded game, zoom all the way in and back out, then repeat
with Shift Lock, a held right button, and the **I** and **O** keys. For
a free pointer, look for a center lock within 300 ms of a zoom-in or while
the zoom key is held. Wheel zoom also qualifies during a right drag, with
the pointer centered, or for one second after a zoom exits center lock.
Confirm that the avatar fades both ways and normal pacing resumes. Test
short reversals and long continuous zooms. Check that Home scrolling, the
**In-game** setting and targets of 500 FPS or less leave pacing unchanged.

### Test rendering without a client

After `bin/build`, run `tests/test_display_wayland.sh` to check EGL resizing
at 100%, 75%, 50% and 25% with headless Weston 15, Pixman and Mesa software
rendering. The same suite exercises fixed landscape, portrait and odd sizes,
HiDPI output and restoration after fullscreen. It checks the viewport source
and destination to catch cropping during a stretch.

For GPU timings, run the optional [OpenGL ES 2 benchmark](../tests/gpu.cc).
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

To check EGL pacing, repeat a run at a fixed scale with
`STAIN_FPS_TARGET=2000` in the benchmark environment. Compare it with the
same run at `STAIN_FPS_TARGET=240` and with the variable unset. To exercise
the refresh-rate check, use `--refresh-rate=60000` and compare targets of
60 and 120. The GPU test binds through Stain's EGL adapter but runs without
the game's frame limiter. Its swap rate can exceed the requested target.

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

The [native host](../host/main.cc) loads the client through an
[Android linker](../host/linker.cmake) and handles startup, shutdown, JNI
and SDL3 calls. The [Blood event loop](../runtime/lib.blood) tracks refresh
changes, processes early input without advancing a frame, requests meter
updates and checks smoke test completion. Blood also calculates
[render dimensions, pointer scale and Android display metrics](../surface/lib.blood) and
[frame timing summaries](../meter/lib.blood). The build links these packages
and the APK index into the host through [one C interface](../runtime/abi.blood).

The [input adapter](../host/input.cc) maps each physical SDL key to a Linux
scan code and an Android key code. The engine expects those two codes in
that order for gameplay. Text entry uses the active keyboard layout.
In a loaded game, unmodified left and right arrows send horizontal pan
events so the player applies its current camera sensitivity. Stain uses
SDL timestamps to measure each hold. With `--arrows game` or a player
without pan support, Stain sends the original key events.

The [Blood APK index](../depot/lib.blood) locates ZIP entries in a read-only
mapping. The [asset reader](../host/assets.cc) returns views of stored entries
directly from the APK. For DEFLATE entries the updater prepares a separate
`deflated.bin` cache. On first use the reader checks the cached bytes against
the entry's CRC. If the cache is missing or invalid, it decodes the entry
from the APK. Subsequent lookups reuse the result.

On Vulkan devices with BC compression and no ETC2 support, the
[texture converter](../host/texture.cc) converts bundled ETC1 textures to
BC1 in memory on first use. This restores reflections and surface details
on affected GPUs. The APK, mapped cache and asset benchmark retain the
original bytes.

## Reproduce the asset benchmark

After `bin/build` and package installation, run `bin/benchmark`. It warms
both paths, then alternates their order across 11 pairs of fresh processes.
Each run checks all bytes against a separate libzip decode. The timers
exclude installation, process startup, indexing and verification.

A warm-cache run with Stain 0.5.0 covered 605 assets totaling 94,194,517 bytes. All bytes
used mapped storage on the mapped path. Median elapsed times were as follows.

| Workload | ZIP reader | Mapped reader |
| --- | ---: | ---: |
| Obtain a view of every asset | 33.585 ms | 1.215 ms |
| Obtain views and read every byte for CRC32 | 36.440 ms | 5.654 ms |
| Repeat cached lookups 64 times | 0.611 ms | 0.597 ms |

The second row includes the first pass. Requesting a view alone can defer
page faults. These timings describe local asset access only. They provide
no evidence of a gameplay FPS advantage.
