// Which of a frame's constant blocks are read for the game's own sample shift (temporal_aa.hpp), the same on both APIs.
//
// A frame binds thousands of constant blocks, nearly all of them one object's. The camera's is the one that stays bound
// while the scene is drawn, however often or rarely the game sets it. So a block weighs as much as the draws it is bound
// for, and one block is read per place it is bound at (root parameter or slot, with its size): the heaviest, which is the
// scene's own camera where shadow maps or reflections use the same place. On some frames they are the heavier ones: at a
// place that is followed the next heaviest are read as well, and the tracker knows its camera again among them.
//
// DX12 blocks are read from the game's memory once the scene list is closed (RankBinds, on the binds as recorded). A DX11
// buffer can only be seen as the game writes it: BlockWatch says beforehand whose writes are kept. It asks for nothing
// but that, on the frames it is needed, and nothing of the camera search: that one may be narrowed, asleep or off.
//
// Pure CPU logic: no graphics API, no clocks.
#pragma once
#include "temporal_aa_pictures.hpp"

#include <atomic>
#include <memory>

namespace na::taa {

constexpr size_t kBlocksRead = 16; // on a frame that looks at all of them
constexpr size_t kAtOnePlace = 3, kOthersRead = 8; // blocks read of a place that is followed, and of all such places beyond the heaviest

struct Block {
    using Bytes = std::shared_ptr<const std::vector<uint8_t>>;
    uint64_t buffer = 0, offset = 0; // bytes
    uint64_t place = 0;              // where it is bound, the same on every frame
    uint32_t size = 0;
    uint64_t weight = 0;             // draws it was bound for
    Bytes bytes;                     // DX11: the buffer's contents when it was drawn with
    bool other = false;              // not the heaviest of its place
};

class BlockRank {
public:
    void Clear() { index_.clear(); blocks_.clear(); }
    void Use(const Block& b)
    {
        const uint64_t key = mix(b.buffer ^ mix(b.offset ^ mix(b.place)) ^ reinterpret_cast<uintptr_t>(b.bytes.get()));
        const auto [at, fresh] = index_.try_emplace(key, uint32_t(blocks_.size()));
        if (!fresh) {
            Block& known = blocks_[at->second];
            known.weight += b.weight;
            known.size = (std::max)(known.size, b.size);
            return;
        }
        if (blocks_.size() >= kMost) { index_.erase(at); return; }
        blocks_.push_back(b);
    }
    // The heaviest block of each place, heaviest first, `most` of them; then the next ones of the places that are followed.
    template<class Follows>
    void Top(size_t most, std::vector<Block>& out, Follows&& follows) const
    {
        out.clear();
        const auto heavier = [&](uint32_t a, uint32_t b) { return blocks_[a].weight != blocks_[b].weight ? blocks_[a].weight > blocks_[b].weight : a < b; };
        struct Place { uint32_t n = 0; std::array<uint32_t, kAtOnePlace> at{}; };
        std::unordered_map<uint64_t, Place> best; // thousands of blocks, a few places
        for (uint32_t i = 0; i < blocks_.size(); ++i) {
            Place& p = best[blocks_[i].place];
            uint32_t k = p.n;
            while (k && heavier(i, p.at[k - 1])) --k;
            if (k >= kAtOnePlace) continue;
            p.n = (std::min)(p.n + 1, uint32_t(kAtOnePlace));
            for (uint32_t m = p.n - 1; m > k; --m) p.at[m] = p.at[m - 1];
            p.at[k] = i;
        }
        std::vector<uint32_t> first, others;
        for (const auto& b : best) {
            first.push_back(b.second.at[0]);
            if (b.second.n > 1 && follows(b.first)) others.insert(others.end(), b.second.at.begin() + 1, b.second.at.begin() + b.second.n);
        }
        std::sort(first.begin(), first.end(), heavier);
        std::sort(others.begin(), others.end(), heavier);
        for (size_t i = 0; i < first.size() && i < most; ++i) out.push_back(blocks_[first[i]]);
        for (size_t i = 0; i < others.size() && i < kOthersRead; ++i) {
            out.push_back(blocks_[others[i]]);
            out.back().other = true;
        }
    }
    void Top(size_t most, std::vector<Block>& out) const { Top(most, out, [](uint64_t) { return false; }); }
    const std::vector<Block>& all() const { return blocks_; }
private:
    static constexpr size_t kMost = 8192;
    static uint64_t mix(uint64_t x)
    {
        x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
        return x ^ (x >> 33);
    }
    std::unordered_map<uint64_t, uint32_t> index_;
    std::vector<Block> blocks_;
};

// The binds of a command list in the order recorded (B: param, op_index; several of one operation belong to one table).
// A block weighs the operations until its parameter is set again. `block_of(bind, n)`: the block without its weight, the
// n-th of its table; `want(place)`: whether that place is asked for.
template<class B, class BlockOf, class Want>
void RankBinds(const std::vector<B>& binds, BlockOf&& block_of, Want&& want, BlockRank& rank)
{
    struct Active { size_t first = 0, end = 0; uint64_t op = 0; };
    std::array<Active, 64> active{}; // a root signature holds no more parameters
    const auto close = [&](Active& a, uint64_t op) {
        for (size_t i = a.first; i < a.end; ++i) {
            Block b = block_of(binds[i], uint32_t(i - a.first));
            if (!want(b.place)) continue;
            b.weight = op > a.op ? op - a.op : 1;
            rank.Use(b);
        }
        a = {};
    };
    uint64_t last = 0;
    for (size_t i = 0; i < binds.size(); ++i) {
        const auto& b = binds[i];
        last = uint64_t(b.op_index) + 1;
        if (b.param >= active.size()) continue;
        Active& a = active[b.param];
        if (a.end == i && a.end && a.op == uint64_t(b.op_index)) { a.end = i + 1; continue; }
        close(a, b.op_index);
        a = {i, i + 1, uint64_t(b.op_index)};
    }
    for (auto& a : active) close(a, last);
}

// DX11: which of the scene's draws on one context are looked at. The first ones and fewer the more there are, and beside
// them each one that follows a change at a slot that is watched: a camera's block bound late, or for few draws, is seen too.
// Within a run of draws with nothing changed a few more are looked at, so that each look can say how many draws it stands
// for: the block most of the scene is drawn with is then the heaviest, also where other views are drawn before it.
class DrawLooks {
public:
    static constexpr uint32_t kMostFresh = 32; // a frame; a game may bind another block there for every object
    static constexpr uint32_t kMostSteps = 32; // a frame, within runs
    static bool Samples(uint32_t n) { return n < 4 || !(n & (n - 1)) || n % 256 == 0; }
    // Another block was bound at a watched slot, or a watched buffer written.
    void Changed() { fresh_ = true; }
    // Whether the next draw is looked at.
    bool Next(uint32_t frame) const { return frame != frame_ || look(fresh_, run_ + 1); }
    // The next draw. Returns how many draws it stands for (0: it is not looked at): those since the last look at this run,
    // or, where a run before it was missed, all since the last look. `missed`: it may have had a block bound that no draw
    // looked at had.
    uint32_t Draw(uint32_t frame, bool& missed)
    {
        if (frame != frame_) { *this = DrawLooks{}; frame_ = frame; fresh_ = true; }
        const bool fresh = fresh_;
        fresh_ = false;
        if (fresh) run_ = counted_ = 0;
        ++run_;
        ++since_;
        const bool looked = look(fresh, run_), sampled = Samples(n_++);
        missed = !looked && fresh;
        if (missed) skipped_ = true;
        if (!looked) return 0;
        if (!sampled) ++(fresh ? extra_ : steps_);
        const uint32_t stands_for = skipped_ ? since_ : run_ - counted_;
        counted_ = run_;
        since_ = 0;
        skipped_ = false;
        return stands_for;
    }
private:
    static bool step(uint32_t n) // 2, 3, 4, 6, 8, 12, 16, 24, ... then every 256th: never more than a third of a run is not counted
    {
        const auto power = [](uint32_t v) { return v && !(v & (v - 1)); };
        return power(n) || (n % 3 == 0 && power(n / 3)) || n % 256 == 0;
    }
    bool look(bool fresh, uint32_t run) const
    {
        return Samples(n_) || (fresh ? extra_ < kMostFresh : step(run) && steps_ < kMostSteps);
    }
    uint32_t frame_ = 0, n_ = 0, extra_ = 0, steps_ = 0;
    uint32_t run_ = 0, counted_ = 0; // draws since the last change, and those of them a look stood for
    uint32_t since_ = 0;             // draws since the last look
    bool fresh_ = false, skipped_ = false;
};

// DX11: whose writes are kept, and what the scene's draws had bound. The layer calls it from the hooks of any thread:
// On and MayKeep need no lock, everything else the layer's own.
class BlockWatch {
public:
    using Bytes = Block::Bytes;
    struct Bind {
        uint64_t buffer = 0;
        uint32_t slot = 0, first = 0, count = 0; // of the range, in constants of 16 bytes; count 0: the whole buffer
        Bytes exact;                             // the range itself, where the layer could read it at the draw
    };
    static constexpr size_t kMaxBytes = 64 * 1024, kFrameBytes = 256 * 1024;
    static constexpr uint32_t kWholeBytes = uint32_t(GameNumbers::kMaxBytes); // of a buffer bound whole: its first bytes

