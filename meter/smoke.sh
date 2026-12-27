#!/bin/sh
# Check both sides of the native interface without a client, GPU or network.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
cleanup() {
    for artifact in abi runtime.h libstain_runtime.a; do
        if [ -f "$tmp/$artifact" ]; then rm "$tmp/$artifact"; fi
    done
    rmdir "$tmp"
}
trap cleanup EXIT

blood test meter
blood build runtime --emit staticlib --release --opt z --rt-prefix stain \
    --emit-header "$tmp/runtime.h" -o "$tmp/libstain_runtime.a"
cc -std=c11 -Wall -Werror -I"$tmp" -x c - -L"$tmp" -Wl,--gc-sections -lstain_runtime -lm -o "$tmp/abi" <<'C'
#include "runtime.h"
#include <assert.h>
int main(void) {
    const uint32_t us[] = {90000, 0, 10000};
    meter_Summary s = stain_meter_summary(us, 3, 60.0);
    assert(!stain_last_trap_code());
    assert(s.frames == 2 && s.fps == 20.0);
    assert(s.elapsed_us == 100000 && s.low_1pct_fps == 1000000.0 / 90000.0);
    assert(s.budget_us == 16667 && s.within_budget_pct == 50.0);
    assert(s.p50_us == 10000 && s.p99_us == 90000 && s.max_us == 90000);
    assert(stain_meter_summary(NULL, 0, 0.0).frames == 0 && !stain_last_trap_code());
}
C
"$tmp/abi"
