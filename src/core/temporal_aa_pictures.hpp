// What the pixels say about a game's own temporal anti-aliasing (temporal_aa.hpp decides from it):
//  1. Whether a temporal pass shows the picture it was given. Reflections, fog and ambient light keep a history of
//     their own the same way, and some anti-aliasing passes tone-map or keep their history in another colour space:
//     DLAA's picture may only be put where the picture itself goes. Compared on 48 small boxes spread over the screen.
//  2. How far the picture moved from one frame to the next, measured on the same boxes. With a still camera all of
//     that is the sample shift: it tells whether a picture holds the shift read from the game's constants, whether the
//     game shifts its picture at all, and, for a game that hands its shift over as two plain numbers instead of inside
//     a camera matrix, which numbers they are.
//
// Pure CPU logic: the API layers copy the boxes into CPU-readable memory and hand them over here.
#pragma once
#include "temporal_aa.hpp"

namespace na::taa {

// --------------------------------------------------------------------------------------------------------
// The boxes
// --------------------------------------------------------------------------------------------------------
constexpr uint32_t kBoxCols = 8, kBoxRows = 6, kBoxSize = 16, kBoxes = kBoxCols * kBoxRows;
constexpr uint32_t kAtlasW = kBoxCols * kBoxSize, kAtlasH = kBoxRows * kBoxSize;

// Where box `i` starts in a picture of w x h, and where it goes in the atlas.
struct BoxPlace { uint32_t x = 0, y = 0, ax = 0, ay = 0; };
inline bool PicturesFit(uint32_t w, uint32_t h) { return w >= kAtlasW * 2 && h >= kAtlasH * 2; }
inline BoxPlace PlaceOf(uint32_t i, uint32_t w, uint32_t h)
{
    const uint32_t c = i % kBoxCols, r = i / kBoxCols;
    BoxPlace p;
    p.x = uint32_t((uint64_t(2 * c + 1) * w) / (2 * kBoxCols)) - kBoxSize / 2;
    p.y = uint32_t((uint64_t(2 * r + 1) * h) / (2 * kBoxRows)) - kBoxSize / 2;
    p.ax = c * kBoxSize;
    p.ay = r * kBoxSize;
    return p;
}

// Bytes of one pixel of a colour format the boxes can be read from, 0 = not one of them.
inline uint32_t TexelBytes(uint32_t f)
{
    switch (f) {
    case 1: case 2: return 16;
    case 9: case 10: return 8;
    case 23: case 24: case 26: case 27: case 28: case 29: case 87: case 88: case 90: case 91: case 92: case 93: return 4;
    default: return 0;
    }
}
namespace pixels {
inline float Half(uint16_t h)
{
    const uint32_t e = (h >> 10) & 31u, m = h & 1023u;
    float v;
    if (e == 0) v = std::ldexp(float(m), -24);
    else if (e == 31) v = 65504.0f; // infinity and not-a-number read as the brightest value
    else v = std::ldexp(float(m | 1024u), int(e) - 25);
    return (h & 0x8000u) ? -v : v;
}
inline float Small(uint32_t v, uint32_t mantissa_bits) // the unsigned 10 and 11 bit floats
{
    const uint32_t e = v >> mantissa_bits, m = v & ((1u << mantissa_bits) - 1u);
    if (e == 0) return std::ldexp(float(m), -14 - int(mantissa_bits));
    if (e == 31) return 65024.0f;
    return std::ldexp(float(m | (1u << mantissa_bits)), int(e) - 15 - int(mantissa_bits));
}
// The stored values, as they are: a picture kept in another encoding is another picture.
inline void Read(uint32_t f, const uint8_t* p, float rgb[3])
{
    uint32_t v = 0;
    switch (f) {
    case 1: case 2: std::memcpy(rgb, p, 12); break;
    case 9: case 10: {
        uint16_t h[3];
        std::memcpy(h, p, 6);
        for (int i = 0; i < 3; ++i) rgb[i] = Half(h[i]);
        break;
    }
    case 26:
        std::memcpy(&v, p, 4);
        rgb[0] = Small(v & 2047u, 6);
        rgb[1] = Small((v >> 11) & 2047u, 6);
        rgb[2] = Small(v >> 22, 5);
        break;
    case 23: case 24:
        std::memcpy(&v, p, 4);
        for (int i = 0; i < 3; ++i) rgb[i] = float((v >> (10 * i)) & 1023u) / 1023.0f;
        break;
    case 87: case 88: case 90: case 91: case 92: case 93:
        for (int i = 0; i < 3; ++i) rgb[i] = float(p[2 - i]) / 255.0f;
        break;
    default:
        for (int i = 0; i < 3; ++i) rgb[i] = float(p[i]) / 255.0f;
    }
    for (int i = 0; i < 3; ++i) if (!std::isfinite(rgb[i])) rgb[i] = 65504.0f;
}
} // namespace pixels

// The boxes of one picture, decoded.
struct Boxes {
    uint32_t w = 0, h = 0;
    std::vector<float> rgb; // kAtlasW x kAtlasH x 3
    bool ok() const { return w && h && rgb.size() == size_t(kAtlasW) * kAtlasH * 3; }
    const float* at(uint32_t box, uint32_t x, uint32_t y) const
    {
        const uint32_t ax = (box % kBoxCols) * kBoxSize + x, ay = (box / kBoxCols) * kBoxSize + y;
        return rgb.data() + (size_t(ay) * kAtlasW + ax) * 3;
    }
};
// `data`: the atlas as copied, `pitch` bytes a row.
inline bool ReadBoxes(Boxes& out, const void* data, size_t pitch, uint32_t format, uint32_t w, uint32_t h)
{
    const uint32_t bytes = TexelBytes(format);
    out.w = out.h = 0;
    if (!data || !bytes || pitch < size_t(bytes) * kAtlasW || !PicturesFit(w, h)) return false;
    out.rgb.resize(size_t(kAtlasW) * kAtlasH * 3);
    for (uint32_t y = 0; y < kAtlasH; ++y) {
        const uint8_t* row = static_cast<const uint8_t*>(data) + size_t(y) * pitch;
        for (uint32_t x = 0; x < kAtlasW; ++x) pixels::Read(format, row + size_t(x) * bytes, out.rgb.data() + (size_t(y) * kAtlasW + x) * 3);
    }
    out.w = w;
    out.h = h;
    return true;
}

// --------------------------------------------------------------------------------------------------------
// 1. The same picture?
// --------------------------------------------------------------------------------------------------------
enum class Likeness : uint8_t { Unclear, Same, Different, NothingToSee };
struct Comparison {
    Likeness likeness = Likeness::NothingToSee;
    double median = 0, high = 0; // of the boxes' relative differences: the middle one and the upper quarter
    uint32_t boxes = 0;          // boxes with something in them
};
namespace pixels {
inline void Cell(const Boxes& b, uint32_t box, double cx, double cy, double step, double mean[3]) // 4 x 4 samples from (cx, cy)
{
    mean[0] = mean[1] = mean[2] = 0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) {
            const double x = (std::min)((std::max)(cx + i * step, 0.0), double(kBoxSize - 1)), y = (std::min)((std::max)(cy + j * step, 0.0), double(kBoxSize - 1));
            const uint32_t x0 = uint32_t(x), y0 = uint32_t(y);
            const uint32_t x1 = (std::min)(x0 + 1, kBoxSize - 1), y1 = (std::min)(y0 + 1, kBoxSize - 1);
            const double fx = x - x0, fy = y - y0;
            const float *a = b.at(box, x0, y0), *c = b.at(box, x1, y0), *d = b.at(box, x0, y1), *e = b.at(box, x1, y1);
            for (int k = 0; k < 3; ++k)
                mean[k] += ((a[k] * (1 - fx) + c[k] * fx) * (1 - fy) + (d[k] * (1 - fx) + e[k] * fx) * fy) / 16.0;
        }
}
inline double Median(std::vector<double>& v, double at = 0.5)
{
    if (v.empty()) return 0;
    const size_t k = (std::min)(v.size() - 1, size_t(at * double(v.size())));
    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
    return v[k];
}
} // namespace pixels
// A temporal pass's picture input beside one of its outputs (the same size, larger or smaller). Compared on means of 4 x 4
// pixels, so that what anti-aliasing changes (edges, noise) does not count, and on the middle box, so that what moved
// does not either.
inline Comparison Compare(const Boxes& in, const Boxes& out)
{
    Comparison c;
    if (!in.ok() || !out.ok()) return c;
    if (in.w > out.w && in.h > out.h) return Compare(out, in); // brought down: the same areas, seen from the larger picture
    double level = 0;
    for (const float v : in.rgb) level += std::fabs(double(v));
    level /= double(in.rgb.size());
    const double eps = (std::max)(0.02 * level, 1e-4);
    const double step = double(in.w) / double(out.w), step_y = double(in.h) / double(out.h);
    std::vector<double> errors, means;
    for (uint32_t b = 0; b < kBoxes; ++b) {
        const BoxPlace pi = PlaceOf(b, in.w, in.h), po = PlaceOf(b, out.w, out.h);
        const double ox = (po.x + 0.5) * step - 0.5 - pi.x, oy = (po.y + 0.5) * step_y - 0.5 - pi.y;
        std::vector<double> cells;
        double brightest = 0, mean = 0;
        for (uint32_t cell = 0; cell < 16; ++cell) {
            const double ux = double(cell % 4) * 4, uy = double(cell / 4) * 4;
            double mi[3], mo[3], top = 0, diff = 0;
            pixels::Cell(in, b, ox + ux * step, oy + uy * step_y, step, mi);
            pixels::Cell(out, b, ux, uy, 1.0, mo);
            for (int k = 0; k < 3; ++k) {
                top = (std::max)({top, std::fabs(mi[k]), std::fabs(mo[k])});
                diff = (std::max)(diff, std::fabs(mi[k] - mo[k]));
            }
            cells.push_back(diff / (top + eps));
            brightest = (std::max)(brightest, top);
            mean += (mi[0] + mi[1] + mi[2]) / 48.0;
        }
        if (brightest < 2 * eps) continue; // black on both sides says nothing
        errors.push_back(pixels::Median(cells));
        means.push_back(mean);
    }
    c.boxes = uint32_t(errors.size());
    if (c.boxes < kBoxes / 3) return c;
    // A flat screen (a fade, a loading screen) looks the same in any two pictures.
    double m = 0, var = 0;
    for (const double v : means) m += v;
    m /= double(means.size());
    for (const double v : means) var += (v - m) * (v - m);
    if (std::sqrt(var / double(means.size())) < 0.05 * std::fabs(m) + 1e-9) return c;
    c.high = pixels::Median(errors, 0.75);
    c.median = pixels::Median(errors);
    c.likeness = c.median < 0.06 && c.high < 0.25 ? Likeness::Same : c.median > 0.25 ? Likeness::Different : Likeness::Unclear;
    return c;
}
// Whether two pictures show the same scene, whatever their brightness (the scene picture and the one a pass blends, made
// from it with fog and reflections drawn in): the brightness of their small areas goes together.
inline Likeness SameScene(const Boxes& a, const Boxes& b)
{
    if (!a.ok() || !b.ok()) return Likeness::NothingToSee;
    if (a.w > b.w && a.h > b.h) return SameScene(b, a); // the same areas, seen from the larger picture
    const double step = double(a.w) / double(b.w), step_y = double(a.h) / double(b.h);
    if (step > 1.0 || step < 0.3 || std::fabs(step - step_y) > 0.02) return Likeness::NothingToSee;
    double la = 0, lb = 0;
    for (const float v : a.rgb) la += std::fabs(double(v));
    for (const float v : b.rgb) lb += std::fabs(double(v));
    la = la / double(a.rgb.size()) * 0.02 + 1e-6;
    lb = lb / double(b.rgb.size()) * 0.02 + 1e-6;
    double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0, n = 0;
    for (uint32_t box = 0; box < kBoxes; ++box) {
        const BoxPlace pa = PlaceOf(box, a.w, a.h), pb = PlaceOf(box, b.w, b.h);
        const double ox = (pb.x + 0.5) * step - 0.5 - pa.x, oy = (pb.y + 0.5) * step_y - 0.5 - pa.y;
        for (uint32_t cell = 0; cell < 16; ++cell) {
            double ma[3], mb[3];
            pixels::Cell(a, box, ox + double(cell % 4) * 4 * step, oy + double(cell / 4) * 4 * step_y, step, ma);
            pixels::Cell(b, box, double(cell % 4) * 4, double(cell / 4) * 4, 1.0, mb);
            const double x = std::log((std::max)(0.0, ma[0] + 2 * ma[1] + ma[2]) / 4 + la), y = std::log((std::max)(0.0, mb[0] + 2 * mb[1] + mb[2]) / 4 + lb);
            sx += x; sy += y; sxx += x * x; syy += y * y; sxy += x * y; n += 1;
        }
    }
    const double vx = sxx / n - sx * sx / (n * n), vy = syy / n - sy * sy / (n * n);
    if (vx < 1e-3 || vy < 1e-3) return Likeness::NothingToSee;
    const double r = (sxy / n - sx * sy / (n * n)) / std::sqrt(vx * vy);
    return r >= 0.85 ? Likeness::Same : r < 0.5 ? Likeness::Different : Likeness::Unclear;
}

