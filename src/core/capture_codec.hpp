// The compressed form of one recorded picture ("<name>.nacap").
//
// A recording used to keep every picture as the bytes the graphics card handed over: about 200 MB a
// frame at 3440x1440. This keeps the same picture in a fraction of that, and it is lossy on purpose:
//
//   1. Every value is rounded to a step that suits what the picture IS (Rule below): a colour keeps a
//      fixed number of steps per doubling of brightness, a motion vector a fixed fraction of a pixel, a depth
//      a fixed share of the distance to its nearer end (0 or 1, so both depth conventions keep their far
//      range). The largest possible error of every value is therefore known beforehand and written
//      in the file. A JPEG has no such bound, and a tool that measures motion on it would be measuring the JPEG.
//   2. The rounded values are then stored without further loss: each is predicted from its left, upper and
//      upper-left neighbours (the predictor of JPEG-LS), and the differences are Rice coded, 16 at a time.
//
// Infinity and "not a number" survive as such: finding them is one reason recordings exist. Negative zero becomes zero.
//
// The picture is cut into bands of 64 rows that know nothing of each other, so several threads can
// work on one picture. Portable (no Windows or D3D12 header): the recorder, the offline tools and Linux use the same file.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace na::capture::codec {

// A plane as D3D12 lays it out in a readback buffer. `bytes` may stop after the last row's own bytes.
struct Plane {
    uint32_t format = 0; // DXGI_FORMAT
    uint32_t width = 0, height = 0, row_pitch = 0;
    uint64_t bytes = 0;
};

enum class Content : uint8_t { Data = 0, Picture = 1, Motion = 2, Depth = 3 };
enum class Mode : uint8_t {
    Exact = 0,    // every value as it was
    Relative = 1, // floats: `amount` binary digits kept after the leading one, so the error is a share of the value
    Absolute = 2, // floats: multiples of 2^amount
    Ends = 3,     // floats: Relative, to the distance from 0 or from 1, whichever is nearer (depth)
    Step = 4,     // integers: multiples of `amount`
};
struct Rule {
    Mode mode = Mode::Exact;
    int32_t amount = 0;
    bool joint_colour = false; // red and blue stored against green
};

enum class Kind : uint8_t { Unsigned, Half, Float, Small }; // Small: the unsigned 11 and 10 bit floats
struct Layout {
    uint32_t stride = 0, count = 0; // bytes a pixel, values a pixel
    Kind kind = Kind::Unsigned;
    std::array<uint8_t, 4> bits{};  // of each value, packed from the lowest bit up
};

// Unknown formats have stride 0: they are kept byte by byte, exactly.
inline Layout LayoutOf(uint32_t dxgi)
{
    switch (dxgi) {
    case 1: case 2: return {16, 4, Kind::Float, {32, 32, 32, 32}};
    case 3: case 4: return {16, 4, Kind::Unsigned, {32, 32, 32, 32}};
    case 9: case 10: return {8, 4, Kind::Half, {16, 16, 16, 16}};
    case 11: case 12: case 13: case 14: return {8, 4, Kind::Unsigned, {16, 16, 16, 16}};
    case 15: case 16: return {8, 2, Kind::Float, {32, 32}};
    case 17: case 18: return {8, 2, Kind::Unsigned, {32, 32}};
    case 23: case 24: case 25: return {4, 4, Kind::Unsigned, {10, 10, 10, 2}};
    case 26: return {4, 3, Kind::Small, {11, 11, 10}};
    case 27: case 28: case 29: case 30: case 31: case 32: // RGBA8
    case 87: case 88: case 90: case 91: case 92: case 93: return {4, 4, Kind::Unsigned, {8, 8, 8, 8}}; // BGRA8, BGRX8
    case 33: case 34: return {4, 2, Kind::Half, {16, 16}};
    case 35: case 36: case 37: case 38: return {4, 2, Kind::Unsigned, {16, 16}};
    case 39: case 40: case 41: return {4, 1, Kind::Float, {32}};
    case 42: case 43: return {4, 1, Kind::Unsigned, {32}};
    case 44: case 45: case 46: case 47: return {4, 2, Kind::Unsigned, {24, 8}};
    case 48: case 49: case 50: case 51: case 52: return {2, 2, Kind::Unsigned, {8, 8}};
    case 54: return {2, 1, Kind::Half, {16}};
    case 53: case 55: case 56: case 57: case 58: case 59: return {2, 1, Kind::Unsigned, {16}};
    case 60: case 61: case 62: case 63: case 64: case 65: return {1, 1, Kind::Unsigned, {8}};
    default: return {};
    }
}

