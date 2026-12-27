#pragma once
// The same rewrite as core/dxbc_centroid.hpp for new-style (DXIL) pixel shaders: a block shaded in pieces is
// shaded on the surface when the shader's interpolated inputs are declared centroid.
//
// A DXIL program is LLVM bitcode. How each input is interpolated is written twice: in the program's own
// description (the "dx.entryPoints" signature, one small tuple per input whose sixth field is the mode), and in
// the pipeline summary part (PSV0) the runtime checks pipelines against. Both are changed, in place:
//  - in the bitcode only one number changes per input: which existing constant the mode field points at
//    (linear 2 -> linear centroid 3, without perspective 4 -> 5). The constant must already be in the
//    program, and the new number must take the same number of bits; otherwise the shader is left as it is.
//    Nothing moves, so every other offset, length and number in the program stays valid;
//  - in PSV0 the matching byte of the input's entry.
// Only the game's own inputs are changed (no system values such as the pixel position).
//
// Pure logic, no graphics calls. Reads only the module's types, constants and metadata; function bodies are
// skipped by their recorded length, so the cost is small next to what the driver does with the shader.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace na::dxil {

namespace detail {

// LLVM's bit stream, read least significant bit first.
struct Bits {
    const uint8_t* p = nullptr;
    size_t nbits = 0, pos = 0;
    bool bad = false;
    uint64_t read(unsigned w)
    {
        if (!w) return 0;
        if (w > 64 || pos + w > nbits) { bad = true; pos = nbits; return 0; }
        uint64_t v = 0;
        unsigned got = 0;
        while (got < w) {
            const size_t b = pos + got;
            const unsigned off = static_cast<unsigned>(b & 7);
            const unsigned take = (w - got) < (8 - off) ? (w - got) : (8 - off);
            v |= static_cast<uint64_t>((p[b >> 3] >> off) & ((1u << take) - 1)) << got;
            got += take;
        }
        pos += w;
        return v;
    }
    uint64_t vbr(unsigned w)
    {
        if (w < 2 || w > 32) { bad = true; return 0; }
        uint64_t v = 0;
        unsigned shift = 0;
        const uint64_t hi = uint64_t{1} << (w - 1);
        for (;;) {
            const uint64_t c = read(w);
            if (bad) return 0;
            if (shift < 64) v |= (c & (hi - 1)) << shift;
            if (!(c & hi)) break;
            shift += w - 1;
            if (shift > 70) { bad = true; return 0; }
        }
        return v;
    }
    void align32()
    {
        pos = (pos + 31) & ~size_t{31};
        if (pos > nbits) { bad = true; pos = nbits; }
    }
};

// Where one number of a record sits in the stream, so it can be written again in place.
struct Loc { size_t pos = 0; uint8_t kind = 0; uint8_t width = 0; }; // kind 1 fixed, 2 vbr, 0 cannot be written

struct AbbrevOp { uint8_t enc = 0; uint64_t value = 0; }; // enc 0 literal, 1 fixed, 2 vbr, 3 array, 4 char6, 5 blob
using Abbrev = std::vector<AbbrevOp>;

struct Record {
    uint32_t code = 0;
    std::vector<uint64_t> ops;
    std::vector<Loc> locs;
};

inline bool ReadScalar(Bits& b, const AbbrevOp& op, uint64_t& v, Loc& loc)
{
    loc = {};
    switch (op.enc) {
    case 0: v = op.value; return true;
    case 1: loc = {b.pos, 1, static_cast<uint8_t>(op.value)}; v = b.read(static_cast<unsigned>(op.value)); return !b.bad;
    case 2: loc = {b.pos, 2, static_cast<uint8_t>(op.value)}; v = b.vbr(static_cast<unsigned>(op.value)); return !b.bad;
    case 4: v = b.read(6); return !b.bad;
    default: return false;
    }
}

inline bool ReadAbbreviated(Bits& b, const Abbrev& a, Record& r)
{
    r = {};
    bool code_read = false;
    const auto add = [&](uint64_t v, const Loc& l) {
        if (!code_read) { r.code = static_cast<uint32_t>(v); code_read = true; return; }
        r.ops.push_back(v);
        r.locs.push_back(l);
    };
    for (size_t i = 0; i < a.size(); ++i) {
        const AbbrevOp& op = a[i];
        if (op.enc == 3) { // an array: a count, then that many of the next operand
            if (i + 1 >= a.size()) return false;
            const uint64_t n = b.vbr(6);
            if (b.bad || n > b.nbits) return false;
            const AbbrevOp& each = a[++i];
            for (uint64_t k = 0; k < n; ++k) {
                uint64_t v; Loc l;
                if (!ReadScalar(b, each, v, l)) return false;
                add(v, l);
            }
        } else if (op.enc == 5) { // a blob: a count, aligned bytes
            const uint64_t n = b.vbr(6);
            b.align32();
            if (b.bad || n > (b.nbits - b.pos) / 8) return false; // not n * 8: a huge n would come out small
            for (uint64_t k = 0; k < n; ++k) add(b.read(8), Loc{});
            b.align32();
            if (b.bad) return false;
        } else {
            uint64_t v; Loc l;
            if (!ReadScalar(b, op, v, l)) return false;
            add(v, l);
        }
    }
    return code_read && !b.bad;
}

inline bool ReadDefineAbbrev(Bits& b, Abbrev& a)
{
    a.clear();
    const uint64_t n = b.vbr(5);
    if (b.bad || n > 1024) return false;
    for (uint64_t i = 0; i < n; ++i) {
        AbbrevOp op;
        if (b.read(1)) { op.enc = 0; op.value = b.vbr(8); }
        else {
            op.enc = static_cast<uint8_t>(b.read(3));
            if (op.enc == 1 || op.enc == 2) {
                op.value = b.vbr(5);
                if (op.value > 64 || (op.enc == 2 && op.value < 2)) return false;
            } else if (op.enc != 3 && op.enc != 4 && op.enc != 5) return false;
        }
        if (b.bad) return false;
        a.push_back(op);
    }
    return true;
}

// The module's numbers this rewrite needs.
struct Module {
    std::vector<std::vector<Abbrev>> info;         // block info abbreviations by block id
    std::vector<uint32_t> i8_types;                // type ids that are 8-bit integers
    uint32_t types = 0;                            // type ids made so far
    uint64_t values = 0;                           // module value ids made so far
    std::vector<std::pair<uint64_t, int64_t>> i8;  // (value id, value) of 8-bit integer constants
    // Metadata: each id is a value reference (ty, value), a tuple, or something else.
    struct Md { uint8_t kind = 0; uint64_t ty = 0, value = 0; Record node; }; // kind 1 value, 2 tuple
    std::vector<Md> md;
    std::string last_name;
    uint64_t constant_type = 0; // the type the constants block is giving values of now
    int64_t entry_points = -1; // the metadata id dx.entryPoints names
};

inline bool IsI8Type(const Module& m, uint64_t ty)
{
    for (uint32_t t : m.i8_types) if (t == ty) return true;
    return false;
}

inline void OnRecord(Module& m, uint32_t block, Record& r)
{
    if (block == 17) { // types: every record but the count and a struct's name makes a type
        if (r.code == 1 || r.code == 19) return;
        if (r.code == 7 && !r.ops.empty() && r.ops[0] == 8) m.i8_types.push_back(m.types);
        ++m.types;
    } else if (block == 8) { // module: global variables, functions and aliases are values
        if (r.code == 7 || r.code == 8 || r.code == 9 || r.code == 14) ++m.values;
    } else if (block == 11) { // module constants
        if (r.code == 1) { m.constant_type = r.ops.empty() ? 0 : r.ops[0]; return; }
        if (IsI8Type(m, m.constant_type)) {
            if (r.code == 4 && !r.ops.empty()) {
                const uint64_t v = r.ops[0];
                m.i8.push_back({m.values, (v & 1) ? -static_cast<int64_t>(v >> 1) : static_cast<int64_t>(v >> 1)});
            } else if (r.code == 2) m.i8.push_back({m.values, 0});
        }
        ++m.values;
    } else if (block == 15) { // module metadata
        switch (r.code) {
        case 4: // a name, for the next named node
            m.last_name.clear();
            for (const uint64_t ch : r.ops) m.last_name.push_back(static_cast<char>(ch & 0xffu));
            return;
        case 6: case 11: return;                                          // kinds and attachments make no id
        case 10:
            if (m.last_name == "dx.entryPoints" && !r.ops.empty()) m.entry_points = static_cast<int64_t>(r.ops[0]);
            m.last_name.clear();
            return;
        case 2: {
            Module::Md d; d.kind = 1;
            if (r.ops.size() >= 2) { d.ty = r.ops[0]; d.value = r.ops[1]; }
            m.md.push_back(std::move(d));
            return;
        }
        case 3: case 5: {
            Module::Md d; d.kind = 2; d.node = std::move(r);
            m.md.push_back(std::move(d));
            return;
        }
        default: m.md.push_back({}); return;
        }
    }
}

// Reads one block's contents (the stream is just past its header). Only the blocks this rewrite needs are read;
// the others are stepped over by their length.
inline bool ReadBlock(Bits& b, Module& m, uint32_t block, unsigned width, size_t end, int depth)
{
    if (depth > 8) return false;
    std::vector<Abbrev> local;
    if (block < m.info.size()) local = m.info[block];
    int64_t info_target = -1; // inside the block info block: the block abbreviations are for
    Record r;
    while (b.pos < end && !b.bad) {
        const uint64_t id = b.read(width);
        if (b.bad) return false;
        if (id == 0) { b.align32(); return !b.bad; } // the end of the block
        if (id == 1) {                                // a block inside this one
            const uint32_t inner = static_cast<uint32_t>(b.vbr(8));
            const unsigned inner_width = static_cast<unsigned>(b.vbr(4));
            b.align32();
            const uint64_t words = b.read(32);
            if (b.bad || inner_width < 2 || inner_width > 32 || words * 32 > b.nbits - b.pos) return false;
            const size_t inner_end = b.pos + static_cast<size_t>(words) * 32;
            const bool wanted = inner == 0 || (block == 8 && (inner == 17 || inner == 11 || inner == 15)) || (depth == 0 && inner == 8);
            if (wanted) {
                if (!ReadBlock(b, m, inner, inner_width, inner_end, depth + 1)) return false;
            }
            b.pos = inner_end;
            continue;
        }
        if (id == 2) { // an abbreviation for this block (or, in the block info block, for another)
            Abbrev a;
            if (!ReadDefineAbbrev(b, a)) return false;
            if (block == 0) {
                if (info_target < 0) return false;
                if (m.info.size() <= static_cast<size_t>(info_target)) m.info.resize(static_cast<size_t>(info_target) + 1);
                m.info[static_cast<size_t>(info_target)].push_back(std::move(a));
            } else local.push_back(std::move(a));
            continue;
        }
        if (id == 3) { // a record written out in full
            r = {};
            r.code = static_cast<uint32_t>(b.vbr(6));
            const uint64_t n = b.vbr(6);
            if (b.bad || n > (b.nbits - b.pos) / 6) return false; // each takes six bits at least
            r.ops.reserve(static_cast<size_t>(n));
            r.locs.reserve(static_cast<size_t>(n));
            for (uint64_t k = 0; k < n; ++k) {
                const Loc l{b.pos, 2, 6};
                r.ops.push_back(b.vbr(6));
                r.locs.push_back(l);
            }
            if (b.bad) return false;
        } else {
            const size_t a = static_cast<size_t>(id - 4);
            if (a >= local.size() || !ReadAbbreviated(b, local[a], r)) return false;
        }
        if (block == 0) {
            if (r.code == 1 && !r.ops.empty() && r.ops[0] < 64) info_target = static_cast<int64_t>(r.ops[0]); // which block
            continue;
        }
        OnRecord(m, block, r);
    }
    return !b.bad;
}

// Writes `v` where `l` says a number is, if it takes the same room. Never moves anything.
inline bool WriteInPlace(uint8_t* p, size_t nbits, const Loc& l, uint64_t old_value, uint64_t v)
{
    const auto put = [&](size_t pos, unsigned w, uint64_t bits) {
        for (unsigned i = 0; i < w; ++i) {
            const size_t at = pos + i;
            const uint8_t mask = static_cast<uint8_t>(1u << (at & 7));
            if ((bits >> i) & 1) p[at >> 3] |= mask; else p[at >> 3] &= static_cast<uint8_t>(~mask);
        }
    };
    if (l.kind == 1) {
        if (l.width < 64 && (v >> l.width)) return false;
        if (l.pos + l.width > nbits) return false;
        put(l.pos, l.width, v);
        return true;
    }
    if (l.kind == 2) {
        const unsigned w = l.width, data = w - 1;
        const auto chunks = [&](uint64_t x) { unsigned n = 1; while (x >> (data * n)) ++n; return n; };
        const unsigned n = chunks(v);
        if (n != chunks(old_value) || l.pos + size_t{n} * w > nbits) return false;
        for (unsigned i = 0; i < n; ++i) {
            const uint64_t part = (v >> (data * i)) & ((uint64_t{1} << data) - 1);
            put(l.pos + size_t{i} * w, w, part | (i + 1 < n ? (uint64_t{1} << data) : 0));
        }
        return true;
    }
    return false;
}

} // namespace detail

