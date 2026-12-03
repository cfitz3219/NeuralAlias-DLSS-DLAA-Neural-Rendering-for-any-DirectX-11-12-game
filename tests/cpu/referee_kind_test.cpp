// Referee: what kind of frames a game shows (core/referee_kind.hpp), on stand-ins for kinds of game that
// have not been run yet. Each stand-in is described by its frames only: no game is named anywhere.
#include "test_support.hpp"
#include "core/referee_kind.hpp"
#include <functional>
using namespace na::referee;
namespace {
struct Frame {
    std::vector<float> data = std::vector<float>(kResultFloats, 0.f);
    SampleScore score;
    float* in() { return data.data() + BlockOffset(kThumbInput); }
    float* screen() { return data.data() + BlockOffset(kThumbScreen); }
    float* point(uint32_t i, uint32_t j) { return data.data() + BlockOffset(kPoints) + (j * kGridW + i) * kPointValues; }
};
// A textured daylight picture that slides by `shift` cells; value in log2 luminance.
float Scene(uint32_t x, uint32_t y, int shift) { return -4.f + float(((x + uint32_t(shift)) * 7 + y * 13) % 23) * .12f; }
// length(i, j): the vector length at a motion point, pixels.
Frame Make(const std::function<float(uint32_t, uint32_t)>& input, const std::function<float(uint32_t, uint32_t)>& screen,
           const std::function<float(float, float)>& length, uint32_t explained_of_100 = 95)
{
    Frame f;
    for (uint32_t y = 0; y < kThumbH; ++y)
        for (uint32_t x = 0; x < kThumbW; ++x) { f.in()[y * kThumbW + x] = input(x, y); f.screen()[y * kThumbW + x] = screen(x, y); }
    uint32_t moving = 0;
    for (uint32_t j = 0; j < kGridH; ++j)
        for (uint32_t i = 0; i < kGridW; ++i) {
            float* p = f.point(i, j);
            for (uint32_t k = 0; k < kPointValues; ++k) p[k] = 0;
            p[kContrast] = .2f;
            const float dx = (float(i) + .5f) / kGridW - .5f, dy = ((float(j) + .5f) / kGridH - .5f) * float(kGridH) / float(kGridW);
            p[kLength] = length(dx * 2, dy * 2);
            if (p[kLength] > .5f) ++moving;
        }
    f.score.moving = moving;
    f.score.explained = moving * explained_of_100 / 100;
    return f;
}
float Pan(float, float) { return 6.f; }
float Still(float, float) { return 0.f; }
// Runs `windows` windows of `per` samples; make(k) gives sample k.
uint32_t Run(FrameKind& kind, unsigned windows, const std::function<Frame(unsigned)>& make, uint32_t w = 2560, uint32_t h = 1440, unsigned per = 6)
{
    unsigned k = 0;
    for (unsigned i = 0; i < windows; ++i) {
        for (unsigned s = 0; s < per; ++s, ++k) { Frame f = make(k); kind.Add(f.data.data(), true, true, w, h, f.score); }
        kind.Close();
    }
    return kind.Traits();
}
} // namespace

