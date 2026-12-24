# ETC2 texture upload benchmark

Run from the Stain root with a local checkout containing Cordial 0.37.2.

```sh
python3 tests/perf/compare.py "build/cordial-4b03f27909-$(cat native/{runtime,meter,perf}.patch | sha256sum | cut -c1-16)"
```

The script extracts two files from the pinned commit into a temporary
directory and applies `native/perf.patch` there. It builds the original and
patched decoder into the same executable. No client, network or GPU is needed.
Pass `--cpu x86-64-v3` to use that compiler target instead of `native`.

The tests compare bytes across both selector orientations, all 256 control
bytes, opaque and punch-through modes, clamp boundaries, the seven decoded
formats, padded strides and cropped edges. The upstream external corpus test
stays disabled. The benchmark also compares every byte of its output before
timing 15 alternating pairs for each 1024×1024 input.

## Observed CPU decode speedup

Three runs on an Intel Core i9-11900 using rustc 1.100.1, `-O -C target-cpu=native`.
Each entry is the range of the original median time divided by the patched
median time across those runs.

| Input | RGB8 | RGB8A1 | RGBA8 |
| --- | ---: | ---: | ---: |
| Deterministic pseudorandom bytes | 3.90–4.19× | 3.24–3.71× | 2.98–3.40× |
| All zero bytes | 1.61–1.74× | 1.54–1.79× | 1.44–1.51× |

These numbers measure a single decode worker writing into ordinary RAM.
Cordial can divide uploads among workers. End-to-end upload time also depends
on memory copies, scheduling and the Vulkan driver. Frames without texture
decoding get no direct benefit. Measuring gameplay FPS requires a separate
run with the frame meter.