// How precisely each kind of content is kept.
constexpr int32_t kColourDigits = 7;  // 128 steps per doubling: at most 0.4 % of the value, half an 8-bit picture's own step
// 8-bit pictures are already rounded: one more step of 1 in 255 moved every third motion reading of a real dark map by more than
// 0.05 pixel, for a quarter less space. They are kept exactly; finer pictures are rounded to at most half an 8-bit picture's step.
constexpr int32_t kColourStep10 = 2;  // 10-bit pictures: at most 1 of 1023
constexpr int32_t kColourStep16 = 128; // 16-bit pictures: at most 64 of 65535
constexpr int32_t kDepthDigits = 13;  // at most 1/16384 of the distance
constexpr int32_t kDataDigits = 12;   // other floats: at most 1/8192 of the value
constexpr int32_t kMotionStep = -8;   // 1/256 pixel: at most 1/512 pixel

// `pixels_per_unit`: how many pixels a motion value of 1 stands for (the motion scale handed to DLSS).
inline Rule RuleFor(uint32_t dxgi, Content content, double pixels_per_unit = 1.0)
{
    const Layout l = LayoutOf(dxgi);
    const bool colour = content == Content::Picture && l.count >= 3;
    switch (l.kind) {
    case Kind::Half:
    case Kind::Float:
        if (content == Content::Motion) {
            const double scale = std::fabs(pixels_per_unit);
            const int up = std::isfinite(scale) && scale > 0 ? static_cast<int>(std::ceil(std::log2(scale))) : 0;
            return {Mode::Absolute, std::clamp(kMotionStep - up, -40, 0), false};
        }
        if (content == Content::Depth) return {Mode::Ends, kDepthDigits, false};
        return {Mode::Relative, colour ? kColourDigits : l.kind == Kind::Half ? 10 : kDataDigits, colour};
    case Kind::Small:
        return {Mode::Exact, 0, colour}; // already 5 or 6 digits
    case Kind::Unsigned:
        if (colour && l.bits[0] == 8) return {Mode::Exact, 0, true};
        if (colour && l.bits[0] == 10) return {Mode::Step, kColourStep10, true};
        if (colour && l.bits[0] == 16) return {Mode::Step, kColourStep16, true};
        return {};
    }
    return {};
}

