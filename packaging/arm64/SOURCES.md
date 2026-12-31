# Stain 0.5.1 experimental ARM64 package sources

[Source and build instructions](https://github.com/gpt4omni/Stain/blob/v0.5.1-arm64.1/docs/arm64.md)
cover the Linux AArch64 AppImage. See the bundled NOTICE and THIRD-PARTY-NOTICES.md
for the native host and linker. The ARM64 page-size patch is in
[linker-pages.patch](https://github.com/gpt4omni/Stain/blob/v0.5.1-arm64.1/packaging/arm64/linker-pages.patch).

The included debian-trixie.sha256 lists the target packages from Debian's archive.
The AppImage also includes SDL 3.4.22, a Temurin 17 verifier runtime, Android
apksig and the AppImage runtime. The cross-build scripts pin the downloads
and assemble the application under [bin](https://github.com/gpt4omni/Stain/tree/v0.5.1-arm64.1/bin).
The Roblox APK downloads separately on first use.
