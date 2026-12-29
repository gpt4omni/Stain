# Building Stain

For ready-to-run packages, see the [install guide](../README.md#install).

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

## Build the release packages

These commands target an Arch Linux x86-64 build machine. Use a JDK 17
installation with `jlink` and `javac`. The release builds use Eclipse
Temurin 17.0.21.1+2. The verifier builder fetches a pinned Android apksig
library and creates a small Java image for it. The packages run without
a system JDK or Android SDK.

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
(cd dist && sha256sum Stain-*.flatpak Stain-*.AppImage > SHA256SUMS)
```

The builders write to `dist/`. Run `bin/build-appimage` without arguments
to rebuild the binaries and verifier first. The Flatpak builder uses the
installed platform and runs a dependency check inside it. The AppImage
builder checks the versioned glibc symbols and tests the extracted image.

## Test the event loop

For a synthetic event-loop test, run
`cmake --build build/standalone --target stain-latency`, then
`SDL_VIDEO_DRIVER=dummy build/standalone/stain-latency --stress`.

To measure how long a queued message waits for the main thread, compare
two FPS targets on an idle machine.

```sh
STAIN_FPS_TARGET=500 build/standalone/stain-latency --dispatch
STAIN_FPS_TARGET=2000 build/standalone/stain-latency --dispatch
```

The test simulates foreground gameplay with and without a blocking callback.
It measures dispatch latency and CPU time. Use a loaded game and
`stain profile` to measure rendering performance.

### Test key holds and playback

```sh
ctest --test-dir build/standalone --output-on-failure -R '^(input|ime|audio|java_adapter)$'
```

The input tests hold E while moving, inject keyboard repeats and check
release on focus loss. The audio tests feed synthetic samples through
the Java and OpenSL ES adapters and verify SDL mixing, including mute and
shutdown while a writer is blocked. They use a dummy output device.

### Test rendering without a client

After `bin/build`, run `tests/test_display_wayland.sh` to check EGL resizing
at 100%, 75%, 50% and 25% with headless Weston 15, Pixman and Mesa software rendering.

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
same run at `STAIN_FPS_TARGET=240` and with the variable unset. The GPU
test binds its context through Stain's EGL adapter, so the first run also
exercises the high-target swap interval request.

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