int main() { return test::run({
    {"an ordinary daylight scene under a panning camera has no traits", [] {
        FrameKind kind;
        const uint32_t t = Run(kind, 6, [](unsigned k) {
            auto pic = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k)); };
            return Make(pic, pic, Pan);
        });
        CHECK(t == 0);
        char line[512]; kind.Format(line, sizeof line);
        CHECK(std::string(line).find("traits=\"ordinary\"") != std::string::npos);
    }},
    {"a night or space picture is told as dark, and black is not taken for bars", [] {
        FrameKind kind;
        const uint32_t t = Run(kind, 4, [](unsigned k) {
            // A few lit things on black that move.
            auto pic = [k](uint32_t x, uint32_t y) { return ((x + k) % 16 < 3 && y % 12 < 3) ? -3.f : -13.f; };
            return Make(pic, pic, Pan);
        });
        CHECK((t & Bit(Trait::Dark)) && !(t & Bit(Trait::Bars)));
    }},
    {"a game that is mostly interface is told as interface: the screen keeps its panels while the 3D picture moves", [] {
        FrameKind kind;
        const uint32_t t = Run(kind, 4, [](unsigned k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            // Panels cover everything but a window in the middle.
            auto screen = [k](uint32_t x, uint32_t y) {
                const bool window = x > 44 && x < 84 && y > 20 && y < 52;
                return window ? Scene(x, y, int(k) * 3) : -2.f + float((x / 9 + y / 7) % 3) * .5f;
            };
            return Make(in, screen, Pan);
        });
        CHECK(t & Bit(Trait::Interface));
        // An ordinary HUD (a strip along the bottom) is not "mostly interface".
        FrameKind hud;
        const uint32_t u = Run(hud, 4, [](unsigned k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            auto screen = [k](uint32_t x, uint32_t y) { return y > 62 ? -2.f : Scene(x, y, int(k) * 3); };
            return Make(in, screen, Pan);
        });
        CHECK(!(u & Bit(Trait::Interface)));
    }},
    {"mostly interface: the picture is compared outside the screen's own cells, and a wrong image still fails there", [] {
        // Panels cover everything but a window in the middle; the 3D picture slides under them.
        const auto window = [](uint32_t x, uint32_t y) { return x > 44 && x < 84 && y > 20 && y < 52; };
        const auto panel = [](uint32_t x, uint32_t y) { return -2.f + float((x * 5 + y * 3) % 7) * .3f; }; // text-like detail
        FrameKind kind;
        Frame last;
        for (unsigned k = 0; k < 8; ++k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            auto screen = [&, k](uint32_t x, uint32_t y) { return window(x, y) ? Scene(x, y, int(k) * 3) : panel(x, y); };
            last = Make(in, screen, Pan);
            kind.Add(last.data.data(), true, true, 2560, 1440, last.score);
        }
        // The map: most of the panel cells, none of the window's.
        const uint32_t panel_cells = kThumbFloats - 39 * 31;
        CHECK(kind.OwnCellCount() > panel_cells * 8 / 10 && kind.OwnCellCount() <= panel_cells);
        for (uint32_t y = 22; y < 51; ++y) for (uint32_t x = 46; x < 83; ++x) CHECK(!kind.OwnCells()[y * kThumbW + x]);
        // The whole screen says "does not look like the screen" of the right image; outside the panels it matches.
        const Sample sample{last.data.data(), true, false, false, 0.f, nullptr};
        const float whole = Score(sample).picture;
        const float outside = kind.PictureOutsideOwnCells(last.data.data());
        CHECK(std::isfinite(whole) && whole < Params().picture_match);
        CHECK(outside > .95f);
        // A wrong image under the same panels (another layer: unrelated detail) fails outside them as well.
        Frame wrong = last;
        for (uint32_t y = 0; y < kThumbH; ++y) for (uint32_t x = 0; x < kThumbW; ++x) wrong.in()[y * kThumbW + x] = -3.f + float((x * 3 + y * 11) % 5) * .4f;
        CHECK(kind.PictureOutsideOwnCells(wrong.data.data()) < Params().picture_partial);
        // The panels close (the screen shows the scene everywhere): the cells are given back at once.
        Frame open = Make([](uint32_t x, uint32_t y) { return Scene(x, y, 40); }, [](uint32_t x, uint32_t y) { return Scene(x, y, 40); }, Pan);
        kind.Add(open.data.data(), true, true, 2560, 1440, open.score);
        CHECK(kind.OwnCellCount() < panel_cells / 20);
        // Before two screens were seen there is no map, and no answer.
        FrameKind fresh;
        CHECK(fresh.OwnCells().empty() && !std::isfinite(fresh.PictureOutsideOwnCells(last.data.data())));
        const auto n = kind.Windows();
        kind.ForgetScreen();
        CHECK(kind.Windows() == n && kind.OwnCells().empty() && !kind.Has(Trait::Interface));
        kind.Add(last.data.data(), true, true, 2560, 1440, last.score);
        CHECK(kind.OwnCells().empty()); // the first image from the replacement chain has no predecessor
    }},
    {"invalid screen pixels cannot testify that the interface stayed still", [] {
        FrameKind kind;
        for (unsigned w = 0; w <= FrameKind::kRaise; ++w) {
            for (unsigned i = 0; i < 8; ++i) {
                const auto frame = Make([i](uint32_t, uint32_t) { return i % 2 ? .25f : 0.f; },
                                        [](uint32_t, uint32_t) { return std::numeric_limits<float>::quiet_NaN(); }, Pan);
                kind.Add(frame.data.data(), true, false, 2560, 1440, frame.score);
            }
            kind.Close();
        }
        CHECK(!kind.Has(Trait::Interface) && kind.OwnCellCount() == 0);
        CHECK(kind.Last().value[unsigned(Trait::Interface)] < 0.f);
    }},
    {"cutscene bars drawn over the picture: the picture is compared between the bars", [] {
        // Bars over a full picture, about an eighth of the height each (a 2.39:1 cutscene on a 16:9 screen).
        // Under them the game goes on drawing, so the cells are the screen's own.
        const uint32_t bar = kThumbH / 8;
        const auto in_bar = [bar](uint32_t y) { return y < bar || y >= kThumbH - bar; };
        FrameKind kind;
        Frame last;
        for (unsigned k = 0; k < 8; ++k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            auto screen = [&, k](uint32_t x, uint32_t y) { return in_bar(y) ? -12.f : Scene(x, y, int(k) * 3); };
            last = Make(in, screen, Pan);
            kind.Add(last.data.data(), true, true, 2560, 1440, last.score);
        }
        const uint32_t bar_cells = 2 * bar * kThumbW;
        CHECK(kind.OwnCellCount() > bar_cells * 8 / 10 && kind.OwnCellCount() <= bar_cells);
        CHECK(kind.ComparesOutsideOwnCells()); // under a quarter of the screen, and still compared between the bars
        CHECK(kind.PictureOutsideOwnCells(last.data.data()) > .95f);
        // The whole screen, bars included, agrees less well with the same right image (0.61 on this stand-in).
        CHECK(Score(Sample{last.data.data(), true, false, false, 0.f, nullptr}).picture < .8f);
        // A small HUD is not worth a map: the whole screen is compared, as before.
        FrameKind hud;
        for (unsigned k = 0; k < 8; ++k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            auto screen = [k](uint32_t x, uint32_t y) { return y > 68 && x < 30 ? -2.f + float((x * 5 + y * 3) % 7) * .3f : Scene(x, y, int(k) * 3); };
            Frame f = Make(in, screen, Pan);
            hud.Add(f.data.data(), true, true, 2560, 1440, f.score);
        }
        CHECK(hud.OwnCellCount() > 0 && !hud.ComparesOutsideOwnCells());
    }},
    {"a clipped sky and black bars hide what is under them without being interface", [] {
        // The top third of the screen is clipped to white while the input under it keeps changing (clouds in HDR).
        FrameKind sky;
        const uint32_t t = Run(sky, 4, [](unsigned k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            auto screen = [k](uint32_t x, uint32_t y) { return y < 40 ? 0.f : Scene(x, y, int(k) * 3); };
            return Make(in, screen, Pan);
        });
        CHECK(!(t & Bit(Trait::Interface)) && sky.Last().value[unsigned(Trait::Interface)] < .05f);
        // The same area drawn as a panel with something on it is interface.
        FrameKind panel;
        const uint32_t u = Run(panel, 4, [](unsigned k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 3); };
            auto screen = [k](uint32_t x, uint32_t y) { return y < 40 ? -2.f + float((x * 5 + y * 3) % 7) * .3f : Scene(x, y, int(k) * 3); };
            return Make(in, screen, Pan);
        });
        CHECK((u & Bit(Trait::Interface)) && panel.Last().value[unsigned(Trait::Interface)] > .45f);
        // Either way the cells are the screen's own for the picture comparison.
        CHECK(sky.OwnCellCount() > kThumbW * 36 && panel.OwnCellCount() > kThumbW * 36);
    }},
    {"racing and flying: motion that grows from the middle outward is told as rush, a pan is not", [] {
        FrameKind kind;
        const uint32_t t = Run(kind, 4, [](unsigned k) {
            auto pic = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k) * 5); };
            return Make(pic, pic, [](float dx, float dy) { return 1.f + 40.f * std::sqrt(dx * dx + dy * dy); });
        });
        CHECK(t & Bit(Trait::Rush));
        CHECK(kind.Last().motion_px > 10.f);
    }},
    {"a picture that does not fill the screen, and a cutscene with bands inside the picture, are told as bars", [] {
        FrameKind kind;
        const uint32_t t = Run(kind, 4, [](unsigned k) {
            auto in = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k)); };
            auto screen = [k](uint32_t x, uint32_t y) { return x < 16 || x >= kThumbW - 16 ? -13.3f : Scene(x, y, int(k)); };
            return Make(in, screen, Pan);
        });
        CHECK(t & Bit(Trait::Bars));
        CHECK(kind.Last().bars_screen > .2f && kind.Last().bars_picture == 0.f);
        FrameKind cut;
        const uint32_t u = Run(cut, 4, [](unsigned k) {
            auto pic = [k](uint32_t x, uint32_t y) { return y < 9 || y >= kThumbH - 9 ? -13.3f : Scene(x, y, int(k)); };
            return Make(pic, pic, Pan);
        });
        CHECK((u & Bit(Trait::Bars)) && cut.Last().bars_picture > .2f);
    }},
    {"dynamic resolution: an input size that keeps changing by itself is told; one change by the player is not", [] {
        FrameKind kind; unsigned k = 0;
        auto frame = [&k] { auto pic = [&k](uint32_t x, uint32_t y) { return Scene(x, y, int(k)); }; return Make(pic, pic, Pan); };
        for (unsigned w = 0; w < 3; ++w) {
            for (unsigned s = 0; s < 6; ++s, ++k) { Frame f = frame(); kind.Add(f.data.data(), true, true, s % 2 ? 2560 : 2304, s % 2 ? 1440 : 1296, f.score); }
            kind.Close();
        }
        CHECK(kind.Has(Trait::SizeMoves));
        FrameKind once;
        for (unsigned w = 0; w < 4; ++w) {
            for (unsigned s = 0; s < 6; ++s, ++k) { Frame f = frame(); once.Add(f.data.data(), true, true, w < 2 ? 2560 : 1707, w < 2 ? 1440 : 960, f.score); }
            once.Close();
        }
        CHECK(!once.Has(Trait::SizeMoves));
    }},
    {"a trait is raised after two windows and dropped only after three windows below the lower mark", [] {
        FrameKind kind;
        auto dark = [](unsigned k) { auto pic = [k](uint32_t x, uint32_t y) { return ((x + k) % 16 < 3 && y % 12 < 3) ? -3.f : -13.f; }; return Make(pic, pic, Pan); };
        auto day = [](unsigned k) { auto pic = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k)); }; return Make(pic, pic, Pan); };
        CHECK(!(Run(kind, 1, dark) & Bit(Trait::Dark)));
        CHECK(Run(kind, 1, dark) & Bit(Trait::Dark));
        // Walking into a lit room for two windows and back out does not flip it.
        CHECK(Run(kind, 2, day) & Bit(Trait::Dark));
        CHECK(Run(kind, 1, dark) & Bit(Trait::Dark));
        CHECK(Run(kind, 2, day) & Bit(Trait::Dark));
        CHECK(!(Run(kind, 1, day) & Bit(Trait::Dark)));
    }},
    {"a still camera says nothing about interface or rush, and motion the vectors miss is told as unexplained", [] {
        FrameKind kind;
        const uint32_t t = Run(kind, 4, [](unsigned) {
            auto pic = [](uint32_t x, uint32_t y) { return Scene(x, y, 0); };
            return Make(pic, pic, Still);
        });
        CHECK(t == 0 && kind.Last().value[unsigned(Trait::Interface)] < 0);
        FrameKind missed;
        const uint32_t u = Run(missed, 4, [](unsigned k) {
            auto pic = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k)); };
            return Make(pic, pic, Pan, 30);
        });
        CHECK(u & Bit(Trait::Unexplained));
    }},
    {"launch memory: remembered traits hold from the first frame and are dropped when no longer true", [] {
        FrameKind kind;
        kind.Seed(Bit(Trait::Dark) | Bit(Trait::Rush));
        CHECK(kind.Has(Trait::Dark) && kind.Has(Trait::Rush));
        auto day = [](unsigned k) { auto pic = [k](uint32_t x, uint32_t y) { return Scene(x, y, int(k)); }; return Make(pic, pic, Pan); };
        CHECK(Run(kind, 2, day) == (Bit(Trait::Dark) | Bit(Trait::Rush)));
        CHECK(Run(kind, 1, day) == 0);
        // A hint after measuring has begun changes nothing.
        kind.Seed(Bit(Trait::Bars));
        CHECK(kind.Traits() == 0);
    }},
}); }
