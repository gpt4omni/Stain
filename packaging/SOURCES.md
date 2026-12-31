# Stain 0.6.0 package sources

The [v0.6.0 tree](https://github.com/gpt4omni/Stain/tree/v0.6.0)
contains the Stain sources, build scripts and [Android compatibility layer
notices](https://github.com/gpt4omni/Stain/blob/v0.6.0/host/THIRD-PARTY-NOTICES.md).
See [Building Stain](https://github.com/gpt4omni/Stain/blob/v0.6.0/docs/build.md)
for the packaging commands.

Both packages carry a small OpenJDK runtime and the Android Open Source
Project's APK verifier. The updater runs them to verify an installation.
The AppImage reads Java from its compressed filesystem. The Flatpak
[unpacks Java](https://github.com/gpt4omni/Stain/blob/v0.6.0/tools/packages.py)
into a private temporary directory for each check, then removes it.
The original notices and licenses are in `verify-android/` alongside the launcher.

- [Eclipse Temurin 17.0.21.1+2](https://github.com/adoptium/temurin17-binaries/releases/tag/jdk-17.0.21.1%2B2) · [OpenJDK sources](https://github.com/adoptium/temurin17-binaries/releases/download/jdk-17.0.21.1%2B2/OpenJDK17U-jdk-sources_17.0.21.1_2.tar.gz) · [Temurin build scripts](https://github.com/adoptium/temurin-build)
- [Android apksig 9.5.3 source archive](https://dl.google.com/dl/android/maven2/com/android/tools/build/apksig/9.5.3/apksig-9.5.3-sources.jar) · Apache 2.0
- [Blood 0.0.22](https://github.com/anomalyco/blood)

The Flatpak uses [GNOME Platform 51](https://gitlab.gnome.org/GNOME/gnome-build-meta).
The release builders include these libraries from Arch Linux as needed.
Each package carries its applicable notices.

| Library | Source and build recipe |
| --- | --- |
| libzip 1.11.4 | [libzip](https://gitlab.archlinux.org/archlinux/packaging/packages/libzip) |
| libdeflate 1.26 | [libdeflate](https://gitlab.archlinux.org/archlinux/packaging/packages/libdeflate) |
| json-c 0.19 | [json-c](https://gitlab.archlinux.org/archlinux/packaging/packages/json-c) |
| bzip2 1.0.8 | [bzip2](https://gitlab.archlinux.org/archlinux/packaging/packages/bzip2) |
| libelf 0.197 | [elfutils](https://gitlab.archlinux.org/archlinux/packaging/packages/elfutils) |
| libgcc and libstdc++ 16.2.1 | [GCC](https://gitlab.archlinux.org/archlinux/packaging/packages/gcc) |

The AppImage also includes [SDL 3.4.22](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.22),
[Debian libsecret 0.21.7-1](https://sources.debian.org/src/libsecret/0.21.7-1/)
and the [AppImage Type 2 runtime](https://github.com/AppImage/type2-runtime/tree/20251108).
The [AppImage builder](https://github.com/gpt4omni/Stain/blob/v0.6.0/bin/build-appimage)
records the download URLs, checksums and SDL configuration.

Roblox is downloaded separately. Neither package distributes Roblox software,
game assets, or player data.