namespace detail {

constexpr uint32_t kBandRows = 64, kBlock = 16;
constexpr uint32_t kUnaryLimit = 20; // a longer quotient is written as the 32 bits themselves
constexpr int32_t kInfinity = 1 << 30, kNan = kInfinity + 1; // codes outside every rounded range

inline float HalfToFloat(uint32_t v)
{
    const uint32_t sign = (v & 0x8000u) << 16, e = (v >> 10) & 31u, m = v & 1023u;
    uint32_t bits;
    if (e == 31) bits = sign | 0x7F800000u | (m << 13);
    else if (e) bits = sign | ((e + 112u) << 23) | (m << 13);
    else {
        const float f = static_cast<float>(m) * (1.0f / 16777216.0f);
        std::memcpy(&bits, &f, 4);
        bits |= sign;
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
// Nearest half. Only finite input whose magnitude a half can hold (what Decode restores).
inline uint32_t FloatToHalf(float f)
{
    const uint32_t sign = std::signbit(f) ? 0x8000u : 0u;
    const float a = std::fabs(f);
    if (a >= 65504.0f) return sign | 0x7BFFu;
    if (a < 1.0f / 16384.0f) return sign | static_cast<uint32_t>(std::lround(a * 16777216.0f)); // 1024 = the smallest normal
    uint32_t bits;
    std::memcpy(&bits, &a, 4);
    bits += 0x0FFFu + ((bits >> 13) & 1u); // to nearest, ties to even
    return sign | ((bits >> 13) - (112u << 10));
}
inline uint32_t Bits(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; }
inline float Value(uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }

// Magnitude bits of a float, rounded to a multiple of 2^shift. Monotone, so neighbours stay neighbours.
inline int32_t RoundBits(uint32_t magnitude, uint32_t shift, uint32_t largest)
{
    const uint32_t q = shift ? (magnitude + (1u << (shift - 1))) >> shift : magnitude;
    return static_cast<int32_t>((std::min)(q, largest >> shift));
}

struct Quantiser {
    Layout layout;
    Rule rule;
    double scale = 1, unscale = 1;
    uint32_t shift = 0, largest = 0;
    std::vector<int32_t> halves; // the code of every 16-bit float

    Quantiser(const Layout& l, const Rule& r) : layout(l), rule(r)
    {
        const bool half = l.kind == Kind::Half;
        const int digits = half && r.mode != Mode::Ends ? 10 : 23; // Ends always works on 32-bit floats
        largest = digits == 10 ? 0x7BFFu : 0x7F7FFFFFu;
        const int keep = r.mode == Mode::Exact ? digits : std::clamp(r.amount, 0, digits);
        shift = static_cast<uint32_t>(digits - keep);
        if (r.mode == Mode::Absolute) { scale = std::ldexp(1.0, -r.amount); unscale = std::ldexp(1.0, r.amount); }
        if (l.kind == Kind::Half) {
            std::vector<int32_t> table(65536);
            for (uint32_t v = 0; v < 65536; ++v) table[v] = In(v);
            halves = std::move(table);
        }
    }
    int32_t Middle() const { return RoundBits(Bits(0.5f), shift, largest); }

    // `bits` of the value: the two alpha bits of a 10-bit picture have nothing to round.
    bool Steps(uint32_t bits) const { return rule.mode == Mode::Step && bits >= 8; }
    int32_t In(uint32_t raw, uint32_t bits = 32) const
    {
        if (layout.kind == Kind::Small) return static_cast<int32_t>(raw);
        if (layout.kind == Kind::Unsigned) return static_cast<int32_t>(Steps(bits) ? (raw + static_cast<uint32_t>(rule.amount) / 2) / static_cast<uint32_t>(rule.amount) : raw);
        const bool half = layout.kind == Kind::Half;
        if (half ? (raw & 0x7C00u) == 0x7C00u : (raw & 0x7F800000u) == 0x7F800000u) {
            if (raw & (half ? 0x3FFu : 0x7FFFFFu)) return kNan;
            return raw >> (half ? 15 : 31) ? -kInfinity : kInfinity;
        }
        if (rule.mode == Mode::Absolute)
            return static_cast<int32_t>(std::floor(static_cast<double>(half ? HalfToFloat(raw) : Value(raw)) * scale + 0.5));
        if (rule.mode == Mode::Ends) {
            const float d = half ? HalfToFloat(raw) : Value(raw);
            if (d <= 0.5f) return Signed(d);
            return 2 * Middle() + Signed(d - 1.0f);
        }
        const uint32_t sign = half ? 0x8000u : 0x80000000u;
        const int32_t q = RoundBits(raw & (sign - 1), shift, largest);
        return raw & sign ? -q : q;
    }
    uint32_t Out(int32_t q, uint32_t bits) const
    {
        const uint32_t limit = bits >= 32 ? UINT32_MAX : (1u << bits) - 1;
        if (layout.kind == Kind::Small) return (std::min)(static_cast<uint32_t>(q), limit);
        if (layout.kind == Kind::Unsigned)
            return Steps(bits) ? static_cast<uint32_t>((std::min)(uint64_t(static_cast<uint32_t>(q)) * static_cast<uint32_t>(rule.amount), uint64_t(limit)))
                                           : static_cast<uint32_t>(q) & limit;
        const bool half = layout.kind == Kind::Half;
        if (q == kNan) return half ? 0x7E00u : 0x7FC00000u;
        if ((q == kInfinity || q == -kInfinity)) return (half ? 0x7C00u : 0x7F800000u) | (q < 0 ? half ? 0x8000u : 0x80000000u : 0u);
        if (rule.mode == Mode::Absolute) {
            const float f = static_cast<float>(q * unscale);
            return half ? FloatToHalf(f) : Bits(f);
        }
        if (rule.mode == Mode::Ends) {
            const int32_t middle = Middle();
            const float d = q <= middle ? Unsigned(q) : 1.0f + Unsigned(q - 2 * middle);
            return half ? FloatToHalf(d) : Bits(d);
        }
        const uint32_t m = (std::min)(static_cast<uint32_t>(q < 0 ? -int64_t(q) : int64_t(q)) << shift, largest);
        return m | (q < 0 ? half ? 0x8000u : 0x80000000u : 0u);
    }

private:
    int32_t Signed(float d) const { const int32_t q = RoundBits(Bits(std::fabs(d)), shift, largest); return d < 0 ? -q : q; }
    float Unsigned(int32_t q) const { const float f = Value((std::min)(static_cast<uint32_t>(std::abs(q)) << shift, largest)); return q < 0 ? -f : f; }
};

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& out) : out_(out) {}
    // Room for `bits` more. Put does not check.
    void Room(uint32_t bits) { if (out_.size() < at_ + bits / 8 + 16) out_.resize((std::max)(out_.size() * 2, at_ + bits / 8 + 4096)); }
    void Put(uint32_t v, uint32_t n) // n <= 32
    {
        acc_ |= uint64_t(v) << fill_;
        fill_ += n;
        if (fill_ < 32) return;
        const uint32_t w = static_cast<uint32_t>(acc_);
        std::memcpy(out_.data() + at_, &w, 4);
        at_ += 4;
        acc_ >>= 32;
        fill_ -= 32;
    }
    void Finish()
    {
        Room(32);
        for (; fill_; fill_ -= (std::min)(fill_, 8u), acc_ >>= 8) out_[at_++] = static_cast<uint8_t>(acc_);
        out_.resize(at_);
    }
private:
    std::vector<uint8_t>& out_;
    size_t at_ = 0;
    uint64_t acc_ = 0;
    uint32_t fill_ = 0;
};

class BitReader {
public:
    BitReader(const uint8_t* p, size_t n) : p_(p), end_(p + n) {}
    uint32_t Get(uint32_t n) // n <= 32
    {
        while (fill_ < n) {
            if (p_ < end_) acc_ |= uint64_t(*p_++) << fill_;
            else if (++past_ > 8) { bad_ = true; return 0; }
            fill_ += 8;
        }
        const uint32_t v = static_cast<uint32_t>(acc_ & ((uint64_t(1) << n) - 1));
        acc_ >>= n;
        fill_ -= n;
        return v;
    }
    uint32_t Unary(uint32_t limit) { uint32_t n = 0; while (n < limit && !bad_ && !Get(1)) ++n; return n; }
    bool Bad() const { return bad_; }
private:
    const uint8_t *p_, *end_;
    uint64_t acc_ = 0;
    uint32_t fill_ = 0, past_ = 0;
    bool bad_ = false;
};

// The JPEG-LS predictor: a plane through the three neighbours, unless an edge runs between them.
inline int32_t Predict(int32_t left, int32_t up, int32_t corner)
{
    const int32_t lo = (std::min)(left, up), hi = (std::max)(left, up);
    const int32_t through = static_cast<int32_t>(static_cast<uint32_t>(left) + static_cast<uint32_t>(up) - static_cast<uint32_t>(corner));
    return (std::min)((std::max)(through, lo), hi);
}
inline uint32_t Fold(uint32_t difference) { return (difference << 1) ^ (0u - (difference >> 31)); }
inline uint32_t Unfold(uint32_t v) { return (v >> 1) ^ (0u - (v & 1u)); }

// Block head: 0 = sixteen zeros, else Rice parameter + 1, written as the change from the block before.
inline void PutHead(BitWriter& w, uint32_t head, uint32_t& previous)
{
    uint32_t change = Fold(head - previous);
    previous = head;
    while (change >= 24) { w.Put(0, 24); change -= 24; }
    w.Put(1u << change, change + 1);
}

inline uint32_t RiceParameter(const uint32_t* v, uint32_t n)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < n; ++i) sum += v[i];
    // Sixteen differences that fall off evenly cost least near log2 of their mean; one stray value must not
    // decide for the other fifteen, so the parameter below is tried too.
    uint32_t k = 0;
    while (k < 31 && (uint64_t(n) << (k + 1)) < sum + n / 2) ++k;
    if (!k) return 0;
    uint64_t here = n, below = 0;
    for (uint32_t i = 0; i < n; ++i) { here += (std::min)(v[i] >> k, kUnaryLimit + 32); below += (std::min)(v[i] >> (k - 1), kUnaryLimit + 32); }
    return below < here ? k - 1 : k;
}

