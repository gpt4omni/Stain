#include "texture.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
using Block = std::array<uint8_t, 8>;

void put(Bytes& b, unsigned offset, uint32_t value) {
    std::memcpy(b.data() + offset, &value, 4);
}

Bytes image(Block block, unsigned width = 4, unsigned height = 4) {
    Bytes b = {0xab, 'K','T','X',' ','1','1',0xbb,13,10,26,10};
    b.resize(76);
    put(b, 12, 0x04030201);
    put(b, 20, 1);
    put(b, 28, 0x8d64);
    put(b, 32, 0x1907);
    put(b, 36, width);
    put(b, 40, height);
    put(b, 52, 1);
    put(b, 56, 1);
    put(b, 64, 8);
    std::memcpy(b.data() + 68, block.data(), 8);
    return b;
}

// The private-buffer path must produce the same bytes as conversion
// from an immutable mapping, or preserve every input byte on failure.
auto convert(std::span<const uint8_t> source) {
    auto copy = stain::etc1_to_bc1(source);
    Bytes owned(source.begin(), source.end());
    assert(stain::etc1_to_bc1_in_place(owned) == bool(copy));
    assert(owned.empty() || !std::memcmp(owned.data(), copy ? copy.get() : source.data(), owned.size()));
    return copy;
}

void expect(Block input, Block output, unsigned width = 4, unsigned height = 4) {
    auto original = image(input, width, height);
    auto converted = convert(original);
    assert(converted && original == image(input, width, height));
    auto expected = image(output, width, height);
    put(expected, 28, 0x83f0);
    assert(std::memcmp(converted.get(), expected.data(), expected.size()) == 0);
    assert(!convert(expected));
}
} // namespace

