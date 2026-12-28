<p align="center">
  <img src="packaging/stain.svg" width="88" alt="">
</p>
<h1 align="center">Stain</h1>
<p align="center"><strong>A fast, lightweight Roblox client for Linux, powered by Blood.</strong></p>
<p align="center">
  <a href="https://github.com/gpt4omni/Stain/releases/download/v0.3.0/Stain-0.3.0-x86_64.flatpak"><strong>Download Flatpak</strong></a>
  &nbsp; · &nbsp;
  <a href="https://github.com/gpt4omni/Stain/releases/download/v0.3.0/Stain-0.3.0-x86_64.AppImage"><strong>Download AppImage</strong></a>
  &nbsp; · &nbsp;
  <a href="https://github.com/gpt4omni/Stain/releases/tag/v0.3.0">0.3.0 release notes</a>
</p>

Stain runs the official Android x86-64 Roblox client directly on Linux.
The launcher and native host together weigh **1.25 MiB**. Once you press
**Open**, the launcher hands control to the player and gets out of the way.

The launcher, event loop, asset index, display calculations and frame meter
are written in [Blood](https://github.com/anomalyco/blood). Native C and C++
adapters connect the player to Linux. The desktop controls use GTK 4 and Python.

<p align="center">
  <img src="docs/launcher.png" width="48%" alt="Stain launcher with Open and Settings">
  <img src="docs/settings.png" width="48%" alt="Settings with a 2,000 FPS target, native resolution and detailed profiling">
</p>

## Install

Choose one package for **Linux x86-64**. Both support Wayland and X11.
The first time you press **Open**, Stain downloads Roblox from APKPure
and checks its Android signature against the official signing certificates.
The verification tools come with the download.

### Flatpak · recommended

Open the [Flatpak bundle](https://github.com/gpt4omni/Stain/releases/download/v0.3.0/Stain-0.3.0-x86_64.flatpak)
in your software center and select **Install**. Or run these commands
from your downloads folder with [Flatpak](https://flatpak.org/setup/) installed.

```sh
flatpak install --user --bundle ./Stain-0.3.0-x86_64.flatpak
flatpak run io.github.gpt4omni.Stain
```

You can now open **Stain** from your app menu. Flatpak keeps its game files
and settings separate from the AppImage and native installs.

### AppImage · portable

Download the [AppImage](https://github.com/gpt4omni/Stain/releases/download/v0.3.0/Stain-0.3.0-x86_64.AppImage),
make it executable and run it.

```sh
chmod +x Stain-0.3.0-x86_64.AppImage
./Stain-0.3.0-x86_64.AppImage
```

Use a desktop with glibc 2.38+, Python 3.11+, PyGObject and GTK 4.
If FUSE is unavailable, run `./Stain-0.3.0-x86_64.AppImage --appimage-extract-and-run`.

## Play

- **Frame rate** — Keep the in-game limit or choose a target up to 2,000 FPS in **Settings**. Stain remembers your choice.
- **Mouse and keyboard** — Hold the right mouse button to keep turning past the window edge. First person, Shift Lock and physical WASD keys work with desktop input.
- **Render scale** — On Wayland, lower the render resolution from 100% to 25% while keeping the same window size.
- **Sign-in** — An unlocked desktop keyring can restore your session. Sign out in Roblox to clear it.

## Performance

In a headless Tower of Hell playtest, Stain 0.3.0 averaged **651 FPS**
over 66.72 seconds of loaded gameplay at 1280×720. The system used a Core
i9-11900 and a GeForce GTX 1080 Ti. The profiler counted 43,452 successful
frame presentations. Actual frame rates depend on the scene and hardware.
The 2,000 FPS setting is a target.

Stain reads uncompressed assets directly from the mapped APK. In a
[warm-cache benchmark](docs/build.md#reproduce-the-asset-benchmark),
getting a view of 605 assets took **1.13 ms** with the mapped reader
and **43.51 ms** with the ZIP reader.

To measure your setup, choose **Settings → Performance data → Detailed profile**,
play for at least a minute, then close the player and run one of the following.

```sh
flatpak run io.github.gpt4omni.Stain analyze
# Or, for the AppImage
./Stain-0.3.0-x86_64.AppImage analyze
```

The report includes frame times, CPU use, GPU activity when available and
time spent waiting on the driver. Recording is off by default.

## About 0.3

Stain is an early, independent project. It works with the unmodified
Android player, and compatibility can change as Roblox updates.

[Player guide](docs/guide.md) · [Build from source](docs/build.md) ·
[Frame meter](meter/README.md) · [Package sources](packaging/SOURCES.md) ·
[GPL v3](LICENSE)

Roblox is a trademark of Roblox Corporation. Stain is unofficial and ships
separately from Roblox and its game assets.
