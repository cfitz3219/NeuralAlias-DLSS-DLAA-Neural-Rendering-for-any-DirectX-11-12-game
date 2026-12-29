// VARIANT: motion/moves-but-not-measured. CPU reference of host_dx12/j2/unseen_motion_shader.hpp; the two are kept in step by
// hand: same sums, same order of decisions, same constants.
//
// Cloth in the wind, leaves, a screen that plays something: they move by a fraction of a pixel, or repeat, so the pictures do
// not give their motion away, and a game may leave them out of its own motion picture. DLSS is then told that they stand still.
// It averages pictures that do not belong on each other, and fine detail (the stitching of a banner) is gone within ten of them.
//
// Where the player stands still, movement shows all the same. The picture's shift comes back to a sample it had before, one
// cycle ago, and a surface that stood still then gives the same picture again (core/same_picture.hpp). So each 8x8 tile is held
// against the newest picture with this one's sample. What the pictures differ by where nothing moves, noise and grain, is the
// middle one of all the tiles with detail: a tile is taken for moving only far above that. In a moving view the middle tile
// differs too, and nothing is done.
//
// A tile that moves and was told to stand still gets a short history of its own in place of DLSS's long one: half of it this
// picture, the rest what was shown there before, held inside what this picture has around the pixel. NVIDIA's own means for
// this, the mask that favours the current picture, is not for the models used today (Programming Guide 3.15).
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace na::motion::unseen {

constexpr uint32_t kTile = 8, kSums = 6;
constexpr float kUnit = 1.f / 256.f;          // of a kept sum; 10 bits, so it holds from -2 to 2 and stops there
constexpr float kDetail = 1.f / 96.f;         // sums of a tile that has something to lose
constexpr uint32_t kDetailTiles = 32;         // tiles with detail, at least, for the middle one to mean something
constexpr float kFloor = 1.f / 256.f;         // a difference below this is never movement (the steps of a picture)
constexpr float kAbove = 4.f;                 // times the middle tile's
constexpr float kStillView = 6.f / 255.f;     // the middle tile's difference in a view that stands still, at most
constexpr float kToldStill = .125f;           // pixels
constexpr uint32_t kToldPixels = 48;          // of the tile's 64 that were told to stand still
constexpr uint32_t kBeside = 2;               // tiles around it that move unseen too: a single one is a spark or an error
constexpr float kRise = .25f, kFall = 1.f / 16.f; // of the tile's weight, a picture
constexpr float kThis = .5f, kSpread = .75f;  // the short history: this picture's share; deviations it may lie from it
constexpr uint32_t kBins = 64;

// Which earlier picture to hold this one against: the newest one with the same sample, some pictures ago, or slow movement has
// had no time to show. No knowledge of the sequence is needed. A game that never repeats a sample gets nothing.
class Samples {
public:
    static constexpr uint32_t kKept = 33, kApart = 8;
    static constexpr float kSame = 1.f / 64.f; // pixels; a shift read out of a game's matrices is not exact to the last bit
    struct Choice { uint32_t now = 0; int then = -1; };
    void Restart() { kept_ = {}; next_ = 0; }
    Choice Next(uint64_t frame, float x, float y)
    {
        Choice c;
        for (uint32_t i = 0; i < kKept; ++i) {
            const Kept& k = kept_[i];
            if (k.ready && k.frame + kApart <= frame && frame - k.frame <= kKept && std::fabs(k.x - x) <= kSame && std::fabs(k.y - y) <= kSame &&
                (c.then < 0 || k.frame > kept_[c.then].frame)) c.then = static_cast<int>(i);
        }
        if (static_cast<int>(next_) == c.then) next_ = (next_ + 1) % kKept;
        c.now = next_;
        next_ = (next_ + 1) % kKept;
        kept_[c.now] = {true, frame, x, y};
        return c;
    }
private:
    struct Kept { bool ready = false; uint64_t frame = 0; float x = 0, y = 0; };
    std::array<Kept, kKept> kept_{};
    uint32_t next_ = 0;
};

// Which 32 of the 64 pixels count for a sum; the other 32 count against it, so an even change of light changes none.
constexpr uint32_t kMasks[kSums][2] = {
    {0x0F0F0F0Fu, 0xF0F0F0F0u}, {0x33CC33CCu, 0x33CC33CCu}, {0x5AA5A55Au, 0xA55A5AA5u},
    {0x6C93B14Eu, 0xD22D369Au}, {0x9A65C32Du, 0x6B1C74D2u}, {0xC5395AA6u, 0x1E8BD364u}};
constexpr uint32_t Ones(uint32_t v) { uint32_t n = 0; for (; v; v &= v - 1) ++n; return n; }

struct Sums {
    std::array<uint32_t, 2> kept{}; // three of 10 bits each
    bool detail = false;
};
inline uint32_t Keep(float s) { return static_cast<uint32_t>(std::clamp(static_cast<int>(std::floor(s / kUnit + .5f)), -512, 511)) & 1023u; }
inline int Wrapped(uint32_t a) { return static_cast<int>(a << 22) >> 22; }

// `tone`: 0..1, evenly spaced to the eye (the shader's tone()), 64 values by rows.
inline Sums SumsOf(const float (&tone)[64])
{
    Sums r;
    for (uint32_t k = 0; k < kSums; ++k) {
        float s = 0;
        for (uint32_t i = 0; i < 64; ++i) s += (kMasks[k][i >> 5] >> (i & 31) & 1u) ? tone[i] : -tone[i];
        s *= .125f; // by the root of 64: a pixel's noise stays what it was
        r.detail = r.detail || std::fabs(s) >= kDetail;
        r.kept[k / 3] |= Keep(s) << (k % 3 * 10);
    }
    return r;
}
inline float Difference(const Sums& a, const Sums& b)
{
    float sum = 0;
    for (uint32_t k = 0; k < kSums; ++k) {
        const float d = static_cast<float>(Wrapped(a.kept[k / 3] >> (k % 3 * 10)) - Wrapped(b.kept[k / 3] >> (k % 3 * 10))) * kUnit;
        sum += d * d;
    }
    return std::sqrt(sum / static_cast<float>(kSums));
}

// The middle tile's difference, from a count over steps of a tenth of an octave and a half: the GPU has no sorting to spare.
inline uint32_t Bin(float d) { return static_cast<uint32_t>(std::clamp((std::log2((std::max)(d, 1e-6f)) + 12.f) * 5.f, 0.f, float(kBins - 1))); }
inline float BinTop(uint32_t b) { return std::exp2(static_cast<float>(b + 1) / 5.f - 12.f); }
struct Level { float limit = 0; uint32_t tiles = 0; float middle = 0; }; // limit 0: nothing is taken for moving
inline Level LevelOf(const std::array<uint32_t, kBins>& count)
{
    Level l;
    for (uint32_t n : count) l.tiles += n;
    if (l.tiles < kDetailTiles) return l;
    uint32_t sum = 0, b = 0;
    for (; b + 1 < kBins; ++b) { sum += count[b]; if (sum * 2 >= l.tiles) break; }
    l.middle = BinTop(b);
    if (l.middle <= kStillView) l.limit = (std::max)(l.middle * kAbove, kFloor);
    return l;
}

// What a tile's weight goes to. `told_still`: enough of its pixels were told to stand still. `beside`: tiles around it above
// the limit that were told to stand still too: a figure walking by is no neighbour in the wind.
inline float Wanted(float difference, float limit, bool told_still, uint32_t beside)
{
    if (limit <= 0 || !told_still || difference <= limit || beside < kBeside) return 0;
    const float t = (std::min)(difference / limit - 1.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
// A tile that has motion now is DLSS's again at once: the short history does not follow motion.
inline float Weight(float before, float wanted, bool told_still)
{
    if (!told_still) return before * .5f < 1.f / 32.f ? 0.f : before * .5f;
    return std::clamp(before + std::clamp(wanted - before, -kFall, kRise), 0.f, 1.f);
}

// One channel of the short history. `now`: this picture where the pixel's middle is. `mean`, `deviation`: of its 3x3 pixels.
inline float Short(float now, float before, bool had, float mean, float deviation)
{
    if (!had) return now;
    const float reach = deviation * kSpread;
    return std::clamp(before, mean - reach, mean + reach) * (1.f - kThis) + now * kThis;
}

} // namespace na::motion::unseen
