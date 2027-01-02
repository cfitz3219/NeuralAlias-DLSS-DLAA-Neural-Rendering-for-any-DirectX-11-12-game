// The compressed recordings (core/capture_codec.hpp): every kind of picture comes back within its promised
// error, and a damaged or cut file is refused. Offline motion measurements rest on these limits.
#include "check.hpp"
#include "core/capture_codec.hpp"

#include <algorithm>
#include <limits>
#include <random>
#include <vector>

using namespace na::capture::codec;

namespace {

std::mt19937 rng(5);

struct Case { uint32_t format, width, height, pitch; Content content; double scale; bool noise; };
struct Outcome { bool restored = false, exact = false, special = true, damage_refused = true; double worst = 0; Rule rule; };

double value(const Layout& l, const uint8_t* texel, uint32_t channel)
{
    if (l.kind == Kind::Float) { float f; std::memcpy(&f, texel + channel * 4, 4); return f; }
    uint16_t h; std::memcpy(&h, texel + channel * 2, 2); return detail::HalfToFloat(h);
}

std::vector<uint8_t> picture(const Case& c, const Plane& p, const Layout& l, uint32_t bpp)
{
    std::vector<uint8_t> out(p.bytes, 0);
    for (uint32_t y = 0; y < c.height; ++y) for (uint32_t x = 0; x < c.width; ++x) {
        uint8_t* d = &out[uint64_t(y) * c.pitch + x * bpp];
        const bool number = l.kind == Kind::Float || l.kind == Kind::Half;
        if (c.noise || !number) { for (uint32_t i = 0; i < bpp; ++i) d[i] = uint8_t(c.noise ? rng() : uint32_t(100 + 20 * std::sin(x * .05) + i)); continue; }
        for (uint32_t ch = 0; ch < l.count; ++ch) {
            double v = c.content == Content::Depth ? 1.0 / (1 + x + y * .5) : c.content == Content::Motion
                ? (3 * std::sin(x * .01) + (rng() % 100) * .001) / c.scale : std::exp(std::sin(x * .02 + ch) + std::cos(y * .03)) * .3;
            const uint32_t roll = rng() % 1000;
            if (roll == 0) v = std::numeric_limits<double>::infinity();
            if (roll == 1) v = std::numeric_limits<double>::quiet_NaN();
            if (roll == 2) v = 0;
            const float f = static_cast<float>(v);
            if (l.kind == Kind::Float) std::memcpy(d + ch * 4, &f, 4);
            else { const uint16_t h = std::isnan(f) ? 0x7e01 : std::isinf(f) ? 0x7c00 : uint16_t(detail::FloatToHalf(f)); std::memcpy(d + ch * 2, &h, 2); }
        }
    }
    return out;
}

Outcome round_trip(const Case& c)
{
    Outcome o;
    const Layout l = LayoutOf(c.format);
    const uint32_t bpp = l.stride ? l.stride : 4;
    const Plane plane{c.format, c.width, c.height, c.pitch, uint64_t(c.pitch) * (c.height - 1) + uint64_t(c.width) * bpp};
    const auto source = picture(c, plane, l, bpp);
    std::vector<uint8_t> packed, raw;
    Plane back;
    if (!Encode(plane, RuleFor(c.format, c.content, c.scale), source.data(), packed) ||
        !Decode(packed.data(), packed.size(), back, o.rule, raw) || raw.size() != source.size()) return o;
    o.restored = back.format == c.format && back.width == c.width && back.height == c.height && back.row_pitch == c.pitch;
    o.exact = true;
    for (uint32_t y = 0; y < c.height; ++y) for (uint32_t x = 0; x < c.width; ++x) {
        const size_t at = uint64_t(y) * c.pitch + x * bpp;
        if (std::memcmp(&source[at], &raw[at], bpp)) o.exact = false;
        if (l.kind == Kind::Half || l.kind == Kind::Float) {
            for (uint32_t ch = 0; ch < l.count; ++ch) {
                const double a = value(l, &source[at], ch), b = value(l, &raw[at], ch);
                if (std::isnan(a) != std::isnan(b) || std::isfinite(a) != std::isfinite(b)) o.special = false;
                if (!std::isfinite(a) || !std::isfinite(b)) continue;
                const double e = std::fabs(a - b), tiny = l.kind == Kind::Float ? 1e-30 : 1e-3;
                if (o.rule.mode == Mode::Absolute) o.worst = (std::max)(o.worst, e * std::fabs(c.scale));
                else {
                    const double size = o.rule.mode == Mode::Ends ? (std::min)(std::fabs(a), std::fabs(a - 1)) : std::fabs(a);
                    if (size > tiny) o.worst = (std::max)(o.worst, e / size);
                }
            }
        } else if (l.kind == Kind::Unsigned && l.stride == 4 && l.bits[0] == 10) {
            uint32_t a, b;
            std::memcpy(&a, &source[at], 4);
            std::memcpy(&b, &raw[at], 4);
            for (int shift : {0, 10, 20}) o.worst = (std::max)(o.worst, std::fabs(double(a >> shift & 1023) - double(b >> shift & 1023)));
        }
    }
    for (int k = 0; k < 4; ++k) {
        auto cut = packed;
        cut.resize(rng() % cut.size());
        if (Decode(cut.data(), cut.size(), back, o.rule, raw)) o.damage_refused = false;
        auto bent = packed;
        bent[rng() % bent.size()] ^= uint8_t(1u << (rng() % 8));
        (void)Decode(bent.data(), bent.size(), back, o.rule, raw); // must return, whatever it says
    }
    return o;
}

} // namespace