// Gathers the comparisons of one pass until they agree. One frame never decides (a cut, a flash).
class PictureCheck {
public:
    static constexpr uint32_t kSame = 3, kDifferent = 6, kUnclear = 24; // frames that say so, in a row for the first two
    static constexpr uint32_t kMaxSlots = 4;
    // Whether to copy the boxes on this frame: a few frames apart while it is being decided, rarely once many frames
    // had nothing to tell (a menu, a dark scene).
    bool Wants(uint64_t key, uint64_t frame) const
    {
        if (!key || in_flight_ >= 2) return false;
        if (key != key_ || decided_) return true;
        return frame >= last_ + (samples_ < 60 ? 4u : 30u);
    }
    void Sent(uint64_t key, uint64_t frame)
    {
        if (key != key_ || decided_) { const uint32_t f = in_flight_; *this = {}; in_flight_ = f; key_ = key; }
        last_ = frame;
        ++in_flight_;
    }
    void Lost() { if (in_flight_) --in_flight_; }
    // The pictures could not be copied on this frame. True once that happened so often in a row that it is given up for now.
    static constexpr uint32_t kUnread = 8;
    bool Unread(uint64_t key, uint64_t frame)
    {
        if (key != key_ || decided_) { const uint32_t f = in_flight_; *this = {}; in_flight_ = f; key_ = key; }
        last_ = frame;
        return ++unread_ >= kUnread && (decided_ = true);
    }
    // One frame's pictures: the pass's input, the pictures it wrote (null: that slot is not one), and the scene picture
    // when the input is another one. True once decided; `answer` is then filled in.
    // `carried`: the picture another operation brought the pass's history in (RouteOne::Carries), where there is one.
    // Reflections, fog and light brought in from the frame before are told from it: it must show the scene itself.
    bool Add(uint64_t key, const Boxes& input, const Boxes* const* outputs, uint32_t slots, const Boxes* scene, PictureAnswer& answer, const Boxes* carried = nullptr)
    {
        Lost();
        if (key != key_ || decided_) return false;
        ++samples_;
        unread_ = 0;
        const Likeness of_scene = scene ? SameScene(*scene, input) : Likeness::Same;
        if (count(scene_, of_scene) == Likeness::Different) {
            answer = {PictureAnswer::Kind::Different, 0, "the picture it blends is not the scene (reflections, fog or light keep a history of their own)", scene_.different < kDifferent};
            return decided_ = true;
        }
        if (scene && scene_.same < kSame) return false;
        if (carried && count(carried_, SameScene(input, *carried)) == Likeness::Different) {
            answer = {PictureAnswer::Kind::Different, 0, "what it is given of the frame before is not the picture (reflections, fog or light brought along)", carried_.different < kDifferent};
            return decided_ = true;
        }
        if (carried && carried_.same < kSame) return false;
        bool open = false;
        uint32_t same = 0, seen = 0;
        bool unsure = false, recoloured = false;
        for (uint32_t k = 0; k < slots && k < kMaxSlots; ++k) {
            if (!outputs[k]) continue;
            last_comparison_ = Compare(input, *outputs[k]);
            const Likeness l = count(out_[k], last_comparison_.likeness);
            // The same scene in other colours (tone mapping, another encoding), or something else altogether.
            if (last_comparison_.likeness != Likeness::Same) recoloured = count(tone_[k], SameScene(input, *outputs[k])) == Likeness::Same || recoloured;
            ++seen;
            if (l == Likeness::Same) same |= 1u << k;
            else if (l != Likeness::Different) open = true;
            else unsure = unsure || out_[k].different < kDifferent;
        }
        if (!seen || open) return false;
        answer = same ? PictureAnswer{PictureAnswer::Kind::Same, same, ""}
                      : PictureAnswer{PictureAnswer::Kind::Different, 0, recoloured ? "it blends the picture and changes its brightness or colour (tone mapping inside it, or another colour space)"
                                                                              : "what it writes is not the picture it was given", unsure, recoloured};
        return decided_ = true;
    }
    const Comparison& last() const { return last_comparison_; }
    uint32_t samples() const { return samples_; }
    void Reset() { *this = {}; }
private:
    struct Votes { uint32_t same = 0, different = 0, unclear = 0; };
    // Votes from frames with something to see; an answer stands once given.
    static Likeness count(Votes& v, Likeness l)
    {
        if (v.same < kSame && v.different < kDifferent && v.unclear < kUnclear) {
            if (l == Likeness::Same) { ++v.same; v.different = 0; }
            else if (l == Likeness::Different) { ++v.different; v.same = 0; }
            else if (l == Likeness::Unclear) { ++v.unclear; v.same = v.different = 0; }
        }
        return v.same >= kSame ? Likeness::Same : v.different >= kDifferent || v.unclear >= kUnclear ? Likeness::Different : Likeness::Unclear;
    }
    uint64_t key_ = 0, last_ = 0;
    uint32_t samples_ = 0, in_flight_ = 0, unread_ = 0;
    bool decided_ = false; // answered: the next picture sent starts anew
    Votes scene_{}, carried_{}, out_[kMaxSlots]{}, tone_[kMaxSlots]{};
    Comparison last_comparison_{};
};

