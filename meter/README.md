# Present timing

Set `STAIN_METER` to an absolute path in an existing writable directory
before starting a Stain-built Cordial runtime. Use a fresh filename for
each run. With the variable unset or relative, no worker starts.

The worker reads Cordial’s existing frame-pacing ring after 500 ms, then
every two seconds after its first report. It atomically replaces the JSON
file only when new intervals arrive. A stationary report can mean rendering
has stopped. The last report survives exit and can omit the final two seconds.

- `total_frames` counts recorded intervals since process start. The first
  present establishes the clock.
- `frames` counts positive intervals in the latest 1,024 ring slots. A
  concurrent update can leave the snapshot one frame behind.
- `fps` divides that count by the sum of those intervals in seconds.
- `p50_ms`, `p99_ms` and `max_ms` describe the same window. Percentiles
  use nearest rank, so p99 equals the maximum below 100 samples.

These intervals measure calls to present on the Vulkan path, before the
display driver handles them. They include loading, idle gaps and stalls.
GLES does not populate this ring. No frame contents are read.

## Offline verification

From the repository root, run `./meter/smoke.sh` to test the Blood library,
generated C ABI and Rust reporter with synthetic intervals. To measure the
cost of analyzing one full window with Blood’s benchmark compiler settings,
run the following command. This benchmark runs without a game or GPU.

```sh
cd meter
blood bench -k bench_full_window --samples 11 --warmup-ms 100 --min-ms 100
```
