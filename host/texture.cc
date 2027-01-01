#include "texture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <type_traits>

#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace stain {
namespace {
using Color = std::array<int, 3>;

int distance2(Color a, Color b) {
    int d = 0;
    for (int i = 0; i < 3; ++i) d += (a[i] - b[i]) * (a[i] - b[i]);
    return d;
}

uint16_t rgb565(Color c) {
    // Quantize each byte independently. Both tables together take 512 bytes.
    static constexpr auto bits = [] {
        std::array<std::array<uint8_t, 256>, 2> table{};
        for (int i = 0; i < 256; ++i) {
            table[0][i] = (i * 31 + 127) / 255;
            table[1][i] = (i * 63 + 127) / 255;
        }
        return table;
    }();
    return (bits[0][c[0]] << 11) | (bits[1][c[1]] << 5) | bits[0][c[2]];
}

constexpr int expand5(int n) { return (n << 3) | (n >> 2); }

Color unpack(uint16_t n) {
    int g = (n >> 5) & 63;
    return {expand5(n >> 11), (g << 2) | (g >> 4), expand5(n & 31)};
}

// One bit in the low position of every BC1 selector.
constexpr uint32_t all_texels = 0x55555555;

// Expand ETC1 column bits into row-major BC1 positions, two columns per lookup.
uint32_t indices(const uint8_t* p, unsigned width, unsigned height) {
    static constexpr auto columns = [] {
        std::array<uint32_t, 256> table{};
        for (unsigned i = 0; i < 256; ++i)
            for (unsigned bit = 0; bit < 8; ++bit)
                table[i] |= ((i >> bit) & 1) << (2 * (bit / 4 + 4 * (bit % 4)));
        return table;
    }();
    auto plane = [](const uint8_t* ptr) { return columns[ptr[1]] | (columns[ptr[0]] << 4); };
    uint32_t values = (plane(p) << 1) | plane(p + 2);
    // Repeat the last visible 2-bit selector within each row, then
    // repeat the last visible 8-bit row. Each product fits in one lane.
    constexpr uint32_t rows = 0x01010101;
    if (width < 4) {
        unsigned shift = 2 * (width - 1);
        uint32_t keep = (rows << shift) - rows;
        uint32_t last = (values >> shift) & (3 * rows);
        values = (values & keep) | ((last * 0x55) & ~keep);
    }
    if (height < 4) {
        unsigned shift = 8 * (height - 1);
        uint32_t keep = (1u << shift) - 1;
        uint32_t last = (values >> shift) & 0xff;
        values = (values & keep) | ((last * rows) & ~keep);
    }
    return values;
}

// For each channel and modifier table, ETC1 has 16 possible individual
// levels followed here by the 32 differential levels. Precompute the four
// clamped values for each combination once at compile time (1536 bytes).
constexpr auto ramps = [] {
    constexpr int delta[8][4] = {
        {2,8,-2,-8}, {5,17,-5,-17}, {9,29,-9,-29}, {13,42,-13,-42},
        {18,60,-18,-60}, {24,80,-24,-80}, {33,106,-33,-106}, {47,183,-47,-183}
    };
    std::array<std::array<std::array<uint8_t, 4>, 48>, 8> table{};
    for (int j = 0; j < 8; ++j) {
        for (int v = 0; v < 48; ++v) {
            int base = v < 16 ? v * 17 : expand5(v - 16);
            for (int i = 0; i < 4; ++i)
                table[j][v][i] = std::clamp(base + delta[j][i], 0, 255);
        }
    }
    return table;
}();

// Keep each channel contiguous for vectorized distance calculations.
struct EtcPalette {
    uint8_t channels[3][8];
    Color operator[](int i) const { return {channels[0][i], channels[1][i], channels[2][i]}; }
};

std::array<int, 8> distances(const EtcPalette& colors, Color c) {
    std::array<int, 8> out;
#if defined(__SSE2__)
    // SSE2's multiply-add computes R² + G² and B² + 0² for four
    // source colors at a time using pairs of signed 16-bit differences.
    auto load = [&](int i) { return _mm_loadu_si64(colors.channels[i]); };
    auto zero = _mm_setzero_si128();
    auto rg = _mm_unpacklo_epi8(load(0), load(1));
    auto b = _mm_unpacklo_epi8(load(2), zero);
    for (int j = 0; j < 2; ++j) {
        auto x = j ? _mm_unpackhi_epi8(rg, zero) : _mm_unpacklo_epi8(rg, zero);
        auto y = j ? _mm_unpackhi_epi16(b, zero) : _mm_unpacklo_epi16(b, zero);
        x = _mm_sub_epi16(x, _mm_set1_epi32(c[0] | c[1] << 16));
        y = _mm_sub_epi16(y, _mm_set1_epi32(c[2]));
        auto d = _mm_add_epi32(_mm_madd_epi16(x, x), _mm_madd_epi16(y, y));
        std::memcpy(&out[4 * j], &d, sizeof d);
    }
#elif defined(__aarch64__) && defined(__ARM_NEON)
    // Eight byte differences per channel. Accumulate the squares in
    // 32-bit lanes because 3 * 255² exceeds the range of a 16-bit sum.
    auto delta = [&](int k) {
        return vabdl_u8(vld1_u8(colors.channels[k]), vdup_n_u8(uint8_t(c[k])));
    };
    auto r = delta(0), g = delta(1), b = delta(2);
    auto lo = vmull_u16(vget_low_u16(r), vget_low_u16(r));
    auto hi = vmull_high_u16(r, r);
    lo = vmlal_u16(lo, vget_low_u16(g), vget_low_u16(g));
    hi = vmlal_high_u16(hi, g, g);
    lo = vmlal_u16(lo, vget_low_u16(b), vget_low_u16(b));
    hi = vmlal_high_u16(hi, b, b);
    vst1q_s32(out.data(), vreinterpretq_s32_u32(lo));
    vst1q_s32(out.data() + 4, vreinterpretq_s32_u32(hi));
#else
    for (int i = 0; i < 8; ++i) out[i] = distance2(colors[i], c);
#endif
    return out;
}

std::array<int, 2> distances(const Color (&pair)[2], Color c) {
    return {distance2(pair[0], c), distance2(pair[1], c)};
}

template<int N>
bool encode(const auto& colors, const uint32_t (&masks)[N], Color a, Color b, uint8_t* dst) {
    uint16_t x = rgb565(a), y = rgb565(b);
    uint16_t first = std::max(x, y), second = std::min(x, y);
    uint32_t selectors = 0;
    if (N == 2 && distance2(a, b) > 48 * 48) {
        // RGB565 moves either endpoint by at most (4, 2, 4), or 6 in RGB
        // distance. The ideal blends are >48/3 away from either source.
        // Quantization and flooring move each by <6+2, leaving >8.
        selectors = x < y ? masks[0] : masks[1];
    } else if (first != second) {
        Color palette[4] = {unpack(first), unpack(second)};
        for (int i = 0; i < 3; ++i) {
            palette[2][i] = (2 * palette[0][i] + palette[1][i]) / 3;
            palette[3][i] = (palette[0][i] + 2 * palette[1][i]) / 3;
        }
        auto d0 = distances(colors, palette[0]);
        auto d1 = distances(colors, palette[1]);
        auto d2 = distances(colors, palette[2]);
        auto d3 = distances(colors, palette[3]);
        // Select indices 2/3 only if an interpolated color beats both
        // endpoints. Strict comparisons give ties to the lower index.
        // Use whole-word masks to select all texels at once.
        for (int i = 0; i < N; ++i) {
            auto closer = [](int lhs, int rhs) { return -uint32_t(lhs < rhs); };
            auto high = (closer(d2[i], d0[i]) & closer(d2[i], d1[i])) |
                        (closer(d3[i], d0[i]) & closer(d3[i], d1[i]));
            auto low = (high & closer(d3[i], d2[i])) | (~high & closer(d1[i], d0[i]));
            selectors |= ((high & masks[i]) << 1) | (low & masks[i]);
        }
    }
    std::memcpy(dst, &first, 2);
    std::memcpy(dst + 2, &second, 2);
    std::memcpy(dst + 4, &selectors, 4);
    return true;
}

// OES_compressed_ETC1_RGB8_texture, section 3.8.3. ETC1 indexes the
// two bit planes by column. S3TC stores two consecutive bits per row texel.
bool convert_block(const uint8_t* src, uint8_t* dst, unsigned width, unsigned height) {
    EtcPalette colors;
    const auto& first_ramp = ramps[src[3] >> 5];
    const auto& second_ramp = ramps[(src[3] >> 2) & 7];
    for (int c = 0; c < 3; ++c) {
        int v = src[c];
        int first = v >> 4;
        int second = v & 15;
        if (src[3] & 2) {
            first = 16 + (v >> 3);
            second = first + (v & 3) - (v & 4);
            if (second < 16 || second > 47) return false;
        }
        std::memcpy(colors.channels[c], first_ramp[first].data(), 4);
        std::memcpy(colors.channels[c] + 4, second_ramp[second].data(), 4);
    }

    uint32_t bits = indices(src + 4, width, height);
    bool flip = src[3] & 1;
    uint32_t first = flip ? 0x5555 : 0x05050505;
    if ((flip ? height : width) <= 2) first = all_texels;
    uint32_t second = first ^ all_texels;
    unsigned origin = bits & 3, opposite = bits >> 30;

    // Solid halves need only two colors. They are already the farthest pair.
    if (bits == (origin * first | opposite * second)) {
        Color pair[] = {colors[origin], colors[second ? 4 + opposite : origin]};
        uint32_t masks[] = {first, second};
        return encode(pair, masks, pair[0], pair[1], dst);
    }

    // Each half has at most four colors. A texel belongs to a color's mask
    // when both selector bits match and the texel is in the correct half.
    uint32_t masks[8];
    for (int i = 0; i < 8; ++i) {
        uint32_t mismatch = bits ^ ((i % 4) * all_texels);
        masks[i] = (i < 4 ? first : second) & ~(mismatch | (mismatch >> 1));
    }

    // Isolating the lowest set bit gives zero or an exact power of two
    // through 2^30. Its binary32 exponent counts trailing zeros. Keep
    // this loop separate so Clang and GCC can vectorize it.
    static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == 4);
    int positions[8];
    for (int i = 0; i < 8; ++i) {
        int bit = int(masks[i] & -masks[i]);
        positions[i] = (std::bit_cast<int>(float(bit)) >> 23) - 127;
    }