// --------------------------------------------------------------------------------------------------------
// 2. How far did it move?
// --------------------------------------------------------------------------------------------------------
struct Movement {
    bool ok = false;         // enough boxes agree on one movement
    double x = 0, y = 0;     // pixels, +x right, +y down (the shift convention of temporal_aa.hpp)
    double spread = 0;       // how far the boxes are apart
    uint32_t boxes = 0;
};
// The movement all boxes share between two pictures of the same size: per box by least squares on the brightness
// slopes, then the middle of what the boxes say. Small movements only (about two pixels): a camera that turns fast gives
// no answer, and one that glides is told from a sample shift by the series (GameNumbers).
inline Movement MovedBy(const Boxes& before, const Boxes& now)
{
    Movement m;
    if (!before.ok() || !now.ok() || before.w != now.w || before.h != now.h) return m;
    constexpr int N = int(kBoxSize);
    double level = 0;
    for (const float v : before.rgb) level += std::fabs(double(v));
    level = level / double(before.rgb.size()) * 0.1 + 1e-6;
    const auto fill = [&](const Boxes& b, uint32_t box, double out[N][N]) { // brightness on a log scale, softened a little
        double raw[N][N];
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                const float* c = b.at(box, uint32_t(x), uint32_t(y));
                raw[y][x] = std::log((std::max)(0.0, 0.25 * double(c[0]) + 0.5 * double(c[1]) + 0.25 * double(c[2])) + level);
            }
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                double sum = 0, weight = 0;
                for (int j = -1; j <= 1; ++j)
                    for (int i = -1; i <= 1; ++i) {
                        if (y + j < 0 || y + j >= N || x + i < 0 || x + i >= N) continue;
                        const double k = (j ? 1.0 : 2.0) * (i ? 1.0 : 2.0);
                        sum += k * raw[y + j][x + i];
                        weight += k;
                    }
                out[y][x] = sum / weight;
            }
    };
    std::vector<double> xs, ys;
    for (uint32_t box = 0; box < kBoxes; ++box) {
        double a[N][N], b[N][N];
        fill(before, box, a);
        fill(now, box, b);
        double dx = 0, dy = 0;
        bool good = false;
        for (int step = 0; step < 6; ++step) {
            double gxx = 0, gyy = 0, gxy = 0, bx = 0, by = 0;
            int n = 0;
            for (int y = 2; y < N - 2; ++y)
                for (int x = 2; x < N - 2; ++x) { // now(p + d) = before(p)
                    const double px = x + dx, py = y + dy;
                    if (px < 1 || py < 1 || px > N - 2 || py > N - 2) continue;
                    const int x0 = (std::min)(int(px), N - 2), y0 = (std::min)(int(py), N - 2);
                    const double fx = px - x0, fy = py - y0;
                    const double v = (b[y0][x0] * (1 - fx) + b[y0][x0 + 1] * fx) * (1 - fy) + (b[y0 + 1][x0] * (1 - fx) + b[y0 + 1][x0 + 1] * fx) * fy;
                    const double gx = (a[y][x + 1] - a[y][x - 1]) * 0.5, gy = (a[y + 1][x] - a[y - 1][x]) * 0.5, e = a[y][x] - v;
                    gxx += gx * gx; gyy += gy * gy; gxy += gx * gy;
                    bx += gx * e; by += gy * e;
                    ++n;
                }
            const double det = gxx * gyy - gxy * gxy, trace = gxx + gyy;
            // Both directions must show in the box (an edge alone says nothing along itself).
            if (n < 60 || trace < 0.002 * n || det < 0.02 * trace * trace) { good = false; break; }
            const double sx = (gyy * bx - gxy * by) / det, sy = (gxx * by - gxy * bx) / det;
            dx += sx; dy += sy;
            if (std::fabs(dx) > 3 || std::fabs(dy) > 3) { good = false; break; }
            good = true;
            if (std::fabs(sx) + std::fabs(sy) < 0.005) break;
        }
        if (good) { xs.push_back(dx); ys.push_back(dy); }
    }
    m.boxes = uint32_t(xs.size());
    if (m.boxes < 8) return m;
    const double mx = pixels::Median(xs), my = pixels::Median(ys);
    std::vector<double> off;
    for (size_t i = 0; i < xs.size(); ++i) off.push_back((std::max)(std::fabs(xs[i] - mx), std::fabs(ys[i] - my)));
    auto sorted = off;
    m.spread = pixels::Median(sorted);
    double n = 0;
    for (size_t i = 0; i < xs.size(); ++i) // the mean of those near the middle: an aliased box alone moves in steps
        if (off[i] <= 2.5 * m.spread + 0.02) { m.x += xs[i]; m.y += ys[i]; n += 1; }
    if (n < 6) { m.x = m.y = 0; return m; }
    m.x /= n;
    m.y /= n;
    m.ok = m.spread < 0.35;
    return m;
}

