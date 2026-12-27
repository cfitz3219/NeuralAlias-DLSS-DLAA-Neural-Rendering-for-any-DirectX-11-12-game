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
    return na::test::summary("block_watch");
}
