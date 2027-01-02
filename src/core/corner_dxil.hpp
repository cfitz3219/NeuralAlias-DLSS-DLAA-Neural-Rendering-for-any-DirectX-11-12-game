#pragma once
// The same rewrite as core/corner_dxbc.hpp for new-style (DXIL) shaders, by the same rule (core/corner_rule.hpp).
//
// A DXIL program is LLVM bitcode, where every result has a running number and an instruction names its inputs by how
// many numbers back they were made. Putting an instruction in therefore moves the numbers after it. So the function is
// read whole into a list with plain numbers, the new instructions go in, and the list is written out again with the
// numbers counted anew. Only function blocks are written again; types, declarations, metadata and everything else of
// the program are carried over bit for bit, so nothing the game's compiler said about its shader changes. The new
// instructions are plain arithmetic, which needs no declaration.
//
// A shader is rewritten whole or not at all: an instruction this reader does not know makes it refuse.
// Pure logic, no graphics calls.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/corner_rule.hpp"
#include "core/dxbc_centroid.hpp" // Checksum, and the bit reader of core/dxil_centroid.hpp

namespace na::corner {

namespace dxil {

using na::dxil::detail::Abbrev;
using na::dxil::detail::Bits;
using na::dxil::detail::ReadAbbreviated;
using na::dxil::detail::ReadDefineAbbrev;
using na::dxil::detail::Record;

struct BitWriter {
    std::vector<uint32_t> w;
    size_t pos = 0;
    void Put(uint64_t v, unsigned width)
    {
        for (unsigned done = 0; done < width;) {
            if (pos / 32 >= w.size()) w.push_back(0);
            const unsigned off = static_cast<unsigned>(pos & 31), take = (width - done) < (32 - off) ? (width - done) : (32 - off);
            const uint64_t part = (v >> done) & ((uint64_t{1} << take) - 1);
            w[pos / 32] |= static_cast<uint32_t>(part << off);
            pos += take;
            done += take;
        }
    }
    void Vbr(uint64_t v, unsigned width)
    {
        const uint64_t hi = uint64_t{1} << (width - 1);
        while (v >= hi) { Put((v & (hi - 1)) | hi, width); v >>= width - 1; }
        Put(v, width);
    }
    void Align() { pos = (pos + 31) & ~size_t{31}; if (pos / 32 > w.size()) w.resize(pos / 32); }
    void Copy(const Bits& from, size_t begin, size_t end)
    {
        Bits b = from;
        b.pos = begin;
        while (b.pos + 32 <= end) Put(b.read(32), 32);
        if (b.pos < end) { const unsigned n = static_cast<unsigned>(end - b.pos); Put(b.read(n), n); }
    }
    void Whole(unsigned width, uint32_t code, const std::vector<uint64_t>& ops) // a record written out in full
    {
        Put(3, width);
        Vbr(code, 6);
        Vbr(ops.size(), 6);
        for (const uint64_t v : ops) Vbr(v, 6);
    }
};

struct Type { uint32_t code = 0; std::vector<uint64_t> ops; };
struct Value {
    enum Kind : uint8_t { kOther, kFunction, kInt, kNull, kUndef, kAggregate } kind = kOther;
    uint64_t type = 0;
    int64_t number = 0;
    std::vector<uint64_t> parts;
};
struct Md { uint8_t kind = 0; uint64_t ty = 0, value = 0; std::vector<uint64_t> ops; }; // 1 a value, 2 a tuple

struct Body { size_t head = 0, content = 0, end = 0; unsigned width = 0; }; // bit positions; head: where its entry starts

struct Program {
    std::vector<std::vector<Abbrev>> info;
    std::vector<Type> types;
    std::vector<Value> values;       // the module's own: globals, functions, constants
    std::vector<uint64_t> defined;   // value ids of functions with a body, in order
    std::vector<Md> md;
    std::map<std::string, std::vector<uint64_t>> named;
    std::map<uint64_t, std::string> names;
    std::vector<Body> bodies;
    unsigned module_width = 0;
    size_t module_length_at = 0;     // where the module block's length is written
    bool relative = false;
    std::string last_name;
};

constexpr uint64_t kNone = ~uint64_t{0};
constexpr uint64_t kOurs = uint64_t{1} << 40; // numbers of results and constants put in here, until they are counted

inline uint64_t FindType(const Program& m, uint32_t code, uint64_t width = 0)
{
    for (size_t i = 0; i < m.types.size(); ++i) if (m.types[i].code == code && (code != 7 || (!m.types[i].ops.empty() && m.types[i].ops[0] == width))) return i;
    return kNone;
}

// Reads constants (the module's or a function's) onto `values`.
inline void OnConstant(std::vector<Value>& values, uint64_t& type, const Record& r)
{
    if (r.code == 1) { type = r.ops.empty() ? 0 : r.ops[0]; return; }
    Value v;
    v.type = type;
    if (r.code == 2) v.kind = Value::kNull;
    else if (r.code == 3) v.kind = Value::kUndef;
    else if (r.code == 4 && !r.ops.empty()) {
        v.kind = Value::kInt;
        v.number = (r.ops[0] & 1) ? -static_cast<int64_t>(r.ops[0] >> 1) : static_cast<int64_t>(r.ops[0] >> 1);
    } else if (r.code == 7) { v.kind = Value::kAggregate; v.parts = r.ops; }
    values.push_back(std::move(v));
}

// Steps through one block. on_block(id, width, head, content, end) says whether to step into it; on_record gets records.
template <class OnBlock, class OnRecord>
bool Walk(Bits& b, std::vector<std::vector<Abbrev>>& info, uint32_t block, unsigned width, size_t end, OnBlock&& on_block, OnRecord&& on_record)
{
    std::vector<Abbrev> local;
    if (block < info.size()) local = info[block];
    int64_t target = -1;
    Record r;
    while (b.pos < end && !b.bad) {
        const size_t head = b.pos;
        const uint64_t id = b.read(width);
        if (b.bad) return false;
        if (id == 0) { on_block(~0u, width, head, head, head); b.align32(); return !b.bad; }
        if (id == 1) {
            const uint32_t inner = static_cast<uint32_t>(b.vbr(8));
            const unsigned inner_width = static_cast<unsigned>(b.vbr(4));
            b.align32();
            const size_t length_at = b.pos;
            const uint64_t words = b.read(32);
            if (b.bad || inner_width < 2 || inner_width > 32 || words * 32 > b.nbits - b.pos) return false;
            const size_t inner_end = b.pos + static_cast<size_t>(words) * 32;
            if (inner == 0) { if (!Walk(b, info, 0, inner_width, inner_end, on_block, on_record)) return false; }
            else if (!on_block(inner, inner_width, head, length_at, inner_end)) return false;
            b.pos = inner_end;
            continue;
        }
        if (id == 2) {
            Abbrev a;
            if (!ReadDefineAbbrev(b, a)) return false;
            if (block == 0) {
                if (target < 0) return false;
                if (info.size() <= static_cast<size_t>(target)) info.resize(static_cast<size_t>(target) + 1);
                info[static_cast<size_t>(target)].push_back(std::move(a));
            } else local.push_back(std::move(a));
            continue;
        }
        if (id == 3) {
            r = {};
            r.code = static_cast<uint32_t>(b.vbr(6));
            const uint64_t n = b.vbr(6);
            if (b.bad || n > (b.nbits - b.pos) / 6) return false;
            for (uint64_t k = 0; k < n; ++k) r.ops.push_back(b.vbr(6));
            if (b.bad) return false;
        } else {
            const size_t a = static_cast<size_t>(id - 4);
            if (a >= local.size() || !ReadAbbreviated(b, local[a], r)) return false;
            const Abbrev& how = local[a];
            if (how.size() >= 3 && how[how.size() - 2].enc == 3 && how.back().enc == 4) // letters in six bits each
                for (size_t k = how.size() - 3; k < r.ops.size(); ++k) r.ops[k] = static_cast<uint8_t>("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._"[r.ops[k] & 63]);
        }
        if (block == 0) { if (r.code == 1 && !r.ops.empty() && r.ops[0] < 64) target = static_cast<int64_t>(r.ops[0]); continue; }
        if (!on_record(r)) return false;
    }
    return !b.bad;
}
// (on_block is called with id ~0 at a block's end, `head` being where the end mark starts; its answer is not used.)

inline bool ReadProgram(const Bits& whole, Program& m)
{
    Bits top = whole;
    top.pos = 32;
    uint64_t type = 0;
    const auto nothing = [](const Record&) { return true; };
    const auto flat = [&](uint32_t id, unsigned width, size_t length_at, size_t end, auto&& on_record) {
        Bits b = whole;
        b.pos = length_at + 32;
        return Walk(b, m.info, id, width, end, [](uint32_t, unsigned, size_t, size_t, size_t) { return true; }, on_record);
    };
    return Walk(top, m.info, ~0u, 2, whole.nbits, [&](uint32_t id, unsigned width, size_t, size_t length_at, size_t end) {
        if (id != 8) return true; // only the module
        if (m.module_length_at) return false; // one module
        m.module_length_at = length_at;
        m.module_width = width;
        Bits b = whole;
        b.pos = length_at + 32;
        return Walk(b, m.info, 8, width, end, [&](uint32_t inner, unsigned inner_width, size_t inner_head, size_t inner_length_at, size_t inner_end) {
            switch (inner) {
            case 17: return flat(17, inner_width, inner_length_at, inner_end, [&](Record& r) {
                if (r.code != 1 && r.code != 19) m.types.push_back({r.code, r.ops});
                return true; });
            case 11: return flat(11, inner_width, inner_length_at, inner_end, [&](Record& r) { OnConstant(m.values, type, r); return true; });
            case 14: return flat(14, inner_width, inner_length_at, inner_end, [&](Record& r) {
                if (r.code == 1 && !r.ops.empty()) { std::string& s = m.names[r.ops[0]]; for (size_t i = 1; i < r.ops.size(); ++i) s.push_back(static_cast<char>(r.ops[i])); }
                return true; });
            case 15: return flat(15, inner_width, inner_length_at, inner_end, [&](Record& r) {
                if (r.code == 4) { m.last_name.clear(); for (const uint64_t c : r.ops) m.last_name.push_back(static_cast<char>(c)); return true; }
                if (r.code == 10) { m.named[m.last_name] = r.ops; return true; }
                if (r.code == 6 || r.code == 11) return true;
                Md d;
                if (r.code == 2 && r.ops.size() >= 2) { d.kind = 1; d.ty = r.ops[0]; d.value = r.ops[1]; }
                else if (r.code == 3 || r.code == 5) { d.kind = 2; d.ops = r.ops; }
                m.md.push_back(std::move(d));
                return true; });
            case 12: m.bodies.push_back({inner_head, inner_length_at + 32, inner_end, inner_width}); return true;
            default: return true;
            }
        }, [&](Record& r) {
            if (r.code == 1) m.relative = !r.ops.empty() && r.ops[0] >= 1;
            else if (r.code == 7 || r.code == 9 || r.code == 14) { Value v; v.type = r.ops.empty() ? 0 : r.ops[0]; m.values.push_back(v); }
            else if (r.code == 8) {
                if (r.ops.size() < 3 || r.ops[0] >= m.types.size()) return false;
                Value v;
                v.kind = Value::kFunction;
                v.type = r.ops[0];
                if (m.types[v.type].code == 8) v.type = m.types[v.type].ops.empty() ? kNone : m.types[v.type].ops[0];
                if (v.type >= m.types.size() || m.types[v.type].code != 21) return false;
                if (!r.ops[2]) m.defined.push_back(m.values.size());
                m.values.push_back(std::move(v));
            }
            return true;
        });
    }, nothing) && m.module_length_at && m.relative && m.bodies.size() == m.defined.size();
}

// One word of an instruction: a plain number, or a reference to a result.
struct Part {
    enum Kind : uint8_t { kPlain, kRef, kRefTyped, kRefSigned, kRefPlain } kind = kPlain; // typed: its type follows when the result comes later
    uint64_t v = 0, type = 0;
};
struct Instruction {
    uint32_t code = 0;
    std::vector<Part> parts;
    uint64_t result = kNone; // its number, when it makes a result
    uint32_t order = ~0u;    // its place among the game's instructions
    bool counts = true;      // false: a note about the source, not an instruction
};

// Splits a record into parts. `next` is the number the next result gets.
inline bool Lift(const Program& m, const Record& r, uint64_t next, Instruction& out)
{
    out = {};
    out.code = r.code;
    const auto& o = r.ops;
    size_t i = 0;
    bool ok = true;
    const auto plain = [&] { if (i >= o.size()) { ok = false; return uint64_t{0}; } out.parts.push_back({Part::kPlain, o[i], 0}); return o[i++]; };
    const auto back = [&](uint64_t rel) { return static_cast<uint64_t>(static_cast<uint32_t>(static_cast<uint32_t>(next) - static_cast<uint32_t>(rel))); };
    const auto ref = [&] { if (i >= o.size()) { ok = false; return uint64_t{0}; } const uint64_t v = back(o[i++]); out.parts.push_back({Part::kRef, v, 0}); return v; };
    const auto typed = [&] {
        if (i >= o.size()) { ok = false; return uint64_t{0}; }
        Part p{Part::kRefTyped, back(o[i++]), 0};
        if (p.v >= next) { if (i >= o.size()) { ok = false; return uint64_t{0}; } p.type = o[i++]; }
        out.parts.push_back(p);
        return p.v;
    };
    const auto rest = [&] { while (i < o.size()) plain(); };
    bool makes = true;
    switch (r.code) {
    case 2: typed(); ref(); plain(); rest(); break;                                  // arithmetic
    case 3: typed(); plain(); plain(); break;                                        // a change of type
    case 43: plain(); plain(); while (ok && i < o.size()) typed(); break;            // an address
    case 29: typed(); ref(); typed(); break;                                         // a choice
    case 6: typed(); typed(); break;                                                 // one of a vector
    case 7: typed(); ref(); typed(); break;
    case 8: typed(); ref(); typed(); break;
    case 9: case 28: typed(); ref(); plain(); rest(); break;                         // a comparison
    case 10: if (i < o.size()) typed(); makes = false; break;                        // return
    case 11: plain(); if (i < o.size()) { plain(); ref(); } makes = false; break;    // a branch
    case 12: plain(); ref(); plain(); while (ok && i < o.size()) { const uint64_t v = plain(); out.parts.back() = {Part::kRefPlain, v, 0}; plain(); } makes = false; break;
    case 15: makes = false; break;
    case 16:                                                                         // the value a block was entered with
        plain();
        while (ok && i + 1 < o.size()) {
            const uint64_t s = o[i++];
            const int64_t rel = (s & 1) ? -static_cast<int64_t>(s >> 1) : static_cast<int64_t>(s >> 1);
            out.parts.push_back({Part::kRefSigned, static_cast<uint64_t>(static_cast<int64_t>(next) - rel), 0});
            plain();
        }
        rest();
        break;
    case 19: plain(); plain(); { const uint64_t v = plain(); if (ok) out.parts.back() = {Part::kRefPlain, v, 0}; } plain(); break; // room for a variable
    case 20: case 41: typed(); rest(); break;                                        // load
    case 44: case 45: typed(); typed(); rest(); makes = false; break;                // store
    case 46: typed(); typed(); ref(); rest(); break;
    case 38: typed(); ref(); rest(); break;
    case 36: rest(); makes = false; break;
    case 26: typed(); rest(); break;                                                 // one part of an answer
    case 27: typed(); typed(); rest(); break;
    case 33: case 35: rest(); makes = false; out.counts = false; break;              // notes about source lines
    case 34: {                                                                       // a call
        plain();
        const uint64_t how = plain();
        uint64_t type = kNone;
        if (how & (uint64_t{1} << 15)) type = plain();
        const uint64_t callee = typed();
        if (!ok) return false;
        if (type == kNone) { if (callee >= m.values.size() || m.values[callee].kind != Value::kFunction) return false; type = m.values[callee].type; }
        if (type >= m.types.size() || m.types[type].code != 21 || m.types[type].ops.size() < 2) return false;
        const auto& f = m.types[type].ops; // variable arguments, what it returns, its parameters
        for (size_t k = 2; k < f.size(); ++k) { if (f[k] < m.types.size() && m.types[f[k]].code == 5) return false; ref(); }
        while (ok && i < o.size()) typed();
        makes = f[1] < m.types.size() && m.types[f[1]].code != 2;
        break;
    }
    default: return false;
    }
    if (!ok || i != o.size()) return false;
    if (makes) out.result = next;
    return true;
}

} // namespace dxil

// Rewrites a DXIL container for `plan`. *out is written only for Changed.
inline Result RewriteDxil(const void* code, size_t size, const Plan& plan, std::vector<uint8_t>* out)
{
    using namespace dxil;
    const auto* p = static_cast<const uint8_t*>(code);
    if (!p || !out || size < 32 || size > (size_t{64} << 20) || std::memcmp(p, "DXBC", 4) != 0) return Result::Unknown;
    const auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, p + at, 4); return v; };
    const size_t chunks = u32(28);
    if (u32(24) != size || chunks > 256 || size < 32 + chunks * 4) return Result::Unknown;
    static constexpr uint8_t kBypass[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    uint8_t sum[16];
    na::dxbc::Checksum(p, size, sum);
    const bool summed = std::memcmp(sum, p + 4, 16) == 0;
    if (!summed && std::memcmp(kBypass, p + 4, 16) != 0) return Result::Unknown;
    size_t dxil_at = 0, dxil_index = 0;
    for (size_t i = 0; i < chunks; ++i) {
        const size_t at = u32(32 + i * 4);
        if (at > size - 8 || u32(at + 4) > size - at - 8) return Result::Unknown;
        if (!std::memcmp(p + at, "DXIL", 4)) { dxil_at = at; dxil_index = i; }
    }
    if (!dxil_at) return Result::Unknown;
    const size_t body = dxil_at + 8, length = u32(dxil_at + 4);
    if (length < 24 || std::memcmp(p + body + 8, "DXIL", 4) != 0) return Result::Unknown;
    const bool pixel = (u32(body) >> 16) == 0;
    const size_t code_at = body + 8 + u32(body + 16), code_size = u32(body + 20);
    if (code_at < body + 24 || code_at > body + length || code_size > body + length - code_at || code_size < 8 || (code_size & 3)) return Result::Unknown;
    if (u32(code_at) != 0xdec04342u) return Result::Unknown;
    Bits whole;
    whole.p = p + code_at;
    whole.nbits = code_size * 8;
    Program m;
    if (!ReadProgram(whole, m)) return Result::Unknown;

    const uint64_t f32 = FindType(m, 3), i32 = FindType(m, 7, 32);
    const auto tuple = [&](uint64_t ref) -> const Md* { return ref && ref <= m.md.size() && m.md[ref - 1].kind == 2 ? &m.md[ref - 1] : nullptr; };
    const auto number = [&](uint64_t ref, int64_t& v) { // a number in the metadata
        if (!ref || ref > m.md.size() || m.md[ref - 1].kind != 1 || m.md[ref - 1].value >= m.values.size()) return false;
        const Value& c = m.values[m.md[ref - 1].value];
        if (c.kind == Value::kNull) { v = 0; return true; }
        v = c.number;
        return c.kind == Value::kInt;
    };
    // Which input is the pixel's position, and which textures the shader declares.
    int64_t position = -1;
    if (pixel) {
        const auto entry = m.named.find("dx.entryPoints");
        if (entry == m.named.end() || entry->second.empty()) return Result::Unknown;
        const Md* e = tuple(entry->second[0] + 1);
        if (!e || e->ops.size() < 3) return Result::Unknown;
        if (const Md* sigs = tuple(e->ops[2])) if (!sigs->ops.empty()) if (const Md* inputs = tuple(sigs->ops[0]))
            for (const uint64_t ref : inputs->ops) {
                const Md* one = tuple(ref);
                int64_t id = 0, kind = 0;
                if (!one || one->ops.size() < 4 || !number(one->ops[0], id) || !number(one->ops[3], kind)) return Result::Unknown;
                if (kind == 3) position = id;
            }
    }
    struct Range { int64_t id, space, first, count; };
    std::vector<Range> textures;
    if (const auto res = m.named.find("dx.resources"); res != m.named.end() && !res->second.empty())
        if (const Md* lists = tuple(res->second[0] + 1)) if (!lists->ops.empty()) if (const Md* srvs = tuple(lists->ops[0]))
            for (const uint64_t ref : srvs->ops) {
                const Md* one = tuple(ref);
                Range r{};
                if (!one || one->ops.size() < 6 || !number(one->ops[0], r.id) || !number(one->ops[3], r.space) || !number(one->ops[4], r.first) || !number(one->ops[5], r.count)) return Result::Unknown;
                textures.push_back(r);
            }
    const bool moved = position >= 0 && (plan.sx != 1.0f || plan.sy != 1.0f);

    struct NewBody { size_t index; BitWriter bits; };
    std::vector<NewBody> fresh;
    for (size_t which = 0; which < m.bodies.size(); ++which) {
        const Body& where = m.bodies[which];
        std::vector<Value> values = m.values;
        const uint64_t own_type = m.values[m.defined[which]].type;
        for (size_t k = 2; k < m.types[own_type].ops.size(); ++k) { Value v; v.type = m.types[own_type].ops[k]; values.push_back(v); }
        // Read the function.
        std::vector<Instruction> list;
        std::vector<uint64_t> blocks_record;
        size_t const_begin = 0, const_end = 0;
        unsigned const_width = 0;
        std::vector<std::vector<uint64_t>> notes; // notes attached to instructions, by their place
        unsigned notes_width = 0;
        uint64_t next = 0;
        uint32_t order = 0;
        bool started = false;
        {
            Bits b = whole;
            b.pos = where.content;
            const bool read = Walk(b, m.info, 12, where.width, where.end, [&](uint32_t id, unsigned width, size_t, size_t length_at, size_t end) {
                if (id == ~0u) return true;
                if (id == 14 || id == 18) return true; // names and use lists are not needed by anyone; left out
                Bits s = whole;
                s.pos = length_at + 32;
                if (id == 11) {
                    if (started || const_begin) return false;
                    const_begin = length_at + 32;
                    const_width = width;
                    uint64_t type = 0;
                    return Walk(s, m.info, 11, width, end, [&](uint32_t x, unsigned, size_t head, size_t, size_t) { if (x == ~0u) const_end = head; return x == ~0u; },
                        [&](Record& r) { OnConstant(values, type, r); return true; });
                }
                if (id == 16) {
                    notes_width = width;
                    return Walk(s, m.info, 16, width, end, [](uint32_t, unsigned, size_t, size_t, size_t) { return true; },
                        [&](Record& r) { if (r.code != 11) return false; notes.push_back(r.ops); return true; });
                }
                return false;
            }, [&](Record& r) {
                if (r.code == 1) { blocks_record = r.ops; return true; }
                if (!started) { started = true; next = values.size(); }
                Instruction one;
                if (!Lift(m, r, next, one)) return false;
                if (one.result != kNone) ++next;
                if (one.counts) one.order = order++;
                list.push_back(std::move(one));
                return true;
            });
            if (!read || blocks_record.empty()) return Result::Unknown;
        }
        const uint64_t first_result = values.size();

        // Our own constants and results.
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> constants;
        std::vector<std::pair<uint64_t, uint64_t>> constant_list;
        uint64_t ours = 0;
        const auto constant = [&](uint64_t type, uint64_t bits) {
            const auto [it, added] = constants.try_emplace({type, bits}, kOurs + constant_list.size());
            if (added) constant_list.push_back({type, bits});
            return it->second;
        };
        const auto F = [&](float v) { uint32_t u; std::memcpy(&u, &v, 4); return constant(f32, u); };
        const auto I = [&](int32_t v) { return constant(i32, v < 0 ? ((static_cast<uint64_t>(-static_cast<int64_t>(v)) << 1) | 1) : (static_cast<uint64_t>(v) << 1)); };
        std::vector<Instruction> made;
        const auto emit = [&](uint32_t c, std::vector<Part> parts) { made.push_back({c, std::move(parts), kOurs * 2 + ours++, ~0u, true}); return made.back().result; };
        const auto binary = [&](uint64_t a, uint64_t b, uint64_t op) { return emit(2, {{Part::kRefTyped, a, 0}, {Part::kRef, b, 0}, {Part::kPlain, op, 0}}); };
        const auto add = [&](uint64_t a, uint64_t b) { return binary(a, b, 0); };
        const auto mul = [&](uint64_t a, uint64_t b) { return binary(a, b, 2); };
        const auto cast = [&](uint64_t a, uint64_t type, uint64_t op) { return emit(3, {{Part::kRefTyped, a, 0}, {Part::kPlain, type, 0}, {Part::kPlain, op, 0}}); };
        const auto less = [&](uint64_t a, uint64_t b) { return emit(28, {{Part::kRefTyped, a, 0}, {Part::kRef, b, 0}, {Part::kPlain, 4, 0}}); };
        const auto choose = [&](uint64_t cond, uint64_t a, uint64_t b) { return emit(29, {{Part::kRefTyped, a, 0}, {Part::kRef, b, 0}, {Part::kRefTyped, cond, 0}}); };
        const auto at_most = [&](uint64_t a, uint64_t b) { return choose(less(a, b), a, b); };
        const auto at_least = [&](uint64_t a, uint64_t b) { return choose(less(b, a), a, b); };

        const auto known = [&](uint64_t v, int64_t& n) { // a constant's number
            if (v >= first_result || v >= values.size()) return false;
            if (values[v].kind == Value::kNull) { n = 0; return true; }
            n = values[v].number;
            return values[v].kind == Value::kInt;
        };
        // A call to one of Direct3D's own operations: where its arguments start and which operation.
        const auto operation = [&](const Instruction& x, size_t& args, int64_t& op) {
            if (x.code != 34) return false;
            size_t callee = 2;
            if (x.parts[1].v & (uint64_t{1} << 15)) callee = 3;
            if (callee + 1 >= x.parts.size()) return false;
            const auto name = m.names.find(x.parts[callee].v);
            if (name == m.names.end() || name->second.compare(0, 6, "dx.op.") != 0) return false;
            args = callee + 1;
            return known(x.parts[args].v, op);
        };

        // Who reads the position, and what each handle stands for.
        std::map<uint64_t, uint64_t> replace; // the game's results that are ours from now on
        uint64_t raw[2] = {kNone, kNone}, full[2] = {kNone, kNone}, place[2] = {kNone, kNone}, pattern[2] = {kNone, kNone};
        std::vector<Instruction> head;
        struct Handle { int64_t space = 0, slot = 0; bool texture = false, dynamic = false; int64_t first = 0, last = 0; bool bindless = false; };
        std::map<uint64_t, Handle> handles;
        bool column[2] = {};
        const Instruction* model[2] = {};
        for (const Instruction& x : list) {
            size_t a; int64_t op;
            if (!operation(x, a, op)) continue;
            const auto arg = [&](size_t i) { return a + i < x.parts.size() ? x.parts[a + i].v : kNone; };
            int64_t n = 0;
            if (op == 4 && moved) {
                int64_t sig = -1, col = -1;
                if (!known(arg(1), sig)) return Result::Dynamic;
                if (sig != position) continue;
                if (!known(arg(3), col)) return Result::Dynamic;
                if (col == 0 || col == 1) { column[col] = true; model[col] = &x; }
            } else if (moved && op >= 87 && op <= 89 && known(arg(1), n) && n == position) return Result::Dynamic;
            else if (op == 57) {
                Handle h;
                int64_t cls = 0, range = 0, index = 0;
                if (!known(arg(1), cls) || !known(arg(2), range)) return Result::Unknown;
                h.texture = cls == 0;
                if (h.texture) {
                    const Range* r = nullptr;
                    for (const Range& one : textures) if (one.id == range) r = &one;
                    if (!r) return Result::Unknown;
                    h.space = r->space;
                    h.first = r->first;
                    h.last = r->count < 0 || r->count == 0xffffffffll ? INT64_MAX : r->first + r->count - 1;
                    h.dynamic = !known(arg(3), index);
                    h.slot = index;
                }
                handles[x.result] = h;
            } else if (op == 217) {
                Handle h;
                const uint64_t bind = arg(1);
                int64_t index = 0, space = 0, cls = 0, first = 0, last = 0;
                if (bind >= values.size()) return Result::Unknown;
                if (values[bind].kind == Value::kAggregate) {
                    const auto& q = values[bind].parts;
                    if (q.size() < 4 || !known(q[0], first) || !known(q[1], last) || !known(q[2], space) || !known(q[3], cls)) return Result::Unknown;
                } else if (values[bind].kind != Value::kNull) return Result::Unknown;
                h.texture = cls == 0;
                h.space = space;
                h.first = first;
                h.last = last < 0 || last == 0xffffffffll ? INT64_MAX : last;
                h.dynamic = !known(arg(2), index);
                h.slot = index;
                handles[x.result] = h;
            } else if (op == 218) { Handle h; h.bindless = h.texture = true; handles[x.result] = h; }
            else if (op == 216) { const auto h = handles.find(arg(1)); if (h != handles.end()) { const Handle copy = h->second; handles[x.result] = copy; } }
        }
        bool wants_near = false;
        for (const Read& r : plan.reads) wants_near |= r.near_x && r.near_y;
        const bool near_possible = column[0] && column[1] && wants_near;
        for (int c = 0; c < 2; ++c) if (column[c]) {
            // Read once at the very start, so that it is there wherever it is wanted.
            Instruction load = *model[c];
            load.order = ~0u;
            load.result = kOurs * 2 + ours++;
            size_t a = 0; int64_t op = 0;
            operation(load, a, op);
            for (const Part& q : load.parts) if (q.kind != Part::kPlain && q.v >= first_result) return Result::Dynamic;
            made.push_back(load);
            raw[c] = load.result;
            full[c] = mul(raw[c], F(1.0f / (c ? plan.sy : plan.sx)));
            if ((c ? plan.sy : plan.sx) < kTurns) { // the drawn pixels take turns
                const uint64_t odd = emit(2, {{Part::kRefTyped, cast(raw[c], i32, 4), 0}, {Part::kRef, I(1), 0}, {Part::kPlain, 10, 0}});
                place[c] = cast(add(cast(add(full[c], F(-0.5f)), i32, 4), odd), f32, 6);
            } else place[c] = cast(cast(full[c], i32, 4), f32, 6);
            pattern[c] = add(place[c], F(0.5f));
        }
        if ((column[0] || column[1]) && (f32 == kNone || i32 == kNone)) return Result::Unknown;
        head.swap(made);
        bool changed = !head.empty();
        for (const Instruction& x : list) { // every other read of the position is now the full-size one
            size_t a; int64_t op, sig, col;
            if (!head.empty() && operation(x, a, op) && op == 4 && known(x.parts[a + 1].v, sig) && sig == position && known(x.parts[a + 3].v, col) && col < 2) replace[x.result] = full[col];
        }

        // Is nothing but the last few bits of this whole number ever used?
        const auto last_bits = [&](auto&& self, uint64_t v, int depth) -> bool {
            bool used = false;
            for (const Instruction& x : list) for (size_t k = 0; k < x.parts.size(); ++k) {
                if (x.parts[k].kind == Part::kPlain || x.parts[k].v != v) continue;
                used = true;
                if (x.code != 2 || depth > 6) return false;
                const uint64_t how = x.parts[2].v;
                int64_t mask = -1;
                if (how == 10 && known(x.parts[1 - k].v, mask) && mask >= 0 && mask <= 255) continue;
                // sums, products, shifts to the left and bit logic: the last bits of the result need only the last bits
                if (!(how <= 2 || (how == 7 && k == 0) || (how >= 10 && how <= 12)) || !self(self, x.result, depth + 1)) return false;
            }
            return used;
        };
        // Where the position becomes a whole number, or is multiplied by a number of the shader's own, it is the pattern's.
        for (Instruction& x : list) {
            size_t a; int64_t op = -1;
            bool pattern_use = false;
            if (x.code == 3) pattern_use = x.parts[2].v == 3 || x.parts[2].v == 4;
            else if (x.code == 2) pattern_use = (x.parts[2].v == 2 || x.parts[2].v == 4 || x.parts[2].v == 6) && (x.parts[0].v < first_result || x.parts[1].v < first_result);
            else if (operation(x, a, op)) { pattern_use = (op >= 26 && op <= 29) || op == 22; if (op >= 54 && op <= 56) for (size_t k = a + 1; k < x.parts.size(); ++k) pattern_use |= x.parts[k].v < first_result; }
            if (!pattern_use) continue;
            for (Part& q : x.parts) if (q.kind != Part::kPlain) for (int c = 0; c < 2; ++c) if (full[c] != kNone) { const auto sw = replace.find(q.v); if (sw != replace.end() && sw->second == full[c]) { q.v = x.code == 3 && last_bits(last_bits, x.result, 0) ? raw[c] : pattern[c]; break; } }
        }

        // The new list.
        std::vector<Instruction> result;
        result.reserve(list.size() + list.size() / 4);
        bool head_done = false;
        for (Instruction& x : list) {
            if (!head_done && x.code != 19) { result.insert(result.end(), head.begin(), head.end()); head_done = true; }
            size_t a; int64_t op;
            if (!plan.reads.empty() && operation(x, a, op)) {
                int coord = -1, offset = -1, slopes = -1;
                switch (op) {
                case 66: coord = 3; offset = 6; break;
                case 60: case 61: case 62: case 64: case 65: case 224: case 255: case 73: case 74: case 223: coord = 3; offset = 7; break;
                case 63: coord = 3; offset = 7; slopes = 10; break;
                case 254: coord = 3; offset = 7; slopes = 11; break;
                case 81: coord = 3; break;
                default: break;
                }
                const Read* read = nullptr;
                if (coord >= 0) {
                    if (a + 4 >= x.parts.size()) return Result::Unknown;
                    const auto h = handles.find(x.parts[a + 1].v);
                    if (h == handles.end()) return Result::Dynamic;
                    if (h->second.texture) {
                        if (h->second.bindless) return Result::Dynamic;
                        if (!h->second.dynamic) read = plan.Find(static_cast<uint32_t>(h->second.space), static_cast<uint32_t>(h->second.slot));
                        else for (const Read& r : plan.reads)
                            if (r.space == h->second.space && r.slot >= h->second.first && r.slot <= h->second.last) return Result::Dynamic;
                    }
                }
                if (read) {
                    if (f32 == kNone || i32 == kNone) return Result::Unknown;
                    for (int c = 0; c < 2; ++c) {
                        const float s = c ? read->sy : read->sx;
                        const uint32_t side = c ? read->height : read->width;
                        const float n = static_cast<float>(c ? read->near_y : read->near_x), w = static_cast<float>(side);
                        const bool near_rule = near_possible && read->near_x && read->near_y;
                        int64_t off = 0;
                        if (offset >= 0 && a + offset + c < x.parts.size()) known(x.parts[a + offset + c].v, off);
                        Part& where_read = x.parts[a + coord + c];
                        const auto swapped = replace.find(where_read.v);
                        const uint64_t v = swapped == replace.end() ? where_read.v : swapped->second;
                        if (v < first_result && values[v].kind == Value::kUndef) continue;
                        if (op == 66) {
                            const uint64_t t = cast(v, f32, 6);
                            uint64_t at = add(mul(t, F(s)), F(0.5f * s));
                            if (near_rule) {
                                const uint64_t d = add(add(mul(place[c], F(-n)), t), F(0.5f - 0.5f * n));
                                at = choose(less(mul(d, d), F(kNearLoad * kNearLoad)), add(mul(raw[c], F(n)), d), at);
                            }
                            at = at_most(at, F(LastTexel(side, s, static_cast<int>(off))));
                            where_read.v = add(cast(add(at, F(1024.0f)), i32, 4), I(-1024)); // made whole downwards, also below zero
                        } else {
                            uint64_t at = mul(v, F(s));
                            if (near_rule) {
                                const uint64_t d = add(mul(full[c], F(-n)), mul(v, F(w)));
                                const uint64_t fade = at_least(at_most(add(mul(mul(d, d), F(kFadeScale)), F(kFadeAdd)), F(1.0f)), F(0.0f));
                                at = add(at, mul(mul(at_most(at_least(d, F(-kNear)), F(kNear)), fade), F((1.0f - s) / w)));
                            }
                            where_read.v = at_most(at_least(at, F(0.0f)), F(LastPlace(side, s, static_cast<int>(off))));
                            if (slopes >= 0) for (const int k : {slopes + c, slopes + 3 + c}) {
                                if (a + k >= x.parts.size()) return Result::Unknown;
                                Part& slope = x.parts[a + k];
                                if (slope.v < first_result && values[slope.v].kind == Value::kUndef) continue;
                                const auto sw = replace.find(slope.v);
                                slope.v = mul(sw == replace.end() ? slope.v : sw->second, F(s));
                            }
                        }
                    }
                    changed = true;
                    result.insert(result.end(), made.begin(), made.end());
                    made.clear();
                }
            }
            result.push_back(std::move(x));
        }
        if (!changed) continue;

        // Count everything anew and write it down.
        const uint64_t added = constant_list.size();
        std::map<uint64_t, uint64_t> numbers;
        std::vector<uint32_t> places(order, 0);
        uint64_t count = first_result + added;
        uint32_t place_now = 0;
        for (const Instruction& x : result) {
            if (x.counts) { if (x.order != ~0u) places[x.order] = place_now; ++place_now; }
            if (x.result != kNone) numbers[x.result] = count++;
        }
        bool lost = false;
        const auto final_number = [&](uint64_t v) -> uint64_t {
            if (v < first_result) return v;
            if (v >= kOurs && v < kOurs * 2) return first_result + (v - kOurs);
            const auto it = numbers.find(v);
            if (it == numbers.end()) { lost = true; return 0; }
            return it->second;
        };
        NewBody nb;
        nb.index = which;
        BitWriter& w = nb.bits;
        const auto open = [&](unsigned outer, uint32_t id, unsigned inner) { w.Put(1, outer); w.Vbr(id, 8); w.Vbr(inner, 4); w.Align(); const size_t at = w.pos / 32; w.Put(0, 32); return at; };
        const auto close = [&](size_t at, unsigned width) { w.Put(0, width); w.Align(); w.w[at] = static_cast<uint32_t>(w.w.size() - at - 1); };
        // (The function block itself is opened where it is joined in: its entry starts at any bit.)
        w.Whole(where.width, 1, blocks_record);
        if (const_begin || added) {
            const unsigned width = const_begin ? const_width : 4;
            const size_t at = open(where.width, 11, width);
            if (const_begin) w.Copy(whole, const_begin, const_end);
            uint64_t type = kNone;
            for (const auto& [t, bits] : constant_list) {
                if (t != type) { w.Whole(width, 1, {t}); type = t; }
                w.Whole(width, t == f32 ? 6 : 4, {bits});
            }
            close(at, width);
        }
        uint64_t now = first_result + added;
        std::vector<uint64_t> ops;
        for (const Instruction& x : result) {
            ops.clear();
            for (const Part& q : x.parts) {
                if (q.kind == Part::kPlain) { ops.push_back(q.v); continue; }
                const auto sw = x.order == ~0u ? replace.end() : replace.find(q.v);
                const uint64_t v = final_number(sw == replace.end() ? q.v : sw->second);
                if (q.kind == Part::kRefPlain) ops.push_back(v);
                else if (q.kind == Part::kRefSigned) {
                    const int64_t rel = static_cast<int64_t>(now) - static_cast<int64_t>(v);
                    ops.push_back(rel < 0 ? ((static_cast<uint64_t>(-rel) << 1) | 1) : (static_cast<uint64_t>(rel) << 1));
                } else {
                    ops.push_back(static_cast<uint32_t>(static_cast<uint32_t>(now) - static_cast<uint32_t>(v)));
                    if (q.kind == Part::kRefTyped && v >= now) ops.push_back(q.type);
                }
            }
            w.Whole(where.width, x.code, ops);
            if (x.result != kNone) ++now;
        }
        if (lost) return Result::Unknown;
        if (!notes.empty()) {
            const size_t at = open(where.width, 16, notes_width);
            for (std::vector<uint64_t>& n : notes) {
                if (n.size() & 1) { if (n[0] >= places.size()) return Result::Unknown; n[0] = places[n[0]]; }
                w.Whole(notes_width, 11, n);
            }
            close(at, notes_width);
        }
        w.Put(0, where.width);
        w.Align();
        fresh.push_back(std::move(nb));
    }
    if (fresh.empty()) return Result::Unchanged;

    // The bitcode again, with the new functions in place of the old.
    BitWriter all;
    size_t from = 0;
    for (const NewBody& nb : fresh) {
        const Body& old = m.bodies[nb.index];
        all.Copy(whole, from, old.head);
        all.Put(1, m.module_width);
        all.Vbr(12, 8);
        all.Vbr(old.width, 4);
        all.Align();
        all.Put(nb.bits.w.size(), 32);
        for (const uint32_t v : nb.bits.w) all.Put(v, 32);
        from = old.end;
    }
    all.Copy(whole, from, whole.nbits);
    const size_t grown = all.w.size() - code_size / 4; // words (the program only grows, or shrinks by its names)
    all.w[m.module_length_at / 32] += static_cast<uint32_t>(grown);

    // And the container.
    const size_t tail_at = code_at + code_size, old_end = body + length, tail = old_end - tail_at;
    out->clear();
    out->insert(out->end(), p, p + code_at);
    out->resize(code_at + all.w.size() * 4);
    std::memcpy(out->data() + code_at, all.w.data(), all.w.size() * 4);
    out->insert(out->end(), p + tail_at, p + tail_at + tail);
    const size_t new_length = out->size() - body;
    out->insert(out->end(), p + old_end, p + size);
    const auto put = [&](size_t at, uint32_t v) { std::memcpy(out->data() + at, &v, 4); };
    put(24, static_cast<uint32_t>(out->size()));
    put(dxil_at + 4, static_cast<uint32_t>(new_length));
    put(body + 4, static_cast<uint32_t>(new_length / 4));
    put(body + 20, static_cast<uint32_t>(all.w.size() * 4));
    for (size_t i = 0; i < chunks; ++i) {
        size_t at = u32(32 + i * 4);
        if (i != dxil_index && at > dxil_at) { at = at + new_length - length; put(32 + i * 4, static_cast<uint32_t>(at)); }
        // The program's own fingerprint, which a driver may know a shader by, must not stay the old one's.
        if (!std::memcmp(out->data() + at, "HASH", 4)) {
            uint32_t n; std::memcpy(&n, out->data() + at + 4, 4);
            if (n >= 20) na::dxbc::Checksum(out->data() + body - 20, new_length + 20, out->data() + at + 12);
        }
    }
    if (summed) na::dxbc::Checksum(out->data(), out->size(), out->data() + 4);
    return Result::Changed;
}

} // namespace na::corner