    // Pack the tie breakers below the distance. Missing colors ignore
    // their exponent and stay negative even at the maximum distance.
    int order[8];
    for (int i = 0; i < 8; ++i)
        order[i] = (8 * (31 - positions[i]) + i) | (masks[i] ? 0 : INT32_MIN);
    auto farthest = [&](Color from) {
        // Rank by squared RGB distance, then by earliest row-major texel.
        // The low three bits recover the chosen palette index.
        auto d = distances(colors, from);
        int best = 0;
        for (int i = 0; i < 8; ++i)
            best = std::max(best, 256 * d[i] + order[i]);
        return colors[best & 7];
    };
    auto a = farthest(colors[origin]);
    return encode(colors, masks, a, farthest(a), dst);
}

struct Layout {
    size_t pos;
    unsigned w, h, levels;
};

// Differential overflow is the only block-level error. Check it across
// the whole mip chain before modifying any byte of a private image.
bool valid_blocks(std::span<const uint8_t> blocks) {
    uint32_t invalid = 0;
    for (size_t pos = 0; pos < blocks.size(); pos += 8) {
        uint32_t header;
        std::memcpy(&header, blocks.data() + pos, 4);
        // Check the RGB bytes in parallel. Flipping the three-bit sign
        // adds four to each delta. Bias by another 28 so valid sums lie
        // in [32, 63], with bit 5 set. All sums lie in [28, 66], so no
        // carry can reach a neighboring channel.
        constexpr uint32_t rgb = 0x010101;
        auto base = (header >> 3) & (31 * rgb);
        auto delta = (header & (7 * rgb)) ^ (4 * rgb);
        auto biased = base + delta + 28 * rgb;
        if (header & (2 << 24)) invalid |= ~biased;
    }
    return !(invalid & 0x202020);
}

