#pragma once
// What a compiled pixel shader reads, taken from the program itself: the texture slots it declares (a
// compiled shader declares only the textures it really uses) and whether it reads its pixel position.
// The shader's description data is not needed, so this also works on shaders whose description was
// stripped before the game shipped.
//
// Pure logic, no graphics calls.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace na::dxbc {

struct PixelInputs {
    uint64_t slots[2] = {}; // bit n: texture slot n is read
    bool position = false;  // x or y of the pixel position is read
    // How each texture slot is read: fetched at a whole pixel (Load), or through a sampler. A program that only
    // fetches gets, under block shading, exactly the block's last pixel; a sampled read lands between pixels.
    uint64_t fetched[2] = {}, sampled[2] = {};
    bool discards = false;  // it can throw its pixel away
    uint32_t constants = 0; // bit n: constant block n is read (any stage's program)
};

namespace detail {
// One operand of an instruction starting at word `w` (before `end`): how many words it takes (0: not understood),
// its kind, and its first index when that is a plain number.
template <class Word>
inline size_t Operand(const Word& word, size_t w, size_t end, uint32_t& kind, uint32_t& index, bool& has_index, int depth = 0)
{
    if (w >= end || depth > 3) return 0;
    const uint32_t t = word(w);
    size_t n = 1;
    for (uint32_t more = t; (more & 0x80000000u) && w + n < end; ++n) more = word(w + n);
    kind = (t >> 12) & 0xffu;
    has_index = false;
    const uint32_t comps = t & 3u, values = comps == 1 ? 1u : comps == 2 ? 4u : 0u;
    if (kind == 4) return n + values;      // numbers written into the program
    if (kind == 5) return n + values * 2;  // the same, double width
    const uint32_t dims = (t >> 20) & 3u;
    for (uint32_t d = 0; d < dims; ++d) {
        const uint32_t how = (t >> (22 + 3 * d)) & 7u;
        if (how == 0) {
            if (w + n >= end) return 0;
            if (d == 0) { index = word(w + n); has_index = true; }
            n += 1;
        } else if (how == 1) {
            n += 2;
        } else if (how == 2 || how == 3) {
            if (how == 3) n += 1;
            uint32_t k = 0, i = 0;
            bool h = false;
            const size_t inner = Operand(word, w + n, end, k, i, h, depth + 1);
            if (!inner) return 0;
            n += inner;
        } else {
            return 0;
        }
    }
    return n <= end - w ? n : 0;
}
} // namespace detail

// False: not a compiled shader this reader understands (nothing is known about it).
inline bool ReadPixelInputs(const void* code, size_t size, PixelInputs& out)
{
    out = {};
    const auto* p = static_cast<const uint8_t*>(code);
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0) return false;
    const auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, p + at, 4); return v; };
    const size_t chunks = u32(28);
    if (chunks > 256 || size < 32 + chunks * 4) return false;
    bool program = false;
    for (size_t i = 0; i < chunks; ++i) {
        const size_t at = u32(32 + i * 4);
        if (at > size - 8) continue;
        const size_t body = at + 8, length = u32(at + 4);
        if (length > size - body) continue;
        const bool isgn = !std::memcmp(p + at, "ISGN", 4), isg1 = !std::memcmp(p + at, "ISG1", 4);
        if (isgn || isg1) {
            // The inputs: name, index, system value, type, register, mask, mask of what is read.
            if (length < 8) continue;
            const size_t count = u32(body), each = isg1 ? 32 : 24, first = body + 8 + (isg1 ? 4 : 0);
            for (size_t k = 0; k < count && first + k * each + 24 <= body + length; ++k) {
                const size_t e = first + k * each;
                if (u32(e + 8) == 1 /* the pixel position */ && (p[e + 21] & 3)) out.position = true;
            }
        } else if (!std::memcmp(p + at, "SHEX", 4) || !std::memcmp(p + at, "SHDR", 4)) {
            // The program: a version word, its length in words, then one instruction after another.
            if (length < 8) continue;
            const size_t words = (std::min)(size_t(u32(body + 4)), length / 4);
            const auto word = [&](size_t w) { return u32(body + w * 4); };
            program = true;
            for (size_t w = 2; w < words;) {
                const uint32_t t = word(w);
                const uint32_t op = t & 0x7ffu;
                size_t len = (t >> 24) & 0x7fu;
                if (op == 53) { // a data block carries its own length
                    if (w + 1 >= words) break;
                    len = word(w + 1);
                }
                if (!len || len > words - w) break;
                if (op == 13) out.discards = true;
                // A read of a texture: fetched at a whole pixel (45, 46) or through a sampler (69-74, 109).
                if (op == 45 || op == 46 || (op >= 69 && op <= 74) || op == 109) {
                    const size_t end = w + len;
                    size_t o = w + 1;
                    for (uint32_t more = t; (more & 0x80000000u) && o < end; ++o) more = word(o);
                    while (o < end) {
                        uint32_t kind = 0, index = 0;
                        bool has_index = false;
                        const size_t took = detail::Operand(word, o, end, kind, index, has_index);
                        if (!took) break;
                        if (kind == 7) { // the texture
                            uint64_t* const read = op <= 46 ? out.fetched : out.sampled; // chosen first: GCC's bounds check misreads it otherwise
                            if (has_index && index < 128) read[index >> 6] |= uint64_t{1} << (index & 63);
                            break;
                        }
                        o += took;
                    }
                }
                if (op == 88 || op == 89) { // a texture or a constant block is declared: the operand names its slot
                    const size_t end = w + len;
                    size_t o = w + 1;
                    for (uint32_t more = t; (more & 0x80000000u) && o < end; ++o) more = word(o);
                    if (o < end) {
                        const uint32_t operand = word(o++);
                        for (uint32_t more = operand; (more & 0x80000000u) && o < end; ++o) more = word(o);
                        const uint32_t kind = (operand >> 12) & 0xffu, dims = (operand >> 20) & 3u, how = (operand >> 22) & 7u;
                        if (op == 88 && kind == 7 && dims >= 1 && how == 0 && o < end) {
                            const uint32_t slot = word(o);
                            if (slot < 128) out.slots[slot >> 6] |= uint64_t{1} << (slot & 63);
                        }
                        if (op == 89 && kind == 8 && dims >= 1 && how == 0 && o < end && word(o) < 32) out.constants |= 1u << word(o);
                    }
                }
                w += len;
            }
        }
    }
    return program;
}

} // namespace na::dxbc