    bool On() const { return on_.load(std::memory_order_relaxed); }
    // False: the writes to this buffer are not kept. True: they probably are (Keeps knows).
    bool MayKeep(uint64_t buffer) const
    {
        const uint32_t h = bit(buffer);
        return bits_[h >> 6].load(std::memory_order_relaxed) >> (h & 63) & 1;
    }
    bool Keeps(uint64_t buffer) const
    {
        if (!reads_ || everything_) return reads_;
        const auto it = keep_.find(buffer);
        return it != keep_.end() && wanted(it->second);
    }
    // Whether this frame's bytes are looked at, not only what is bound.
    bool Reading() const { return reading_.load(std::memory_order_relaxed); }
    // The slots a draw is asked about (the first 64), readable without a lock.
    uint64_t Slots() const { return slots_.load(std::memory_order_relaxed); }

    // The game wrote a buffer, or `size` bytes of it from `at` on. `context`: 0 for the immediate context, else the
    // deferred one the write is recorded on. What a buffer is mapped to is slow to read, and some games write one anew for
    // every one of thousands of draws: after its first few writes in a frame, one is only copied when the draw to come is
    // looked at (`sampled`), and a frame copies no more than kFrameBytes.
    void Upload(uint64_t context, uint64_t buffer, const void* data, size_t size, bool sampled, size_t at = 0)
    {
        if (!data || !size || !Keeps(buffer)) return;
        const auto known = keep_.find(buffer);
        const size_t need = known != keep_.end() ? known->second.bytes : kWholeBytes; // as far in as its draws read
        if (at >= need) return;
        size = (std::min)(size, need - at);
        Latest& latest = latest_[{context, buffer}];
        Bytes& kept = latest.bytes;
        latest.tick = tick_;
        const bool often = ++latest.writes > kFewWrites && !sampled;
        // The last quarter of a frame's bytes is for the buffers a camera was seen in: a game that writes many others
        // first does not use up its place.
        const size_t most = known != keep_.end() && known->second.followed ? kFrameBytes : kFrameBytes / 4 * 3;
        if (often || written_ + size > most) { kept.reset(); latest.lost = often ? Lost::Often : Lost::Full; return; }
        written_ += size;
        const auto* from = static_cast<const uint8_t*>(data);
        if (!at && (!kept || kept->size() <= size)) { kept = std::make_shared<const std::vector<uint8_t>>(from, from + size); return; }
        auto whole = kept ? std::make_shared<std::vector<uint8_t>>(*kept) : std::make_shared<std::vector<uint8_t>>(); // the old bytes may be a draw's
        if (whole->size() < at + size) whole->resize(at + size);
        std::copy(from, from + size, whole->begin() + std::ptrdiff_t(at));
        kept = std::move(whole);
    }
    // A scene draw that is looked at, with its constant buffers. `stands_for`: so many draws had the same (DrawLooks).
    void Draw(uint64_t context, const Bind* binds, size_t n, uint32_t stands_for = 1)
    {
        if (!On()) return;
        ++draws_;
        for (size_t i = 0; i < n; ++i) {
            const Bind& b = binds[i];
            if (!b.buffer || (!ranks_ && !followed_slot(b.slot))) continue;
            const uint32_t need = b.count ? uint32_t((std::min)((uint64_t(b.first) + b.count) * 16, uint64_t(kMaxBytes))) : kWholeBytes;
            bound_.Use({b.buffer, 0, uint64_t(followed_slot(b.slot)), need, stands_for, {}});
            if (!reads_) continue;
            Bytes bytes = b.exact;
            uint64_t at = 0;
            if (!bytes) {
                auto it = latest_.find({context, b.buffer});
                if (context && (it == latest_.end() || it->second.tick != tick_)) { // recorded before the last picture ended, or never
                    const auto shared = latest_.find({0, b.buffer});
                    if (shared != latest_.end() && (it == latest_.end() || shared->second.tick >= it->second.tick)) it = shared;
                }
                if (it == latest_.end() || !it->second.bytes) {
                    const bool stranger = it == latest_.end() && !Keeps(b.buffer);
                    strangers_ += stranger;
                    if (followed_slot(b.slot) && !unheld_) {
                        unheld_ = true;
                        lost_why_ = it != latest_.end() ? it->second.lost : stranger ? Lost::New : Lost::NotWritten;
                    }
                    lost_ |= stranger && followed_slot(b.slot);
                    continue;
                }
                bytes = it->second.bytes;
                at = uint64_t(b.first) * 16;
            }
            if (at >= bytes->size()) continue;
            const uint64_t left = bytes->size() - at;
            const uint32_t size = uint32_t((std::min)(b.count ? uint64_t(b.count) * 16 : uint64_t(kWholeBytes), left));
            ++known_;
            const uint64_t place = PlaceOf(b.slot, b.count, size);
            if (all_ || std::find(followed_.begin(), followed_.end(), place) != followed_.end()) found_.Use({b.buffer, at, place, size, stands_for, bytes});
        }
    }
    // The blocks to read, once the scene has been drawn (or was handed over).
    void Blocks(std::vector<Block>& out)
    {
        found_.Top(kBlocksRead, out, [&](uint64_t place) { return std::find(followed_.begin(), followed_.end(), place) != followed_.end(); });
    }
    // A buffer was drawn with at a followed slot whose bytes were not kept: what it held is not known on this frame.
    bool Unheld() const { return unheld_; }
    // Why, for the first of them: a buffer never seen there before, one not written since it is known, one written for draw
    // after draw, or a frame that wrote more than is copied.
    enum class Lost : uint8_t { New, NotWritten, Often, Full };
    Lost WhyUnheld() const { return lost_why_; }
    // A draw that was not looked at may have had another block there (DrawLooks; no lock needed).
    void Missed() { missed_.store(true, std::memory_order_relaxed); }
    // Every block the scene's draws had at the followed slots was there to be read.
    bool Whole() const { return !unheld_ && !missed_.load(std::memory_order_relaxed); }

