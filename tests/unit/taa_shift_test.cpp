// The game's own sample shift read from its cameras (core/temporal_aa.hpp ShiftTracker): a camera without an unjittered
// copy, once proven, goes on being read while other cameras of the frame come and go. One lost picture is one picture
// with the game's TAA between two of DLAA's, which is seen as a flicker.
#include "test_support.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_aa_pictures.hpp"
#include "core/temporal_aa_blocks.hpp"
#include <memory>
#include <cmath>
#include <random>
#include <vector>
using namespace na::taa;
namespace {
constexpr uint32_t kW = 2560, kH = 1440;
Mat Mul(const Mat& a, const Mat& b)
{
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
    return r;
}
// Column vectors; the picture moved by (x, y) pixels.
Mat Camera(double fov, double zn, double zf, double x, double y)
{
    Mat p{};
    const double f = 1 / std::tan(fov / 2);
    p[0] = f * double(kH) / kW;
    p[5] = f;
    p[2] = 2 * x / kW;
    p[6] = -2 * y / kH;
    p[10] = zn / (zf - zn);
    p[11] = zf * zn / (zf - zn);
    p[14] = 1;
    return p;
}
Mat View(uint64_t frame)
{
    const double a = 0.013 * double(frame), c = std::cos(a), s = std::sin(a);
    return {c, 0, s, 3 - 0.02 * double(frame), 0, 1, 0, 1.7, -s, 0, c, 5, 0, 0, 0, 1};
}
double Radical(uint32_t i, uint32_t base)
{
    double f = 1, r = 0;
    for (; i; i /= base) { f /= base; r += f * (i % base); }
    return r;
}
void Put(std::vector<uint8_t>& bytes, size_t at, const Mat& m)
{
    float f[16];
    for (int i = 0; i < 16; ++i) f[i] = float(m[i]);
    std::memcpy(bytes.data() + at, f, sizeof f);
}
} // namespace
int main()
{
    return test::run({
        {"a proven camera is read on every picture while other cameras come and go", [] {
            ShiftTracker t;
            int read = 0, wrong = 0;
            for (uint64_t fr = 1; fr < 900; ++fr) {
                const uint32_t i = uint32_t(fr % 8) + 1;
                const double jx = Radical(i, 2) - 0.5, jy = Radical(i, 3) - 0.5;
                std::vector<uint8_t> main(256), other(256);
                Put(main, 64, Mul(Camera(1.0, 0.1, 5000, jx, jy), View(fr)));
                // Two of one other camera, a sample's size apart, in another buffer every few pictures: never told.
                Put(other, 0, Mul(Camera(0.7, 0.3, 900, 0.3, 0.2), View(fr + 500)));
                Put(other, 128, Mul(Camera(0.7, 0.3, 900, -0.2, 0.4), View(fr + 500)));
                std::vector<MatrixSpot> spots;
                FindSpots(main.data(), main.size(), 42, spots);
                if (fr > 300) FindSpots(other.data(), other.size(), 1000 + fr / 6, spots);
                t.Frame(fr, spots, kW, kH, false);
                double x = 0, y = 0;
                if (!t.Current(fr, &x, &y)) continue;
                read += fr > 300;
                wrong += std::fabs(x - jx) > 2e-3 || std::fabs(y - jy) > 2e-3;
            }
            CHECK(read == 599);
            CHECK(wrong == 0);
        }},
        {"another view whose lens sways is not the game's shift, whether it is there first or comes and goes later", [] {
            for (const int kind : {0, 1, 2}) { // 0: from the start, 1: comes and goes, 2: comes and goes with a shift of its own
                GameShift shift;
                ShiftForecast forecast;
                int right = 0, wrong = 0, gone = 0;
                for (uint64_t fr = 1; fr <= 2700; ++fr) {
                    const uint32_t i = uint32_t(fr % 64) + 1;
                    const double jx = Radical(i, 2) - 0.5, jy = Radical(i, 3) - 0.5;
                    std::vector<uint8_t> main(256), other(256);
                    Put(main, 64, Mul(Camera(1.0, 0.1, 5000, jx, jy), View(fr)));
                    std::vector<MatrixSpot> spots;
                    FindSpots(main.data(), main.size(), 42, spots);
                    for (uint64_t v = 0; v < 2; ++v) {
                        if (kind && (fr < 400 || (fr / 45 + v) % 3 == 0)) continue;
                        const double a = double(fr) * 0.21 + double(v);
                        const double ox = kind == 2 ? Radical(uint32_t(fr % 7) + 1, 5) - 0.5 : 0.4 * std::sin(a);
                        const double oy = kind == 2 ? Radical(uint32_t(fr % 7) + 1, 7) - 0.5 : 0.3 * std::cos(a);
                        const Mat view = View(fr + 500 * (v + 1));
                        Put(other, 0, Mul(Camera(0.7, 0.3, 900, 0, 0), view));
                        Put(other, 128, Mul(Camera(0.7, 0.3, 900, ox, oy), view));
                        FindSpots(other.data(), other.size(), 1000 + v, spots);
                    }
                    ReadShift(shift, forecast, fr, spots, kW, kH, false, 0, 0, true);
                    double at[2] = {0, 0};
                    const ShiftFrom from = shift.Tell(fr, forecast, nullptr, at);
                    if (fr <= 400) continue;
                    gone += !Sure(from) || !shift.Proven();
                    const bool ok = std::fabs(at[0] - jx) < 2e-3 && std::fabs(at[1] - jy) < 2e-3;
                    right += ok;
                    wrong += Sure(from) && !ok;
                }
                CHECK(wrong == 0);
                CHECK(gone == 0);
                CHECK(right == 2300);
            }
        }},
        {"another view with a pattern of its own, proven first, gives way to the camera of every picture", [] {
            GameShift shift;
            ShiftForecast forecast;
            int right = 0, wrong = 0;
            for (uint64_t fr = 1; fr <= 2700; ++fr) {
                const uint32_t i = uint32_t(fr % 64) + 1;
                const double jx = Radical(i, 2) - 0.5, jy = Radical(i, 3) - 0.5;
                std::vector<uint8_t> main(256), other(256);
                std::vector<MatrixSpot> spots;
                Put(main, 64, Mul(Camera(1.0, 0.1, 5000, jx, jy), View(fr)));
                if (fr > 100) FindSpots(main.data(), main.size(), 42, spots);
                if (fr / 90 % 3 != 1) { // away for a second and a half now and then
                    const Mat view = View(fr + 500);
                    Put(other, 0, Mul(Camera(0.7, 0.3, 900, 0, 0), view));
                    Put(other, 128, Mul(Camera(0.7, 0.3, 900, Radical(uint32_t(fr % 7) + 1, 5) - 0.5, Radical(uint32_t(fr % 7) + 1, 7) - 0.5), view));
                    FindSpots(other.data(), other.size(), 1000, spots);
                }
                ReadShift(shift, forecast, fr, spots, kW, kH, false, 0, 0, true);
                double at[2] = {0, 0};
                const ShiftFrom from = shift.Tell(fr, forecast, nullptr, at);
                if (fr <= 400) continue;
                const bool ok = std::fabs(at[0] - jx) < 2e-3 && std::fabs(at[1] - jy) < 2e-3;
                right += ok;
                wrong += Sure(from) && !ok;
            }
            CHECK(wrong == 0);
            CHECK(right == 2300);
        }},
        {"a picture whose constants do not tell the shift keeps it, foretold", [] {
            GameShift shift;
            ShiftForecast forecast;
            int away = 0, lost = 0, wrong = 0, gone = 0;
            for (uint64_t fr = 1; fr < 1200; ++fr) {
                const uint32_t i = uint32_t(fr % 8) + 1;
                const double jx = Radical(i, 2) - 0.5, jy = Radical(i, 3) - 0.5;
                std::vector<uint8_t> main(256);
                Put(main, 64, Mul(Camera(1.0, 0.1, 5000, jx, jy), View(fr)));
                std::vector<MatrixSpot> spots;
                const bool hidden = fr > 300 && fr < 1000 && fr % 60 < 1 + fr / 60 % 20; // one picture, then up to twenty in a row
                if (!hidden) FindSpots(main.data(), main.size(), 42, spots);
                shift.cameras.Frame(fr, spots, kW, kH, false);
                shift.Settle(fr);
                double at[2] = {0, 0};
                if (shift.Current(fr, &at[0], &at[1])) forecast.Seen(fr, at[0], at[1]);
                if (fr <= 300) continue;
                const ShiftFrom from = shift.Tell(fr, forecast, nullptr, at);
                away += hidden;
                lost += !Sure(from);
                gone += !shift.Live() || !shift.Proven();
                wrong += std::fabs(at[0] - jx) > 2e-3 || std::fabs(at[1] - jy) > 2e-3;
            }
            CHECK(away > 100);
            CHECK(lost == 0);
            CHECK(gone == 0);
            CHECK(wrong == 0);
        }},
        {"a camera that is gone, or that stands still, is let go of", [] {
            for (const bool still : {false, true}) {
                GameShift shift;
                ShiftForecast forecast;
                uint64_t end = 0;
                for (uint64_t fr = 1; fr < 900 && !end; ++fr) {
                    const uint32_t i = uint32_t(fr % 8) + 1;
                    const bool on = fr <= 400;
                    std::vector<uint8_t> main(256);
                    Put(main, 64, Mul(Camera(1.0, 0.1, 5000, on ? Radical(i, 2) - 0.5 : 0, on ? Radical(i, 3) - 0.5 : 0), View(fr)));
                    std::vector<MatrixSpot> spots;
                    if (on || still) FindSpots(main.data(), main.size(), 42, spots);
                    shift.cameras.Frame(fr, spots, kW, kH, false);
                    shift.Settle(fr);
                    double at[2] = {0, 0};
                    if (shift.Current(fr, &at[0], &at[1])) forecast.Seen(fr, at[0], at[1]);
                    const ShiftFrom from = shift.Tell(fr, forecast, nullptr, at);
                    // For a third of a second it may as well be another camera's block; then it is believed.
                    if (still && fr > 400 + 24) CHECK(from == ShiftFrom::Constants && std::fabs(at[0]) < 2e-3 && std::fabs(at[1]) < 2e-3);
                    if (!on && !Sure(from)) end = fr;
                    if (!on && still && !shift.Live()) end = fr;
                }
                CHECK(end > 400 && end <= 400 + (still ? 60u : GameShift::kHold + 1u));
            }
        }},
        {"a long round is learned from the pictures as they come, with gaps, old readings and other cameras' among them", [] {
            // Rounds of 64 and 128 as some games take them, the usual sequence turned either way, and samples of no known
            // sequence. A sixth of the readings is missing, one in ten is of an older picture, one in twenty says nothing.
            for (const uint32_t round : {8u, 16u, 23u, 64u, 128u})
                for (const bool usual : {true, false}) {
                    const auto sample = [&](uint64_t frame, double out[2]) {
                        const uint32_t i = uint32_t(frame % round);
                        out[0] = usual ? 0.5 - Radical(i, 2) : Radical(i * 7 + 3, 5) - 0.5;
                        out[1] = usual ? Radical(i, 3) - 0.5 : Radical(i * 3 + 1, 7) - 0.5;
                    };
                    std::mt19937 rng(round);
                    ShiftForecast f;
                    int told = 0, wrong = 0, asked = 0;
                    for (uint64_t fr = 1; fr < 4000; ++fr) {
                        double is[2], out[2];
                        sample(fr, is);
                        const uint32_t dice = rng() % 60;
                        double read[2] = {is[0], is[1]};
                        if (dice >= 10 && dice < 16) sample(fr - 1 - rng() % 20 % fr, read);
                        else if (dice >= 16 && dice < 19) read[0] = read[1] = 0;
                        if (dice >= 10) f.Seen(fr, read[0] + 1e-3 * (int(rng() % 5) - 2), read[1]);
                        if (fr < 1500) continue;
                        ++asked;
                        if (!f.Foretell(fr, out, 24)) continue;
                        ++told;
                        wrong += std::fabs(out[0] - is[0]) > 5e-3 || std::fabs(out[1] - is[1]) > 5e-3;
                    }
                    CHECK(f.cycle() == round);
                    CHECK(told == asked);
                    CHECK(wrong == 0);
                }
        }},
        {"the usual sequence is known from a few pictures, long before its round has ended", [] {
            ShiftForecast f;
            int unknown = 0;
            for (uint64_t fr = 1; fr < 400; ++fr) {
                const uint32_t i = uint32_t(fr + 38) % 64;
                const double is[2] = {0.5 - Radical(i, 2), Radical(i, 3) - 0.5};
                double out[2];
                if (fr >= 20) {
                    const bool known = f.Next(fr, out);
                    unknown += !known;
                    if (known) CHECK(std::fabs(out[0] - is[0]) < 1e-3 && std::fabs(out[1] - is[1]) < 1e-3);
                }
                f.Seen(fr, is[0], is[1]);
            }
            CHECK(unknown < 30); // only where the round might have ended, the first time
            CHECK(f.cycle() == 64);
        }},
        {"a game that starts its samples over, leaves some out or takes another round is followed at once", [] {
            for (const uint32_t round : {8u, 64u}) {
                ShiftForecast f;
                uint64_t at = 0;
                uint32_t now = round;
                int wrong = 0;
                const auto play = [&](int frames, uint64_t& fr) {
                    for (int n = 0; n < frames; ++n, ++fr, ++at) {
                        const uint32_t i = uint32_t(at % now) + 1;
                        const double is[2] = {Radical(i, 2) - 0.5, Radical(i, 3) - 0.5};
                        double out[2];
                        f.Seen(fr, is[0], is[1]);
                        wrong += f.Foretell(fr, out, 24) && std::max(std::fabs(out[0] - is[0]), std::fabs(out[1] - is[1])) > 5e-3;
                    }
                };
                uint64_t fr = 1;
                play(600, fr);
                CHECK(wrong == 0);
                at = 0; // a cut
                play(300, fr);
                CHECK(wrong <= 2);
                fr += 3; // three pictures without the scene: its samples waited
                play(300, fr);
                CHECK(wrong <= 4);
                at += 5; // (of eight, that is as if it came three late: what an old block says as well)
                play(300, fr);
                CHECK(wrong <= 4 + 7);
                now = round * 2; // another quality of its TAA
                play(600, fr);
                CHECK(wrong <= 4 + 7 + 8);
                CHECK(f.cycle() == now);
                CHECK(f.Sure());
            }
        }},
        {"of several cameras at one place it is still the scene's that is read", [] {
            // One buffer place for all: the scene's camera, another view's and the scene's lens elsewhere without a shift, and
            // the scene's of two pictures before; in any order, one picture in five without the right one. The game keeps the
            // unshifted matrix beside each (a pair), or does not (one matrix alone).
            for (const bool pair : {false, true}) {
                GameShift shift;
                ShiftForecast forecast;
                CameraShiftCheck check;
                std::mt19937 rng(5);
                int unsure = 0, wrong = 0, away = 0, odd = 0;
                const auto shifted = [](uint64_t fr, double out[2]) {
                    const uint32_t i = uint32_t(fr + 38) % 64;
                    out[0] = 0.5 - Radical(i, 2);
                    out[1] = Radical(i, 3) - 0.5;
                };
                for (uint64_t fr = 3; fr < 3000; ++fr) {
                    double is[2], was[2];
                    shifted(fr, is);
                    shifted(fr - 2, was);
                    const bool hidden = fr > 400 && rng() % 5 == 0;
                    std::vector<std::vector<uint8_t>> blocks;
                    const auto add = [&](size_t at, double fov, double zf, const double* px, uint64_t view) {
                        std::vector<uint8_t> b(256);
                        const Mat v = View(view);
                        Put(b, 64, Mul(Camera(fov, 0.1, zf, px ? px[0] : 0, px ? px[1] : 0), v));
                        if (pair) Put(b, 128, Mul(Camera(fov, 0.1, zf, 0, 0), v));
                        blocks.insert(blocks.begin() + std::ptrdiff_t(at), b);
                    };
                    add(0, 0.6, 900, nullptr, fr + 900);
                    if (fr > 400) add(0, 1.0, 5000, was, fr - 2);
                    if (fr % 3 == 0) add(0, 1.0, 5000, nullptr, fr + 1300);
                    std::shuffle(blocks.begin(), blocks.end(), rng);
                    if (!hidden) add(fr > 400 ? rng() % blocks.size() : 0, 1.0, 5000, is, fr);
                    std::vector<MatrixSpot> spots;
                    for (const auto& b : blocks) FindSpots(b.data(), b.size(), 42, spots);
                    ReadShift(shift, forecast, fr, spots, kW, kH, false, 0, 0, !hidden);
                    double at[2] = {0, 0}, none[2] = {0, 0}, held[2];
                    if (fr <= 400) continue;
                    away += hidden;
                    const auto from = TellShift(shift, forecast, check, fr, nullptr, none, kW, kH, at, held);
                    unsure += !Sure(from);
                    wrong += std::fabs(at[0] - is[0]) > 2e-3 || std::fabs(at[1] - is[1]) > 2e-3;
                    odd += !hidden && from != ShiftFrom::Constants;
                }
                CHECK(shift.GetReport().solo != pair);
                CHECK(away > 400);
                CHECK(odd == 0);
                CHECK(unsure == 0);
                CHECK(wrong == 0);
            }
        }},
        {"the picture is told what it was drawn with, also where the game draws one with an old block or puts it elsewhere", [] {
            // A block holds the camera of its picture and the one of the picture before, each with its own shift. Every few
            // pictures one is drawn with the last picture's block, has its own at another slot, or has an old block beside its
            // own that weighs more. Two other cameras use the slot as well. Later the view stands still: only the shift moves.
            enum class Odd { None, OldBlock, OtherSlot, OtherSlotOldStays, OldBeside };
            for (int rhythm = 0; rhythm < 35; ++rhythm)
            for (const Odd odd : {Odd::None, Odd::OldBlock, Odd::OtherSlot, Odd::OtherSlotOldStays, Odd::OldBeside}) {
                GameShift shift;
                ShiftForecast forecast;
                CameraShiftCheck check;
                int wrong = 0, unsure = 0, unheld = 0, unlike = 0;
                const auto shifted = [](uint64_t fr, double out[2]) {
                    const uint32_t i = uint32_t(fr % 64);
                    out[0] = 0.5 - Radical(i, 2);
                    out[1] = Radical(i, 3) - 0.5;
                };
                const auto camera = [&](uint64_t fr) {
                    double px[2];
                    shifted(fr, px);
                    return Mul(Camera(1.0, 0.1, 5000, px[0], px[1]), View(std::min<uint64_t>(fr, 900)));
                };
                const auto block = [](const Mat& now, const Mat& before) {
                    auto b = std::make_shared<std::vector<uint8_t>>(448);
                    Put(*b, 0, now);
                    Put(*b, 128, before);
                    return Block::Bytes(b);
                };
                const auto scene = [&](uint64_t fr) { return block(camera(fr), camera(fr - 1)); };
                for (uint64_t fr = 4; fr < 2000; ++fr) {
                    const bool now = odd != Odd::None && fr > uint64_t(rhythm % 7) * 5 && fr % uint64_t(5 + rhythm % 5) == uint64_t(rhythm % 3);
                    BlockRank rank;
                    const auto bind = [&](uint64_t place, const Block::Bytes& bytes, uint64_t draws) { rank.Use({1, 0, place, 448, draws, bytes}); };
                    const auto nothing = std::make_shared<std::vector<uint8_t>>(448); // a camera's block with its matrices left empty
                    for (const uint64_t k : {0u, 1u, 2u}) {
                        const bool many = !k && (fr + uint64_t(rhythm)) % 6 == 5;
                        if ((fr / (4 + k) + k + uint64_t(rhythm / 7)) % 3 == 0 && !many) continue;
                        const Mat view = View(std::min<uint64_t>(fr, 900) + 400 * (k + 1)), m = Mul(Camera(0.6 + 0.13 * double(k), 0.1, 900, 0.3, 0.2), view);
                        const auto its = std::make_shared<std::vector<uint8_t>>(*block(m, m));
                        Put(*its, 64, Mul(Camera(0.6 + 0.13 * double(k), 0.1, 900, -0.2, 0.4), view)); // as if unshifted, but it is not
                        if (k == 1) bind(42, nothing, 30);
                        bind(k == 1 ? 43 : 42, its, many ? 510 : 20 + 10 * k);
                    }
                    if (now && odd == Odd::OldBeside) bind(42, scene(fr - 2), 382);
                    const bool old = now && odd == Odd::OldBlock, stays = now && odd == Odd::OtherSlotOldStays;
                    const bool elsewhere = stays || (now && odd == Odd::OtherSlot);
                    if (elsewhere) bind(42, stays ? scene(fr - 1) : nothing, 255);
                    bind(elsewhere ? 43 : 42, scene(old ? fr - 1 : fr), 255);
                    std::vector<Block> read;
                    rank.Top(kBlocksRead, read, [&](uint64_t p) { return shift.FollowsCamera(p); });
                    std::vector<MatrixSpot> spots;
                    for (const auto& b : read)
                        if (shift.cameras.WantPlace(b.place, fr)) FindSpots(b.bytes->data(), b.bytes->size(), b.place, spots);
                    ReadShift(shift, forecast, fr, spots, kW, kH, false, 0, 0, true);
                    // The camera the motion is made with comes from the heaviest block of the scene.
                    const Mat motion = camera(old || stays ? fr - 1 : now && odd == Odd::OldBeside ? fr - 2 : fr);
                    double is[2], at[2] = {0, 0}, none[2] = {0, 0}, held[2];
                    shifted(old ? fr - 1 : fr, is);
                    const auto from = TellShift(shift, forecast, check, fr, &motion, none, kW, kH, at, held);
                    if (fr <= 500) continue; // (the other slot is met on a picture that looks at every block)
                    unsure += !Sure(from);
                    unheld += check.holds() != CameraShiftCheck::Holds::Yes;
                    double has[2]; // what the motion's camera itself holds, to be taken out of it
                    shifted(old || stays ? fr - 1 : now && odd == Odd::OldBeside ? fr - 2 : fr, has);
                    unlike += std::fabs(held[0] - has[0]) > 2e-3 || std::fabs(held[1] - has[1]) > 2e-3;
                    wrong += std::fabs(at[0] - is[0]) > 2e-3 || std::fabs(at[1] - is[1]) > 2e-3;
                }
                CHECK(unsure == 0);
                CHECK(unheld == 0);
                CHECK(unlike == 0);
                CHECK(wrong == 0);
            }
        }},
        {"a camera kept from a picture before says nothing about this picture's shift", [] {
            GameShift shift;
            ShiftForecast forecast;
            CameraShiftCheck check;
            int told_old = 0, read = 0, asked = 0;
            const auto shifted = [](uint64_t fr, double out[2]) { out[0] = Radical(uint32_t(fr), 2) - 0.5; out[1] = Radical(uint32_t(fr), 3) - 0.5; }; // never comes round
            for (uint64_t fr = 3; fr < 1200; ++fr) {
                double is[2], none[2] = {0, 0}, at[2] = {0, 0}, held[2] = {0, 0};
                shifted(fr, is);
                const bool lost = fr > 400 && fr % 7 == 0; // the game's constants were not kept, and neither was its camera
                std::vector<uint8_t> b(256);
                Put(b, 64, Mul(Camera(1.0, 0.1, 5000, is[0], is[1]), View(fr)));
                Put(b, 128, Mul(Camera(1.0, 0.1, 5000, 0, 0), View(fr)));
                std::vector<MatrixSpot> spots;
                if (!lost) FindSpots(b.data(), b.size(), 42, spots);
                ReadShift(shift, forecast, fr, spots, kW, kH, false, 0, 0, !lost);
                double was[2];
                shifted(lost ? fr - 1 : fr, was);
                const Mat camera = Mul(Camera(1.0, 0.1, 5000, was[0], was[1]), View(lost ? fr - 1 : fr));
                const auto from = TellShift(shift, forecast, check, fr, &camera, none, kW, kH, at, held, !lost);
                if (fr <= 400) continue;
                read += !lost && from == ShiftFrom::Constants;
                asked += lost;
                if (!lost) continue;
                told_old += from == ShiftFrom::Camera;
                CHECK(std::fabs(held[0] - was[0]) < 2e-3); // what it holds itself is still told
            }
            CHECK(read > 600 && asked > 100);
            CHECK(told_old == 0);
        }},
        {"the pictures are measured until it is known whether the camera holds the game's shift", [] {
            using Holds = CameraShiftCheck::Holds;
            CHECK(MeasuredUntilTold(false, true, true, true, Holds::Unknown));
            CHECK(!MeasuredUntilTold(false, true, true, true, Holds::Yes) && !MeasuredUntilTold(false, true, true, true, Holds::No));
            CHECK(!MeasuredUntilTold(true, true, true, true, Holds::Unknown) && !MeasuredUntilTold(false, false, true, true, Holds::Unknown));
            CHECK(!MeasuredUntilTold(false, true, false, true, Holds::Unknown) && !MeasuredUntilTold(false, true, true, false, Holds::Unknown));
        }},
        {"pictures refused for themselves do not count against the pass, unless there is no end of them", [] {
            const auto run = [](const char* why, uint64_t every, uint64_t frames) { // the pictures DLAA worked in the pass's place
                RouteLedger ledger;
                RouteOne route;
                route.allowed = true;
                route.shader = 7;
                route.most = Way::StandIn;
                EngageAsk ask;
                ask.dlaa_on = ask.trace_running = ask.dlaa_ready = true;
                Way way = Way::None;
                uint64_t in_place = 0;
                for (uint64_t fr = 1; fr <= frames; ++fr) {
                    const RoutePlan plan = ledger.Decide(ask, route, fr);
                    ledger.Settle(plan, way, route);
                    way = plan.way;
                    RouteFrame f;
                    f.way = way;
                    f.held = way != Way::Under;
                    const bool refused = way != Way::Under && fr > 100 && fr % every < every / 2;
                    if (refused) ledger.Refused(fr, why);
                    f.written = f.held && !refused;
                    f.delivered = !refused;
                    in_place += f.delivered && f.held;
                    ledger.EndFrame(fr, f);
                }
                return in_place;
            };
            CHECK(run(RouteLedger::kShiftUnread, 40, 4000) == 4000 - 97 * 20 - 1); // twenty in a row, again and again
            CHECK(run("the pass wrote elsewhere", 40, 4000) < 1500);
            CHECK(run(RouteLedger::kCameraUnsure, 100000, 4000) < 200 + 100);    // for good: DLAA works before the pass
        }},
        {"a camera's block bound late or for few draws is among the draws looked at", [] {
            DrawLooks looks;
            for (uint32_t frame = 1; frame < 4; ++frame) {
                int taken = 0, late = 0;
                bool missed, any = false;
                for (int d = 0; d < 3000; ++d) {
                    if (d == 1900) looks.Changed();
                    const bool next = looks.Next(frame), take = looks.Draw(frame, missed) != 0;
                    CHECK(next == take);
                    taken += take;
                    late += take && d == 1900;
                    any |= missed;
                }
                CHECK(late == 1);
                CHECK(taken < 60);
                CHECK(!any);
            }
            bool missed, any = false;
            int taken = 0;
            for (int d = 0; d < 3000; ++d) { looks.Changed(); taken += looks.Draw(9, missed) != 0; any |= missed; } // one for every object
            CHECK(any);
            CHECK(taken < 60);
        }},
        {"the draws looked at say how many had each block: the scene's is the heaviest, whatever is drawn before it", [] {
            for (const uint32_t objects : {0u, 200u}) { // before them, objects with a block of their own each
                DrawLooks looks;
                uint32_t frame = 5;
                for (const uint32_t draws : {40u, 90u, 255u, 6000u}) {
                    uint32_t counted = 0, before = 0;
                    bool missed;
                    ++frame;
                    for (uint32_t d = 0; d < objects; ++d) { looks.Changed(); before += looks.Draw(frame, missed); }
                    looks.Changed();
                    for (uint32_t d = 0; d < draws; ++d) counted += looks.Draw(frame, missed);
                    CHECK(before <= objects);
                    CHECK(counted * 3 >= draws * 2 && counted <= draws + objects);
                }
            }
        }},
        {"two cameras with samples of their own, there on every picture: the one most of the scene is drawn with is followed", [] {
            for (const bool scene_in_pair : {false, true}) {
                GameShift shift;
                ShiftForecast forecast;
                int right = 0, wrong = 0;
                for (uint64_t fr = 1; fr <= 2000; ++fr) {
                    const uint32_t i = uint32_t(fr % 64) + 1;
                    const double jx = Radical(i, 2) - 0.5, jy = Radical(i, 3) - 0.5;
                    std::vector<uint8_t> main(256), other(256);
                    std::vector<MatrixSpot> spots;
                    Put(main, 64, Mul(Camera(1.0, 0.1, 5000, jx, jy), View(fr)));
                    if (scene_in_pair) Put(main, 192, Mul(Camera(1.0, 0.1, 5000, 0, 0), View(fr)));
                    if (fr > 100) FindSpots(main.data(), main.size(), 42, spots, 200 + fr % 50);
                    const Mat view = View(fr + 500);
                    Put(other, 0, Mul(Camera(0.7, 0.3, 900, 0, 0), view));
                    Put(other, 128, Mul(Camera(0.7, 0.3, 900, Radical(uint32_t(fr % 7) + 1, 5) - 0.5, Radical(uint32_t(fr % 7) + 1, 7) - 0.5), view));
                    FindSpots(other.data(), other.size(), 1000, spots, 90 + fr % 20);
                    ReadShift(shift, forecast, fr, spots, kW, kH, false, 0, 0, true);
                    double at[2] = {0, 0};
                    const ShiftFrom from = shift.Tell(fr, forecast, nullptr, at);
                    if (fr <= 200) continue;
                    const bool ok = std::fabs(at[0] - jx) < 2e-3 && std::fabs(at[1] - jy) < 2e-3;
                    right += ok;
                    wrong += Sure(from) && !ok;
                }
                CHECK(wrong == 0);
                CHECK(right == 1800);
            }
        }},
        {"a camera's block is known again in a long pool of buffers, also on a picture that does not write one", [] {
            struct Follow { // a tracker that follows slot 0
                bool WantAny(uint64_t) const { return true; }
                bool WantAll(uint64_t frame) const { return frame % 64 == 0; }
                void Followed(std::vector<uint64_t>& out) const { out.assign(1, BlockWatch::PlaceOf(0, 0, 448)); }
            } shift;
            BlockWatch watch;
            int unread = 0;
            uint64_t next = 0, scene = 0;
            for (uint64_t fr = 1; fr < 2000; ++fr) {
                watch.Next(shift, fr);
                const std::vector<uint8_t> camera(448, uint8_t(fr)), object(144, 1);
                for (int k = 0; k < 5; ++k) { // five cameras a picture, 200 buffers in turn
                    const uint64_t id = 1000 + next % 200;
                    if (k == 3 && fr % 7 == 0) continue; // the scene is drawn with the last picture's
                    ++next;
                    if (k == 3) scene = id;
                    watch.Upload(0, id, camera.data(), camera.size(), true);
                }
                watch.Upload(0, 5, object.data(), object.size(), true);
                for (int d = 0; d < 6; ++d) {
                    const BlockWatch::Bind binds[] = {{scene, 0, 0, 0, {}}, {5, 1, 0, 0, {}}};
                    watch.Draw(0, binds, 2);
                }
                unread += fr > 600 && !watch.Whole();
            }
            CHECK(unread == 0);
            CHECK(!watch.everything());
        }},
    });
}
