#pragma once
// Block shading on thin surfaces. When a draw is shaded once per block of pixels (the Fold's saving,
// core/fold_shading.hpp), the graphics card runs the game's pixel shader at the block's centre. On a surface
// thinner than the block (a grass blade, a twig, the rim of any triangle) that centre lies off the surface, so
// the shader is given values from outside it: texture positions past the edge of the art, lighting vectors
// that no longer make sense. The result is a black pixel or a spark that the game never draws by itself.
//
// Direct3D's cure is in the shader's own input declarations: an input declared "centroid" is evaluated at a
// point the surface covers. With one shading per pixel and no multisampling that point is the pixel centre, so
// the shader behaves exactly as before; it only differs where a block's centre is off the surface. This
// rewrites the declarations of a compiled pixel shader (linear -> linear centroid, with and without
// perspective) and renews the container's checksum, which the runtime checks.
//
// Old-style programs (SHDR / SHEX) here; new-style (DXIL) programs in core/dxil_centroid.hpp, the same rule.
// Pure logic, no graphics calls.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/dxil_centroid.hpp"

namespace na::dxbc {

// A test switch ([j2] shade_on_surface, default 1; read when the settings are, so a change takes the game's next
// start): false leaves every shader as the game wrote it.
inline std::atomic<bool> g_shade_on_surface{true};

enum class Centroid : uint8_t {
    Changed,    // *out holds the rewritten program
    ChangedPartly, // *out holds it, but some new-style inputs could not be changed (core/dxil_centroid.hpp)
    Unchanged,  // nothing to change (no interpolated inputs, or already centroid / per sample)
    NewStyle,   // a DXIL program that could not be rewritten in place (core/dxil_centroid.hpp says why it can't)
    Unknown,    // not a compiled shader this reader understands
};

namespace detail {
// The container checksum: MD5's rounds over everything after the checksum field, with the container's own
// ending (the bit count leads the last block and a second count closes it) in place of MD5's padding.
struct Md5 {
    uint32_t s[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    static constexpr uint32_t rot(uint32_t v, uint32_t n) { return (v << n) | (v >> (32 - n)); }
    void block(const uint8_t* p)
    {
        static constexpr uint32_t k[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
            0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
            0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
            0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
            0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
        static constexpr uint8_t r[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20,
            5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
        uint32_t m[16];
        std::memcpy(m, p, 64);
        uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t f, g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
            else { f = c ^ (b | ~d); g = (7 * i) & 15; }
            const uint32_t t = d;
            d = c; c = b;
            b = b + rot(a + f + k[i] + m[g], r[i]);
            a = t;
        }
        s[0] += a; s[1] += b; s[2] += c; s[3] += d;
    }
};
} // namespace detail

// The 16 checksum bytes of a whole container (`size` bytes, at least 20).
inline void Checksum(const uint8_t* container, size_t size, uint8_t out[16])
{
    const uint8_t* p = container + 20;
    const size_t n = size - 20;
    detail::Md5 h;
    const size_t whole = n / 64, left = n - whole * 64;
    for (size_t i = 0; i < whole; ++i) h.block(p + i * 64);
    const uint32_t bits = static_cast<uint32_t>(n * 8), bits2 = (bits >> 2) | 1;
    const uint8_t* last = p + whole * 64;
    uint8_t b[64] = {};
    if (left >= 56) {
        std::memcpy(b, last, left);
        b[left] = 0x80;
        h.block(b);
        std::memset(b, 0, sizeof b);
        std::memcpy(b, &bits, 4);
        std::memcpy(b + 60, &bits2, 4);
        h.block(b);
    } else {
        std::memcpy(b, &bits, 4);
        if (left) std::memcpy(b + 4, last, left);
        b[4 + left] = 0x80;
        std::memcpy(b + 60, &bits2, 4);
        h.block(b);
    }
    std::memcpy(out, h.s, 16);
}

// Rewrites a compiled pixel shader's interpolated inputs to centroid. *out is written only for Changed.
inline Centroid CentroidInputs(const void* code, size_t size, std::vector<uint8_t>* out)
{
    const auto* p = static_cast<const uint8_t*>(code);
    if (!p || size < 32 || size > (size_t{64} << 20) || std::memcmp(p, "DXBC", 4) != 0) return Centroid::Unknown;
    const auto u32 = [&](const uint8_t* base, size_t at) { uint32_t v; std::memcpy(&v, base + at, 4); return v; };
    const size_t chunks = u32(p, 28);
    if (u32(p, 24) != size || chunks > 256 || size < 32 + chunks * 4) return Centroid::Unknown;
    // The checksum the game's file carries must be the one this arithmetic gives: a container it cannot
    // reproduce is one it must not rewrite. A new-style program may instead carry Direct3D's "not checked"
    // value (sixteen bytes of 1), which it then keeps.
    uint8_t sum[16];
    Checksum(p, size, sum);
    static constexpr uint8_t kBypass[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    const bool summed = std::memcmp(sum, p + 4, 16) == 0, bypass = std::memcmp(kBypass, p + 4, 16) == 0;
    if (!summed && !bypass) return Centroid::Unknown;
    bool program = false, new_style = false;
    size_t dxil_at = 0, psv_at = 0;
    std::vector<size_t> words_to_change;
    for (size_t i = 0; i < chunks; ++i) {
        const size_t at = u32(p, 32 + i * 4);
        if (at > size - 8) return Centroid::Unknown;
        const size_t body = at + 8, length = u32(p, at + 4);
        if (length > size - body) return Centroid::Unknown;
        if (!std::memcmp(p + at, "DXIL", 4)) { new_style = true; dxil_at = at; }
        if (!std::memcmp(p + at, "PSV0", 4)) psv_at = at;
        if (std::memcmp(p + at, "SHEX", 4) != 0 && std::memcmp(p + at, "SHDR", 4) != 0) continue;
        if (length < 8) return Centroid::Unknown;
        const uint32_t version = u32(p, body);
        if ((version >> 16) != 0) return Centroid::Unknown; // 0 = a pixel shader
        const size_t words = u32(p, body + 4);
        if (words < 2 || words > length / 4) return Centroid::Unknown;
        program = true;
        for (size_t w = 2; w < words;) {
            const uint32_t t = u32(p, body + w * 4);
            const uint32_t op = t & 0x7ffu;
            size_t len = (t >> 24) & 0x7fu;
            if (op == 53) { // a data block carries its own length
                if (w + 1 >= words) return Centroid::Unknown;
                len = u32(p, body + (w + 1) * 4);
            }
            if (!len || len > words - w) return Centroid::Unknown;
            if (op == 0x62) { // an interpolated input is declared; bits 11..14 say how
                const uint32_t how = (t >> 11) & 0xfu;
                if (how == 2 || how == 4) words_to_change.push_back(body + w * 4); // linear, linear without perspective
            }
            w += len;
        }
    }
    if (!program) {
        if (!new_style) return Centroid::Unknown;
        std::vector<uint8_t> copy(p, p + size);
        const na::dxil::Rewrite rewrite = na::dxil::CentroidDxil(copy.data(), size, dxil_at, psv_at);
        switch (rewrite) {
        case na::dxil::Rewrite::Unchanged: return Centroid::Unchanged;
        case na::dxil::Rewrite::CannotRewrite: return Centroid::NewStyle;
        case na::dxil::Rewrite::Changed: case na::dxil::Rewrite::ChangedPartly: break;
        }
        const bool partly = rewrite == na::dxil::Rewrite::ChangedPartly;
        if (summed) Checksum(copy.data(), copy.size(), copy.data() + 4);
        if (out) *out = std::move(copy);
        return partly ? Centroid::ChangedPartly : Centroid::Changed;
    }
    if (bypass) return Centroid::Unknown; // an old-style program is always summed
    if (words_to_change.empty()) return Centroid::Unchanged;
    if (!out) return Centroid::Changed;
    out->assign(p, p + size);
    for (const size_t at : words_to_change) {
        uint32_t t;
        std::memcpy(&t, out->data() + at, 4);
        const uint32_t how = (t >> 11) & 0xfu;
        t = (t & ~(0xfu << 11)) | ((how + 1) << 11); // 2 -> 3 linear centroid, 4 -> 5 without perspective, centroid
        std::memcpy(out->data() + at, &t, 4);
    }
    Checksum(out->data(), out->size(), out->data() + 4);
    return Centroid::Changed;
}

} // namespace na::dxbc
