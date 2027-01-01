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
| Read and checksum all asset bytes | 5,149 µs | 5,074 µs |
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
