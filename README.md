# Stain

An experimental Linux x86-64 launcher for the signed Android build of Roblox.
Stain runs the x86-64 engine directly alongside a local build of the
[Cordial 0.37.2 runtime](https://github.com/luohoa97/cordial/tree/4b03f27909713721182c7fed0ba04e1efbc43ba9).
The launcher, mapped asset reader and frame statistics are written in
[Blood](https://github.com/anomalyco/blood). The Android compatibility layer
uses Rust and C++, with a Python helper for package installation.

**Demo status** — The signed Android client 2.749.1427 reached the landing
screen on Wayland with a GTX 1080 Ti. Sign-in, joining a live experience and
performance against Sober still need a player test. This is an unofficial
project. A Roblox update can affect compatibility.

## Try it

Open **Stain** in the app launcher, sign in through the Roblox window and pick an
experience. Use **Play and record frame statistics** from the desktop
entry's actions or start `stain meter` in a terminal to time gameplay. The
default launch keeps the reporting worker off.

| Command | What it does |
| --- | --- |
| `stain` | Start with a separate Stain profile. |
| `stain play 1818` | Request a place by numeric ID. |
| `stain meter` | Open Roblox and record local Vulkan present intervals. Accepts an optional place ID. |
| `stain report` | Show the latest sample, even after exit. |
| `stain doctor` | Check the local runtime, helper and package receipt. |
| `stain smoke` | Run for 15 seconds with timing and startup diagnostics. |
| `stain sync` | Check APKPure for a newer signed x86-64 build. |
| `stain import base.apk` | Verify and install a local APK. Supply a matching x86-64 split as a second argument if needed. |

For a comparison with Sober, use the same experience, camera, resolution,
graphics level, frame cap and display settings. Warm up both clients. Alternate
several runs of the same route and use the same in-game frame counter in both.
Record the initial join time separately. If both hit the cap, compare stalls
and frame times with the same measurement tool in both clients.

Stain's [meter](meter/README.md) reports a rolling window of up to 1,024 Vulkan
present intervals. Read `stain report` during steady gameplay. Menus, idle
pauses and loading screens can replace the sample. The meter measures when
the client calls present, before the display driver handles the frame. It
doesn't measure input latency. The GLES path has no sample.

## Build and install

Use Linux x86-64 with a working graphics driver. The tested toolchain included
Blood 0.0.22, Rust with Cargo, Clang, Git, Bash, GNU coreutils with
`mv --exchange`, `flock`, pkg-config and Python 3.11 or newer at
`/usr/bin/python3`. Install GTK 4.12+, libadwaita 1.5+, zlib-ng with its
native API, and their development files. Include PipeWire headers for audio.
For APK verification install Java 17+ and Android SDK Build Tools with
`aapt` and `apksigner`. The helper searches `ANDROID_HOME`,
`ANDROID_SDK_ROOT`, `~/Android/Sdk` and the executable search path.

```sh
bin/build
bin/test
bin/install --no-build
~/.local/bin/stain sync
~/.local/bin/stain doctor
~/.local/bin/stain meter
```

The build fetches the pinned Cordial source, its linker and JNI submodules,
and locked Cargo dependencies. It applies [the patches](native/) and links
the two Blood libraries into the runtime. The launcher replaces itself with
the runtime on startup. This build uses the Android client without VR or
embedded WebKit. Web links use the default browser. Sign-in challenges that
need an embedded browser may fail. The desktop entry leaves URL associations
alone.

The user installation goes into `~/.local/lib/stain` with an executable link
in `~/.local/bin`. On the test machine the launcher was 466,304 bytes and
the runtime was 15,939,776 bytes. Including the Python helper they total
15.66 MiB, excluding system libraries, compiler output and game data. The
installed game package and extracted files took about 437 MiB.

## How the reader works

The host already extracts assets for filesystem access. Re-inflating those
same bytes for Android asset handles wastes time and memory. Stain indexes
the APK once and initializes each entry independently. For files from 16 KiB
through 256 MiB, Blood maps the extracted file read-only and checks its length
and CRC against the ZIP entry using zlib-ng. Missing or inconsistent data
falls back to APK decoding. Successful mappings live until exit. Updates
select a new version directory so a running game keeps its existing files.

The texture decoder also precomputes ETC2 subblock palettes before selecting
pixels. The [texture tests](tests/perf/README.md) compare output against the
pinned original across control bytes, orientations, alpha modes and cropped
edges.

## Reproduce the measurements

Run after building and installing the game package. The asset benchmark
reads local files without launching the game.

```bash
bin/benchmark
rev=$(cat native/{runtime,meter,perf}.patch | sha256sum | cut -c1-16)
python3 tests/perf/compare.py "build/cordial-4b03f27909-$rev" --cpu x86-64
```

On an Intel Core i9-11900, 11 alternating pairs produced these medians
with a warm Linux page cache. The control uses the original ZIP reader in
the same runtime. All 94,194,517 bytes across 605 assets matched a separate
ZIP decode. The mapped path covered 93,361,881 bytes.

| Workload | ZIP | Stain |
| --- | ---: | ---: |
| First read of all assets in a fresh process | 59.124 ms | 8.493 ms |
| 64 passes over cached entries | 1.227 ms | 0.915 ms |

The timer excludes extraction, process startup and the verification pass.
In separate single-worker tests on synthetic 1024×1024 textures, CPU decode
was 3.43–4.14× faster on pseudorandom bytes and 1.42–1.60× faster on zeroes.
These results apply to the work measured. They give no estimate of a
gameplay FPS advantage over Sober.

## Packages and local data

The first launch can download an APK from the third-party APKPure mirror.
After a successful update check or import, normal launches wait 24 hours
before checking again. New packages must pass Android signature verification
against [Roblox's published certificates](https://www.roblox.com/.well-known/assetlinks.json),
package, version and ABI checks. Subsequent launches check a local file
metadata receipt. The receipt and asset CRCs detect changes and corruption.
They cannot authenticate content against a malicious local writer.

Data lives under `$XDG_DATA_HOME/stain` or `~/.local/share/stain` by default.
The profile can contain private account data. Keep it and diagnostic logs
private. The optional meter only writes timing summaries to `frames.json`.
No account or Roblox game files are included in this repository.

## Credits and license

Stain is distributed under the [GNU GPL v3](LICENSE). The runtime builds on
[Cordial](https://github.com/luohoa97/cordial) and its contributors' Android
compatibility work. [Mocktail](https://github.com/komaruworld/mocktail)
was a reference for the architecture. See the upstream [notice](native/NOTICE)
and [third-party notices](native/THIRD-PARTY-NOTICES.md). Roblox is a
trademark of Roblox Corporation. This project is independent of Roblox.