// A game that hands its sample shift to its shaders as two plain numbers (in pixels, in shares of the picture, or in
// clip units) leaves no shifted camera to read. Two numbers next to each other in its constants that change from frame to
// frame exactly as the picture moves are that shift; which unit and which signs follow from the size of the movement.
// Measured over a window of frames, and believed when a second window finds the same two numbers. The same windows tell
// when the picture does not shift at all although the game blends its frames ("still").
// The frames of a window are looked at without our own sample. Movement of the camera does not disturb: only changes of
// speed from frame to frame are compared.
class GameNumbers {
public:
    static constexpr uint32_t kWindow = 36;          // frames measured in one go
    static constexpr uint32_t kLate = 24;            // frames a picture may take to arrive
    static constexpr size_t kMaxBytes = 8192;        // of one constant buffer
    static constexpr size_t kMaxPlaces = 16;
    static constexpr uint32_t kUselessWindows = 4;   // measured well and found nothing: rarely looked at from then on
    static constexpr uint32_t kStillFrames = 48, kUnreadFrames = 96; // as ShiftTracker

    // Once a frame, before the next one begins: `ask`: a pass of the game blends its frames and no shift is known.
    void Frame(uint64_t frame, bool ask)
    {
        if (proven_) {
            if (now_frame_ != frame && ++unread_ >= 600) { // the game keeps its constants elsewhere now: learned again
                *this = GameNumbers{};
                next_ = frame + 30;
            }
            return;
        }
        if (first_) {
            if (frame >= first_ + kWindow - 1 + kLate || seen_ >= kWindow) solve(frame);
            return;
        }
        if (!ask || frame < next_) return;
        first_ = frame + 1;
        moves_.assign(kWindow, {});
        bytes_.clear();
        seen_ = 0;
        last_ = {};
        last_frame_ = 0;
    }
    bool Measuring(uint64_t frame) const { return first_ && frame >= first_ && frame < first_ + kWindow; }
    // The constants of a frame, during a window all of them, once the numbers are known only theirs.
    bool WantPlace(uint64_t place, uint64_t frame) const { return proven_ ? place == found_.place : Measuring(frame); }
    bool WantAny(uint64_t frame) const { return proven_ || Measuring(frame); }
    void Constants(uint64_t frame, uint64_t place, const void* data, size_t size, uint32_t w, uint32_t h)
    {
        if (!data || !w || !h) return;
        if (proven_) {
            if (place != found_.place || size < size_t(found_.offset) + 8) return;
            float v[2];
            std::memcpy(v, static_cast<const uint8_t*>(data) + found_.offset, 8);
            const double x = pixels_of(v[0], found_.unit, found_.sign_x, w, found_.half_x), y = pixels_of(v[1], found_.unit, found_.sign_y, h, found_.half_y);
            if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1.5 || std::fabs(y) > 1.5) return;
            if (now_frame_ && now_frame_ != frame) {
                if (std::fabs(x - x_) < 1e-4 && std::fabs(y - y_) < 1e-4) ++still_run_;
                else still_run_ = 0;
            }
            x_ = x; y_ = y;
            now_frame_ = frame;
            unread_ = 0;
            return;
        }
        if (!Measuring(frame)) return;
        w_ = w; h_ = h;
        Place* p = nullptr;
        for (auto& b : bytes_) if (b.place == place) p = &b;
        if (!p) {
            if (bytes_.size() >= kMaxPlaces) return;
            bytes_.push_back({});
            p = &bytes_.back();
            p->place = place;
            p->size = (std::min)(size, kMaxBytes) & ~size_t(3);
        }
        const uint32_t k = uint32_t(frame - first_);
        if (size < p->size || (p->have >> k & 1)) return; // the first upload of a frame
        const auto* from = static_cast<const uint8_t*>(data);
        p->data[k].assign(from, from + p->size); // frame by frame: a whole window at once would show as a hitch
        p->have |= 1ull << k;
    }
    // The scene picture of a window's frame, in order of frames, some frames late; `ours_x`, `ours_y`: what of our own
    // sample was in it all the same. A picture that did not come: Lost.
    void Picture(uint64_t frame, Boxes&& scene, double ours_x, double ours_y)
    {
        if (!Measuring(frame)) return;
        ++seen_;
        if (last_frame_ && frame == last_frame_ + 1) {
            Movement m = MovedBy(last_, scene);
            m.x -= ours_x - last_ours_[0];
            m.y -= ours_y - last_ours_[1];
            moves_[size_t(frame - first_)] = m;
        }
        last_ = std::move(scene);
        last_frame_ = frame;
        last_ours_[0] = ours_x;
        last_ours_[1] = ours_y;
    }
    void Lost(uint64_t frame) { if (Measuring(frame)) ++seen_; }

    bool Proven() const { return proven_; }
    bool Still() const { return !proven_ && still_windows_ >= 2; }
    bool Live() const { return proven_ && still_run_ < kStillFrames && unread_ < kUnreadFrames; }
    bool Stands() const { return still_run_ >= ShiftTracker::kQuietFrames; }
    bool Quiet() const { return Stands() || unread_ >= ShiftTracker::kQuietFrames; }
    bool Current(uint64_t frame, double* x, double* y) const
    {
        if (!proven_ || now_frame_ != frame) return false;
        *x = x_;
        *y = y_;
        return true;
    }
    uint32_t windows() const { return windows_; }
    uint64_t place() const { return found_.place; }
    uint32_t offset() const { return found_.offset; }
    const char* unit() const { return found_.unit == 0 ? "pixels" : found_.unit == 1 ? "picture" : "clip"; }
    double fit() const { return found_.fit; }
    double unrest() const { return unrest_; } // the last window's jumps from frame to frame, in pixels
    const char* why() const { return why_; }
    void Reset() { *this = GameNumbers{}; }