inline void PutBlock(BitWriter& w, const uint32_t* v, uint32_t n, uint32_t& previous)
{
    w.Room(80 + n * (kUnaryLimit + 32));
    uint32_t any = 0;
    for (uint32_t i = 0; i < n; ++i) any |= v[i];
    if (!any) { PutHead(w, 0, previous); return; }
    const uint32_t k = RiceParameter(v, n);
    PutHead(w, k + 1, previous);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t q = v[i] >> k;
        if (q >= kUnaryLimit) { w.Put(0, kUnaryLimit); w.Put(v[i], 32); continue; }
        if (q + 1 + k <= 32) { w.Put((1u << q) | (k ? (v[i] & ((1u << k) - 1)) << (q + 1) : 0u), q + 1 + k); continue; }
        w.Put(1u << q, q + 1);
        w.Put(v[i] & ((1u << k) - 1), k);
    }
}

inline bool GetBlock(BitReader& r, uint32_t* v, uint32_t n, uint32_t& previous)
{
    const uint32_t head = previous + Unfold(r.Unary(65));
    if (head > 32 || r.Bad()) return false;
    previous = head;
    if (!head) { std::fill(v, v + n, 0u); return true; }
    const uint32_t k = head - 1;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t q = r.Unary(kUnaryLimit);
        v[i] = q == kUnaryLimit ? r.Get(32) : (q << k) | (k ? r.Get(k) : 0u);
    }
    return !r.Bad();
}

