// The Referee's promises, checked with made-up pictures and made-up measurements: a scene that
// looks like the screen scores as a match and an unrelated layer does not; motion vectors that
// predict the frame pass and reversed or wrong-length ones fail; the jitter sense DLSS was told
// is the one that wins. This is the brain that decides what DLSS gets fed, so its verdicts must
// not drift when unrelated code changes.
#include "check.hpp"
#include "core/referee.hpp"

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

using namespace na::referee;

namespace {

// A deterministic, textured pattern in log-luminance units. Different seeds are unrelated
// pictures (a scene vs a shadow map); the same seed is the same picture.
float pattern(uint32_t x, uint32_t y, uint32_t seed)
{
    uint32_t h = x * 2654435761u ^ y * 2246822519u ^ seed * 3266489917u;
    h ^= h >> 13;
    h *= 1274126177u;
    h ^= h >> 16;
    return -4.f + 4.f * float(h & 0xffffu) / 65535.f;
}

std::vector<float> thumb(uint32_t seed, float offset = 0.f)
{
    std::vector<float> out(kThumbFloats);
    for (uint32_t y = 0; y < kThumbH; ++y)
        for (uint32_t x = 0; x < kThumbW; ++x) out[y * kThumbW + x] = pattern(x, y, seed) + offset;
    return out;
}

// One sample whose thumbnails are filled from the given seeds; everything else stays zero
// (unmeasured), which Score must treat as "no evidence", never as evidence either way.
struct SampleData {
    std::vector<float> data = std::vector<float>(kResultFloats, 0.f);
    void set_thumb(Block block, const std::vector<float>& values)
    {
        float* dst = data.data() + BlockOffset(block);
        for (uint32_t i = 0; i < kThumbFloats; ++i) dst[i] = values[i];
    }
    // Every motion point measured the same way: errors for standing still, following the
    // vector, and the jitter placements, plus contrast and vector length.
    void set_points(float still, float follows, float reverse, float none, float half, float twice)
    {
        float* pts = data.data() + BlockOffset(kPoints);
        for (uint32_t i = 0; i < kGridW * kGridH; ++i) {
            float* p = pts + i * kPointValues;
            p[kStill] = still;
            p[kVector] = none;
            p[kFollows] = follows;
            p[kReverse] = reverse;
            p[kHalf] = half;
            p[kTwice] = twice;
            p[kContrast] = 0.2f;
            p[kLength] = 4.f;
            p[kStillStructure] = 0.f;
            p[kDepartedHighlights] = 0.f;
            p[kRetainedHighlights] = 0.f;
        }
    }
};

Verdicts judge_one(const SampleData& sd, bool screen, bool motion, float jitter_change = 0.f)
{
    Sample s;
    s.data = sd.data.data();
    s.have_screen = screen;
    s.have_motion = motion;
    s.jitter_change = jitter_change;
    Window w;
    w.Add(Score(s));
    return Judge(w);
}

} // namespace

