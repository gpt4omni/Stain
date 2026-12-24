#!/bin/sh
# Check both sides of the native interface without a client, GPU or network.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
cleanup() {
    for artifact in abi adapter report.json relative.json meter.h libstain_meter.a; do
        if [ -f "$tmp/$artifact" ]; then rm "$tmp/$artifact"; fi
    done
    rmdir "$tmp"
}
trap cleanup EXIT

blood test
blood build meter --emit staticlib --release --opt z --rt-prefix stain \
    --emit-header "$tmp/meter.h" -o "$tmp/libstain_meter.a"
cc -std=c11 -Wall -Werror -I"$tmp" -x c - -L"$tmp" -lstain_meter -lm -o "$tmp/abi" <<'C'
#include "meter.h"
#include <assert.h>
int main(void) {
    const uint32_t us[] = {90000, 0, 10000};
    meter_Summary s = stain_meter_summary(us, 3);
    assert(!stain_last_trap_code());
    assert(s.frames == 2 && s.fps == 20.0);
    assert(s.p50_us == 10000 && s.p99_us == 90000 && s.max_us == 90000);
    assert(stain_meter_summary(NULL, 0).frames == 0 && !stain_last_trap_code());
}
C
"$tmp/abi"
rustc --edition=2021 -Dwarnings -L "native=$tmp" smoke.rs -o "$tmp/adapter"
cd "$tmp"
STAIN_METER=relative.json ./adapter
STAIN_METER="$PWD/report.json" ./adapter