private:
    struct Place { uint64_t place = 0; size_t size = 0; uint64_t have = 0; std::array<std::vector<uint8_t>, kWindow> data; };
    struct Found { uint64_t place = 0; uint32_t offset = 0; uint8_t unit = 0; int8_t sign_x = 1, sign_y = 1; double half_x = 0, half_y = 0, fit = 0; };
    static double unit_of(uint8_t unit, uint32_t size) { return unit == 0 ? 1.0 : unit == 1 ? double(size) : 0.5 * double(size); }
    static double pixels_of(double v, uint8_t unit, int sign, uint32_t size, double half) { return sign * v * unit_of(unit, size) - half; }

    void solve(uint64_t frame)
    {
        ++windows_;
        const uint64_t first = first_;
        first_ = 0;
        // Jumps: how much the movement changed from one frame to the next. A shift of the samples is all jumps, a
        // camera hardly any.
        struct Jump { uint32_t k; double x, y; };
        std::vector<Jump> jumps;
        double sum = 0;
        for (uint32_t k = 2; k < kWindow; ++k) {
            if (!moves_[k].ok || !moves_[k - 1].ok) continue;
            jumps.push_back({k, moves_[k].x - moves_[k - 1].x, moves_[k].y - moves_[k - 1].y});
            sum += jumps.back().x * jumps.back().x + jumps.back().y * jumps.back().y;
        }
        std::vector<Place> bytes;
        bytes.swap(bytes_);
        last_ = {};
        next_ = frame + (windows_ < 12 ? 90u : 1800u);
        (void)first;
        if (jumps.size() < 16) { why_ = "the picture moved too much, or shows too little, to measure its shift"; return; }
        unrest_ = std::sqrt(sum / double(jumps.size()));
        if (unrest_ < 0.03) {
            why_ = "the picture does not shift from frame to frame";
            if (++still_windows_ < 2) return;
            next_ = frame + 14400; // looked at again now and then: the player may turn a shifting TAA on
            return;
        }
        still_windows_ = 0;
        if (unrest_ < 0.12) { why_ = "the picture's movement is too even to be a sample shift"; useless(frame); return; }
        Found best;
        for (const auto& p : bytes) {
            for (size_t o = 0; o + 8 <= p.size; o += 4) {
                if (!moves(p, o) || !moves(p, o + 4)) continue;
                double kx, ky, fx, fy;
                if (!fit(p, o, jumps, [](const Jump& j) { return j.x; }, &kx, &fx) || !fit(p, o + 4, jumps, [](const Jump& j) { return j.y; }, &ky, &fy)) continue;
                if (fx < 0.75 || fy < 0.75) continue;
                Found f;
                f.place = p.place;
                f.offset = uint32_t(o);
                f.fit = 0.5 * (fx + fy);
                f.sign_x = kx < 0 ? -1 : 1;
                f.sign_y = ky < 0 ? -1 : 1;
                double nearest = 1e9;
                for (uint8_t u = 0; u < 3; ++u) {
                    const double d = std::fabs(std::log(std::fabs(kx) / unit_of(u, w_))) + std::fabs(std::log(std::fabs(ky) / unit_of(u, h_)));
                    if (d < nearest) { nearest = d; f.unit = u; }
                }
                if (nearest > 0.9 || !centre(p, f)) continue; // moves with the picture, but not by the right amount
                if (f.fit > best.fit + 1e-3) best = f;
            }
        }
        if (best.fit <= 0) { why_ = "no numbers of the game move as its picture does"; useless(frame); return; }
        useless_ = 0;
        const bool again = best.place == found_.place && best.offset == found_.offset && best.unit == found_.unit &&
                           best.sign_x == found_.sign_x && best.sign_y == found_.sign_y && found_.fit > 0;
        found_ = best;
        why_ = again ? "" : "two numbers of the game move as its picture does: measured once more";
        next_ = frame + 30;
        if (!again) return;
        proven_ = true;
        unread_ = still_run_ = 0;
        now_frame_ = 0;
        moves_.clear();
    }
    void useless(uint64_t frame) { if (++useless_ >= kUselessWindows) next_ = frame + 7200; }
    static float value(const Place& p, uint32_t k, size_t o) { float v; std::memcpy(&v, p.data[k].data() + o, 4); return v; }
    static bool moves(const Place& p, size_t o) // changes on most frames, and by believable amounts
    {
        uint32_t changed = 0, pairs = 0;
        float before = 0;
        bool have = false;
        for (uint32_t k = 0; k < kWindow; ++k) {
            if (!(p.have >> k & 1)) { have = false; continue; }
            const float v = value(p, k, o);
            if (!std::isfinite(v) || std::fabs(v) > 4.0f) return false;
            if (have) { ++pairs; if (v != before) ++changed; }
            before = v;
            have = true;
            if (pairs == 6 && !changed) return false;
        }
        return pairs >= 16 && changed * 2 >= pairs;
    }
    template<class J, class Axis>
    static bool fit(const Place& p, size_t o, const std::vector<J>& jumps, Axis axis, double* slope, double* likeness)
    {
        double sxx = 0, sxy = 0, syy = 0;
        uint32_t n = 0;
        for (const auto& j : jumps) {
            if ((p.have >> (j.k - 2) & 7) != 7) continue;
            const double d = double(value(p, j.k, o)) - 2.0 * double(value(p, j.k - 1, o)) + double(value(p, j.k - 2, o)), y = axis(j);
            sxx += d * d; sxy += d * y; syy += y * y;
            ++n;
        }
        if (n < 14 || !(sxx > 0) || !(syy > 0)) return false;
        *slope = sxy / sxx;
        *likeness = std::fabs(sxy) / std::sqrt(sxx * syy);
        return std::isfinite(*slope) && *slope != 0;
    }
    // The numbers' middle: a shift swings around the pixel's centre, or counts from its corner (0 to 1).
    bool centre(const Place& p, Found& f) const
    {
        const auto half = [&](size_t o, int sign, uint32_t size, double* out) {
            double lo = 1e9, hi = -1e9;
            for (uint32_t k = 0; k < kWindow; ++k)
                if (p.have >> k & 1) {
                    const double v = pixels_of(double(value(p, k, o)), f.unit, sign, size, 0);
                    lo = (std::min)(lo, v);
                    hi = (std::max)(hi, v);
                }
            const double middle = 0.5 * (lo + hi);
            if (hi - lo > 2.5) return false;
            *out = std::fabs(middle) < 0.25 ? 0.0 : std::fabs(std::fabs(middle) - 0.5) < 0.2 ? (middle > 0 ? 0.5 : -0.5) : 9.0;
            return *out < 1.0;
        };
        return half(f.offset, f.sign_x, w_, &f.half_x) && half(size_t(f.offset) + 4, f.sign_y, h_, &f.half_y);
    }

    uint64_t first_ = 0, next_ = 0;
    std::vector<Movement> moves_; // by frame of the window: from the frame before
    std::vector<Place> bytes_;
    Boxes last_{};
    uint64_t last_frame_ = 0;
    double last_ours_[2] = {0, 0};
    uint32_t seen_ = 0, windows_ = 0, still_windows_ = 0, useless_ = 0, w_ = 0, h_ = 0;
    double unrest_ = 0;
    Found found_{};
    bool proven_ = false;
    double x_ = 0, y_ = 0;
    uint64_t now_frame_ = 0;
    uint32_t unread_ = 0, still_run_ = 0;
    const char* why_ = "";
};

