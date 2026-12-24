# Stain 0.2.0

Stain is an experimental Linux x86-64 launcher and compatibility host for
the unmodified x86-64 Android build of Roblox. It runs the native client
in a desktop window. The repository contains no Roblox APK or game assets.

**Compatibility is incomplete.** On this Linux host, Roblox for Android
2.749.1427 (24086) reached the menus, but recent attempts to join public
experiences returned error 524 before the client confirmed loading.
In-game performance remains unverified.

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
- SDL3, Vulkan, EGL, OpenGL ES 2, libelf, libzip, libdeflate, zlib and
  zlib-ng with its native API.
- JDK 17+ with JNI headers. Set `JAVA_HOME` if CMake cannot find the JDK.
  Package verification uses `aapt` and `apksigner` from Android SDK Build
  Tools. Set `ANDROID_HOME` to the SDK, use `~/Android/Sdk`, or put both
  tools on `PATH`.

Run from the repository root. The build downloads the pinned Android linker,
its two submodules and OpenSL ES headers. The tests use synthetic fixtures.

```sh
bin/build
bin/test
bin/install --no-build
```

The installer puts the programs in `~/.local/lib/stain`, links
`~/.local/bin/stain` and adds **Stain** to the desktop application menu.
Run `bin/install` to build and install in one step. The examples below assume
`~/.local/bin` is on `PATH`.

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
| `stain` or `stain play` | Launch with the player profile. |
| `stain smoke` | Run a 15-second startup test in a separate profile. |
| `stain meter` | Launch with [frame timing](meter/README.md) enabled. |
| `stain report` | Print the latest timing window as JSON, including menus. |
| `stain report game` | Print the latest frame sample from a loaded game as JSON. |
| `stain assets` | Time the mapped asset reader and verify every asset. |
| `stain assets zip` | Repeat with the ZIP reader as a baseline. |
| `stain doctor` | Check for the runtime, installer and current package receipt. |

Menus and join attempts leave the last gameplay report in place, so it can
come from an earlier session. `stain report game` ignores older samples that
lack load confirmation. Run `stain meter` and wait for an experience to load
to record a new one.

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
under `$XDG_DATA_HOME/stain`, defaulting to `~/.local/share/stain`. The
native client runs with your user permissions. Keep profiles and logs private.

## How the host reads assets

The [C/C++ host](host/) uses a [generic Android linker](host/linker.cmake)
to load the client's native library. Stain supplies Android and JNI adapters
for the application lifecycle, assets, graphics, input and audio. SDL3 handles
desktop windows, events and audio. [Blood](meter/lib.blood) computes the
frame timing summaries.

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
