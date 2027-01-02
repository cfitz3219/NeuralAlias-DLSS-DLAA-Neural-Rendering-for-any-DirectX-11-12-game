// A camera that is a picture late: providers/camera/last_frame_copy.hpp. Made-up blocks only.
#include "test_support.hpp"
#include "providers/camera/last_frame_copy.hpp"

#include <vector>

using na::camera::LastFrameCopy;

namespace {
constexpr size_t kLive = 64, kLate = 256, kOther = 384;
// A block of 512 bytes with a matrix that depends on `step` at each place.
void Put(std::vector<uint8_t>& block, size_t at, int step, float seed)
{
    for (int i = 0; i < 16; ++i) {
        const float v = seed + float(i) + 0.01f * float(step) * float(i % 5);
        std::memcpy(block.data() + at + size_t(i) * 4, &v, 4);
    }
}
std::vector<uint8_t> Block(int live, int late)
{
    std::vector<uint8_t> b(512, 0);
    Put(b, kLive, live, 1);
    Put(b, kLate, late, 1);
    Put(b, kOther, 0, 50);
    return b;
}
}

int main()
{
    return test::run({
        {"the copy of last frame's camera is found out in a moving view, and stays known", [] {
            LastFrameCopy rule;
            size_t live = LastFrameCopy::kNone;
            int frames = 0;
            for (int f = 1; f < 10 && live == LastFrameCopy::kNone; ++f, ++frames) {
                const auto b = Block(f, f - 1);
                live = rule.Judge(7, uint64_t(f), b.data(), b.size(), kLate);
            }
            CHECK(live == kLive);
            CHECK(frames == 4); // one to remember, three to prove it
            const auto still = Block(30, 30);
            CHECK(rule.Judge(7, 100, still.data(), still.size(), kLate) == kLive); // a new search may land on it again
            CHECK(rule.Judge(8, 101, still.data(), still.size(), kLate) == LastFrameCopy::kNone); // another block
            rule.Forget(7, kLate);
            CHECK(rule.Judge(7, 102, still.data(), still.size(), kLate) == LastFrameCopy::kNone);
        }},
        {"the live camera is never taken for a copy", [] {
            LastFrameCopy rule;
            for (int f = 1; f < 200; ++f) {
                const auto b = Block(f, f - 1);
                CHECK(rule.Judge(7, uint64_t(f), b.data(), b.size(), kLive) == LastFrameCopy::kNone);
            }
        }},
        {"a still view, a second copy of the same camera and a missed picture prove nothing", [] {
            LastFrameCopy rule;
            for (int f = 1; f < 50; ++f) {
                const auto b = Block(3, 3);
                CHECK(rule.Judge(7, uint64_t(f), b.data(), b.size(), kLate) == LastFrameCopy::kNone);
            }
            for (int f = 50; f < 100; ++f) { // both move together
                const auto b = Block(f, f);
                CHECK(rule.Judge(7, uint64_t(f), b.data(), b.size(), kLate) == LastFrameCopy::kNone);
            }
            for (int f = 100; f < 200; ++f) { // every third picture is missing
                if (f % 3 == 0) continue;
                const auto b = Block(f, f - 1);
                CHECK(rule.Judge(7, uint64_t(f), b.data(), b.size(), kLate) == LastFrameCopy::kNone);
            }
        }},
        {"blocks larger than its reach and odd offsets are left alone", [] {
            LastFrameCopy rule;
            std::vector<uint8_t> big(20000, 0);
            for (int f = 1; f < 10; ++f) {
                CHECK(rule.Judge(7, uint64_t(f), big.data(), big.size(), 8192) == LastFrameCopy::kNone);
                CHECK(rule.Judge(7, uint64_t(f), big.data(), big.size(), 24) == LastFrameCopy::kNone);
                CHECK(rule.Judge(7, uint64_t(f), big.data(), 32, 0) == LastFrameCopy::kNone);
            }
        }},
    });
}