int main() {
    // If both endpoints quantize to white the selector must stay opaque.
    expect({0xff,0xff,0xff,0,0,0,0,0}, {0xff,0xff,0xff,0xff,0,0,0,0});
    // ETC1 individual mode, red on the left and blue on the right, then
    // flipped to top/bottom. A negative modifier keeps zero channels black.
    expect({0xf0,0,0x0f,0,0xff,0xff,0,0}, {0,0xf8,31,0,0x50,0x50,0x50,0x50});
    expect({0xf0,0,0x0f,1,0xff,0xff,0,0}, {0,0xf8,31,0,0,0,0x55,0x55});
    // Reverse the two solid halves. BC1 always stores the larger endpoint first.
    expect({0x0f,0,0xf0,0,0xff,0xff,0,0}, {0,0xf8,31,0,5,5,5,5});
    // Solid halves with grey values 2 and 5 are both closer to interpolated
    // colors after quantization. They must use selectors 3 and 2 respectively.
    expect({0,0,0,6,0,0,0,0}, {0x21,8,0,0,0xaf,0xaf,0xaf,0xaf});
    // Red base 31, delta -4. The second half rounds to 27 out of 31.
    expect({0xfc,0,0,2,0xff,0xff,0,0}, {0,0xf8,0,0xd8,0x50,0x50,0x50,0x50});
    // White and black selectors in different columns over light grey.
    expect({0x55,0x55,0x55,0xfc,0,2,0,18}, {0xff,0xff,0,0,0xa2,0xa9,0xaa,0xaa});
    // Equal distances must still pick the earliest row-major texel for
    // endpoints, then the lower BC1 index when assigning selectors.
    expect({0xa5,0x86,0x8f,0x20,0x1f,0x6d,0xb9,0x34}, {0xd3,0xbc,0xfe,0x4a,0x50,0x50,0x50,0x50});
    expect({0x2a,0x2a,0x2a,0x96,0x78,0xfa,0xef,0x66}, {0x51,0x8c,0,0,0xc7,0x45,0x46,0x15});
    // Only the bottom-right texel uses the darker endpoint. Its mask
    // has just bit 30 set, the last possible row-major tie breaker.
    expect({0x88,0x88,0x88,0xfc,0x80,0,0x80,0}, {0xb6,0xb5,0,0,0,0,0,0x40});
    // Mixed selectors in both halves include black and white. Their
    // squared RGB distance is 195075, too large for a 16-bit accumulator.
    expect({0xf0,0xf0,0xf0,0xfc,0x7c,0x34,0x27,0xa9}, {0xff,0xff,0,0,0x68,0x6c,0x52,0xd0});
    // Partial blocks replicate both the last column and the last row.
    expect({0x33,0x74,0x29,0x0c,0x39,0x3c,0xbb,0x9c}, {0x78,0x5b,0x63,0x2b,0xf5,5,5,5}, 3, 2);

    // Repeated full and partial blocks have identical ETC1 bytes. Only
    // the red half is visible in the last block of each row.
    constexpr unsigned columns = 2048, blocks = 4 * columns;
    Block split{0xf0,0,0x0f,0,0xff,0xff,0,0};
    auto repeated = image(split, 4 * columns - 2, 16);
    put(repeated, 64, 8 * blocks);
    repeated.resize(68 + 8 * blocks);
    for (unsigned i = 1; i < blocks; ++i)
        std::memcpy(repeated.data() + 68 + 8 * i, split.data(), 8);
    auto full = convert(repeated);
    assert(full);
    Block both{0,0xf8,31,0,0x50,0x50,0x50,0x50}, left{0,0xf8,0,0xf8,0,0,0,0};
    for (unsigned i = 0; i < blocks; ++i) {
        auto& expected = i % columns == columns - 1 ? left : both;
        assert(!std::memcmp(full.get() + 68 + 8 * i, expected.data(), 8));
    }

    // Force collisions in both block tables, including a zero key and
    // an invalid differential after many already-convertible blocks.
    auto noisy = repeated;
    for (unsigned i = 0; i < blocks; ++i)
        put(noisy, 68 + 8 * i, i % 5000);
    put(noisy, 72, 0);
    assert(convert(noisy));
    put(noisy, 68 + 8 * (blocks - 1), 0x02000004);
    assert(!convert(noisy));

    // A smaller texture has 32 cache slots. Force both collisions and
    // repeats, and compare every block with an independent uncached call.
    auto tiled = image({}, 32, 32);
    tiled.resize(68 + 64 * 8);
    put(tiled, 64, 64 * 8);
    auto expected = tiled;
    put(expected, 28, 0x83f0);
    for (unsigned i = 0; i < 64; ++i) {
        Block block{uint8_t(std::min(i, 39u)),0x74,0x29,0x0c,0x39,0x3c,0xbb,0x9c};
        auto isolated = convert(image(block));
        assert(isolated);
        std::memcpy(tiled.data() + 68 + 8 * i, block.data(), 8);
        std::memcpy(expected.data() + 68 + 8 * i, isolated.get() + 68, 8);
    }
    auto actual = convert(tiled);
    assert(actual && !std::memcmp(actual.get(), expected.data(), expected.size()));

    auto ktx = image({0xff,0xff,0xff,0,0,0,0,0});
    put(ktx, 56, 3);
    for (int i = 0; i < 2; ++i) {
        const auto next = image({0,0,0,0,0xff,0xff,0,0});
        ktx.insert(ktx.end(), next.begin() + 64, next.end());
    }
    auto converted = convert(ktx);
    assert(converted && converted[68] == 255);
    assert(converted[76] == 8 && converted[88] == 8);
    assert(converted[80] == 0 && converted[92] == 0);

    // Exercise every possible differential in each channel of the
    // final mip. Invalid data here must leave both earlier levels intact.
    for (unsigned c = 0; c < 3; ++c) for (int v = 0; v < 256; ++v) {
        auto probe = ktx;
        probe.at(92 + c) = uint8_t(v);
        probe.at(95) = 2;
        int second = (v >> 3) + (v & 3) - (v & 4);
        assert(bool(convert(probe)) == (second >= 0 && second < 32));
    }

    // The metadata precedes every mip size. A one-row level stays one
    // row high while its width shrinks, including the final 1x1 mip.
    auto strip = ktx;
    strip.insert(strip.begin() + 64, {4,0,0,0,'k',0,'v',0});
    put(strip, 60, 8);
    put(strip, 40, 1);
    auto row = convert(strip);
    assert(row && !std::memcmp(row.get() + 64, strip.data() + 64, 8));
    assert(!std::memcmp(row.get() + 72, converted.get() + 64, ktx.size() - 64));
    strip.pop_back();
    assert(!convert(strip));

    // Every partial block uses only visible selectors. Change both ETC1
    // planes outside the image, then check the replicated BC1 edges.
    for (uint8_t mode = 0; mode < 4; ++mode) {
        Block source{0x33,0x74,0x29,uint8_t(0x0c | mode),0x39,0x3c,0xbb,0x9c};
        for (unsigned w = 1; w <= 4; ++w) for (unsigned h = 1; h <= 4; ++h) {
            auto altered = source;
            for (unsigned x = 0; x < 4; ++x) for (unsigned y = 0; y < 4; ++y) {
                if (x < w && y < h) continue;
                unsigned i = 4 * x + y;
                altered[5 - i / 8] ^= 1 << (i % 8);
                altered[7 - i / 8] ^= 1 << (i % 8);
            }
            auto a = convert(image(source, w, h));
            auto b = convert(image(altered, w, h));
            assert(a && b && !std::memcmp(a.get() + 68, b.get() + 68, 8));
            auto index = [&](unsigned x, unsigned y) { return (a[72 + y] >> (2 * x)) & 3; };
            for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
                assert(index(x, y) == index(std::min(w - 1, x), std::min(h - 1, y)));
        }
    }

    // In the 1x1 mip only texel zero is visible. The other fifteen
    // selectors must not affect the endpoints.
    auto small = image({0xf0,0,0x0f,0,0xff,0xff,0,0});
    put(small, 36, 1);
    put(small, 40, 1);
    auto red = convert(small);
    assert(red && red[68] == 0 && red[69] == 0xf8 && red[70] == 0 && red[71] == 0xf8);

    // A transparent BC1 block and both ETC2 punch-through variants
    // have the same byte count as ETC1. Preserve the original alpha
    // and avoid treating sRGB-encoded bytes as linear RGB.
    for (unsigned format : {0x83f1, 0x9276, 0x9277, 0x9275}) {
        auto other = image({8,8,16,16,0xff,0xff,0,0});
        put(other, 28, format);
        if (format != 0x9275) put(other, 32, 0x1908); // GL_RGBA
        auto saved = other;
        assert(!convert(other) && other == saved);
    }

    for (size_t n = 0; n < ktx.size(); ++n)
        assert(!convert({ktx.data(), n}));
    for (auto pos : {0,12,16,20,24,28,32,36,40,44,48,52,56,60,64,76,88}) {
        auto bad = ktx;
        put(bad, pos, 0xffffffff);
        assert(!convert(bad));
    }
    for (auto pos : {36,40,56}) {
        auto bad = ktx;
        put(bad, pos, 0);
        assert(!convert(bad));
    }
    assert(!convert(image({0xfb,0,0,2,0,0,0,0}))); // differential overflow
    assert(!convert(image({0,0,4,2,0,0,0,0}))); // differential underflow
    ktx.push_back(0);
    assert(!convert(ktx));
}