inline uint32_t Checksum(const uint8_t* p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull ^ n;
    for (; n >= 8; p += 8, n -= 8) { uint64_t v; std::memcpy(&v, p, 8); h = (h ^ v) * 0x100000001B3ull; h ^= h >> 29; }
    for (; n; ++p, --n) h = (h ^ *p) * 0x100000001B3ull;
    return static_cast<uint32_t>(h ^ (h >> 32));
}

struct Shape { Layout layout; uint32_t width = 0, row_bytes = 0; };
inline bool ShapeOf(const Plane& p, Shape& s)
{
    if (!p.width || !p.height || !p.row_pitch || p.height > 65536 || p.width > (1u << 20) || p.row_pitch > (1u << 24)) return false;
    s.layout = LayoutOf(p.format);
    s.width = p.width;
    if (!s.layout.stride) { // unknown format: every byte of the row, the padding included
        s.layout = {1, 1, Kind::Unsigned, {8}};
        s.width = p.height > 1 ? p.row_pitch : static_cast<uint32_t>((std::min)(p.bytes, uint64_t(p.row_pitch)));
    }
    const uint64_t row = uint64_t(s.width) * s.layout.stride;
    if (!row || row > p.row_pitch) return false;
    s.row_bytes = static_cast<uint32_t>(row);
    const uint64_t body = uint64_t(p.row_pitch) * (p.height - 1);
    // An unknown format's last row is shorter than its pitch: how much shorter is only known from `bytes`.
    return p.bytes > body && (LayoutOf(p.format).stride ? p.bytes >= body + row : true) && p.bytes <= body + p.row_pitch;
}

inline void LoadRow(const uint8_t* src, const Shape& s, const Quantiser& q, int32_t* const* rows)
{
    const Layout& l = s.layout;
    const uint32_t wide = l.bits[0] == l.bits[l.count - 1] && l.bits[0] % 8 == 0 ? l.bits[0] / 8u : 0u; // equal whole-byte values
    const int32_t* codes = q.halves.empty() ? nullptr : q.halves.data();
    for (uint32_t c = 0, shift = 0; c < l.count; shift += l.bits[c], ++c) {
        int32_t* out = rows[c];
        const uint32_t mask = l.bits[c] >= 32 ? UINT32_MAX : (1u << l.bits[c]) - 1;
        const uint8_t* p = src + (wide ? c * wide : 0);
        for (uint32_t x = 0; x < s.width; ++x, p += l.stride) {
            uint32_t v = 0;
            if (wide == 4) std::memcpy(&v, p, 4);
            else if (wide == 2) { uint16_t t; std::memcpy(&t, p, 2); v = t; }
            else if (wide == 1) v = *p;
            else { std::memcpy(&v, p, 4); v = (v >> shift) & mask; }
            out[x] = codes ? codes[v] : q.In(v, l.bits[c]);
        }
    }
}