    // At a frame's end: what the coming `frame` is for.
    template<class Shift> // GameShift
    void Next(const Shift& shift, uint64_t frame)
    {
        learn();
        const bool any = shift.WantAny(frame);
        all_ = shift.WantAll(frame);
        ranks_ = all_ || shift.WantAll(frame + 1); // the frame before tells which buffers to keep
        shift.Followed(followed_);
        reads_ = any;
        // Where writes are missed from here on, nothing may be left to be taken for the latest; a deferred context's count
        // for one frame.
        for (auto it = latest_.begin(); it != latest_.end();) {
            // With every buffer kept nothing else lets go of one: a game that makes new buffers all the time would fill the
            // memory with the bytes of those long gone.
            const bool stale = everything_ && !it->second.writes && ++it->second.idle > kIdleTicks;
            // A game may record the coming picture on other threads while this one ends: what they wrote stays for one more.
            const bool past = it->first.first && it->second.tick + 1 < tick_;
            if (past || !Keeps(it->first.second) || stale) { it = latest_.erase(it); continue; }
            if (it->second.writes) it->second.idle = 0;
            it->second.writes = 0;
            ++it;
        }
        written_ = 0;
        publish();
    }
    // DLAA is switched off: nothing is looked at until the next Next. Which buffers to keep stays known.
    void Rest()
    {
        if (!On()) return;
        latest_.clear(); bound_.Clear(); found_.Clear();
        all_ = ranks_ = reads_ = false;
        draws_ = known_ = strangers_ = 0;
        lost_ = false;
        written_ = 0;
        unheld_ = false;
        missed_.store(false, std::memory_order_relaxed);
        publish();
    }
    void Reset()
    {
        latest_.clear(); keep_.clear(); followed_.clear(); bound_.Clear(); found_.Clear();
        all_ = ranks_ = reads_ = everything_ = false;
        draws_ = known_ = strangers_ = changed_ = missing_ = 0;
        lost_ = false;
        tick_ = written_ = 0;
        unheld_ = false;
        missed_.store(false, std::memory_order_relaxed);
        publish();
    }
    bool everything() const { return everything_; }
    size_t kept() const { return keep_.size(); }
    size_t remembered() const { return latest_.size(); } // buffers whose bytes are held
    size_t written() const { return written_; } // bytes copied in this frame

