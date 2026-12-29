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
// differs too, and this first way finds nothing.
//
// While the view turns, what DLSS made of a tile gives it away: detail that this picture has and that a short history, led by
// the same motion, keeps, is missing from DLSS's (the constants from kSuspect on say how grain and dithering are told apart).
//
// A tile found either way gets a short history of its own in place of DLSS's long one: half of it this
// picture, the rest what was shown where the motion says it came from, held inside what this picture has around the pixel. NVIDIA's own means for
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
// While the view turns no earlier picture has the same samples. Then three things together tell cloth in the wind from a wall:
// DLSS's picture has lost detail this picture has (a cheap first look, all over the screen); it has lost it against a short
// history that follows the same motion; and this picture still resembles the one before it, moved. The last one keeps out
// grain, dithering and patterns finer than a pixel, which DLSS is right to smooth.
constexpr float kSuspect = .5f, kSeen = 1.f / 48.f; // DLSS's detail to this picture's; detail worth a look
constexpr float kLostAll = .60f, kLostNone = .70f;  // DLSS's detail to the short history's
// A tile that is taken, or lies among kAllRound taken ones, stays with them as long as DLSS's picture is the softer one there:
// cloth slows down and speeds up in the wind, and DLSS needs many pictures to win its detail back.
constexpr float kStaysAll = .72f, kStaysNone = .82f;
constexpr uint32_t kAllRound = 3;
constexpr float kAlike = 1.f, kUnlike = 1.12f;      // change since the picture before, in deviations of a pixel's surroundings
constexpr float kSame = .25f, kOther = .35f;         // hardly any change at all: the motion told is right, and DLSS is too
constexpr float kApart = 1.5f;                      // pixels between the motions told in a tile: more is the outline of something
constexpr float kEvidence = 1.f / 8.f;              // a picture's share of the evidence
constexpr uint32_t kTrialUp = 32, kTrialDown = 8, kTrialDone = 160; // of 255: pictures a tile is watched before it is judged
constexpr uint32_t kTrialAsks = 64;                 // the short history is asked for; without one a trial stops here