inline void StoreRow(uint8_t* dst, const Shape& s, const Quantiser& q, const int32_t* const* rows)
{
    const Layout& l = s.layout;
    const uint32_t wide = l.bits[0] == l.bits[l.count - 1] && l.bits[0] % 8 == 0 ? l.bits[0] / 8u : 0u;
    for (uint32_t x = 0; x < s.width; ++x, dst += l.stride) {
        uint32_t packed = 0;
        for (uint32_t c = 0, shift = 0; c < l.count; shift += l.bits[c], ++c) {
            const uint32_t v = q.Out(rows[c][x], l.bits[c]);
            if (wide) std::memcpy(dst + c * wide, &v, wide); // little endian, as every machine this runs on
            else packed |= v << shift;
        }
        if (!wide) std::memcpy(dst, &packed, 4);
    }
}

// Two rows of every value: the one being worked on and the one above it.
struct Rows {
    std::vector<int32_t> store;
    std::array<int32_t*, 4> now{}, above{};
    Rows(uint32_t count, uint32_t width) : store(size_t(count) * width * 2)
    {
        for (uint32_t c = 0; c < count; ++c) { now[c] = store.data() + size_t(c) * 2 * width; above[c] = now[c] + width; }
    }
    void Next() { std::swap(now, above); }
};

inline int32_t Expected(const int32_t* now, const int32_t* above, uint32_t x, bool first)
{
    if (first) return x ? now[x - 1] : 0;
    return x ? Predict(now[x - 1], above[x], above[x - 1]) : above[0];
}

inline void EncodeBand(const Shape& s, const Quantiser& q, const Plane& p, const uint8_t* src, uint32_t first_row, std::vector<uint8_t>& out)
{
    const uint32_t count = s.layout.count, last = (std::min)(first_row + kBandRows, p.height);
    Rows rows(count, s.width);
    std::vector<uint32_t> diff(s.width);
    std::vector<uint8_t> tail; // a last row shorter than the row's bytes (unknown formats only)
    std::array<uint32_t, 4> head{};
    out.clear();
    BitWriter w(out);
    for (uint32_t y = first_row; y < last; ++y) {
        const uint64_t at = uint64_t(y) * p.row_pitch;
        const uint8_t* row = src + at;
        if (at + s.row_bytes > p.bytes) {
            tail.assign(s.row_bytes, 0);
            std::memcpy(tail.data(), row, static_cast<size_t>(p.bytes - at));
            row = tail.data();
        }
        LoadRow(row, s, q, rows.now.data());
        if (q.rule.joint_colour)
            for (uint32_t c = 0; c < 3; c += 2)
                for (uint32_t x = 0; x < s.width; ++x)
                    rows.now[c][x] = static_cast<int32_t>(static_cast<uint32_t>(rows.now[c][x]) - static_cast<uint32_t>(rows.now[1][x]));
        for (uint32_t c = 0; c < count; ++c) {
            const int32_t *now = rows.now[c], *above = rows.above[c];
            diff[0] = Fold(static_cast<uint32_t>(now[0]) - static_cast<uint32_t>(Expected(now, above, 0, y == first_row)));
            if (y == first_row)
                for (uint32_t x = 1; x < s.width; ++x) diff[x] = Fold(static_cast<uint32_t>(now[x]) - static_cast<uint32_t>(now[x - 1]));
            else
                for (uint32_t x = 1; x < s.width; ++x) diff[x] = Fold(static_cast<uint32_t>(now[x]) - static_cast<uint32_t>(Predict(now[x - 1], above[x], above[x - 1])));
            for (uint32_t x = 0; x < s.width; x += kBlock) PutBlock(w, diff.data() + x, (std::min)(kBlock, s.width - x), head[c]);
        }
        rows.Next();
    }
    w.Finish();
}

