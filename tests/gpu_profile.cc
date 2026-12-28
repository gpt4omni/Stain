#include "gpu_profile.h"

#include <cassert>

using stain::profile::detail::GraphicsUsage;

int main() {
    // No probes before a profiled render device has actually been opened.
    assert(!stain::profile::gpu_sample());

    GraphicsUsage first, second;
    first.include(1, "drm-client-id:\t7\ndrm-engine-render:\t50 ns\ndrm-engine-video: 1000 ns\n");
    first.include(1, "drm-client-id: 7\ndrm-engine-render: 50 ns\n"); // dup()
    first.include(1, "drm-client-id: 9\ndrm-engine-render: 0 ns\ndrm-engine-capacity-render: 2\n");
    second.include(1, "drm-client-id: 7\ndrm-engine-render: 150 ns\n");
    second.include(1, "drm-engine-capacity-render: 2\ndrm-client-id: 9\ndrm-engine-render: 300 ns");
    assert(first.clients.size() == 2 && second.since(first, 1000) == 25.);
    assert(!second.since(first, 0));
    assert(second.since(first, 100) == 100.);

    // A temporary counter drop must not be counted again on recovery.
    GraphicsUsage base, low, recovered;
    base.include(0, "drm-client-id: 0\ndrm-engine-gfx: 80 ns");
    low.include(0, "drm-client-id: 0\ndrm-engine-gfx: 20 ns");
    recovered.include(0, "drm-client-id: 0\ndrm-engine-gfx: 90 ns");
    assert(low.since(base, 100) == 0.);
    assert(recovered.since(low, 100) == 10.);
    assert(!base.since(first, 100));

    GraphicsUsage invalid;
    invalid.include(0, "drm-engine-gfx: 90 ns");
    invalid.include(0, "drm-client-id: 1\ndrm-engine-gfx: 20 us");
    invalid.include(0, "drm-client-id: 2\ndrm-engine-gfx: -2 ns");
    invalid.include(0, "drm-client-id: 3\ndrm-engine-gfx: 50 ns\ndrm-engine-capacity-gfx: 0");
    invalid.include(0, "drm-client-id: 4\ndrm-engine-copy: 90 ns");
    invalid.include(0, "drm-client-id: 5\ndrm-engine-gfx: 18446744073709551616 ns");
    assert(invalid.clients.empty() && !invalid.since({}, 100));

    first.include(2, "drm-client-id: 7\ndrm-engine-render: 100 ns");
    second.include(2, "drm-client-id: 7\ndrm-engine-render: 200 ns");
    assert(!second.since(first, 1000)); // Multiple devices.
}