// ChangedPartly: some inputs were changed, others could not be (their centroid constant is not in the program).
enum class Rewrite : uint8_t { Changed, ChangedPartly, Unchanged, CannotRewrite };

// Rewrites, inside a whole DXIL container `c` (already copied, `size` bytes), the pixel shader's interpolated
// inputs to centroid. The container's checksum is left to the caller. `dxil_at`: the DXIL part's header offset,
// `psv_at`: the PSV0 part's header offset (or 0 when the container has none).
inline Rewrite CentroidDxil(uint8_t* c, size_t size, size_t dxil_at, size_t psv_at)
{
    using namespace detail;
    const auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, c + at, 4); return v; };
    const size_t body = dxil_at + 8, length = u32(dxil_at + 4);
    if (length < 24 || length > size - body) return Rewrite::CannotRewrite;
    const uint32_t version = u32(body);
    if (((version >> 16) & 0xffffu) != 0) return Rewrite::CannotRewrite; // 0 = a pixel shader
    if (std::memcmp(c + body + 8, "DXIL", 4) != 0) return Rewrite::CannotRewrite;
    const size_t code_at = body + 8 + u32(body + 16), code_size = u32(body + 20);
    if (code_at < body + 24 || code_at > body + length || code_size > body + length - code_at || code_size < 8) return Rewrite::CannotRewrite;
    uint8_t* bc = c + code_at;
    if (bc[0] != 'B' || bc[1] != 'C' || bc[2] != 0xC0 || bc[3] != 0xDE) return Rewrite::CannotRewrite;

    Bits b;
    b.p = bc;
    b.nbits = code_size * 8;
    b.pos = 32;
    Module m;
    if (!ReadBlock(b, m, ~0u, 2, b.nbits, 0) && m.entry_points < 0) return Rewrite::CannotRewrite;
    if (m.entry_points < 0) return Rewrite::CannotRewrite;

    const auto tuple = [&](uint64_t ref_plus_one) -> const Module::Md* { // a tuple operand: metadata id + 1
        if (!ref_plus_one || ref_plus_one > m.md.size()) return nullptr;
        const Module::Md& d = m.md[static_cast<size_t>(ref_plus_one - 1)];
        return d.kind == 2 ? &d : nullptr;
    };
    const auto int_of = [&](uint64_t ref_plus_one, int64_t& out) { // an 8- or 32-bit integer operand
        if (!ref_plus_one || ref_plus_one > m.md.size()) return false;
        const Module::Md& d = m.md[static_cast<size_t>(ref_plus_one - 1)];
        if (d.kind != 1 || !IsI8Type(m, d.ty)) return false;
        for (const auto& [id, v] : m.i8) if (id == d.value) { out = v; return true; }
        return false;
    };
    const auto i8_ref = [&](int64_t want) -> uint64_t { // the metadata id + 1 of the 8-bit constant `want`, or 0
        for (size_t i = 0; i < m.md.size(); ++i) {
            const Module::Md& d = m.md[i];
            if (d.kind != 1 || !IsI8Type(m, d.ty)) continue;
            for (const auto& [id, v] : m.i8) if (id == d.value && v == want) return i + 1;
        }
        return 0;
    };

    if (static_cast<size_t>(m.entry_points) >= m.md.size() || m.md[static_cast<size_t>(m.entry_points)].kind != 2) return Rewrite::CannotRewrite;
    const Record& entry = m.md[static_cast<size_t>(m.entry_points)].node;
    if (entry.ops.size() < 3) return Rewrite::CannotRewrite;
    const Module::Md* sigs = tuple(entry.ops[2]);
    if (!sigs) return Rewrite::Unchanged; // no signatures at all
    if (sigs->node.ops.empty()) return Rewrite::Unchanged;
    const Module::Md* inputs = tuple(sigs->node.ops[0]);
    if (!inputs) return Rewrite::Unchanged; // no inputs

    // PSV0's input entries, to change the same byte there (and to check both describe the same inputs).
    size_t psv_elems = 0, psv_each = 0, psv_count = 0;
    if (psv_at) {
        const size_t pb = psv_at + 8, plen = u32(psv_at + 4), pend = pb + plen;
        if (plen < 8 || plen > size - pb) return Rewrite::CannotRewrite;
        const size_t info = u32(pb);
        size_t at = pb + 4 + info;
        if (at > pend) return Rewrite::CannotRewrite;
        if (info >= 36) {
            psv_count = c[pb + 4 + 28]; // SigInputElements
            const size_t outputs = c[pb + 4 + 29], patch = c[pb + 4 + 30];
            if (at + 4 > pend) return Rewrite::CannotRewrite;
            const size_t resources = u32(at); at += 4;
            if (resources) {
                if (at + 4 > pend) return Rewrite::CannotRewrite;
                const size_t each = u32(at); at += 4 + resources * each;
            }
            if (at + 4 > pend) return Rewrite::CannotRewrite;
            at += 4 + u32(at);                // string table
            if (at + 4 > pend) return Rewrite::CannotRewrite;
            at += 4 + size_t{u32(at)} * 4;    // semantic index table
            if (psv_count + outputs + patch) {
                if (at + 4 > pend) return Rewrite::CannotRewrite;
                psv_each = u32(at); at += 4;
                if (psv_each < 16 || at + psv_count * psv_each > pend) return Rewrite::CannotRewrite;
                psv_elems = at;
            }
        }
    }
    if (psv_elems && psv_count != inputs->node.ops.size()) return Rewrite::CannotRewrite;

    struct Change { Loc loc; uint64_t from, to; size_t index; uint8_t mode; };
    std::vector<Change> changes;
    size_t left = 0;
    for (size_t i = 0; i < inputs->node.ops.size(); ++i) {
        const Module::Md* e = tuple(inputs->node.ops[i]);
        if (!e || e->node.ops.size() < 6 || e->node.locs.size() < 6) return Rewrite::CannotRewrite;
        int64_t kind = -1, mode = -1;
        if (!int_of(e->node.ops[3], kind) || !int_of(e->node.ops[5], mode)) return Rewrite::CannotRewrite;
        if (psv_elems) { // the summary must agree with the program before either is changed
            const uint8_t* pe = c + psv_elems + i * psv_each;
            if ((pe[11] == 0) != (kind == 0) || pe[13] != static_cast<uint8_t>(mode)) return Rewrite::CannotRewrite;
        }
        if (kind != 0 || (mode != 2 && mode != 4)) continue; // a system value, or not plainly interpolated
        const uint64_t to = i8_ref(mode + 1);
        if (!to) { ++left; continue; } // the program has no such constant: this input is left as it is
        changes.push_back({e->node.locs[5], e->node.ops[5], to, i, static_cast<uint8_t>(mode + 1)});
    }
    if (changes.empty()) return left ? Rewrite::CannotRewrite : Rewrite::Unchanged;
    // Every change must fit before any is made: a shader is rewritten whole or not at all.
    std::vector<uint8_t> trial(bc, bc + code_size);
    for (const Change& ch : changes)
        if (!WriteInPlace(trial.data(), b.nbits, ch.loc, ch.from, ch.to)) return Rewrite::CannotRewrite;
    std::memcpy(bc, trial.data(), code_size);
    if (psv_elems)
        for (const Change& ch : changes) c[psv_elems + ch.index * psv_each + 13] = ch.mode;
    return left ? Rewrite::ChangedPartly : Rewrite::Changed;
}

} // namespace na::dxil