Layout parse(std::span<const uint8_t> input, bool preflight) {
    static_assert(std::endian::native == std::endian::little);
    constexpr uint8_t ktx[] = {0xab, 'K','T','X',' ','1','1',0xbb,13,10,26,10};
    if (input.size() < 64 || input.size() > 16u << 20 ||
        std::memcmp(input.data(), ktx, sizeof ktx)) return {};
    auto word = [&](size_t pos) {
        uint32_t value;
        std::memcpy(&value, input.data() + pos, 4);
        return value;
    };
    // Only little-endian, 2D, non-array GL_ETC1_RGB8_OES textures.
    if (word(12) != 0x04030201 || word(16) || word(20) != 1 || word(24) ||
        word(28) != 0x8d64 || word(32) != 0x1907 || word(44) || word(48) || word(52) != 1)
        return {};
    unsigned w = word(36), h = word(40), levels = word(56);
    if (!w || !h || w > 16384 || h > 16384 || !levels ||
        levels > unsigned(std::bit_width(std::max(w, h))) || word(60) % 4) return {};
    size_t pos = 64ull + word(60);
    if (pos > input.size()) return {};

    // Check the whole mip chain before copying metadata or spending time
    // converting large levels that would be discarded for a bad tail.
    size_t end = pos;
    for (unsigned level = 0; level < levels; ++level) {
        auto width = std::max(1u, w >> level), height = std::max(1u, h >> level);
        auto bytes = ((width + 3) / 4) * ((height + 3) / 4) * 8;
        if (input.size() - end < 4 + bytes || word(end) != bytes) return {};
        if (preflight && !valid_blocks(input.subspan(end + 4, bytes))) return {};
        end += 4 + bytes;
    }
    if (end != input.size()) return {};
    return {pos, w, h, levels};
}