// The game's sample shift wherever it can be read: from its cameras first (exact, and known within a second), else from
// the numbers it hands its shaders. Both APIs ask only this.
//
// Not every picture tells it: a cutscene's camera comes from another buffer, another view is drawn first, a camera is learned
// again. DLAA let go of the game's temporal pass for such a picture shows as a jump: the game's own TAA has blended other
// pictures, and with a level its input is drawn in blocks. So what was known goes on for kHold pictures without a reading,
// unless what is read says that the shift has stopped.
class GameShift {
public:
    static constexpr uint32_t kHold = 24;  // pictures of the scene
    static constexpr uint32_t kMiddle = 4; // and as many of them on which even a guess is better than the game's own picture

    ShiftTracker cameras;
    GameNumbers numbers;

    // Once a frame with the scene in it, when both readers have had it. `whole`: every block the scene was drawn with at the
    // places followed was there to be read.
    void Settle(uint64_t frame, bool whole = false)
    {
        double x, y;
        settled_ = frame;
        whole_ = whole;
        if (live() && Current(frame, &x, &y)) {
            held_ = report();
            held_cameras_ = cameras.Proven();
            holding_ = true;
            unread_ = 0;
        } else if (holding_ && (++unread_ > kHold || stands())) holding_ = false;
    }
    // The shift the picture of `frame` was drawn with. `camera` (or nullptr): what the camera the motion is made with says.
    ShiftFrom Tell(uint64_t frame, const ShiftForecast& forecast, const double* camera, double out[2]) const
    {
        double foretold[2] = {0, 0};
        const bool known = forecast.Foretell(frame, foretold, kHold);
        if (Current(frame, &out[0], &out[1])) {
            if (!known || ShiftForecast::Apart(foretold, out[0], out[1]) <= ShiftForecast::kMiss) return ShiftFrom::Constants;
            // An odd reading. Where the scene's own camera was read and none of its blocks says what was foretold (that one
            // would have been taken), the game did draw this picture so: with the block of the picture before, for one.
            if (whole_ && frame == settled_ && FromCameras() && cameras.Itself()) return ShiftFrom::Constants;
            out[0] = foretold[0]; // else it is another camera's block, or an old one beside the right one that was missed
            out[1] = foretold[1];
            return ShiftFrom::Foretold;
        }
        out[0] = out[1] = 0;
        if (!holding_) return ShiftFrom::Unknown;
        if (known) { out[0] = foretold[0]; out[1] = foretold[1]; return ShiftFrom::Foretold; }
        if (camera) { out[0] = camera[0]; out[1] = camera[1]; return ShiftFrom::Camera; }
        return unread_ <= kMiddle && frame - settled_ <= kMiddle ? ShiftFrom::Middle : ShiftFrom::Unknown;
    }
    // Why `frame` was not told as Constants. `kept`: the bytes of every buffer drawn with at the places followed were there.
    Unread Why(uint64_t frame, bool kept = true) const
    {
        double x, y;
        if (Current(frame, &x, &y)) return Unread::Odd;
        return cameras.Another(frame) ? Unread::Another : kept ? Unread::NotSeen : Unread::NotKept;
    }

