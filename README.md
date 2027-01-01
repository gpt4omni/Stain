<h1 align="center">
  <img src="packaging/launcher.svg" width="448" alt="Stain">
</h1>
<p align="center"><strong>Stupidly fast. Lightweight. Written in Blood.</strong></p>
<p align="center">
  <a href="https://github.com/gpt4omni/Stain/releases/download/v0.7.0/Stain-0.7.0-x86_64.flatpak"><strong>Download Flatpak</strong></a>
  &nbsp; · &nbsp;
  <a href="https://github.com/gpt4omni/Stain/releases/download/v0.7.0/Stain-0.7.0-x86_64.AppImage"><strong>Download AppImage</strong></a>
  &nbsp; · &nbsp;
  <a href="https://github.com/gpt4omni/Stain/releases/tag/v0.7.0">0.7.0 release notes</a>
</p>

Stain brings the Android edition of Roblox to Linux. Set a frame rate,
pick a resolution and press **Open**. The launcher exits when the player
starts. Together, the x86-64 launcher and native host weigh **1.30 MiB**,
excluding Roblox and bundled dependencies.

[Blood](https://github.com/anomalyco/blood) powers the launcher, event loop,
asset index, display calculations and frame meter. Native C and C++ adapters
connect the player to Linux. GTK 4 and Python provide the desktop controls.

<p align="center">
  <img src="docs/split-launcher.png" width="48%" alt="Stain’s Split launcher with a red and black striped S, quick settings and Open">
  <img src="docs/split-settings.png" width="48%" alt="Display settings for a stretched 1280×960 base at 75% render scale">
</p>

**New in 0.7** · [Signed launcher updates](docs/guide.md#update-stain) ·
[Camera fade fix](docs/guide.md#camera-and-frame-rate) ·
[Performance measurements](docs/benchmarks-0.7.md)

[True stretch](docs/guide.md#true-stretch) ·
[Rejoin](docs/guide.md#rejoin-a-public-server) ·
[Custom shaders](docs/guide.md#optional-shaders) ·
[FastFlags](docs/guide.md#fastflags)

**Split** is the default theme. To change it, open **Settings → General → Theme**
and select **Save**. You keep your game settings across all five designs.

<details>
<summary>See Rift, Afterimage, Draft and Weave</summary>

<p align="center">
  <img src="docs/rift-launcher.png" width="48%" alt="Rift launcher">
  <img src="docs/afterimage-launcher.png" width="48%" alt="Afterimage launcher">
  <img src="docs/draft-launcher.png" width="48%" alt="Draft launcher">
  <img src="docs/weave-launcher.png" width="48%" alt="Weave launcher">
</p>

</details>

## Install

Choose a package for **Linux x86-64**. The Flatpak download is **10.3 MiB**
and the AppImage is **16.1 MiB**. Both support Wayland and X11.
The first time you press **Open**, Stain downloads Roblox from APKPure
and checks its Android signature against the official signing certificates.
The verification tools come with the download. Interrupted downloads retry
automatically. See [first-install help](docs/guide.md#if-the-first-roblox-install-fails) if the problem persists.

### Flatpak · recommended

Open the [Flatpak bundle](https://github.com/gpt4omni/Stain/releases/download/v0.7.0/Stain-0.7.0-x86_64.flatpak)
in your software center and select **Install**. Or run these commands
from your downloads folder with [Flatpak](https://flatpak.org/setup/) installed.

```sh
flatpak install --user --bundle ./Stain-0.7.0-x86_64.flatpak
flatpak run io.github.gpt4omni.Stain
```

You can now open **Stain** from your app menu. Flatpak keeps its game files
and settings separate from the AppImage and native installs. The 0.7
bundle sets up a signed update source. You can also install from the
[Flatpak reference](https://github.com/gpt4omni/Stain/releases/download/v0.7.0/io.github.gpt4omni.Stain.flatpakref).

### AppImage · portable

Download the [AppImage](https://github.com/gpt4omni/Stain/releases/download/v0.7.0/Stain-0.7.0-x86_64.AppImage),
make it executable and run it.

```sh
chmod +x Stain-0.7.0-x86_64.AppImage
./Stain-0.7.0-x86_64.AppImage
```

Use a desktop with glibc 2.38+, Python 3.11+, PyGObject and GTK 4.
Keep the file in a writable folder. Install GnuPG with `gpgv` for signed updates.
For in-app web pages such as the server list, install [WebKitGTK](docs/guide.md#game-pages-and-servers).
If FUSE is unavailable, run `./Stain-0.7.0-x86_64.AppImage --appimage-extract-and-run`.

### ARM64 and Fedora Asahi Remix · experimental

[ARM64 AppImage](https://github.com/gpt4omni/Stain/releases/download/v0.7.0-arm64.1/Stain-0.7.0-aarch64.AppImage)
 · [Archive without FUSE](https://github.com/gpt4omni/Stain/releases/download/v0.7.0-arm64.1/Stain-0.7.0-aarch64.tar.gz)
 · [Setup and compatibility](https://github.com/gpt4omni/Stain/blob/v0.7.0-arm64.1/docs/arm64.md)

The ARM64 build targets Linux with 4 KiB or 16 KiB pages, including Fedora
Asahi Remix on supported Macs. Keep the AppImage in a permanent folder
and run these commands there to check your system and add Stain to your
desktop app menu.

```sh
chmod +x Stain-0.7.0-aarch64.AppImage
./Stain-0.7.0-aarch64.AppImage doctor --system
./Stain-0.7.0-aarch64.AppImage --install-desktop
```

We haven't verified this build on Apple Silicon. On Asahi, start windowed
and leave **Settings → Display → Resolution** on **Logical** to limit HiDPI memory use.

### Updates

Moving from 0.6 or earlier? Install 0.7 once using the same package type.
After that, open the download arrow in the top right of the launcher to
check for updates. AppImages and native user installs check daily by
default. You can turn **Install automatically** off there. Flatpak uses
your desktop’s update service. [How updates work](docs/guide.md#update-stain).

## Play

| I want to… | How |
| --- | --- |
| Get more frames | Choose **Display → FPS target** up to 4,000, or use **In-game**. Set a separate **Background FPS** limit to save power when you switch windows. |
| Fill my screen at 4∶3 | Choose **Display → Resolution → Stretch**, pick a preset or type a size, then press **F11** in the player. Requires Wayland with viewport support. |
| Go back to the same server | Choose a public server under **Servers → View**. After it loads, use **Rejoin** in the launcher or **Ctrl+Shift+J** from Home. Ordinary Play doesn't supply a server ID. |
| Turn faster | Hold **←** or **→**. Change **General → Arrow speed** or use **Game keys** for steering. |
| Adjust audio | Set **General → Volume**. Press **Ctrl+Shift+M** to mute or unmute for this session. |
| Use a shader | On Wayland, choose **Shaders** for Vivid, Sharpen, CRT or a trusted `.fx` file. [Experimental](docs/guide.md#optional-shaders). Requires Gamescope and the native build or AppImage. |
| Manage FastFlags | Open **Settings → FastFlags** to review, import and save allowlisted settings for the next launch. Roblox may ignore individual flags. |
| Stay signed in | Unlock your desktop keyring. Sign out in Roblox to clear the saved session. |

Hold the right mouse button to turn past the window edge. Hold an interaction
key to complete a timed prompt. Press **F11** or **Left Alt+Enter** to toggle
fullscreen. See the [player guide](docs/guide.md) for shortcuts, examples and
troubleshooting.

## Performance

In 12 launches per version, 0.7.0 drew the launcher in **240 ms** at the
median, down from **274 ms** in 0.6.0. It creates the settings pages when
you first open them. Repeated asset lookups took **33% less time** in
our local test.

Stain 0.7.0 averaged **3,168 FPS** in 1 Player Baseplate (−1.8% vs 0.6.0).
In Tower of Hell, with detailed profiling enabled on both versions, it
averaged **1,287 FPS** (+0.2%). Both tests counted frames submitted to
Wayland at 1280×720 and included time lost to pauses.
[See the launch pairs, 1% lows, memory use and test setup](docs/benchmarks-0.7.md).

### Earlier benchmarks

On Roblox Home, [0.6.0 made 86% fewer camera checks](docs/benchmarks-0.6.md)
during scrolling. In a game it still checked on every tick.

Compared with 0.4.0 across 24 local runs, Stain 0.5.0 cut median RAM use
by **24 MiB** in 1 Player Baseplate and **29 MiB** in Tower of Hell. It averaged
**3,511 FPS** in Baseplate (+4.0%) and **1,464 FPS** in the tower (−3.1%).

![Stain 0.5.0 and 0.4.0 game submissions, 1% lows and resident memory](docs/benchmarks-0.5.svg)

We counted new game buffers submitted to Wayland on a Core i9-11900 and
GTX 1080 Ti at 1280×720. Your display can show fewer frames. The averages
include three pauses of about 4.7 seconds across the two versions.
[See the test setup and individual runs](docs/benchmarks-0.5.md) or
[read the earlier comparison with Sober and Cordial](docs/benchmarks.md).

Stain reads uncompressed assets directly from the mapped APK. In a
[warm-cache benchmark](docs/build.md#reproduce-the-asset-benchmark),
getting a view of 605 assets took **1.22 ms** with the mapped reader
and **33.59 ms** with the ZIP reader.

To measure your setup, choose **Settings → General → Performance data → Detailed profile**,
select **Save**, then **Open**. Play for at least a minute, close the player
and run one of the following commands.

```sh
flatpak run io.github.gpt4omni.Stain analyze
# Or, for the AppImage
./Stain-0.7.0-x86_64.AppImage analyze
```

The report includes FPS, 1% lows, gaps longer than 100 ms, gameplay RAM,
CPU use, GPU activity when available and time spent waiting on the driver.
Recording is off by default. Run `stain diagnostics` for a local summary of
your setup and any saved measurements.

## About Stain

Stain is an early, independent project. It works with the unmodified
Android player, and compatibility can change as Roblox updates.

[Player guide](docs/guide.md) · [Build from source](docs/build.md) ·
[Frame meter](meter/README.md) · [Package sources](packaging/SOURCES.md) ·
[GPL v3](LICENSE)

Roblox is a trademark of Roblox Corporation. Stain is unofficial and ships
separately from Roblox and its game assets.
