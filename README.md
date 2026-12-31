<h1 align="center">
  <img src="packaging/launcher.svg" width="448" alt="Stain">
</h1>
<p align="center"><strong>Stupidly fast. Lightweight. Written in Blood.</strong></p>
<p align="center">
  <a href="https://github.com/gpt4omni/Stain/releases/download/v0.5.2/Stain-0.5.2-x86_64.flatpak"><strong>Download Flatpak</strong></a>
  &nbsp; · &nbsp;
  <a href="https://github.com/gpt4omni/Stain/releases/download/v0.5.2/Stain-0.5.2-x86_64.AppImage"><strong>Download AppImage</strong></a>
  &nbsp; · &nbsp;
  <a href="https://github.com/gpt4omni/Stain/releases/tag/v0.5.2">0.5.2 release notes</a>
</p>

Stain runs the Android edition of Roblox on Linux. Choose your
FPS target and render scale in **Settings**, then select **Save** and
**Open**. The launcher exits when the player starts. Together, the
launcher binary and native host weigh **1.25 MiB** on x86-64, excluding Roblox
and bundled dependencies.

[Blood](https://github.com/anomalyco/blood) powers the launcher, event loop,
asset index, display calculations and frame meter. Native C and C++ adapters
connect the player to Linux. GTK 4 and Python provide the desktop controls.

<p align="center">
  <img src="docs/split-launcher.png" width="48%" alt="Stain’s Split launcher with a red and black striped S, quick settings and Open">
  <img src="docs/split-settings.png" width="48%" alt="Split settings showing FPS target, render scale, resolution, performance data, arrows and theme">
</p>

**Split** is the new default. Select the gear, choose **Theme** and press
**Save** to switch designs. Your game settings stay the same.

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

Open the [Flatpak bundle](https://github.com/gpt4omni/Stain/releases/download/v0.5.2/Stain-0.5.2-x86_64.flatpak)
in your software center and select **Install**. Or run these commands
from your downloads folder with [Flatpak](https://flatpak.org/setup/) installed.

```sh
flatpak install --user --bundle ./Stain-0.5.2-x86_64.flatpak
flatpak run io.github.gpt4omni.Stain
```

You can now open **Stain** from your app menu. Flatpak keeps its game files
and settings separate from the AppImage and native installs.

### AppImage · portable

Download the [AppImage](https://github.com/gpt4omni/Stain/releases/download/v0.5.2/Stain-0.5.2-x86_64.AppImage),
make it executable and run it.

```sh
chmod +x Stain-0.5.2-x86_64.AppImage
./Stain-0.5.2-x86_64.AppImage
```

Use a desktop with glibc 2.38+, Python 3.11+, PyGObject and GTK 4.
For in-app web pages such as the server list, install [WebKitGTK](docs/guide.md#game-pages-and-servers).
If FUSE is unavailable, run `./Stain-0.5.2-x86_64.AppImage --appimage-extract-and-run`.

### ARM64 and Fedora Asahi Remix · experimental

[ARM64 AppImage](https://github.com/gpt4omni/Stain/releases/download/v0.5.2-arm64.1/Stain-0.5.2-aarch64.AppImage)
 · [Archive without FUSE](https://github.com/gpt4omni/Stain/releases/download/v0.5.2-arm64.1/Stain-0.5.2-aarch64.tar.gz)
 · [Setup and compatibility](https://github.com/gpt4omni/Stain/blob/v0.5.2-arm64.1/docs/arm64.md)

The ARM64 build targets Linux with 4 KiB or 16 KiB pages, including Fedora
Asahi Remix on supported Macs. Keep the AppImage in a permanent folder
and run these commands there to check your system and add Stain to your
desktop app menu.

```sh
chmod +x Stain-0.5.2-aarch64.AppImage
./Stain-0.5.2-aarch64.AppImage doctor --system
./Stain-0.5.2-aarch64.AppImage --install-desktop
```

We haven't verified this build on Apple Silicon. On Asahi, start windowed
and leave **Resolution** on **Logical** to limit HiDPI memory use.

### ARM64 and Fedora Asahi Remix · experimental

[ARM64 AppImage](https://github.com/gpt4omni/Stain/releases/download/v0.5.1-arm64.2/Stain-0.5.1-aarch64.AppImage)
 · [Archive without FUSE](https://github.com/gpt4omni/Stain/releases/download/v0.5.1-arm64.2/Stain-0.5.1-aarch64.tar.gz)
 · [Setup and compatibility](https://github.com/gpt4omni/Stain/blob/v0.5.1-arm64.2/docs/arm64.md)

Build 2 targets Linux ARM64 with 4 KiB or 16 KiB pages, including Fedora
Asahi Remix on supported Macs. Run `doctor --system` before the first
download. We have yet to verify gameplay on Apple Silicon.

## Play

- **Frame rate** — Keep the in-game limit or choose a target up to 4,000 FPS in **Settings**. Stain remembers your choice.
- **Mouse and keyboard** — Hold the right mouse button to keep turning past the window edge. Keep an interaction key held to complete timed prompts. Desktop repeat still works in text fields.
- **Fullscreen** — Toggle with **F11** or **Left Alt+Enter**.
- **Camera** — Left and right arrows follow your mouse sensitivity. For games with their own arrow controls, choose **Settings → Left/right arrows → Game keys**.
- **Audio** — Game sound follows your default desktop output.
- **Resolution** — On Wayland, choose **Native** for full display density or **Logical** for the desktop’s window dimensions. Adjust **Render scale** from 25% to 100% of that size.
- **Sign-in** — An unlocked desktop keyring can restore your session. Sign out in Roblox to clear it.

## Performance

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

To measure your setup, choose **Settings → Performance data → Detailed profile**,
select **Save**, then **Open**. Play for at least a minute, close the player
and run one of the following commands.

```sh
flatpak run io.github.gpt4omni.Stain analyze
# Or, for the AppImage
./Stain-0.5.2-x86_64.AppImage analyze
```

The report includes frame times, gameplay RAM, CPU use, GPU activity when available and
time spent waiting on the driver. Recording is off by default.

## About Stain

Stain is an early, independent project. It works with the unmodified
Android player, and compatibility can change as Roblox updates.

[Player guide](docs/guide.md) · [Build from source](docs/build.md) ·
[Frame meter](meter/README.md) · [Package sources](packaging/SOURCES.md) ·
[GPL v3](LICENSE)

Roblox is a trademark of Roblox Corporation. Stain is unofficial and ships
separately from Roblox and its game assets.
