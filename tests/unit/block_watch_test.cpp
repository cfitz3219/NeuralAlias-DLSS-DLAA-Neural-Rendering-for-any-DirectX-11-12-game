// The constant buffers watched for the game's sample shift on DX11 (core/temporal_aa_blocks.hpp): a game that makes new
// buffers all the time may not fill the memory.
#include "check.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_aa_blocks.hpp"

#include <vector>

using namespace na::taa;

namespace {
constexpr uint64_t kPlace = uint64_t(1) << 40 | 1ull << 39 | 256; // slot 0, sixteen constants
struct Shift { // a game whose shift is known and followed
    bool WantAny(uint64_t) const { return true; }
    bool WantAll(uint64_t) const { return false; }
    void Followed(std::vector<uint64_t>& out) const { out.assign(1, kPlace); }
};
} // namespace

int main()
{
    BlockWatch watch;
    const Shift shift;
    const std::vector<uint8_t> bytes(256, 1);
    uint64_t buffer = 1;
    size_t most = 0;
    constexpr uint64_t kSteady = 7; // one buffer the game keeps and rewrites on every frame
    for (uint64_t frame = 1; frame <= 5000; ++frame) {
        watch.Next(shift, frame);
        for (int i = 0; i < 20; ++i) {
            const uint64_t id = 1000 + buffer++;
            watch.Upload(0, id, bytes.data(), bytes.size(), true);
            const BlockWatch::Bind bind{id, 0, 0, 16, {}};
            watch.Draw(0, &bind, 1);
        }
        watch.Upload(0, kSteady, bytes.data(), bytes.size(), true);
        most = (std::max)(most, watch.remembered());
    }
    NA_CHECK("a game that never uses a buffer twice has all of them kept", watch.everything());
    NA_CHECK("the bytes of buffers long gone are let go", most < 20 * 100);
    const BlockWatch::Bind bind{kSteady, 0, 0, 16, {}};
    for (int i = 0; i < 3; ++i) watch.Draw(0, &bind, 1); // the one bound for most draws comes first
    std::vector<Block> found;
    watch.Blocks(found);
    NA_CHECK("a buffer still written is still read", !found.empty() && found[0].buffer == kSteady);
    {   // Now and then a buffer never seen before, never one that comes round again.
        BlockWatch w;
        uint64_t next = 100;
        uint32_t lost = 0, late = 0;
        for (uint64_t frame = 1; frame <= 6000; ++frame) {
            w.Next(shift, frame);
            const uint64_t id = frame % 3 ? 50 : next++;
            w.Upload(0, id, bytes.data(), bytes.size(), true);
            const BlockWatch::Bind one{id, 0, 0, 16, {}};
            w.Draw(0, &one, 1);
            if (!w.Unheld()) continue;
            ++lost;
            late += frame > 5000;
            NA_CHECK("a buffer never seen there is named as such", w.WhyUnheld() == BlockWatch::Lost::New);
        }
        NA_CHECK("a new buffer on every third picture: all are kept in the end", w.everything() && lost < 2000 && !late);
    }
    {   // Recorded on another thread while the picture before ends.
        BlockWatch w;
        const BlockWatch::Bind one{50, 0, 0, 16, {}};
        const std::vector<uint8_t> other(256, 2);
        for (uint64_t frame = 1; frame <= 10; ++frame) {
            w.Upload(9, 50, bytes.data(), bytes.size(), true);
            w.Next(shift, frame);
            w.Draw(9, &one, 1);
        }
        NA_CHECK("what a deferred context wrote before the last picture ended is still there", !w.Unheld());
        w.Next(shift, 11);
        w.Upload(0, 50, other.data(), other.size(), true);
        w.Draw(9, &one, 1);
        w.Blocks(found);
        NA_CHECK("but the picture's own write counts first", found.size() == 1 && (*found[0].bytes)[0] == 2);
    }
    {   // Many other buffers are written before the camera's.
        BlockWatch w;
        const std::vector<uint8_t> big(BlockWatch::kWholeBytes, 1);
        const BlockWatch::Bind one{50, 0, 0, 16, {}};
        for (uint64_t frame = 1; frame <= 5000; ++frame) { // until every buffer is kept
            w.Next(shift, frame);
            const uint64_t id = 1000 + frame;
            w.Upload(0, id, bytes.data(), bytes.size(), true);
            w.Upload(0, 50, bytes.data(), bytes.size(), true);
            const BlockWatch::Bind both[] = {{id, 0, 0, 16, {}}, one};
            w.Draw(0, both, 2);
        }
        w.Next(shift, 5001);
        for (uint64_t id = 1; id < 40; ++id) w.Upload(0, 100000 + id, big.data(), big.size(), true);
        w.Upload(0, 50, bytes.data(), bytes.size(), true);
        w.Draw(0, &one, 1);
        NA_CHECK("other buffers do not use up the camera's place", w.everything() && !w.Unheld());
        const BlockWatch::Bind far_one{100039, 0, 0, 0, {}};
        w.Draw(0, &far_one, 1);
        NA_CHECK("and one that found no place says so", w.Unheld() && w.WhyUnheld() == BlockWatch::Lost::Full);
    }
    return na::test::summary("block_watch");
}
