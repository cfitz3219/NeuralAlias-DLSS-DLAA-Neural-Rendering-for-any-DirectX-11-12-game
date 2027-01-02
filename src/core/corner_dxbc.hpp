#pragma once
// Rewrites a compiled Direct3D shader (SM 4.0 to 5.1, the SHDR / SHEX form) so that it reads pictures held in a corner
// (core/corner_rule.hpp says why and by which rule). This form is a list of instructions with numbered registers, so
// instructions can be put in anywhere: each read gets a few sums before it, on registers of our own, and a pixel shader
// that uses its position gets one multiplication at its start. The container's checksum is renewed.
//
// A shader is rewritten whole or not at all. Pure logic, no graphics calls.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/corner_rule.hpp"
#include "core/dxbc_centroid.hpp" // Checksum

namespace na::corner {

namespace dxbc {

// The opcodes used here, by the numbers of Microsoft's published format.
enum Op : uint32_t {
    kAdd = 0, kAnd = 1, kFtoi = 27, kFtou = 28, kIadd = 30, kItof = 43, kLd = 45, kLdMs = 46, kLt = 49, kMad = 50, kMin = 51, kMax = 52,
    kCustomData = 53, kMov = 54, kMovc = 55, kMul = 56, kRoundNe = 64, kRoundNi = 65, kRoundZ = 67, kSample = 69, kSampleC = 70, kSampleCLz = 71,
    kSampleL = 72, kSampleD = 73, kSampleB = 74, kDclResource = 88, kDclIndexRange = 91, kDclFirst = 88, kDclLast = 106,
    kDclInputPsSiv = 100, kDclTemps = 104, kLod = 108, kGather4 = 109, kInterfaceCall = 120, kGather4C = 126, kGather4Po = 127,
    kGather4PoC = 128, kDclFirst11 = 143, kDclLast11 = 162, kEvalSnapped = 203, kEvalCentroid = 205, kDclGsInstances = 206, kLoop = 48, kBfi = 140, kGather4S = 219,
    kGather4CS = 220, kGather4PoS = 221, kGather4PoCS = 222, kLdS = 223, kLdMsS = 224, kSampleLS = 228, kSampleClzS = 229,
    kSampleClampS = 230, kSampleBClampS = 231, kSampleDClampS = 232, kSampleCClampS = 233,
};
enum Type : uint32_t { kTemp = 0, kInput = 1, kImm32 = 4, kImm64 = 5, kSampler = 6, kResource = 7 };

struct Operand {
    size_t at = 0, len = 0;      // words, within the instruction
    uint32_t token = 0;
    uint32_t type = 0, dims = 0;
    size_t index_at[3] = {};     // where each index starts
    uint32_t index_kind[3] = {}; // 0 a number, 2 worked out while running, 3 both
};

// One operand and everything nested in its indices.
inline bool ReadOperand(const uint32_t* w, size_t n, size_t at, Operand& o, int depth = 0)
{
    if (at >= n || depth > 4) return false;
    o = {};
    o.at = at;
    o.token = w[at];
    size_t p = at + 1;
    for (uint32_t t = o.token; t >> 31; ++p) { // modifiers and precision
        if (p >= n) return false;
        t = w[p];
    }
    o.type = (o.token >> 12) & 0xffu;
    const uint32_t comps = o.token & 3u;
    if (o.type == kImm32 || o.type == kImm64) {
        const size_t count = comps == 1 ? 1 : comps == 2 ? 4 : 0;
        p += o.type == kImm32 ? count : count == 1 ? 2 : 4;
        if (p > n) return false;
        o.len = p - at;
        return true;
    }
    o.dims = (o.token >> 20) & 3u;
    for (uint32_t d = 0; d < o.dims; ++d) {
        o.index_at[d] = p;
        const uint32_t kind = (o.token >> (22 + 3 * d)) & 7u;
        o.index_kind[d] = kind;
        if (kind == 0 || kind == 3) ++p;
        else if (kind == 1 || kind == 4) p += 2;
        else if (kind != 2) return false;
        if (kind >= 2) {
            Operand inner;
            if (!ReadOperand(w, n, p, inner, depth + 1)) return false;
            p += inner.len;
        }
        if (p > n) return false;
    }
    o.len = p - at;
    return true;
}

inline bool IsDeclaration(uint32_t op) { return (op >= kDclFirst && op <= kDclLast) || (op >= kDclFirst11 && op <= kDclLast11) || op == kDclGsInstances; }

// How an instruction reads a picture: which of its operands is the place, the picture, and the two slopes.
struct ReadShape { int place = -1, picture = -1, slope_x = -1, slope_y = -1; bool whole = false; };
inline ReadShape ShapeOf(uint32_t op)
{
    switch (op) {
    case kLd: case kLdMs: return {1, 2, -1, -1, true};
    case kLdS: case kLdMsS: return {2, 3, -1, -1, true};
    case kSample: case kSampleC: case kSampleCLz: case kSampleL: case kSampleB: case kLod: case kGather4: case kGather4C: return {1, 2};
    case kSampleD: return {1, 2, 4, 5};
    case kGather4Po: case kGather4PoC: return {1, 3};
    case kGather4S: case kGather4CS: case kSampleLS: case kSampleClzS: case kSampleClampS: case kSampleBClampS: case kSampleCClampS: return {2, 3};
    case kSampleDClampS: return {2, 3, 5, 6};
    case kGather4PoS: case kGather4PoCS: return {2, 4};
    default: return {};
    }
}

// Writes instructions on our own registers.
struct Writer {
    std::vector<uint32_t>& w;
    static uint32_t Bits(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }
    static constexpr uint32_t Swizzle(uint32_t x, uint32_t y, uint32_t z, uint32_t v) { return x | (y << 2) | (z << 4) | (v << 6); }
    size_t at = 0;
    void Begin(uint32_t op) { at = w.size(); w.push_back(op); }
    void End() { w[at] |= static_cast<uint32_t>(w.size() - at) << 24; }
    void Dest(uint32_t reg, uint32_t mask) { w.push_back(0x00100002u | (mask << 4)); w.push_back(reg); }
    void Src(uint32_t reg, uint32_t swizzle = 0xE4u, uint32_t type = kTemp) { w.push_back(0x00100006u | (swizzle << 4) | (type << 12)); w.push_back(reg); }
    void Imm(uint32_t a, uint32_t b, uint32_t c = 0, uint32_t d = 0) { w.push_back(0x00004002u); w.push_back(a); w.push_back(b); w.push_back(c); w.push_back(d); }
    void ImmF(float a, float b, float c = 0, float d = 0) { Imm(Bits(a), Bits(b), Bits(c), Bits(d)); }
};
constexpr uint32_t kSaturate = 1u << 13, kXY = 0x3u, kXYZW = 0xFu, kSwXYXX = Writer::Swizzle(0, 1, 0, 0);

} // namespace dxbc

// Rewrites `code` for `plan`. *out is written only for Changed.
inline Result RewriteDxbc(const void* code, size_t size, const Plan& plan, std::vector<uint8_t>* out)
{
    using namespace dxbc;
    const auto* p = static_cast<const uint8_t*>(code);
    if (!p || !out || size < 32 || size > (size_t{64} << 20) || std::memcmp(p, "DXBC", 4) != 0) return Result::Unknown;
    const auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, p + at, 4); return v; };
    const size_t chunks = u32(28);
    if (u32(24) != size || chunks > 256 || size < 32 + chunks * 4) return Result::Unknown;
    uint8_t sum[16];
    na::dxbc::Checksum(p, size, sum);
    if (std::memcmp(sum, p + 4, 16) != 0) return Result::Unknown; // not ours to sign again
    size_t program_at = 0, program_index = 0;
    for (size_t i = 0; i < chunks; ++i) {
        const size_t at = u32(32 + i * 4);
        if (at > size - 8 || u32(at + 4) > size - at - 8) return Result::Unknown;
        if (!std::memcmp(p + at, "SHEX", 4) || !std::memcmp(p + at, "SHDR", 4)) { program_at = at; program_index = i; }
    }
    if (!program_at || u32(program_at + 4) < 8) return Result::Unknown;
    const size_t words = u32(program_at + 12);
    if (words < 2 || words > u32(program_at + 4) / 4) return Result::Unknown;
    std::vector<uint32_t> in(words);
    std::memcpy(in.data(), p + program_at + 8, words * 4);
    const bool pixel = (in[0] >> 16) == 0;
    const bool ranged = (in[0] & 0xffu) == 0x51; // SM 5.1 names a picture by its declaration's number
    const bool moved = plan.sx != 1.0f || plan.sy != 1.0f;

    // First pass: what is declared, and is everything of a kind that can be followed?
    struct Range { uint32_t id, space, first, last; };
    std::vector<Range> ranges;
    uint32_t position = ~0u, position_mask = 0, temps = 0;
    size_t temps_at = 0, body_at = 0;
    for (size_t w = 2; w < words;) {
        const uint32_t t = in[w], op = t & 0x7ffu;
        size_t len = (t >> 24) & 0x7fu;
        if (op == kCustomData) { if (w + 1 >= words) return Result::Unknown; len = in[w + 1]; }
        if (!len || len > words - w) return Result::Unknown;
        if (op == kDclTemps && len >= 2) { temps_at = w; temps = in[w + 1]; }
        else if (op == kDclInputPsSiv && len >= 4 && in[w + len - 1] == 1) { // the pixel's position
            if (position != ~0u && position != in[w + 2]) return Result::Dynamic;
            position = in[w + 2];
            position_mask |= (in[w + 1] >> 4) & 0xfu;
        } else if (op == kDclIndexRange && position != ~0u) {
            Operand o;
            if (!ReadOperand(&in[w], len, 1, o)) return Result::Unknown;
            if (o.type == kInput && o.dims == 1 && in[w + o.index_at[0]] <= position && position < in[w + o.index_at[0]] + in[w + len - 1]) return Result::Dynamic;
        } else if (op == kDclResource && ranged) {
            Operand o;
            if (!ReadOperand(&in[w], len, 1, o) || o.dims != 3) return Result::Unknown;
            ranges.push_back({in[w + o.index_at[0]], in[w + len - 1], in[w + o.index_at[1]], in[w + o.index_at[2]]});
        } else if (op == kInterfaceCall) return Result::Dynamic;
        const bool table = op == kCustomData; // the shader's own constant table is declared among the declarations
        if (!body_at && !IsDeclaration(op) && !table) body_at = w;
        w += len;
    }
    if (!body_at) return Result::Unchanged;
    const bool use_position = pixel && position != ~0u && moved;

    // Our registers: the position, the place read, sums, sums, the slopes, the position in whole pixels.
    // rPattern is the position with the drawn pixels taking turns, for whole numbers and patterns.
    const uint32_t rPos = temps, rPlace = temps + 1, rA = temps + 2, rB = temps + 3, rC = temps + 4, rWhole = temps + 5, rPattern = temps + 6, kOwn = 7;
    if (temps + kOwn > 4096) return Result::Dynamic;

    // Is nothing but the last few bits of the whole numbers made by the instruction at `from` ever used?
    const auto last_bits = [&](size_t from) {
        uint32_t alive = 0, reg = 0;
        bool straight = true, used = false;
        for (size_t w = body_at; w < words;) {
            const uint32_t t = in[w], op = t & 0x7ffu;
            const size_t len = op == kCustomData ? in[w + 1] : (t >> 24) & 0x7fu;
            if (op == kCustomData || IsDeclaration(op)) { w += len; continue; }
            if (w < from && op == kLoop) return false; // could come round again
            std::vector<Operand> ops;
            size_t at = 1;
            for (uint32_t x = t; x >> 31 && at < len; ++at) x = in[w + at];
            while (at < len) { Operand one; if (!ReadOperand(&in[w], len, at, one)) return false; ops.push_back(one); at += one.len; }
            if (w == from) {
                if (ops.empty() || ops[0].type != kTemp || ops[0].index_kind[0] != 0) return false;
                reg = in[w + ops[0].index_at[0]];
                alive = (ops[0].token >> 4) & 0xfu;
            } else if (w > from) {
                const bool flow = (op >= 2 && op <= 10) || op == kLoop || (op >= 18 && op <= 23) || op == 31 || op == 62 || op == 63 || op == 76;
                const bool writes = !flow && op != 13 && !ops.empty() && ops[0].type == kTemp && ops[0].index_kind[0] == 0 && in[w + ops[0].index_at[0]] == reg;
                const uint32_t lanes = ops.empty() ? 0 : (ops[0].token >> 4) & 0xfu;
                for (size_t k = 0; k < ops.size(); ++k) {
                    const Operand& a = ops[k];
                    for (uint32_t d = 0; d < a.dims; ++d) if (a.index_kind[d] >= 2) { // inside an index: any use of ours counts
                        Operand inner;
                        if (!ReadOperand(&in[w], len, a.index_at[d] + (a.index_kind[d] == 2 ? 0 : a.index_kind[d] == 3 ? 1 : 2), inner)) return false;
                        if (inner.type == kTemp && in[w + inner.index_at[0]] == reg && (alive >> ((inner.token >> 4) & 3u) & 1u)) return false;
                    }
                    if (a.type != kTemp || a.index_kind[0] != 0 || in[w + a.index_at[0]] != reg || (k == 0 && writes)) continue;
                    const uint32_t shape = (a.token >> 2) & 3u;
                    const bool logic = op == kAnd || op == kBfi;
                    for (uint32_t c = 0; c < 4; ++c) {
                        if (logic && !(lanes >> c & 1u)) continue;
                        const uint32_t from_lane = (a.token & 3u) == 1 ? 0 : shape == 2 ? (a.token >> 4) & 3u : shape == 1 ? (a.token >> (4 + 2 * c)) & 3u : c;
                        if (!(alive >> from_lane & 1u)) continue;
                        used = true;
                        // the mask of an `and`, or how many bits a `bfi` takes: a number in the instruction itself
                        const size_t other = op == kAnd ? 3 - k : op == kBfi && k == 3 ? 1 : 0;
                        if (!logic || !other || a.token >> 31 || ops[other].type != kImm32) return false;
                        const uint32_t n = in[w + ops[other].at + ((ops[other].token & 3u) == 2 ? 1 + c : 1)];
                        if (n > (op == kAnd ? 255u : 8u)) return false;
                    }
                }
                straight = straight && !flow;
                if (writes && straight) alive &= ~lanes;
                if (!alive && straight) return used;
            }
            w += len;
        }
        return used;
    };

    std::vector<uint32_t> o;
    o.reserve(words + words / 2);
    o.insert(o.end(), in.begin(), in.begin() + static_cast<ptrdiff_t>(body_at));
    if (temps_at) o[temps_at + 1] = temps + kOwn;
    else { o.push_back(kDclTemps | (2u << 24)); o.push_back(temps + kOwn); }
    Writer e{o};
    if (use_position) {
        if (position_mask & kXY) {
            e.Begin(kMul); e.Dest(rPos, position_mask & kXY); e.Src(position, 0xE4u, kInput); e.ImmF(1.0f / plan.sx, 1.0f / plan.sy); e.End();
            const float turn_x = plan.sx < kTurns ? 1.0f : 0.0f, turn_y = plan.sy < kTurns ? 1.0f : 0.0f;
            e.Begin(kFtoi); e.Dest(rA, position_mask & kXY); e.Src(position, 0xE4u, kInput); e.End();
            e.Begin(kAnd); e.Dest(rA, position_mask & kXY); e.Src(rA); e.Imm(turn_x != 0, turn_y != 0); e.End();
            e.Begin(kItof); e.Dest(rA, position_mask & kXY); e.Src(rA); e.End();
            e.Begin(kAdd); e.Dest(rWhole, position_mask & kXY); e.Src(rPos); e.ImmF(-0.5f * turn_x, -0.5f * turn_y); e.End();
            e.Begin(kRoundNi); e.Dest(rWhole, position_mask & kXY); e.Src(rWhole); e.End();
            e.Begin(kAdd); e.Dest(rWhole, position_mask & kXY); e.Src(rWhole); e.Src(rA); e.End();
            e.Begin(kAdd); e.Dest(rPattern, position_mask & kXY); e.Src(rWhole); e.ImmF(0.5f, 0.5f); e.End();
        }
        if (position_mask & 0xCu) for (const uint32_t r : {rPos, rPattern}) { e.Begin(kMov); e.Dest(r, position_mask & 0xCu); e.Src(position, 0xE4u, kInput); e.End(); }
    }
    const size_t after_head = o.size();
    bool changed = use_position;

    for (size_t w = body_at; w < words;) {
        const uint32_t t = in[w], op = t & 0x7ffu;
        size_t len = (t >> 24) & 0x7fu;
        if (op == kCustomData) len = in[w + 1];
        if (op == kCustomData || IsDeclaration(op)) { o.insert(o.end(), &in[w], &in[w] + len); w += len; continue; }
        // The instruction's own operands.
        std::vector<Operand> ops;
        size_t at = 1;
        for (uint32_t x = t; x >> 31; ++at) { if (at >= len) return Result::Unknown; x = in[w + at]; }
        const size_t head = at;
        // A call or a jump to a label, and the like, read as operands too; words that are not operands end the walk.
        while (at < len) {
            Operand one;
            if (!ReadOperand(&in[w], len, at, one)) return Result::Unknown;
            ops.push_back(one);
            at += one.len;
        }
        // The position's uses, in this instruction and inside its indices, go to our register.
        std::vector<uint32_t> mine(&in[w], &in[w] + len);
        if (use_position) {
            bool pattern = op == kFtoi || op == kFtou || (op >= kRoundNe && op <= kRoundZ);
            for (const Operand& a : ops) pattern |= a.type == kImm32;
            const bool repeats = (op == kFtoi || op == kFtou) && last_bits(w);
            const auto swap = [&](auto&& self, const Operand& a) -> bool {
                if (a.type == kInput && a.dims == 1) {
                    if (a.index_kind[0] == 0 && in[w + a.index_at[0]] == position && !repeats) { // (a repeating pattern keeps the drawn pixel's number)
                        mine[a.at] = (a.token & ~(0xffu << 12)) | (kTemp << 12);
                        mine[a.index_at[0]] = pattern ? rPattern : rPos;
                    }
                }
                for (uint32_t d = 0; d < a.dims; ++d) {
                    if (a.index_kind[d] < 2) continue;
                    Operand inner;
                    const size_t where = a.index_at[d] + (a.index_kind[d] == 2 ? 0 : a.index_kind[d] == 3 ? 1 : 2);
                    if (!ReadOperand(&in[w], len, where, inner) || !self(self, inner)) return false;
                }
                return true;
            };
            if (op >= kEvalSnapped && op <= kEvalCentroid) { // asks where inside the pixel: has no meaning for the position
                for (const Operand& a : ops) if (a.type == kInput && a.dims == 1 && in[w + a.index_at[0]] == position) return Result::Dynamic;
            }
            for (const Operand& a : ops) if (!swap(swap, a)) return Result::Unknown;
        }
        const ReadShape shape = ShapeOf(op);
        const Read* read = nullptr;
        if (shape.picture >= 0 && !plan.reads.empty()) {
            if (static_cast<size_t>(shape.picture) >= ops.size()) return Result::Unknown;
            const Operand& tex = ops[static_cast<size_t>(shape.picture)];
            if (tex.type != kResource) return Result::Unknown;
            if (!ranged) {
                if (tex.dims != 1 || tex.index_kind[0] != 0) return Result::Dynamic;
                read = plan.Find(0, in[w + tex.index_at[0]]);
            } else {
                if (tex.dims != 2) return Result::Unknown;
                const Range* range = nullptr;
                for (const Range& r : ranges) if (r.id == in[w + tex.index_at[0]]) range = &r;
                if (!range) return Result::Unknown;
                if (tex.index_kind[1] == 0) read = plan.Find(range->space, in[w + tex.index_at[1]]);
                else for (const Read& r : plan.reads) // picked while running: fine as long as none of them is in a corner
                    if (r.space == range->space && r.slot >= range->first && r.slot <= range->last) return Result::Dynamic;
            }
        }
        if (!read) { o.insert(o.end(), mine.begin(), mine.end()); w += len; continue; }
        changed = true;

        // Offsets written into the instruction are texels, the same in the corner; only the border must leave room.
        int off_x = 0, off_y = 0;
        for (size_t x = 1; x < head; ++x) if ((in[w + x] & 0x3fu) == 1) {
            const auto nibble = [&](uint32_t shift) { const int v = static_cast<int>((in[w + x] >> shift) & 0xfu); return v > 7 ? v - 16 : v; };
            off_x = nibble(9); off_y = nibble(13);
        }
        const auto copy = [&](const Operand& a) { o.insert(o.end(), mine.begin() + static_cast<ptrdiff_t>(a.at), mine.begin() + static_cast<ptrdiff_t>(a.at + a.len)); };
        const Operand& place = ops[static_cast<size_t>(shape.place)];
        const float sx = read->sx, sy = read->sy;
        const bool near_rule = use_position && (position_mask & kXY) == kXY && read->near_x && read->near_y;
        const float nx = static_cast<float>(read->near_x), ny = static_cast<float>(read->near_y);
        if (shape.whole) { // a texel by its number
            const bool modified = (place.token >> 31) != 0;
            e.Begin(modified ? kIadd : kMov); e.Dest(rPlace, kXYZW); copy(place); if (modified) e.Imm(0, 0, 0, 0); e.End();
            e.Begin(kItof); e.Dest(rA, kXY); e.Src(rPlace, kSwXYXX); e.End();
            if (near_rule) {
                // how far from the pixel's own texel, in texels; near ones are counted in drawn pixels
                e.Begin(kMad); e.Dest(rB, kXY); e.Src(rWhole, kSwXYXX); e.ImmF(-nx, -ny); e.Src(rA, kSwXYXX); e.End();
                e.Begin(kAdd); e.Dest(rB, kXY); e.Src(rB, kSwXYXX); e.ImmF(0.5f - 0.5f * nx, 0.5f - 0.5f * ny); e.End();
                e.Begin(kMul); e.Dest(rC, kXY); e.Src(rB, kSwXYXX); e.Src(rB, kSwXYXX); e.End();
                e.Begin(kLt); e.Dest(rC, kXY); e.Src(rC, kSwXYXX); e.ImmF(kNearLoad * kNearLoad, kNearLoad * kNearLoad); e.End();
                e.Begin(kMad); e.Dest(rB, kXY); e.Src(position, kSwXYXX, kInput); e.ImmF(nx, ny); e.Src(rB, kSwXYXX); e.End();
            }
            e.Begin(kMad); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.ImmF(sx, sy); e.ImmF(0.5f * sx, 0.5f * sy); e.End();
            if (near_rule) { e.Begin(kMovc); e.Dest(rA, kXY); e.Src(rC, kSwXYXX); e.Src(rB, kSwXYXX); e.Src(rA, kSwXYXX); e.End(); }
            e.Begin(kMin); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.ImmF(LastTexel(read->width, sx, off_x), LastTexel(read->height, sy, off_y)); e.End();
            e.Begin(kRoundNi); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.End();
            e.Begin(kFtoi); e.Dest(rPlace, kXY); e.Src(rA, kSwXYXX); e.End();
        } else { // a 0..1 position
            e.Begin(kMov); e.Dest(rPlace, kXYZW); copy(place); e.End();
            const float w0 = static_cast<float>(read->width), h0 = static_cast<float>(read->height);
            if (near_rule) {
                e.Begin(kMul); e.Dest(rA, kXY); e.Src(rPos, kSwXYXX); e.ImmF(-nx, -ny); e.End();
                e.Begin(kMad); e.Dest(rA, kXY); e.Src(rPlace, kSwXYXX); e.ImmF(w0, h0); e.Src(rA, kSwXYXX); e.End(); // texels from the own place
                e.Begin(kMul); e.Dest(rB, kXY); e.Src(rA, kSwXYXX); e.Src(rA, kSwXYXX); e.End();
                e.Begin(kMad | kSaturate); e.Dest(rB, kXY); e.Src(rB, kSwXYXX); e.ImmF(kFadeScale, kFadeScale); e.ImmF(kFadeAdd, kFadeAdd); e.End();
                e.Begin(kMax); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.ImmF(-kNear, -kNear); e.End();
                e.Begin(kMin); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.ImmF(kNear, kNear); e.End();
                e.Begin(kMul); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.Src(rB, kSwXYXX); e.End();
                e.Begin(kMul); e.Dest(rA, kXY); e.Src(rA, kSwXYXX); e.ImmF((1.0f - sx) / w0, (1.0f - sy) / h0); e.End();
                e.Begin(kMad); e.Dest(rPlace, kXY); e.Src(rPlace, kSwXYXX); e.ImmF(sx, sy); e.Src(rA, kSwXYXX); e.End();
            } else { e.Begin(kMul); e.Dest(rPlace, kXY); e.Src(rPlace, kSwXYXX); e.ImmF(sx, sy); e.End(); }
            e.Begin(kMax); e.Dest(rPlace, kXY); e.Src(rPlace, kSwXYXX); e.ImmF(0.0f, 0.0f); e.End();
            e.Begin(kMin); e.Dest(rPlace, kXY); e.Src(rPlace, kSwXYXX);
            e.ImmF(LastPlace(read->width, sx, off_x), LastPlace(read->height, sy, off_y)); e.End();
            if (shape.slope_x >= 0) {
                if (static_cast<size_t>(shape.slope_y) >= ops.size()) return Result::Unknown;
                e.Begin(kMul); e.Dest(rB, kXYZW); copy(ops[static_cast<size_t>(shape.slope_x)]); e.ImmF(sx, sy, 1, 1); e.End();
                e.Begin(kMul); e.Dest(rC, kXYZW); copy(ops[static_cast<size_t>(shape.slope_y)]); e.ImmF(sx, sy, 1, 1); e.End();
            }
        }
        // The read itself, with our registers in place of the game's.
        const size_t start = o.size();
        o.insert(o.end(), mine.begin(), mine.begin() + static_cast<ptrdiff_t>(head));
        for (size_t i = 0; i < ops.size(); ++i) {
            const int k = static_cast<int>(i);
            if (k == shape.place) e.Src(rPlace);
            else if (k == shape.slope_x) e.Src(rB);
            else if (k == shape.slope_y) e.Src(rC);
            else copy(ops[i]);
        }
        const size_t length = o.size() - start;
        if (length > 127) return Result::Dynamic;
        o[start] = (o[start] & ~(0x7fu << 24)) | (static_cast<uint32_t>(length) << 24);
        w += len;
    }
    if (!changed || (o.size() - after_head == words - body_at && !use_position)) return Result::Unchanged;
    o[1] = static_cast<uint32_t>(o.size());

    // The container again, with the longer program in place of the old.
    out->clear();
    const size_t old_body = program_at + 8, old_length = u32(program_at + 4), extra = words * 4 < old_length ? old_length - words * 4 : 0;
    const size_t new_length = o.size() * 4 + extra;
    const ptrdiff_t shift = static_cast<ptrdiff_t>(new_length) - static_cast<ptrdiff_t>(old_length);
    out->insert(out->end(), p, p + old_body);
    out->resize(old_body + o.size() * 4);
    std::memcpy(out->data() + old_body, o.data(), o.size() * 4);
    out->insert(out->end(), p + old_body + words * 4, p + size);
    const auto put = [&](size_t at, uint32_t v) { std::memcpy(out->data() + at, &v, 4); };
    put(24, static_cast<uint32_t>(out->size()));
    put(program_at + 4, static_cast<uint32_t>(new_length));
    for (size_t i = 0; i < chunks; ++i) {
        const size_t at = u32(32 + i * 4);
        if (i != program_index && at > program_at) put(32 + i * 4, static_cast<uint32_t>(static_cast<ptrdiff_t>(at) + shift));
    }
    na::dxbc::Checksum(out->data(), out->size(), out->data() + 4);
    return Result::Changed;
}

} // namespace na::corner