inline bool DecodeBand(const Shape& s, const Quantiser& q, const Plane& p, const uint8_t* data, size_t size, uint32_t first_row, uint8_t* dst)
{
    const uint32_t count = s.layout.count, last = (std::min)(first_row + kBandRows, p.height);
    Rows rows(count, s.width);
    std::vector<uint32_t> diff(s.width);
    std::vector<uint8_t> line(s.row_bytes);
    std::vector<int32_t> plain[2];
    if (q.rule.joint_colour) for (auto& v : plain) v.resize(s.width);
    std::array<uint32_t, 4> head{};
    BitReader r(data, size);
    for (uint32_t y = first_row; y < last; ++y) {
        for (uint32_t c = 0; c < count; ++c) {
            for (uint32_t x = 0; x < s.width; x += kBlock)
                if (!GetBlock(r, diff.data() + x, (std::min)(kBlock, s.width - x), head[c])) return false;
            for (uint32_t x = 0; x < s.width; ++x)
                rows.now[c][x] = static_cast<int32_t>(static_cast<uint32_t>(Expected(rows.now[c], rows.above[c], x, y == first_row)) + Unfold(diff[x]));
        }
        std::array<const int32_t*, 4> value{rows.now[0], rows.now[1], rows.now[2], rows.now[3]};
        if (q.rule.joint_colour)
            for (uint32_t c = 0; c < 3; c += 2) {
                auto& v = plain[c / 2];
                for (uint32_t x = 0; x < s.width; ++x) v[x] = static_cast<int32_t>(static_cast<uint32_t>(rows.now[c][x]) + static_cast<uint32_t>(rows.now[1][x]));
                value[c] = v.data();
            }
        StoreRow(line.data(), s, q, value.data());
        const uint64_t at = uint64_t(y) * p.row_pitch;
        std::memcpy(dst + at, line.data(), static_cast<size_t>((std::min)(uint64_t(s.row_bytes), p.bytes - at)));
        rows.Next();
    }
    return true;
}

struct Header { // little endian, 48 bytes, then for each band {bytes, checksum}, then the bands
    char magic[8];
    uint32_t version, format, width, height, row_pitch;
    uint8_t mode, joint_colour, reserved[2];
    int32_t amount;
    uint32_t bands;
    uint64_t bytes;
};
static_assert(sizeof(Header) == 48);
constexpr char kMagic[8] = {'N', 'A', 'C', 'A', 'P', 'T', 'R', '\n'};

inline bool Allowed(const Layout& l, const Rule& r)
{
    const bool real = l.kind == Kind::Half || l.kind == Kind::Float;
    if (r.joint_colour && l.count < 3) return false;
    switch (r.mode) {
    case Mode::Exact: return l.kind != Kind::Float; // needs more than the code range
    case Mode::Relative: return real && r.amount >= 0 && r.amount <= (l.kind == Kind::Half ? 10 : 20);
    case Mode::Ends: return real && r.amount >= 0 && r.amount <= 20;
    case Mode::Absolute: return real && r.amount >= -60 && r.amount <= 20;
    case Mode::Step: return l.kind == Kind::Unsigned && r.amount >= 1 && r.amount <= 4096 && l.bits[0] <= 16;
    }
    return false;
}

} // namespace detail

struct InOrder { template <class F> void operator()(uint32_t n, F&& f) const { for (uint32_t i = 0; i < n; ++i) f(i); } };

// The largest absolute value in a float plane, for Mode::Absolute: multiples of its step must fit the code range.
inline bool FitsAbsolute(const Plane& p, const uint8_t* src, int32_t amount)
{
    detail::Shape s;
    if (!detail::ShapeOf(p, s) || (s.layout.kind != Kind::Half && s.layout.kind != Kind::Float)) return false;
    const bool half = s.layout.kind == Kind::Half;
    const double largest = std::ldexp(double(detail::kInfinity - 2), amount);
    if (half && largest >= 65504.0) return true;
    const uint32_t limit = largest >= 3.4e38 ? 0x7F7FFFFFu : detail::Bits(static_cast<float>(largest * 0.999));
    bool ok = true;
    for (uint32_t y = 0; y < p.height && ok; ++y) {
        const uint8_t* row = src + uint64_t(y) * p.row_pitch;
        for (uint32_t i = 0; i < s.width * s.layout.count; ++i) {
            uint32_t v = 0;
            if (half) { uint16_t t; std::memcpy(&t, row + i * 2, 2); v = detail::Bits(detail::HalfToFloat(t)); }
            else std::memcpy(&v, row + i * size_t(4), 4);
            v &= 0x7FFFFFFFu;
            if (v > limit && v < 0x7F800000u) ok = false;
        }
    }
    return ok;
}

