# Game benchmarks

On December 29, 2026, we ran three clients on the same Linux PC. Each dot
is one full trial. The bars show the median of the three trials in each
game. We calculated ranges and medians before rounding. Overlapping dots
indicate similar results.

![Median frame submissions per second with dots for each trial](benchmarks.svg)

| Game | Client | Median FPS | Trial range | Median 1% low | Longest gap |
| --- | --- | ---: | ---: | ---: | ---: |
| 1 Player Baseplate | Stain | 3,415.6 | 3,388.8–3,442.2 | 1,205.6 | 14 ms |
| | Sober | 3,750.6 | 3,532.7–3,869.3 | 783.7 | 3,410 ms |
| | Cordial | 220.9 | 220.9–239.6 | 24.4 | 4,701 ms |
| Tower of Hell | Stain | 1,342.7 | 1,218.1–1,388.1 | 422.6 | 51 ms |
| | Sober | 1,399.2 | 1,129.7–1,877.1 | 156.4 | 3,413 ms |
| | Cordial | 218.1 | 216.6–218.7 | 20.5 | 4,705 ms |

Sober led on median FPS in both games. Stain submitted about 9% fewer
frames per second in Baseplate and 4% fewer in Tower of Hell. Stain had
the highest median 1% low in both games. A few multi-second gaps affected
the comparison clients. We included those gaps in the results. These
measurements cannot identify which component caused a pause. Separate
Stain diagnostics also recorded pauses of about 4.7 seconds. The gaps
in the table describe only the 18 comparison runs.

## Test setup

- Core i9-11900, GeForce GTX 1080 Ti, NVIDIA 580.178.04 and Linux 7.2.15.
- Each game submitted 1280×720 buffers with manual graphics level 1.
  We confirmed the settings in the game and checked every measured buffer.
  The engine may select a different internal resolution for the 3D scene.
- Stain 0.4.0 development build with 100% scale and `--fps 4000`,
  Sober 1.8.0 from Flatpak, and the local Cordial release build from the
  0.34.1 series. Each used its existing signed-in profile. Audio output
  was isolated or disabled. Normal profiling was off.
- We requested a 4,000 FPS game preference in each client. Cordial also
  used immediate presentation and its highest available launcher limit
  of 480 FPS. It submitted about 240 per second between stalls. That
  limit makes this a comparison of these configurations. It cannot tell
  us how fast Cordial would run without a cap.
- All three used a private 60 Hz wlroots 0.20 Wayland compositor with a
  Vulkan renderer and explicit synchronization. Cordial reserved one row
  of its 1280×721 outer window, leaving its game surface at 1280×720.
  Stain and Sober rendered directly into their 1280×720 windows.

## How to read the numbers

We joined **1 Player Baseplate** by 0EIXT and **Tower of Hell** through
each game's normal play button. We stayed at spawn with the default
camera. The solo scene varied slightly with spawn position. In the public
tower, players, effects and the level changed during testing. That makes
the tower a more variable workload. Three trials on one PC give a useful
snapshot, with limited evidence for small differences.

We rotated client order so each ran first, second and third once per
game. After checking the scene we allowed at least 15 seconds of warmup,
then collected 60 consecutive intervals of about one second each. For
each trial, FPS equals new buffers divided by the exact elapsed time
on the compositor's monotonic clock. We kept all 18 trials.

The counter watched one game surface per run. It counted mapped commits
with a new, non-null buffer, excluding the outer shell for Cordial,
cursors, empty commits and compositor redraws. A test client with two
full-size surfaces and a small overlay verified the counter separately.
We checked for surface changes, conflicting surfaces and failed output
commits. All 18 runs passed these checks.

A submission counts even if the display never scans it out. The counter
doesn't check pixel uniqueness, simulation rate or input latency. A
monitor running at 60 Hz can show at most 60 full refreshes per second.

The [trial data](benchmarks.csv) gives the exact duration, buffer count,
submission rate and timing statistics. Gaps use consecutive submissions
within a run. The 1% low is one second divided by the mean of the slowest
1% of gaps, rounded up to a whole number of samples. The table reports
the median of those three rates and the longest gap across all three
runs. A gap at or below 500 µs fits the 2,000 FPS time budget.

To measure your own setup, see [the profiling guide](guide.md#profile-a-game).