    // Known, now or until a moment ago.
    bool Proven() const { return holding_ || cameras.Proven() || numbers.Proven(); }
    bool FromCameras() const { return cameras.Proven() || (holding_ && held_cameras_); }
    ShiftTracker::Report GetReport() const
    {
        auto r = report();
        return r.state != ShiftTracker::State::Proven && holding_ ? held_ : r;
    }
    bool WantPlace(uint64_t place, uint64_t frame) const { return cameras.WantPlace(place, frame) || numbers.WantPlace(place, frame); }
    bool WantAny(uint64_t frame) const { return cameras.WantAny(frame) || numbers.WantAny(frame); }
    // Where more cameras than one may stand on a frame.
    bool FollowsCamera(uint64_t place) const { return cameras.Follows(place); }
    // Whether `frame` looks at every constant block the scene draws bind (otherwise only at the places in Followed).
    bool WantAll(uint64_t frame) const { return cameras.LearningFrame(frame) || numbers.Measuring(frame); }
    void Followed(std::vector<uint64_t>& out) const
    {
        out.clear();
        cameras.Followed(out);
        if (numbers.Proven() && std::find(out.begin(), out.end(), numbers.place()) == out.end()) out.push_back(numbers.place());
    }
    bool Current(uint64_t frame, double* x, double* y) const { return cameras.Current(frame, x, y) || (!FromCameras() && numbers.Current(frame, x, y)); }
    bool Live() const { return holding_ || live(); }
    // No shift was seen for the last few frames (see RouteLedger::Decide).
    bool Quiet() const { return FromCameras() ? cameras.Quiet() : numbers.Quiet(); }
    bool Stands() const { return stands(); }
    // Our own sample stays out of `frame`.
    bool WantQuiet(uint64_t frame) const { return cameras.WantQuiet() || numbers.Measuring(frame); }
    // At the end of `frame`, when it had the scene in it (a menu or a loading screen tells nothing, and however long it
    // lasts, nothing is forgotten for it). `pass_seen`: a pass blends the game's frames with an earlier result of its own.
    // `picture_pass`: one of them is proven to hold the game's picture (its pictures were compared), or to blend it in other
    // colours (RouteOne::recolours). Only then is the
    // shift measured on the pictures: those frames go without our own sample, and a game with no TAA of its own, which
    // may well keep a history for its exposure, reflections or fog, must never lose ours for that.
    void EndFrame(uint64_t frame, bool pass_seen, bool picture_pass)
    {
        cameras.Needed(pass_seen);
        numbers.Frame(frame, picture_pass && !FromCameras());
    }
    void Reset() { *this = GameShift{}; }

private:
    bool live() const { return cameras.Live() || (!cameras.Proven() && numbers.Live()); }
    bool stands() const { return cameras.Proven() ? cameras.Stands() : numbers.Stands(); }
    ShiftTracker::Report report() const
    {
        auto r = cameras.GetReport();
        if (r.state == ShiftTracker::State::Proven) return r;
        if (numbers.Proven()) {
            r.state = ShiftTracker::State::Proven;
            r.numbers = true;
            r.solo = false;
            r.live = numbers.Live();
            r.jittered_place = numbers.place();
            r.jittered_offset = numbers.offset();
            r.why = "";
        } else {
            r.still = numbers.Still();
            if (numbers.windows() && numbers.why()[0]) r.why = numbers.why();
        }
        return r;
    }

