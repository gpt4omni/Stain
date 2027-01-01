# Stain 0.7.0 performance checks

## Launcher

The launcher creates the settings pages on first use. That saves work on
the way to **Open**. The first click on **Settings** takes a little longer.

| Median per fresh process | 0.6.0 | 0.7.0 |
| --- | ---: | ---: |
| Time to first paint | 273.9 ms | 240.2 ms |
| CPU time to first paint | 239.0 ms | 204.9 ms |
| Build the first window | 88.4 ms | 59.0 ms |
| Widgets in the first window | 608 | 75 |
| First Settings activation | 0.5 ms | 27.9 ms |
| Next Settings activation | 0.2 ms | 0.2 ms |

We ran 12 fresh Python processes per version in alternating pairs on one
logical CPU. Each used the shipped GTK launcher code, a temporary home
directory, Cairo and a 1920×1080 Xvfb display. First paint starts before
Python launches and ends at GTK's first completed paint. This excludes
package mounting, network checks and the game's own startup. We also
reopened the window three times in each process and timed the Settings
button handler on the last window. Those button timings exclude repaint.

## Game assets

| Median time in `stain assets` | 0.6.0 | 0.7.0 |
| --- | ---: | ---: |
| First lookup of each asset | 1,207 µs | 1,100 µs |
| First lookups plus reading and checksumming all asset bytes | 5,149 µs | 5,074 µs |
| 64 more passes over every name | 649 µs | 434 µs |

Each version ran twice to warm the file cache, then 12 times across six
blocks in 0.6, 0.7, 0.7, 0.6 order. All 607 assets passed verification
in every run. Each version read 78,976,400 bytes in archive order with
the same CRC-32. The 33% saving applies to the repeated lookup step.
Download time, decompression on a cache miss and GPU uploads are separate.

## Camera regression check

In 1 Player Baseplate we reproduced an avatar staying partly transparent
after leaving first person at a 4,000 FPS target. We repeated the
transition in 0.7 with the mouse wheel, right mouse button held, slow
wheel steps and the I/O keys. The avatar returned to full opacity.
Stain briefly paces the transition at up to 240 FPS when the requested
rate exceeds 500. It leaves the saved target in place.

## Baseplate release check

In the first two pairs of runs, 0.7.0 averaged **2,858 FPS** in
**1 Player Baseplate**, down 4.5% from **2,993 FPS** in 0.6.0.
Each version had one 4.7-second pause. The other two runs stayed
below 15 ms for every gap between submitted frames.

| Stain | Average FPS | 1% low | p99 gap | Longest gap | Gaps over 100 ms | Other CPU cores |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.6.0 | 2,993 | 570 | 0.592 ms | 4,706.1 ms | 1 | 1.88 |
| 0.7.0 | 2,858 | 541 | 0.721 ms | 4,704.3 ms | 1 | 2.65 |

We ran 0.6, 0.7, 0.7 and 0.6 in that order. Stain's profiler was off.
We verified the scene, stayed at spawn and measured for 50 seconds
per launch. The changes within pairs were −9.6% and +0.8%. With
two pairs and different background CPU loads, these results don't
establish a consistent gameplay speedup or slowdown.

### How we measured gameplay

We ran native x86-64 builds on a Core i9-11900 and GTX 1080 Ti with
NVIDIA 580.178.04. Both versions used Roblox build 27600, a 4,000 FPS
target, 1280×720 buffers, the same player settings, dummy audio and
a private 60 Hz Wayland compositor. We gave the player the same 16
logical CPUs and reduced scheduling priority in every run. Each launch
included eight rounds of scrolling up and down on Home.

**Average FPS** divides all new game buffers submitted to Wayland by
the total observed time. The display can show fewer frames. We counted
complete compositor intervals inside each observation window and checked
the individual buffer timestamps. A slow interval stays in the results.

**1% low** is the reciprocal of the mean of the slowest 1% of gaps
between submissions, rounding the number of gaps up. **p99** is the
99th percentile of those gaps. We report the median of each metric
across launches. A single long stall can have a large effect on the
1% low and barely move p99, so we include the worst gap and count
pauses over 100 ms across all launches.

**Other CPU cores** estimates the mean CPU use outside the player.
We subtracted the player's CPU time from machine busy time over the
whole observation window. Background work varied during testing.

[Download the per-launch measurements](benchmarks-0.7.csv).