int main()
{
    bool halves = true;
    for (uint32_t v = 0; v < 65536; ++v) if ((v & 0x7c00) != 0x7c00 && detail::FloatToHalf(detail::HalfToFloat(v)) != v) halves = false;
    NA_CHECK("every half-float survives the way through a float", halves);

    bool whole = true, exact = true, refused = true;
    for (uint32_t f = 1; f <= 100; ++f) {
        const auto o = round_trip({f, 37, 70, 1024, Content::Data, 1, true});
        const Kind kind = LayoutOf(f).kind;
        whole = whole && o.restored;
        refused = refused && o.damage_refused;
        if (!LayoutOf(f).stride || kind == Kind::Unsigned || kind == Kind::Small) exact = exact && o.exact;
    }
    NA_CHECK("every texture format can be recorded, unknown ones too", whole);
    NA_CHECK("masks and other whole numbers come back exactly", exact);
    NA_CHECK("a cut file is refused", refused);

    for (bool noise : {false, true}) {
        for (uint32_t f : {28u, 87u, 90u, 26u}) NA_CHECK("8-bit and 11-bit pictures come back exactly: the motion search reads them", round_trip({f, 333, 200, 1536, Content::Picture, 1, noise}).exact);
        NA_CHECK("10-bit pictures stay within 1 step of 1023", round_trip({24, 333, 200, 1536, Content::Picture, 1, noise}).worst <= 1);
    }
    for (uint32_t f : {10u, 2u}) {
        const auto o = round_trip({f, 333, 200, 5376, Content::Picture, 1, false});
        NA_CHECK("HDR pictures stay within 0.4 % of each value", o.restored && o.worst > 0 && o.worst <= 1 / 256.0 * 1.001);
        NA_CHECK("infinite and missing values stay what they were", o.special);
    }
    for (double scale : {1.0, -1.0, 3440.0}) {
        const auto o = round_trip({16, 333, 130, 2816, Content::Motion, scale, false});
        NA_CHECK("motion stays within 1/512 pixel, whatever unit the game uses", o.restored && o.special && o.worst <= 1 / 512.0 + 1e-5);
    }
    for (uint32_t f : {41u, 40u}) {
        const auto o = round_trip({f, 333, 130, 1536, Content::Depth, 1, false});
        NA_CHECK("depth stays within 1/16384 of its distance to the nearer end", o.restored && o.special && o.worst <= 1 / 16384.0 * 1.01);
    }
    {   // the two alpha bits of a 10-bit picture have nothing to round
        const Rule rule = RuleFor(24, Content::Picture);
        const detail::Quantiser q(LayoutOf(24), rule);
        bool same = true;
        for (uint32_t a = 0; a < 4; ++a) same = same && q.Out(q.In(a, 2), 2) == a;
        NA_CHECK("the alpha of a 10-bit picture comes back exactly", same && rule.mode == Mode::Step);
    }
    return na::test::summary("capture_codec");
}
