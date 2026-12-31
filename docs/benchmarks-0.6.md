# Stain 0.6.0 performance checks

## Home and background rendering

During repeated scrolling on Roblox Home, Stain 0.6.0 made **237 camera
checks per second**, down from **1,703** in 0.5.2. These are medians across
four launches of each version, a reduction of 86%. Both versions
still checked the camera on every game tick in these runs.

In a separate live Tower of Hell session we chose a foreground target of
240 FPS and a background limit of 30. On two focus losses the rate fell
to 30.10 and 29.78 FPS. After the second return it measured 240.45 FPS.
The limiter is optional. It doesn't pause the game.

## 1 Player Baseplate

| Version | Average FPS | 1% low | p99 frame gap | RAM | Other CPU cores |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0.5.2 | 2,516 | 552 | 1,320 µs | 982.5 MiB | 3.97 |
| 0.6.0 | 2,119 | 648 | 1,308 µs | 978.4 MiB | 5.91 |

We counted 586,819 new game buffers. Average FPS divides the total for
each version by its measured time. The other performance columns show
the median of the per-launch results. The last column shows the mean
CPU time used outside Stain in core equivalents.

Across the four pairs, 0.6.0 submitted more frames per second twice.
The mean of the four percentage changes was −11.6% with a sample
standard deviation of 42.3 percentage points. This gives every pair
equal weight. The table above pools frames and time across all runs.
Background CPU use varied enough that the results don't establish a
consistent foreground speedup or slowdown.

### Launches in test order

| Pair | Version | FPS | 1% low | Longest gap | RAM | Other CPU cores |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 0.5.2 | 2,139 | 304 | 11.78 ms | 971.9 MiB | 6.13 |
| 1 | 0.6.0 | 1,348 | 74 | 4,707.53 ms | 970.3 MiB | 9.07 |
| 2 | 0.6.0 | 1,428 | 362 | 22.34 ms | 982.8 MiB | 9.37 |
| 2 | 0.5.2 | 3,114 | 924 | 4.82 ms | 987.2 MiB | 1.18 |
| 3 | 0.6.0 | 3,029 | 935 | 15.02 ms | 974.0 MiB | 1.44 |
| 3 | 0.5.2 | 2,884 | 800 | 20.44 ms | 977.9 MiB | 2.84 |
| 4 | 0.5.2 | 1,899 | 95 | 4,704.49 ms | 989.7 MiB | 5.73 |
| 4 | 0.6.0 | 2,652 | 943 | 15.15 ms | 990.8 MiB | 3.74 |

### Checking the effect of background work

Stain's profiler recorded one checkpoint about every second. We paired
66 gameplay checkpoints from each version. For each match, the CPU
usage of other processes differed by at most 0.25 cores. We maximized
the number of matches and then minimized the total load difference.
Each checkpoint could appear once. The selection used no frame data.

| Profile metric | 0.5.2 | 0.6.0 |
| --- | ---: | ---: |
| Other CPU cores | 3.92 | 3.88 |
| Presents per second | 2,470 | 2,539 |
| Checkpoints without a present | 2 | 1 |

The matched checkpoints put 0.6.0 ahead by 2.8%. Repeating the comparison
with limits of 0.10 and 0.50 cores gave +2.5% and +2.3% respectively.
This subset can miss pauses or heavy-load periods
with no match. Neighboring seconds share the same game session. The
full-run results above include every completed measurement.

[Launch data](benchmarks-0.6.csv) · [Profile checkpoints and load matches](benchmarks-0.6-checkpoints.csv)

In the checkpoint file, rows with the same phase and nonempty
`load_match` form a pair. Divide the sum of `presents` by the sum of
`interval_ms` and multiply by 1,000 to reproduce the rate for each
version. For the table above, select only matched rows with phase `game`.

## How we tested

We ran the native x86-64 builds on a Core i9-11900 and GTX 1080 Ti with
the NVIDIA 580.178.04 driver. Both used Android player build 27600,
the same profile, dummy audio, a 4,000 FPS request and 1280×720 buffers
at 100% scale. We used a private 60 Hz Wayland compositor and the same
reduced scheduling priority and CPU affinity for both versions.

We scrolled Home in both directions eight times, then opened **1 Player
Baseplate** and stayed at spawn. We started the 33-second observation
period ten seconds after each successful load. We counted complete
one-second compositor intervals inside that period. We verified the
timestamps against the recorded buffer totals and checked the surface
size and output commits. Every completed window is included.

- **FPS** counts new game buffers submitted to Wayland. The display
  can show fewer frames. The compositor can replace a buffer before
  it's displayed.
- **1% low** is one second divided by the mean duration of the slowest
  1% of gaps between submissions in a run, rounding the gap count up.
  The in-app frame meter uses a shorter rolling window.
- **RAM** is the median resident memory of the Stain player process
  during gameplay. Other CPU use subtracts Stain process CPU time
  from machine busy time and divides by elapsed time.
- **Detailed profiling** was enabled on both clients. The CPU and memory
  data use complete profile checkpoints inside the observation period.
  These checkpoints have slightly different boundaries from the compositor
  intervals. We added extra driver and address lookup counters to the
  0.6.0 profiler after the comparison.

An initial 0.5.2 attempt ended early when our test harness mistook a
pause for a stale session. We observed at least four seconds without a
new frame. We changed the harness to keep counting time through pauses
and repeated the launch. A later 0.5.2 measurement and a 0.6.0 measurement
both included a pause of about 4.7 seconds near the 45-second mark after
launch. The host continued processing events during both pauses.
We haven't established the cause.