    ShiftTracker::Report held_;
    uint64_t settled_ = 0;
    uint32_t unread_ = 0;
    bool holding_ = false, held_cameras_ = false, whole_ = false;
};

// Once a frame, with the matrices its scene was drawn with (ShiftTracker::Frame) and after GameNumbers::Constants: the shift
// is read and the forecast told of it. `whole`: see GameShift::Settle.
inline void ReadShift(GameShift& shift, ShiftForecast& forecast, uint64_t frame, const std::vector<MatrixSpot>& spots, uint32_t w, uint32_t h,
                      bool ours_in_matrix, double ours_x, double ours_y, bool whole)
{
    double s[2];
    const bool foretold = forecast.Foretell(frame, s, GameShift::kHold);
    shift.cameras.Frame(frame, spots, w, h, ours_in_matrix, ours_x, ours_y, foretold ? s : nullptr);
    shift.Settle(frame, whole);
    if (shift.Current(frame, &s[0], &s[1])) forecast.Seen(frame, s[0], s[1]);
}
// The shift the picture of `frame` was drawn with, as the hand-over tells it. `camera` (or nullptr) is the one the motion is
// made with, `ours` our own sample in it: it is compared with what is read, and once it is known to hold the shift it can
// stand in for a frame that does not tell it. `in_camera`: the part of the game's shift that camera's matrix holds itself,
// which is another one where it was read from another picture's block.
// `of_this_picture` false: the camera is one kept from a picture before. What it holds is still told, but it says nothing
// about this picture's shift, and is not compared with it.
inline ShiftFrom TellShift(const GameShift& shift, const ShiftForecast& forecast, CameraShiftCheck& check, uint64_t frame,
                           const Mat* camera, const double ours[2], uint32_t w, uint32_t h, double out[2], double in_camera[2], bool of_this_picture = true)
{
    double held[2];
    const bool holds = camera && check.Read(*camera, w, h, held);
    if (holds) for (int k = 0; k < 2; ++k) held[k] -= ours[k];
    const ShiftFrom from = shift.Tell(frame, forecast, holds && of_this_picture ? held : nullptr, out);
    for (int k = 0; k < 2; ++k) in_camera[k] = holds ? held[k] : out[k];
    if (camera && of_this_picture && from == ShiftFrom::Constants) check.Add(*camera, out[0] + ours[0], out[1] + ours[1], w, h);
    return from;
}

// Whether the camera's matrix holds the game's shift takes a few pictures to tell. Until then its motion could be a shift out
// of step: the pictures are measured instead. (In the pass's place such a picture is refused.)
inline bool MeasuredUntilTold(bool in_pass_place, bool camera, bool shift_known, bool game_shifts, CameraShiftCheck::Holds holds)
{
    return !in_pass_place && camera && shift_known && game_shifts && holds == CameraShiftCheck::Holds::Unknown;
}

} // namespace na::taa