struct BlockPair { uint64_t source, result; };

template<bool in_place>
bool convert(std::span<const uint8_t> input, uint8_t* result, Layout layout) {
    auto [pos, w, h, levels] = layout;
    if constexpr (!in_place) std::memcpy(result, input.data(), pos);
    constexpr uint32_t bc1 = 0x83f0; // GL_COMPRESSED_RGB_S3TC_DXT1_EXT
    std::memcpy(result + 28, &bc1, 4);

    // For immutable images store offsets only (up to 16 KiB or 1/4 of
    // the payload). In place we need both blocks, but the table still
    // costs at most 64 KiB or half the payload. Allocation is optional.
    using Slot = std::conditional_t<in_place, BlockPair, uint32_t>;
    constexpr unsigned hash_bits = 12;
    constexpr size_t max_slots = 1u << hash_bits;
    auto capacity = (input.size() - pos) / (in_place ? 2 : 4) / sizeof(Slot);
    auto slots = std::min(max_slots, std::bit_floor(capacity));
    std::unique_ptr<Slot[]> recent;
    if (slots >= 32) recent.reset(new (std::nothrow) Slot[slots]());

    for (unsigned level = 0; level < levels; ++level) {
        if constexpr (!in_place) std::memcpy(result + pos, input.data() + pos, 4);
        pos += 4;
        for (unsigned y = 0; y < h; y += 4) {
            for (unsigned x = 0; x < w; x += 4, pos += 8) {
                auto src = input.data() + pos;
                auto dst = result + pos;
                // Edge blocks depend on the visible dimensions as well.
                if (recent && w - x >= 4 && h - y >= 4) {
                    uint64_t block;
                    std::memcpy(&block, src, 8);
                    auto hash = (block * 0x9e3779b97f4a7c15ull) >> (64 - hash_bits);
                    auto slot = hash & (slots - 1);
                    auto& last = recent[slot];
                    if constexpr (in_place) {
                        // A zero ETC1 block quantizes to a zero BC1 block.
                        if (last.source == block) {
                            std::memcpy(dst, &last.result, 8);
                        } else {
                            if (!convert_block(src, dst, 4, 4)) return false;
                            last.source = block;
                            std::memcpy(&last.result, dst, 8);
                        }
                        continue;
                    } else {
                        if (last && !std::memcmp(input.data() + last, src, 8)) {
                            std::memcpy(dst, result + last, 8);
                            continue;
                        }
                        last = pos;
                    }
                }
                if (!convert_block(src, dst, w - x, h - y)) return false;
            }
        }
        w = std::max(w / 2, 1u);
        h = std::max(h / 2, 1u);
    }
    return true;
}
} // namespace

std::unique_ptr<uint8_t[]> etc1_to_bc1(std::span<const uint8_t> input) {
    auto layout = parse(input, false);
    if (!layout.pos) return {};
    std::unique_ptr<uint8_t[]> result(new (std::nothrow) uint8_t[input.size()]);
    if (!result || !convert<false>(input, result.get(), layout)) return {};
    return result;
}

bool etc1_to_bc1_in_place(std::span<uint8_t> input) {
    auto layout = parse(input, true);
    return layout.pos && convert<true>(input, input.data(), layout);
}
} // namespace stain
