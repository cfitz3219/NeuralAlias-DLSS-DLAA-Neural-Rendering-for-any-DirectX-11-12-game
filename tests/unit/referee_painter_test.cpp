// The Referee's "who painted this?" question (core/referee_painter.hpp): passes in draw order, and on a few
// lines of the scene picture which pass changed each pixel and which changed it last, by distance.
#include "test_support.hpp"
#include "core/referee_painter.hpp"
using namespace na::referee::painter;
namespace {
PassKey Scene(bool on_sample, bool mesh = true)
{
    PassKey k;
    k.target = 1; k.depth = 2; k.target_kind = Target::SceneColour; k.depth_kind = Depth::Scene;
    k.depth_test = mesh; k.mesh = mesh; k.on_sample = on_sample; k.sample_live = true;
    return k;
}
PassKey Elsewhere()
{
    PassKey k;
    k.target = 7; k.depth = 8; k.target_kind = Target::Other; k.depth_kind = Depth::Other; k.mesh = true; k.depth_test = true;
    return k;
}
} // namespace

int main()
{
    return test::run({
        {"draws with the same targets and state are one pass; a change begins the next", [] {
            Recorder r;
            r.Begin();
            Step s = r.Note(Scene(true), 300);
            CHECK(s.keep && s.slot == 0); // the picture before the scene's first pass
            CHECK(!r.Note(Scene(true), 600).keep);
            s = r.Note(Elsewhere(), 900); // closes the scene pass: its picture is kept
            CHECK(s.keep && s.slot == 1);
            CHECK(!r.Note(Scene(false, false), 3).keep); // closing a pass into another picture keeps nothing
            s = r.End();
            CHECK(s.keep && s.slot == 2);
            CHECK(r.Passes().size() == 3 && r.Slots() == 3);
            CHECK(r.Passes()[0].draws == 2 && r.Passes()[0].vertices == 900 && r.Passes()[0].slot == 1);
            CHECK(r.Passes()[1].slot == -1 && r.Passes()[2].slot == 2);
        }},
        {"a pass keeps the pictures it reads, each once", [] {
            Recorder r;
            r.Begin();
            r.Note(Scene(false, false), 3);
            r.AddRead({7, 960, 540, false});
            r.AddRead({7, 960, 540, false});
            r.AddRead({2, 1920, 1080, true});
            CHECK(r.Passes()[0].n_reads == 2 && r.Passes()[0].reads[1].depth);
        }},
        {"the far pixels are named with the pass that painted them last", [] {
            // Width 4. Pass 0 (on the sample) paints everything; pass 1 (a full-screen pass on the game's grid)
            // repaints only the two far pixels of each line.
            Recorder r;
            r.Begin();
            r.Note(Scene(true), 300);
            r.Note(Scene(false, false), 3);
            r.End();
            const unsigned width = 4, bpp = 4, slots = r.Slots();
            CHECK(slots == 3);
            std::vector<uint8_t> lines(size_t(slots) * kRows * width * bpp, 0);
            const auto px = [&](unsigned slot, unsigned row, unsigned x) { return lines.data() + ((size_t(slot) * kRows + row) * width + x) * bpp; };
            for (unsigned row = 0; row < kRows; ++row)
                for (unsigned x = 0; x < width; ++x) {
                    px(1, row, x)[0] = 10;
                    px(2, row, x)[0] = x < 2 ? 99 : 10;
                }
            std::vector<float> depth(kRows * width);
            for (unsigned row = 0; row < kRows; ++row)
                for (unsigned x = 0; x < width; ++x) depth[row * width + x] = x < 2 ? .002f : .2f; // reversed depth: small is far
            const Report rep = Analyse(r.Passes(), lines.data(), slots, width, bpp, depth.data());
            CHECK(rep.reversed && rep.depth_known);
            CHECK(rep.band_pixels[1] == 2 * kRows && rep.band_pixels[4] == 2 * kRows);
            CHECK(rep.shares[0].painted[1] == 2 * kRows && rep.shares[0].painted[4] == 2 * kRows);
            CHECK(rep.shares[0].last[1] == 0 && rep.shares[0].last[4] == 2 * kRows);
            CHECK(rep.shares[1].painted[1] == 2 * kRows && rep.shares[1].last[1] == 2 * kRows && rep.shares[1].painted[4] == 0);
        }},
        {"depth that runs the usual way gives the same bands", [] {
            CHECK(Band(.998f, false) == 1 && Band(.8f, false) == 4 && Band(1.f, false) == 0);
            CHECK(Band(0.f, true) == 0 && Band(.005f, true) == 2 && Band(.02f, true) == 3);
            const float usual[4] = {.99f, .999f, 1.f, .7f};
            CHECK(!Reversed(usual, 4));
        }},
        {"more passes than can be described are counted into the last one", [] {
            Recorder r;
            r.Begin();
            for (unsigned i = 0; i < kMaxPasses + 5; ++i) {
                PassKey k = Elsewhere();
                k.target = 100 + i;
                r.Note(k, 10);
            }
            CHECK(r.Passes().size() == kMaxPasses && r.Overflow());
        }},
    });
}