// `run(n, f)` calls f(0..n-1), on as many threads as it likes, and returns when all are done.
template <class Run = InOrder>
bool Encode(const Plane& p, Rule rule, const uint8_t* src, std::vector<uint8_t>& out, Run&& run = {})
{
    out.clear();
    detail::Shape s;
    if (!src || !detail::ShapeOf(p, s)) return false;
    if (!LayoutOf(p.format).stride) rule = {};
    // Motion too large for its fixed step (garbage, or a scale nobody told us) keeps a share of its value instead.
    if (rule.mode == Mode::Absolute && !FitsAbsolute(p, src, rule.amount))
        rule = {Mode::Relative, s.layout.kind == Kind::Half ? 10 : kDataDigits, false};
    if (!detail::Allowed(s.layout, rule)) return false;
    const detail::Quantiser q(s.layout, rule);
    const uint32_t bands = (p.height + detail::kBandRows - 1) / detail::kBandRows;
    std::vector<std::vector<uint8_t>> band(bands);
    run(bands, [&](uint32_t i) { detail::EncodeBand(s, q, p, src, i * detail::kBandRows, band[i]); });
    detail::Header h{};
    std::memcpy(h.magic, detail::kMagic, sizeof h.magic);
    h.version = 1;
    h.format = p.format; h.width = p.width; h.height = p.height; h.row_pitch = p.row_pitch;
    h.mode = static_cast<uint8_t>(rule.mode); h.joint_colour = rule.joint_colour; h.amount = rule.amount;
    h.bands = bands; h.bytes = p.bytes;
    size_t total = sizeof h + size_t(bands) * 8;
    for (const auto& b : band) total += b.size();
    out.resize(total);
    std::memcpy(out.data(), &h, sizeof h);
    size_t at = sizeof h + size_t(bands) * 8;
    for (uint32_t i = 0; i < bands; ++i) {
        const uint32_t entry[2] = {static_cast<uint32_t>(band[i].size()), detail::Checksum(band[i].data(), band[i].size())};
        std::memcpy(out.data() + sizeof h + size_t(i) * 8, entry, 8);
        if (!band[i].empty()) std::memcpy(out.data() + at, band[i].data(), band[i].size());
        at += band[i].size();
    }
    return true;
}

// Restores the readback buffer's layout: same pitch, same size, padding zero.
template <class Run = InOrder>
bool Decode(const uint8_t* data, size_t size, Plane& p, Rule& rule, std::vector<uint8_t>& raw, Run&& run = {})
{
    detail::Header h;
    if (!data || size < sizeof h) return false;
    std::memcpy(&h, data, sizeof h);
    if (std::memcmp(h.magic, detail::kMagic, sizeof h.magic) != 0 || h.version != 1 || h.mode > static_cast<uint8_t>(Mode::Step)) return false;
    p = {h.format, h.width, h.height, h.row_pitch, h.bytes};
    rule = {static_cast<Mode>(h.mode), h.amount, h.joint_colour != 0};
    detail::Shape s;
    if (!detail::ShapeOf(p, s) || !detail::Allowed(s.layout, rule)) return false;
    if (h.bands != (p.height + detail::kBandRows - 1) / detail::kBandRows || size - sizeof h < size_t(h.bands) * 8) return false;
    std::vector<size_t> at(size_t(h.bands) + 1);
    at[0] = sizeof h + size_t(h.bands) * 8;
    for (uint32_t i = 0; i < h.bands; ++i) {
        uint32_t entry[2];
        std::memcpy(entry, data + sizeof h + size_t(i) * 8, 8);
        if (entry[0] > size - at[i]) return false;
        at[i + 1] = at[i] + entry[0];
        if (detail::Checksum(data + at[i], entry[0]) != entry[1]) return false;
    }
    raw.assign(static_cast<size_t>(p.bytes), 0);
    const detail::Quantiser q(s.layout, rule);
    std::vector<uint8_t> good(h.bands, 0);
    run(h.bands, [&](uint32_t i) { good[i] = detail::DecodeBand(s, q, p, data + at[i], at[i + 1] - at[i], i * detail::kBandRows, raw.data()); });
    return std::find(good.begin(), good.end(), uint8_t(0)) == good.end();
}

} // namespace na::capture::codec
