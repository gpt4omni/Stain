# Stain 0.5.0 game benchmarks

Stain 0.5.0 used less resident memory in all 12 primary pairs on December 29,
2026. Median memory fell by **24.25 MiB** in 1 Player Baseplate and **29.35 MiB**
in Tower of Hell. Average frame submissions rose **4.0%** in Baseplate and
fell **3.1%** in the tower.

![Average game submissions per second, individual launches, median 1% lows and resident memory](benchmarks-0.5.svg)

## Results

Each game has six paired tests. Every pair contains one fresh launch of
each version. Each version went first three times per game. The average
uses the total number of new buffers divided by total elapsed time. It
includes every second of every completed measurement, even during pauses.

| Game | Version | Average FPS | Launch range | 1% low | p99 gap | RAM (MiB) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 1 Player Baseplate | 0.4.0 | 3,375.6 | 3,103.1–3,535.8 | 1,249.4 | 423.0 µs | 938.1 |
| 1 Player Baseplate | 0.5.0 | 3,510.8 | 3,379.2–3,581.2 | 1,308.7 | 417.0 µs | 913.8 |
| Tower of Hell | 0.4.0 | 1,511.2 | 1,414.6–1,561.4 | 475.3 | 1,605.0 µs | 1,072.2 |
| Tower of Hell | 0.5.0 | 1,464.2 | 1,293.1–1,539.9 | 472.2 | 1,577.5 µs | 1,042.8 |

Stain 0.5.0 averaged more submissions in all six Baseplate pairs and in
two of six Tower of Hell pairs. Long pauses affected both versions.
Two 0.4.0 Baseplate launches and one 0.5.0 Tower launch each had a gap
of about 4.7 seconds. The compositor continued running during the pauses.
Their cause remains unresolved.

To see how much these gaps affect the comparison, we also looked at pairs
where neither launch had a gap of one second or longer. In those four
Baseplate pairs, the difference was **+1.4%** (3,487 to 3,536 FPS).
In the five Tower pairs, it was **−0.7%** (1,509 to 1,498 FPS).
The chart and table above include all the pauses.

The tower results also varied by launch order. The median paired change
was +1.9% when 0.4.0 ran first and −4.3% when 0.5.0 ran first. With only
three pairs per order and changing public rounds, we can’t conclude
which version is consistently faster in the tower.

Median file-backed memory fell by 16.7 MiB in Baseplate and 16.0 MiB
in Tower of Hell. Stain now lets Linux reclaim clean asset pages
after indexing and texture conversion. The file-backed figure also
includes libraries and other mapped files.

### Variation between pairs

Each entry below is the mean of six paired changes ± one sample standard
deviation (SD). Positive RAM savings mean 0.5.0 used less memory.
The SD describes how much the observed changes varied between pairs.

| Game | FPS change | FPS change (%) | RAM saved (MiB) |
| --- | ---: | ---: | ---: |
| 1 Player Baseplate | +135.3 ± 137.9 | +4.19 ± 4.41 | 23.6 ± 5.3 |
| Tower of Hell | −47.0 ± 113.7 | −2.96 ± 7.60 | 29.3 ± 12.9 |

For each pair we divided the FPS change by that pair’s 0.4.0 rate. The SD
in the percentage column is in percentage points. Averaging those six
changes differs slightly from comparing the two pooled rates above.

[Download the measurements for each launch](benchmarks-0.5.csv).
The [earlier comparison with Sober and Cordial](benchmarks.md) used a
different run length and a development build of 0.4.0.

### Check on background activity

A package test ran in the background for part of the first 0.5.0 Baseplate
measurement. We kept it in the main results and flagged it in the CSV.
We then ran two extra Baseplate pairs, once in each order, with package
testing paused. They appear separately as rows 25–28.

Omitting the first pair alone gives a +3.1% Baseplate difference across
the other five original pairs. In the first extra pair, 0.5.0 gained 3.2%
and used 53.2 MiB less RAM. In the second it gained 12.2% but used 3.2 MiB
more RAM. Other processes averaged 2.48 CPU cores during 0.4.0 and 1.05
during 0.5.0 in that last pair, so its FPS difference needs particular caution.

