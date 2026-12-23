#pragma once
// What a game's pipelines are made of, kept on disk between launches (observe/pipelines_ahead.cpp builds
// them from here before the game asks for them). Plain files, no DirectX: a recipe is a run of bytes this
// file does not interpret, plus the fingerprints of the blobs it needs (shader programs, root signatures),
// each kept once however many recipes share it.
//
// recipes.bin only ever grows at its end, blobs before the recipes that use them, every record with its own
// checksum. A launch that ends in the middle of a write leaves a torn last record: reading stops there and
// the file is cut back to the last whole one. uses.bin says in which session each recipe was last asked for,
// so what a game (or a new version of it) no longer uses goes away by itself.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace na::pipelines {

struct Key {
    uint64_t a = 0, b = 0;
    bool operator==(const Key& o) const { return a == o.a && b == o.b; }
    explicit operator bool() const { return (a | b) != 0; }
};
struct KeyHash {
    size_t operator()(const Key& k) const { return static_cast<size_t>(k.a ^ (k.b >> 7)); }
};

// 128-bit fingerprint (MurmurHash3 x64, public domain): several GB/s, so naming a shader costs microseconds.
inline Key Fingerprint(const void* data, size_t size)
{
    const auto rotl = [](uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    const auto mix = [](uint64_t k) {
        k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ull; return k ^ (k >> 33);
    };
    constexpr uint64_t c1 = 0x87c37b91114253d5ull, c2 = 0x4cf5ad432745937full;
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h1 = 0x4e41, h2 = 0x4e41;
    size_t left = size;
    for (; left >= 16; left -= 16, p += 16) {
        uint64_t k1, k2;
        std::memcpy(&k1, p, 8);
        std::memcpy(&k2, p + 8, 8);
        h1 ^= rotl(k1 * c1, 31) * c2; h1 = (rotl(h1, 27) + h2) * 5 + 0x52dce729;
        h2 ^= rotl(k2 * c2, 33) * c1; h2 = (rotl(h2, 31) + h1) * 5 + 0x38495ab5;
    }
    uint64_t k1 = 0, k2 = 0;
    if (left) std::memcpy(&k1, p, left < 8 ? left : 8);
    if (left > 8) std::memcpy(&k2, p + 8, left - 8);
    h2 ^= rotl(k2 * c2, 33) * c1;
    h1 ^= rotl(k1 * c1, 31) * c2;
    h1 ^= size; h2 ^= size;
    h1 += h2; h2 += h1;
    h1 = mix(h1); h2 = mix(h2);
    h1 += h2; h2 += h1;
    return {h1, h2};
}

struct View {
    const uint8_t* data = nullptr;
    size_t size = 0;
};
struct Recipe {
    Key key;               // fingerprint of `body`
    std::vector<Key> uses; // the blobs it needs
    View body;             // points into Contents::file
    uint32_t last = 0;     // session it was last asked for
};
struct Contents {
    std::vector<uint8_t> file; // everything below points into it
    std::unordered_map<Key, View, KeyHash> blobs;
    std::vector<Recipe> recipes; // in the order the game first asked for them
    uint32_t session = 0;        // sessions completed so far
    uint64_t bytes = 0;
    size_t stale = 0;            // recipes left out: not asked for in kKeepSessions sessions
};

constexpr uint32_t kKeepSessions = 20;
constexpr uint64_t kMaxBytes = 256ull << 20;
constexpr size_t kMaxRecipes = 20000;

// When the file is written anew, which costs reading and writing all of it while the game plays: when recipes have gone
// stale, or when it is nearly full, and then not again until it has really grown. A few times a launch at most, and
// after the disk refused only minutes later.
class TidyWhen {
public:
    static constexpr int kMost = 3;
    static constexpr int64_t kAfterRefusalMs = 5 * 60 * 1000;
    explicit TidyWhen(bool stale) : stale_(stale) {}
    bool Due(int64_t now_ms, uint64_t bytes, size_t recipes) const
    {
        if (tries_ >= kMost || now_ms < not_before_) return false;
        const bool nearly_full = bytes > kMaxBytes / 4 * 3 || recipes > kMaxRecipes / 4 * 3;
        const bool grown = !done_ || bytes >= bytes_ + kMaxBytes / 8 || recipes >= recipes_ + kMaxRecipes / 8;
        return stale_ || (nearly_full && grown);
    }
    // After a try: `bytes` and `recipes` are what the file holds now.
    void Tried(int64_t now_ms, bool ok, uint64_t bytes, size_t recipes)
    {
        ++tries_;
        if (!ok) { not_before_ = now_ms + kAfterRefusalMs; return; }
        done_ = true; stale_ = false;
        bytes_ = bytes; recipes_ = recipes;
    }
private:
    bool stale_ = false, done_ = false;
    int tries_ = 0;
    int64_t not_before_ = INT64_MIN;
    uint64_t bytes_ = 0;
    size_t recipes_ = 0;
};

// The note that lies beside the file while pipelines are being built counts launches in a row that ended in the middle
// of it. One such launch and the next one builds nothing; the one after that tries once more; if that ends in the
// middle too, the next nine build nothing.
struct Unfinished {
    static constexpr int kStartAgain = 12;
    static bool MayBuild(int note) { return note <= 0 || note == 2 || note >= kStartAgain; }
    static int Next(int note) { return note <= 0 || note >= kStartAgain ? 1 : note + 1; } // while building, and for a launch that builds nothing
};

// The device pipelines are built on. A game may make a device only to look at a graphics card and drop it again; the
// one it makes pipelines on is the one it draws with. Until that is known the newest one counts.
class DeviceChoice {
public:
    // True: build on this one from now on.
    bool Offer(const void* device, bool made_a_pipeline)
    {
        if (device == device_) { sure_ = sure_ || made_a_pipeline; return false; }
        if (sure_ || !device) return false;
        device_ = device; sure_ = made_a_pipeline;
        return true;
    }
private:
    const void* device_ = nullptr;
    bool sure_ = false;
};

class Store {
public:
    explicit Store(std::filesystem::path folder) : folder_(std::move(folder)) {}

    // Everything readable. False: nothing kept yet, or a file of another version (started again).
    bool Load(Contents& out)
    {
        out = {};
        std::error_code ec;
        const auto path = folder_ / "recipes.bin";
        const uint64_t on_disk = std::filesystem::file_size(path, ec);
        if (ec) return false;
        Header h{};
        if (on_disk < sizeof h || on_disk > kMaxBytes * 2 || !ReadAll(path, on_disk, out.file)) return Restart(out);
        std::memcpy(&h, out.file.data(), sizeof h);
        if (h.magic != kMagic || h.version != kVersion) return Restart(out);
        size_t at = sizeof h;
        while (at + sizeof(Record) <= out.file.size()) {
            Record r{};
            std::memcpy(&r, out.file.data() + at, sizeof r);
            if (r.size > out.file.size() - at - sizeof r) break;
            const uint8_t* data = out.file.data() + at + sizeof r;
            if (r.kind == kBlob) {
                if (!(Fingerprint(data, r.size) == r.key)) break;
                out.blobs[r.key] = {data, r.size};
            } else if (r.kind == kRecipe) {
                Recipe one;
                if (!ParseRecipe(data, r.size, one) || !(one.key == r.key)) break;
                bool whole = true;
                for (const Key& k : one.uses) whole = whole && out.blobs.count(k);
                if (whole) out.recipes.push_back(std::move(one));
            } else break;
            at += sizeof r + r.size;
        }
        if (at != out.file.size()) std::filesystem::resize_file(path, at, ec); // a torn end
        if (ec) return Restart(out);
        bytes_ = out.bytes = at;
        recipes_ = out.recipes.size();
        LoadUses(out);
        return true;
    }

    // One batch of new blobs and recipes, written together. False once the store is full or the disk refuses.
    struct NewBlob { Key key; std::vector<uint8_t> data; };
    struct NewRecipe { Key key; std::vector<Key> uses; std::vector<uint8_t> body; };
    bool Append(const std::vector<NewBlob>& blobs, const std::vector<NewRecipe>& recipes)
    {
        std::vector<uint8_t> out;
        if (!bytes_) Put(out, Header{kMagic, kVersion});
        for (const auto& b : blobs) PutRecord(out, kBlob, b.key, b.data.data(), b.data.size());
        for (const auto& r : recipes) PutRecipe(out, r.key, r.uses, r.body.data(), r.body.size());
        if (bytes_ + out.size() > kMaxBytes || recipes_ + recipes.size() > kMaxRecipes) return false;
        std::error_code ec;
        std::filesystem::create_directories(folder_, ec);
        std::ofstream f(folder_ / "recipes.bin", std::ios::binary | (bytes_ ? std::ios::app : std::ios::trunc));
        f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
        f.flush();
        if (!f) return false;
        bytes_ += out.size();
        recipes_ += recipes.size();
        return true;
    }

    // `session`: this launch's number. `last`: per recipe, the session it was last asked for.
    bool SaveUses(uint32_t session, const std::unordered_map<Key, uint32_t, KeyHash>& last)
    {
        std::vector<uint8_t> out;
        Put(out, Header{kUsesMagic, kVersion});
        Put(out, session);
        Put(out, static_cast<uint32_t>(last.size()));
        for (const auto& u : last) { Put(out, u.first.a); Put(out, u.first.b); Put(out, u.second); }
        Put(out, Fingerprint(out.data(), out.size()).a);
        return Replace("uses.bin", out);
    }

    // Writes the file again, once, without stale recipes and without blobs nobody needs any more. When that still fills
    // more than half of it, also without what was not asked for in the last 5 sessions, the last one, or this one.
    // Nothing is written when nothing would go. `blobs`: the ones in the file afterwards. False: the disk refused.
    bool Tidy(std::unordered_set<Key, KeyHash>& blobs)
    {
        Contents c;
        if (!Load(c)) return false;
        std::unordered_set<Key, KeyHash> kept_blobs;
        std::vector<const Recipe*> kept;
        uint64_t bytes = 0;
        for (const uint32_t window : {kKeepSessions, 5u, 1u, 0u}) {
            kept.clear();
            kept_blobs.clear();
            bytes = sizeof(Header);
            for (const Recipe& r : c.recipes) {
                if (c.session > r.last && c.session - r.last > window) continue;
                for (const Key& k : r.uses) if (kept_blobs.insert(k).second) bytes += sizeof(Record) + c.blobs[k].size;
                bytes += sizeof(Record) + sizeof(uint32_t) + r.uses.size() * sizeof(Key) + r.body.size;
                kept.push_back(&r);
            }
            if (bytes <= kMaxBytes / 2 && kept.size() <= kMaxRecipes / 2) break;
        }
        if (c.stale || kept.size() != c.recipes.size() || kept_blobs.size() != c.blobs.size()) {
            std::vector<uint8_t> out;
            out.reserve(static_cast<size_t>(bytes));
            Put(out, Header{kMagic, kVersion});
            std::unordered_set<Key, KeyHash> written;
            for (const Recipe* r : kept) {
                for (const Key& k : r->uses)
                    if (written.insert(k).second) { const View v = c.blobs[k]; PutRecord(out, kBlob, k, v.data, v.size); }
                PutRecipe(out, r->key, r->uses, r->body.data, r->body.size);
            }
            if (!Replace("recipes.bin", out)) return false;
            bytes_ = out.size();
            recipes_ = kept.size();
        }
        blobs = std::move(kept_blobs);
        return true;
    }

    uint64_t Bytes() const { return bytes_; }
    size_t Recipes() const { return recipes_; }

private:
    static constexpr uint32_t kMagic = 0x5250414Eu, kUsesMagic = 0x5550414Eu, kVersion = 1; // "NAPR", "NAPU"
    enum : uint32_t { kBlob = 1, kRecipe = 2 };
    struct Header { uint32_t magic, version; };
    struct Record { uint32_t kind, size; Key key; };

    template <typename T>
    static void Put(std::vector<uint8_t>& out, const T& v)
    {
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        out.insert(out.end(), p, p + sizeof v);
    }
    static void PutRecord(std::vector<uint8_t>& out, uint32_t kind, const Key& key, const uint8_t* data, size_t size)
    {
        Put(out, Record{kind, static_cast<uint32_t>(size), key});
        out.insert(out.end(), data, data + size);
    }
    static void PutRecipe(std::vector<uint8_t>& out, const Key& key, const std::vector<Key>& uses, const uint8_t* body, size_t size)
    {
        std::vector<uint8_t> one;
        Put(one, static_cast<uint32_t>(uses.size()));
        for (const Key& k : uses) Put(one, k);
        one.insert(one.end(), body, body + size);
        PutRecord(out, kRecipe, key, one.data(), one.size());
    }
    static bool ParseRecipe(const uint8_t* data, size_t size, Recipe& out)
    {
        uint32_t n = 0;
        if (size < sizeof n) return false;
        std::memcpy(&n, data, sizeof n);
        if (n > (size - sizeof n) / sizeof(Key)) return false;
        out.uses.resize(n);
        if (n) std::memcpy(out.uses.data(), data + sizeof n, n * sizeof(Key));
        const size_t head = sizeof n + n * sizeof(Key);
        out.body = {data + head, size - head};
        out.key = Fingerprint(out.body.data, out.body.size);
        return true;
    }
    static bool ReadAll(const std::filesystem::path& path, uint64_t size, std::vector<uint8_t>& out)
    {
        std::ifstream f(path, std::ios::binary);
        out.resize(static_cast<size_t>(size));
        f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
        return static_cast<bool>(f);
    }
    bool Restart(Contents& out)
    {
        out = {};
        bytes_ = 0; // the next Append starts the file anew
        recipes_ = 0;
        return false;
    }
    // Written whole beside the old file, then moved over it.
    bool Replace(const char* name, const std::vector<uint8_t>& data)
    {
        std::error_code ec;
        std::filesystem::create_directories(folder_, ec);
        const auto path = folder_ / name;
        auto temp = path;
        temp += ".tmp";
        {
            std::ofstream f(temp, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
            f.flush();
            if (!f) { f.close(); std::filesystem::remove(temp, ec); return false; }
        }
        std::filesystem::rename(temp, path, ec);
        if (!ec) return true;
        std::filesystem::remove(temp, ec);
        return false;
    }
    void LoadUses(Contents& c)
    {
        std::error_code ec;
        const auto path = folder_ / "uses.bin";
        const uint64_t size = std::filesystem::file_size(path, ec);
        constexpr size_t kHead = sizeof(Header) + 8, kEach = 20, kTail = 8;
        std::vector<uint8_t> f;
        if (ec || size < kHead + kTail || size > (64u << 20) || !ReadAll(path, size, f)) return;
        Header h{};
        uint32_t n = 0;
        uint64_t sum = 0;
        std::memcpy(&h, f.data(), sizeof h);
        std::memcpy(&n, f.data() + sizeof h + 4, 4);
        std::memcpy(&sum, f.data() + f.size() - kTail, 8);
        if (h.magic != kUsesMagic || h.version != kVersion || f.size() != kHead + size_t{n} * kEach + kTail ||
            Fingerprint(f.data(), f.size() - kTail).a != sum) return;
        std::memcpy(&c.session, f.data() + sizeof h, 4);
        std::unordered_map<Key, uint32_t, KeyHash> last;
        last.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
            Key k;
            uint32_t s = 0;
            const uint8_t* p = f.data() + kHead + i * kEach;
            std::memcpy(&k, p, 16);
            std::memcpy(&s, p + 16, 4);
            last[k] = s;
        }
        for (Recipe& r : c.recipes) {
            const auto it = last.find(r.key);
            r.last = it != last.end() ? it->second : c.session; // saved after the last note: new
        }
        const auto gone = std::remove_if(c.recipes.begin(), c.recipes.end(),
                                         [&](const Recipe& r) { return c.session > r.last && c.session - r.last > kKeepSessions; });
        c.stale = static_cast<size_t>(c.recipes.end() - gone);
        c.recipes.erase(gone, c.recipes.end());
    }

    std::filesystem::path folder_;
    uint64_t bytes_ = 0;
    size_t recipes_ = 0;
};

} // namespace na::pipelines