int main()
{
    // Edge correlation: the picture question in miniature.
    {
        const std::vector<float> scene = thumb(1);
        const std::vector<float> brighter = thumb(1, 1.5f); // same edges, tone-mapped brighter
        const std::vector<float> unrelated = thumb(2);
        const std::vector<float> flat(kThumbFloats, -2.f);
        NA_CHECK("the same picture, brighter, still matches (edges, not brightness)",
                 EdgeCorrelation(scene.data(), brighter.data(), kThumbW, kThumbH) > 0.99f);
        NA_CHECK("an unrelated layer does not match the screen",
                 std::fabs(EdgeCorrelation(scene.data(), unrelated.data(), kThumbW, kThumbH)) < 0.2f);
        NA_CHECK("a flat layer gives no verdict rather than a false match",
                 !std::isfinite(EdgeCorrelation(flat.data(), scene.data(), kThumbW, kThumbH)));
        NA_CHECK("a flat image has no edge energy", EdgeEnergy(flat.data(), kThumbW, kThumbH) == 0.f);
        NA_CHECK("a textured image has edge energy", EdgeEnergy(scene.data(), kThumbW, kThumbH) > 0.05f);
    }

    // The picture verdict end to end.
    {
        SampleData sd;
        sd.set_thumb(kThumbInput, thumb(1));
        sd.set_thumb(kThumbOutput, thumb(1));
        sd.set_thumb(kThumbScreen, thumb(1, 0.7f));
        NA_CHECK("a scene that looks like the screen passes the picture question",
                 judge_one(sd, true, false).picture == Verdict::Pass);

        sd.set_thumb(kThumbScreen, thumb(2));
        NA_CHECK("a scene that does not look like the screen fails the picture question",
                 judge_one(sd, true, false).picture == Verdict::Fail);

        // A black scene under a black screen (a fade, a loading screen) is neither a match nor
        // a mismatch; it must not be scored as "does not look like the screen".
        sd.set_thumb(kThumbInput, std::vector<float>(kThumbFloats, -9.f));
        sd.set_thumb(kThumbOutput, std::vector<float>(kThumbFloats, -9.f));
        sd.set_thumb(kThumbScreen, std::vector<float>(kThumbFloats, -9.f));
        NA_CHECK("black on black is not judged a mismatch",
                 judge_one(sd, true, false).picture == Verdict::NotMeasured);
    }

    // Motion and jitter verdicts from measured points.
    {
        SampleData sd;
        // Vectors predict the frame well; the told jitter placement explains it best.
        sd.set_points(0.50f, 0.05f, 0.50f, 0.40f, 0.30f, 0.30f);
        const Verdicts v = judge_one(sd, false, true, 0.5f);
        NA_CHECK("motion vectors that predict the frame pass", v.motion == Verdict::Pass);
        NA_CHECK("the picture shifting by the told jitter passes", v.jitter == Verdict::Pass);
    }
    {
        SampleData sd;
        // The reversed jitter placement explains the frame; the told one does not.
        sd.set_points(0.50f, 0.50f, 0.05f, 0.40f, 0.30f, 0.30f);
        NA_CHECK("jitter in the opposite sense fails the jitter question",
                 judge_one(sd, false, true, 0.5f).jitter == Verdict::Fail);
    }
    {
        SampleData sd;
        // Half-length vectors predict clearly better: the real vectors are twice the motion.
        sd.set_points(1.00f, 0.40f, 0.50f, 0.45f, 0.05f, 0.60f);
        NA_CHECK("vectors twice the real motion fail the motion question",
                 judge_one(sd, false, true, 0.5f).motion == Verdict::Fail);
    }
    {
        SampleData sd;
        // Nothing predicts better than standing still.
        sd.set_points(0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f);
        NA_CHECK("vectors no better than standing still fail the motion question",
                 judge_one(sd, false, true, 0.5f).motion == Verdict::Fail);
    }
    {
        SampleData sd;
        sd.set_points(0.50f, 0.05f, 0.50f, 0.40f, 0.30f, 0.30f);
        NA_CHECK("with no pair of frames, motion is not measured rather than passed",
                 judge_one(sd, false, false).motion == Verdict::NotMeasured);
    }

    // The CPU reference sampler itself: a picture that moved 4 pixels right, with vectors
    // pointing back to where each point was, must be predicted almost exactly — and the same
    // picture with reversed vectors must not be. This pins the sign convention every route
    // relies on; flipping it anywhere would smear every game at once.
    {
        const uint32_t w = 384, h = 216;
        auto picture = [w, h](int shift) {
            Image im;
            im.w = w;
            im.h = h;
            im.v.resize(size_t(w) * h);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const float px = float(int(x) - shift), py = float(y);
                    im.v[size_t(y) * w + x] =
                        0.55f + 0.30f * std::sin(px * 0.11f) * std::cos(py * 0.07f) +
                        0.15f * std::sin((px + py) * 0.045f);
                }
            return im;
        };
        const Image previous = picture(0);
        const Image current = picture(4); // the scene moved 4 pixels right

        auto mean_errors = [&](float vx) {
            std::vector<float> motion(size_t(w) * h * 2);
            for (size_t i = 0; i < size_t(w) * h; ++i) {
                motion[i * 2] = vx;
                motion[i * 2 + 1] = 0.f;
            }
            MotionInputs in;
            in.current = &current;
            in.previous = &previous;
            in.motion = &motion;
            in.motion_w = w;
            in.motion_h = h;
            std::vector<float> points(kPointFloats, -1.f);
            SamplePoints(in, points.data());
            double still = 0, follows = 0;
            uint32_t n = 0;
            for (uint32_t i = 0; i < kGridW * kGridH; ++i) {
                const float* p = points.data() + i * kPointValues;
                if (p[kStill] < 0) continue;
                still += p[kStill];
                follows += p[kFollows];
                ++n;
            }
            return std::pair<double, double>{n ? still / n : 0.0, n ? follows / n : 1.0};
        };

        const auto correct = mean_errors(-4.f); // current-to-previous: back 4 pixels
        NA_CHECK("correctly signed motion predicts a moved picture almost exactly",
                 correct.second < 0.05 * correct.first);
        const auto reversed = mean_errors(4.f);
        NA_CHECK("reversed motion does not predict a moved picture",
                 reversed.second > 0.8 * reversed.first);
    }

    // Black-on-black detection used by the picture question.
    {
        const std::vector<float> dark(kThumbFloats, -9.f);
        const std::vector<float> bright(kThumbFloats, -1.f);
        NA_CHECK("a dark scene under a dark screen is black on both", BlackOnBoth(dark.data(), dark.data()));
        NA_CHECK("a dark scene under a bright screen is not black on both",
                 !BlackOnBoth(dark.data(), bright.data()));
    }

    return na::test::summary("referee");
}