## Test setup

- **PC** — Core i9-11900, GeForce GTX 1080 Ti, NVIDIA 580.178.04, Linux 7.2.15.
- **Clients** — The native Stain hosts matched the 0.4.0 and 0.5.0 AppImage
  binaries byte for byte. They ran directly with the same system libraries,
  Roblox build 24086 and saved profile. Audio output and Stain's built-in
  profiling were off.
- **Graphics** — 1280×720 buffers, 100% scale, manual graphics level 1 and
  a requested 4,000 FPS limit. The game's internal 3D resolution can differ.
- **Scenes** — We stayed at spawn with the default camera in **1 Player
  Baseplate** by 0EIXT and **Tower of Hell**. Spawn position varies. The
  public tower also changes with the round, other players and effects.
- **Timing** — A private 60 Hz wlroots Wayland compositor counted new
  buffers on the game surface. After the scene check and at least 15
  seconds of warmup, it recorded 48 consecutive intervals of about one
  second each. We used the exact elapsed time from the monotonic clock.
  All completed runs kept one game surface, with no size mismatches or
  failed output commits. We checked the game scene at both ends of each
  run and cross-checked 2,841,218 timestamps in the 24 main runs.
- **Interrupted test** — The test runner received a termination signal
  partway through the second 0.5.0 Tower launch. It produced no complete
  window. We repeated that launch before continuing the sequence.

## Reading the numbers

A submission counts even if a newer buffer replaces it before display.
The counter excludes cursor updates, empty commits and redraws by the
compositor. These rates don’t measure unique images, display refreshes,
simulation speed or input latency.

- **1% low** uses the mean of the longest 1% of gaps between consecutive
  submissions within each launch, rounding the sample count up. In
  microseconds the formula is `1,000,000 / mean_gap_us`. **p99 gap** is
  the 99th percentile of the same launch’s full set of gaps. The table
  shows the medians of those per-launch results. A gap of 500 µs fits
  the time budget for 2,000 FPS.
- **RAM** is median resident memory (RSS) of the running player process,
  sampled once a second from `/proc` during each measurement, then summarized
  by the median across launches. It includes shared pages and excludes
  dedicated GPU memory. A once-per-second sample can miss short peaks.
  The CSV reports the medians for file-backed, anonymous and shared
  memory separately. These medians may not sum to the median total.
- **CPU** columns in the CSV give average CPU usage in core equivalents
  for the player and for the rest of the system. Individual games and
  background activity vary across launches. Six pairs on one machine
  give limited evidence for small differences.

## Camera sensitivity

In a separate Baseplate test, we measured rotation against the floor grid.
Moving **Camera Sensitivity** from 0.3 to 1.0 increased the turning speed
of the arrow keys by a factor of 3.34 and the response to a fixed mouse
movement by a factor of 3.33. We also checked both directions in Shift Lock.

With 0.5.0 installed, we repeated the test at 75% render scale and
sensitivity 0.3. Holding the right arrow for 1.5 seconds turned the camera
53.98°. A 360-pixel mouse drag turned it 53.99°. Both stopped on release.
These input tests are separate from the frame rate comparison.

## Package sizes

| File | 0.4.0 bytes | 0.5.0 bytes | Reduction |
| --- | ---: | ---: | ---: |
| Flatpak | 17,036,200 | 10,732,320 | 37.0% |
| AppImage | 22,354,424 | 16,804,344 | 24.8% |
| Launcher + native host | 1,322,232 | 1,264,968 | 4.3% |

The downloads exclude Roblox. The Flatpak also uses a shared GNOME runtime
and needs about 34 MiB of temporary space while checking Android signatures.
The launcher and native host sizes exclude libraries and helper programs.

[Profile your own game](guide.md#profile-a-game) · [Get Stain](../README.md#install)
