# Stain player guide

For the quick install, see the [README](../README.md#install).

Replace `stain` in these examples with `flatpak run io.github.gpt4omni.Stain`
or `./Stain-0.5.2-x86_64.AppImage` for the corresponding release package.
For a one-time Flatpak import from Downloads, grant read access for that command.

```sh
flatpak run --filesystem=xdg-download:ro io.github.gpt4omni.Stain import "$HOME/Downloads/base.apk"
```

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
| `stain meter` | Launch with [frame timing](../meter/README.md) enabled. |
| `stain profile` | Record both frame timing and per-interval performance data. |
| `stain analyze [FILE [FILE]]` | Summarize the newest profile, open a specific run or compare two runs. |
| `stain report` | Print the latest timing window as JSON, including menus. |
| `stain report game` | Print the last archived game sample as JSON. |
| `stain assets` | Time the mapped asset reader and verify every asset. |
| `stain assets zip` | Repeat with the ZIP reader as a baseline. |
| `stain doctor` | Check for the runtime, installer and current package receipt. |

The launcher opens in **Split**. Select the gear, pick **Theme**, then
**Save** to switch to Rift, Afterimage, Draft or Weave. Select **Cancel**
to discard edits. The launcher saves preferences in `$XDG_CONFIG_HOME/stain/launcher.json`
(normally `~/.config/stain/launcher.json`). The **Open** button applies
them on every launch. Direct commands and desktop shortcuts use their own
arguments. You can pass `--fps N`, `--scale N`, `--resolution logical|native` and `--arrows camera|game`
in any order to `play`, `meter`, `profile` or `smoke`. Use each option at most once.

With no valid installation, starting the player triggers a sync. After a
successful sync or import, normal launches wait 24 hours before checking
again. If an automatic update check fails, Stain can use the previous
installation while its receipt still matches.

The [updater](../tools/packages.py) uses Android apksig in release packages and SDK tools in native installs to check APK
signatures against pinned signing certificates, the package name, version
and split. It verifies the native library's x86-64 ELF header and rejects
downgrades. On launch, the [Blood launcher](../src/main.blood) checks the size,
modification time and inode of the base APK and extracted library against
the installation receipt. That fast check cannot authenticate local edits.

Stain stores packages, the `player/` and `smoke/` profiles and timing reports
under `$XDG_DATA_HOME/stain`, defaulting to `~/.local/share/stain`. Only one
process can run each profile at a time. **Stain** and **Stain Meter** share
the player profile. Smoke tests use separate XDG directories for data,
cache, configuration and state. The AppImage and native installations use your user permissions.
The Flatpak keeps its own data under
`~/.var/app/io.github.gpt4omni.Stain/data/stain`. Keep profiles and logs private.

### If the first Roblox install fails

Wait for any other install to finish. Press **Open** to retry, or run
`stain sync` in a terminal to retry with more detail. Keep your profile
and package files in place.

| Launcher message | What to check |
| --- | --- |
| Download failed | Check your internet connection. |
| TLS connection failed | Check the system clock and update your system’s trusted certificates. |
| APKPure couldn’t supply Roblox | The mirror may be unavailable or lack a compatible build. Retry later or [import an official APK](#install-the-client-and-launch). |
| APK verification failed or Roblox package error | Import an unmodified official Roblox APK. For split packages, pass the base APK first, then the split for your CPU from the same release. |
| Missing APK tools | For native installs, install Android SDK Build Tools and Java 17+. Flatpak and AppImage include the verifier. |
| Couldn’t save Roblox | Check free space and write access to the Stain data directory above. |

### Stay signed in

Sign in once in Stain after upgrading. Stain and Stain Meter share one
**Stain sign-in** entry in your desktop keyring. The [session adapter](../host/session.cc)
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

## Game pages and servers

Select a game card to open its details. Scroll to **Servers** and select
**View**. Stain opens web content requested by the player in a separate
window. Press **Esc** or **Close** to return to Roblox. The list depends
on the experience and the servers your account can access.

The viewer uses the current sign-in for official Roblox pages. It uses
a temporary browser session and closes when you sign out or exit Stain.
For native installs and the AppImage, install the Python bindings for
Soup 3 and WebKitGTK 2.42 or later (WebKit 6.0 or WebKit2 4.1). Fedora
provides the [webkitgtk6.0 package](https://packages.fedoraproject.org/pkgs/webkitgtk/webkitgtk6.0/). Stain can
launch games without the viewer.

## Keyboard and sound

In a game, hold the interaction key until the prompt completes. Stain
sends a single press for the duration of a hold and releases held keys
when the window loses focus or the keyboard disconnects. Text fields still
use desktop key repeat.

Press **F11** by itself or **Left Alt+Enter** to toggle fullscreen. Allow the desktop to finish
resizing the window. Avoid forcing fullscreen with desktop shortcuts.

Game audio follows the default desktop output. If a game is quiet, check
the Roblox volume and the Stain stream in your desktop mixer while the
game is running. For a one-time test on a system with PulseAudio support,
run `SDL_AUDIO_DRIVER=pulseaudio stain play`. If the audio server itself
restarts, reopen Stain to reconnect to it.

## Camera and frame rate

Hold the right mouse button to turn past the window edge. Release it to
return the pointer to the start of the drag. In first person and Shift
Lock, Stain follows the game's request to keep the pointer centered.
Switching away from the game releases the pointer.

By default, holding **←** or **→** on its own turns the camera at a speed
that follows your in-game **Camera Sensitivity**, including in Shift Lock.
For steering or other game controls, choose
**Settings → Left/right arrows → Game keys** in Stain and save.
For one launch, use `stain play --arrows game`.
The up and down arrows keep their usual behavior.

In a game, press **Esc** and open **Settings → Display & Graphics**.
Scroll past **Reduce motion** to **Maximum Frame Rate**. On build 24086
you can select **Default** or a limit from 60 to 240 FPS. Stain asks the
player to leave a loaded game on normal window close so it can save your
camera sensitivity and frame limit. A crash or forced exit can lose changes.

For a higher limit, choose **Settings → FPS target** in the launcher.
The launcher remembers your selection, including the optional 3,000 and
4,000 FPS targets. For one launch, run `stain play --fps 2000` with any
whole number from 30 to 4000. Stain supplies the request through the player's
`FramerateCap` preference and preserves the previous in-game limit on
save unless you change it in the game. Select **In-game** to use your saved
in-game limit on future launches. Higher targets can increase heat and
power consumption. A target of 2,000 FPS allows 0.5 ms per frame.

At targets above 500 FPS, the avatar can stay visible in first person
or turn transparent after zooming out. Stain briefly limits rendering
to 240 FPS so the fade can finish. The limit lasts 0.55 seconds after
you enter first person with the wheel or scroll vertically while the
pointer is centered, including in Shift Lock. Each qualifying scroll
restarts the timer. Your saved frame rate stays the same.

The OpenGL ES fallback normally waits one display refresh per frame.
When your target exceeds the display's reported refresh rate, Stain asks
EGL to skip that wait on the first window bind. Targets above 240 FPS
always request this, even if the refresh rate is unknown. The driver can enforce a
[minimum swap interval](https://github.com/KhronosGroup/EGL-Registry/blob/main/sdk/docs/man/eglSwapInterval.xml).
Stain leaves subsequent in-game changes alone. Vulkan uses its own
presentation settings.

## Try a lower render resolution

On a high-density Wayland desktop, **Settings → Resolution → Logical**
uses the desktop window's dimensions as the base resolution. At 2× density,
a 1280×720 window uses a 1280×720 base instead of 2560×1440. **Native**
uses full display density. ARM64 defaults to Logical and x86-64 defaults
to Native. You can override the choice for one launch with
`stain play --resolution logical` or `stain play --resolution native`.

**Render scale** applies to that base resolution.
On Wayland, run `stain play --scale 75` or choose **Play at 75% render scale**
from Stain's desktop menu. Stain keeps the same window size and adjusts
Android display density so controls keep their apparent size, subject to
pixel rounding. At 1920×1080, 75% requests a 1440×810 render target,
about 44% fewer pixels. Text and fine details may look softer. The setting
doesn't change the client's frame limit.

`--scale` accepts a whole percentage from 25 to 100 for one launch.
Omit it to return to 100%. Scaling requires SDL3 to obtain a viewport from
a Wayland compositor with `wp_viewporter` support. If you request scaling on
X11 or Stain cannot set up the scaled surface, it warns and uses the base
resolution.

To check scaling from a menu, run `stain meter --scale 75`, then
`stain report` in another terminal. Look for `sample_current` set to `true`.
The `render_width` and `render_height` should be roughly 75% of
`output_width` and `output_height`. Equal dimensions indicate 100% render scale.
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

The [meter](../meter/README.md) measures intervals between successful presentation
calls. It cannot measure scanout or the engine's internal rendering resolution.
At 2,000 FPS its 1,024 intervals cover only 0.512 seconds. The game report
also keeps the longest gameplay interval (`run_game_max_ms`) and the count
over 100 ms (`run_game_over_100ms`) across all games in that run. Use a
detailed profile to measure sustained throughput and locate stalls.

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
  The time of the longest frame is measured from the start of profiling.
  Each raw row records when its longest interval ended (`max_frame_end_ms`)
  and how long ago the last frame arrived (`present_age_ms`). A pause can
  span several rows before the next frame completes the interval.
- **Gameplay RSS** is the median resident memory reported at the end of
  complete gameplay intervals. **Peak RSS** includes the menu and loading
  screens. Both figures include shared memory and file-backed pages.
  Compare the same scene after a similar warmup to measure changes.
- **Game presents** shows how many frames the client submitted successfully
  through Vulkan and EGL during gameplay. The monitor can display fewer frames.
  A menu can use a different graphics API from the game. Check this line
  before comparing profiles. Older profiles omit these counts.
- Compare `logical_width` and `logical_height` in SDL window units with
  `output_width` and `output_height` in base pixels to check desktop scaling.
  `requested_scale_pct` records the launch option. `applied_scale_pct`
  includes fallback to 100%. `render_width` and `render_height` give Stain's
  target in pixels. The game can choose a different internal draw size.
  These dimensions describe the end of each profile interval. They are zero
  and the applied scale is null when the display is unavailable.
- The budget counts show how often a frame took longer than the requested
  interval or 16.67 ms. **Within budget** shows the share of measured
  gameplay intervals at or below the requested time, rounded to the nearest
  microsecond. The counts include samples omitted from percentiles.
  When recorded, the analyzer also totals the microseconds above and
  below the requested budget separately. Each total is divided by all
  measured intervals, including overflow. The portion above twice the
  budget is part of the excess. For example, at 2,000 FPS a 1,500 µs
  frame adds 1,000 µs of excess, including 500 µs beyond twice the budget.
  A 400 µs frame offsets that with 100 µs to spare. A pause counts when
  the next successful presentation completes it. Use gameplay FPS for
  throughput because timing can omit intervals across transitions.
  The main thread's CPU time is part of the process total. When Linux exposes
  aggregate CPU counters, **Whole machine** shows how many CPU cores were
  busy on average, including Stain. Compare this with **Process** to spot
  competing workloads. The profiler reads no other process names or IDs.
  A comparison includes machine load only when both runs have complete
  measurements. **Presenter scheduling samples** shows the Linux scheduling
  policy and priority of the thread that completed the first measured frame
  interval in each reporting period. The count after × is the number of
  observations. Compare runs with the same policy when possible.
  These observations never change scheduling. GPU activity is optional.
  A device-wide reading includes other applications. If GPU activity is high,
  try reducing the scale and check both frame times and readability.
- Stage timings include waits and may overlap. For example, the activity tick
  includes the message callback. Driver calls measure host time. The
  `fence_wait` row excludes Vulkan calls with a zero timeout. The worker
  wait deliberately sleeps until a command arrives or its deadline expires.
  A sampled row counts every call but reports durations only for timed calls.
- With an FPS target, compare the mean time spent in a `present` call to
  the requested frame budget. At 2,000 FPS the budget is 0.5 ms. A mean
  of 0.75 ms takes 150% of that budget for the driver call alone. This
  includes any time waiting to hand the frame to the display system.
  The Display line shows which native connection the window used. X11 includes
  Xwayland. Wayland presentation timing alone cannot establish whether the
  graphics driver used explicit synchronization through DRM syncobj.
  On a Wayland desktop with Xwayland available, compare `SDL_VIDEO_DRIVER=wayland stain profile --fps 2000`
  and `SDL_VIDEO_DRIVER=x11 stain profile --fps 2000` at the same window
  size and 100% scale. Check both the `Present ms` and FPS rows in
  `stain analyze` before choosing a backend.
- Detailed measurement has overhead. Confirm changes with the lighter
  `stain meter`. Ordinary play disables both recorders. The profile format
  records aggregate counts and timings without account IDs, game names,
  typed text, session contents or GPU identifiers.

## Early release notes

The host implements a subset of Android and JNI. Android media codecs and
image capture are unavailable. A successful startup test checks the app-ready
signal and presentation activity. It runs without a player sign-in.
Client updates can change compatibility.

Some Android text fields show what you typed only after you click away.
On Wayland, Stain may show dots and a caret in the lower left as you type.
On X11, Stain omits this indicator to keep keyboard focus in the client.

For public joins, Stain supplies the Android production channel, app policy
and account information during startup. Roblox can still return
[524 for a server or account restriction](https://en.help.roblox.com/hc/en-us/articles/41933144508180-Error-Code-524-You-do-not-have-permission-to-join-this-game).