// Which earlier picture to hold this one against: the newest one with the same sample, some pictures ago, or slow movement has
// had no time to show. No knowledge of the sequence is needed. A game that never repeats a sample gets nothing.
class Samples {
public:
    static constexpr uint32_t kKept = 33, kApart = 8;
    // Pixels. A shift read out of a game's matrices is not exact to the last bit; on hard detail a small error shows.
    static constexpr float kExact = 1.f / 256.f, kSame = 1.f / 64.f;
    struct Choice { uint32_t now = 0; int then = -1; uint64_t then_frame = 0; };
    void Restart() { kept_ = {}; next_ = 0; }
    Choice Next(uint64_t frame, float x, float y)
    {
        Choice c;
        bool exact = false;
        for (const float same : {kExact, kSame})
          for (uint32_t i = 0; i < kKept && (same == kExact || !exact); ++i) {
            const Kept& k = kept_[i];
            if (k.ready && k.frame + kApart <= frame && frame - k.frame <= kKept && std::fabs(k.x - x) <= same && std::fabs(k.y - y) <= same &&
                (c.then < 0 || k.frame > kept_[c.then].frame)) { c.then = static_cast<int>(i); c.then_frame = k.frame; exact = same == kExact; }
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

// Which 32 of the 64 pixels count for a sum; the other 32 count against it, so an even change of light changes none. Scattered
// without a pattern, and another way in neighbouring tiles: with even ones, stitches and stripes of some widths cancel out.
constexpr uint32_t kSets = 8;
constexpr uint32_t kMasks[kSets][kSums][2] = {
    {{0xE3F4908Fu, 0xAE0F03B8u}, {0x8A7A21F2u, 0xF46A51E9u}, {0xBFFB54F5u, 0x418C8091u}, {0x87AE1F5Cu, 0xD80157CAu}, {0xEEE632A2u, 0x309D698Eu}, {0x2282CC07u, 0xFFF22D65u}},
    {{0x110782ADu, 0x43D7FCB3u}, {0x5C1A7B3Eu, 0x415A898Fu}, {0xEA419839u, 0x365B8EBCu}, {0x0CE470D3u, 0x13DA51F7u}, {0x454087C8u, 0xCF729DDEu}, {0x32BB4E05u, 0xDCBC2517u}},
    {{0x5561BFE4u, 0xB6656828u}, {0xCB1B58DFu, 0x2695C826u}, {0xCF29A23Cu, 0x851EDD89u}, {0x7BAA8D56u, 0xA0A6A61Eu}, {0xE785F44Cu, 0x7CAC0C6Au}, {0x1E7618A5u, 0x6ADB02F9u}},
    {{0x4AC956B5u, 0x2A36D1B5u}, {0xB23E5EA4u, 0xCF203732u}, {0x58B6F305u, 0x93B718E2u}, {0x019A3A3Eu, 0xEB8EA687u}, {0x56B0767Du, 0x4E6B6029u}, {0xA75D84E3u, 0x52D3039Eu}},
    {{0xE4478B1Au, 0xB124F717u}, {0x4D90F8FAu, 0x1E613E07u}, {0x62B54F64u, 0x2A3D662Eu}, {0x20CF79F6u, 0xC14B2C55u}, {0x113B2B5Bu, 0x12EEA696u}, {0x9EA4834Fu, 0x5DC079E1u}},
    {{0x0E0B5DACu, 0xF46C514Fu}, {0xA6FB4A97u, 0x881A13D6u}, {0xABDB4749u, 0xB941E462u}, {0xFE49B839u, 0x9C355690u}, {0x6A8F7B22u, 0xE2897992u}, {0x3D3481CCu, 0x8ACE3F8Du}},
    {{0x9165ED09u, 0x7E28F589u}, {0x69D3BD2Bu, 0x63F2A006u}, {0xF318A4E6u, 0x57A07EC4u}, {0xA0976B26u, 0x0B7F6C98u}, {0xBDC0EB98u, 0xC6E429ACu}, {0x74E311FDu, 0xA029D0F3u}},
    {{0x4AD12E79u, 0x70BC26BCu}, {0x6CBC9195u, 0x7BB80AC9u}, {0x4C1E36DFu, 0x3561F460u}, {0x774621C5u, 0x1BAD05B7u}, {0xE0B15259u, 0xF32B85D6u}, {0xB1CACE25u, 0xCDDA8E28u}}};
constexpr uint32_t SetOf(uint32_t tile_x, uint32_t tile_y) { return (tile_x * 3 + tile_y * 5) % kSets; }
constexpr uint32_t Ones(uint32_t v) { uint32_t n = 0; for (; v; v &= v - 1) ++n; return n; }

struct Sums {
    std::array<uint32_t, 2> kept{}; // three of 10 bits each
    bool detail = false;
};
inline uint32_t Keep(float s) { return static_cast<uint32_t>(std::clamp(static_cast<int>(std::floor(s / kUnit + .5f)), -512, 511)) & 1023u; }
inline int Wrapped(uint32_t a) { return static_cast<int>(a << 22) >> 22; }

// `tone`: 0..1, evenly spaced to the eye (the shader's tone()), 64 values by rows.
inline Sums SumsOf(const float (&tone)[64], uint32_t set = 0)
{
    Sums r;
    for (uint32_t k = 0; k < kSums; ++k) {
        float s = 0;
        for (uint32_t i = 0; i < 64; ++i) s += (kMasks[set][k][i >> 5] >> (i & 31) & 1u) ? tone[i] : -tone[i];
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

// The middle tile's difference, from a count over steps of a fifth of an octave, and how far into its step it lies: the GPU has
// no sorting to spare.
inline uint32_t Bin(float d) { return static_cast<uint32_t>(std::clamp((std::log2((std::max)(d, 1e-6f)) + 12.f) * 5.f, 0.f, float(kBins - 1))); }
inline float BinAt(float b) { return std::exp2(b / 5.f - 12.f); }
struct Level { float limit = 0; uint32_t tiles = 0; float middle = 0; }; // limit 0: nothing is taken for moving
inline Level LevelOf(const std::array<uint32_t, kBins>& count)
{
    Level l;
    for (uint32_t n : count) l.tiles += n;
    if (l.tiles < kDetailTiles) return l;
    uint32_t sum = 0, b = 0;
    for (; b + 1 < kBins; ++b) { sum += count[b]; if (sum * 2 >= l.tiles) break; }
    if (b + 1 == kBins) sum += count[b];
    l.middle = BinAt(static_cast<float>(b + 1) - (static_cast<float>(sum) - static_cast<float>(l.tiles) * .5f) / static_cast<float>((std::max)(count[b], 1u)));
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
// Mean squares over a tile: `lost_*` of the detail (each pixel against its four neighbours) in DLSS's picture and in the short
// history, `change` of this picture against the one before it, moved, `around` of the deviations of each pixel's 3x3.
struct Evidence { float lost_dlss = 0, lost_short = 0, change = 0, around = 0; };
inline bool Suspect(float dlss, float picture) { return picture >= kSeen * kSeen && dlss < picture * kSuspect * kSuspect; }
inline uint32_t Trial(uint32_t before, bool suspect) { return suspect ? (std::min)(before + kTrialUp, 255u) : before > kTrialDown ? before - kTrialDown : 0u; }
inline float WantedTurning(const Evidence& e, uint32_t trial)
{
    if (trial < kTrialDone || e.lost_short <= 0) return 0;
    const float lost = std::sqrt(e.lost_dlss / (e.lost_short + 1e-6f)), change = std::sqrt(e.change / (e.around + 1e-5f));
    return std::clamp((kLostNone - lost) / (kLostNone - kLostAll), 0.f, 1.f) * std::clamp((kUnlike - change) / (kUnlike - kAlike), 0.f, 1.f) *
           std::clamp((change - kSame) / (kOther - kSame), 0.f, 1.f);
}
inline float WantedToStay(const Evidence& e, float weight, uint32_t taken_beside)
{
    if (e.lost_short <= 0 || (weight < .5f && taken_beside < kAllRound)) return 0;
    const float lost = std::sqrt(e.lost_dlss / (e.lost_short + 1e-6f)), change = std::sqrt(e.change / (e.around + 1e-5f));
    return std::clamp((kStaysNone - lost) / (kStaysNone - kStaysAll), 0.f, 1.f) * std::clamp((kUnlike - change) / (kUnlike - kAlike), 0.f, 1.f);
}
// A tile that has motion now and shows no loss is DLSS's again at once.
inline float Weight(float before, float wanted, bool told_still)
{
    if (!told_still && wanted <= 0) return before * .5f < 1.f / 32.f ? 0.f : before * .5f;
    return std::clamp(before + std::clamp(wanted - before, -kFall, kRise), 0.f, 1.f);
}

// One channel of the short history. `now`: this picture where the pixel's middle is. `mean`, `deviation`: of its 3x3 pixels.
inline float Short(float now, float before, bool had, float mean, float deviation)
{
    if (!had) return now;
    const float reach = deviation * kSpread; // this picture itself is always inside: alone, the range would dull single threads
    return std::clamp(before, (std::min)(now, mean - reach), (std::max)(now, mean + reach)) * (1.f - kThis) + now * kThis;
}

} // namespace na::motion::unseen