    // Above the layer's own places (the viewport's). The range's start is left out: a game may put its camera elsewhere in
    // a large buffer on every frame. `size`: of a buffer bound whole.
    static uint64_t PlaceOf(uint32_t slot, uint32_t count, uint32_t size)
    {
        return uint64_t(slot + 1) << 40 | (count ? 1ull << 39 | uint64_t(count) * 16 : uint64_t(size));
    }
private:
    static constexpr size_t kKeep = 128, kKeepFollowed = 512; // buffers; a game's pool for its camera may be long
    static constexpr uint64_t kKeepTicks = 600;
    static constexpr uint32_t kNewWeight = 8; // pictures without a new buffer that make up for one with
    static uint32_t bit(uint64_t buffer) { return uint32_t((buffer * 0x9E3779B97F4A7C15ull) >> 56); } // 256 bits
    bool followed_slot(uint32_t slot) const
    {
        for (const uint64_t p : followed_) if ((p >> 40) == uint64_t(slot) + 1) return true;
        return false;
    }
    // What this frame showed: the buffers its draws had bound for longest are the ones to keep. A game that takes its
    // constant buffers from a pool has others at the same places on the next frame: all of the pool is learned in time,
    // and when it never ends every buffer is kept.
    void learn()
    {
        ++tick_;
        if (draws_) {
            std::vector<Block> top = bound_.all();
            std::stable_sort(top.begin(), top.end(), [](const Block& a, const Block& b) { return a.weight > b.weight; });
            size_t taken = 0;
            for (const Block& b : top) { // `place`: whether it was bound at a followed slot
                if (!b.place && ++taken > kBlocksRead) continue;
                Kept& k = keep_[b.buffer];
                k.tick = tick_;
                k.bytes = (std::max)(k.bytes, b.size);
                if (b.place) k.followed = tick_;
            }
            if (reads_) {
                changed_ = strangers_ > known_ ? changed_ + 1 : 0;
                // Not only in a row: a game that makes a new buffer on every third picture is never learned either.
                missing_ = lost_ ? missing_ + kNewWeight : missing_ - (missing_ != 0);
                if (changed_ > kKeep || missing_ > kKeepFollowed * kNewWeight) everything_ = true; // no pool that comes round again
            }
        }
        for (auto it = keep_.begin(); it != keep_.end();) it = it->second.tick + kKeepTicks < tick_ ? drop(it) : std::next(it);
        // Those at a followed slot go last, and more of them are kept: one bound again on a picture it was not written on must
        // still be known, and in a pool that is longer than what is kept every buffer would be let go of right before its turn.
        size_t followed = 0;
        for (const auto& k : keep_) followed += k.second.followed && k.second.followed + kKeepTicks >= tick_;
        const size_t most = kKeep + (std::min)(followed, kKeepFollowed - kKeep);
        while (keep_.size() > most)
            drop(std::min_element(keep_.begin(), keep_.end(), [](const auto& a, const auto& b) {
                return std::pair{a.second.followed, a.second.tick} < std::pair{b.second.followed, b.second.tick};
            }));
        bound_.Clear();
        found_.Clear();
        draws_ = known_ = strangers_ = 0;
        lost_ = false;
        unheld_ = false;
        missed_.store(false, std::memory_order_relaxed);
    }
    struct Kept {
        uint64_t tick = 0, followed = 0; // the tick it was last bound at, and at a followed slot
        uint32_t bytes = 0;              // how far into it its draws read
    };
    bool wanted(const Kept& k) const { return all_ || (k.followed && k.followed + kKeepTicks >= tick_); }
    std::unordered_map<uint64_t, Kept>::iterator drop(std::unordered_map<uint64_t, Kept>::iterator it)
    {
        latest_.erase({0, it->first}); // its next writes are missed
        return keep_.erase(it);
    }
    void publish()
    {
        uint64_t bits[4] = {};
        if (reads_)
            for (const auto& k : keep_) if (wanted(k.second)) bits[bit(k.first) >> 6] |= 1ull << (bit(k.first) & 63);
        for (int i = 0; i < 4; ++i) bits_[i].store(reads_ && everything_ ? ~0ull : bits[i], std::memory_order_relaxed);
        uint64_t slots = ranks_ ? ~0ull : 0;
        for (const uint64_t p : followed_) if ((p >> 40) && (p >> 40) <= 64) slots |= 1ull << ((p >> 40) - 1);
        slots_.store(slots, std::memory_order_relaxed);
        reading_.store(reads_, std::memory_order_relaxed);
        on_.store(reads_ || ranks_, std::memory_order_relaxed);
    }
    struct Hash { size_t operator()(const std::pair<uint64_t, uint64_t>& k) const { return size_t((k.first * 0x9E3779B97F4A7C15ull ^ k.second) * 0xff51afd7ed558ccdull >> 8); } };

    static constexpr uint32_t kFewWrites = 8;
    static constexpr uint32_t kIdleTicks = 60; // frames without a write
    struct Latest { Bytes bytes; uint32_t writes = 0, idle = 0; uint64_t tick = 0; Lost lost = Lost::NotWritten; }; // no bytes: not known
    std::unordered_map<std::pair<uint64_t, uint64_t>, Latest, Hash> latest_; // by context and buffer
    std::unordered_map<uint64_t, Kept> keep_;
    std::vector<uint64_t> followed_;
    BlockRank bound_, found_; // this frame's buffers (all it bound), and the blocks that can be read
    bool all_ = false, ranks_ = false, reads_ = false, everything_ = false, unheld_ = false, lost_ = false;
    Lost lost_why_ = Lost::New;
    uint32_t draws_ = 0, known_ = 0, strangers_ = 0, changed_ = 0, missing_ = 0;
    uint64_t tick_ = 0;
    size_t written_ = 0;
    std::array<std::atomic<uint64_t>, 4> bits_{};
    std::atomic<uint64_t> slots_{0};
    std::atomic<bool> on_{false}, reading_{false}, missed_{false};
};

} // namespace na::taa
