// A game's shader list, kept on disk so its next start is quicker. The first version rewrote a nearly full list about every two
// seconds while the game played, and could build again right after a launch that crashed in the middle of it (83a64ab0).
#include "test_support.hpp"
#include "core/pipeline_store.hpp"
#include <filesystem>
using namespace na::pipelines;

int main() { return test::run({
    {"a nearly full list is written again once, not over and over during play", [] {
        const auto folder = std::filesystem::temp_directory_path() / "na_pipeline_store_test";
        std::filesystem::remove_all(folder);
        {
            Store store(folder);
            std::vector<Store::NewRecipe> many;
            for (uint32_t i = 0; i < 18000; ++i) { // all of them asked for in this launch, so none can go
                std::vector<uint8_t> body(8);
                std::memcpy(body.data(), &i, sizeof i);
                many.push_back({Fingerprint(body.data(), body.size()), {}, body});
            }
            CHECK(store.Append({}, many));
            TidyWhen when(false);
            unsigned rewrites = 0;
            for (int64_t now = 0; now < 60 * 60 * 1000; now += 2000) { // an hour of play, looked at every two seconds
                if (!when.Due(now, store.Bytes(), store.Recipes())) continue;
                std::unordered_set<Key, KeyHash> blobs;
                const bool ok = store.Tidy(blobs);
                when.Tried(now, ok, store.Bytes(), store.Recipes());
                ++rewrites;
            }
            CHECK(rewrites == 1);
        }
        std::filesystem::remove_all(folder);
    }},
    {"a disk that refuses is asked three times at most, minutes apart", [] {
        TidyWhen when(true);
        std::vector<int64_t> asked;
        for (int64_t now = 0; now < 60 * 60 * 1000; now += 2000)
            if (when.Due(now, kMaxBytes, kMaxRecipes)) { asked.push_back(now); when.Tried(now, false, kMaxBytes, kMaxRecipes); }
        CHECK(asked.size() == 3 && asked[1] - asked[0] >= 5 * 60 * 1000 && asked[2] - asked[1] >= 5 * 60 * 1000);
    }},
    {"after a launch that ended in the middle, the next one builds nothing", [] {
        int note = Unfinished::Next(0);           // this launch builds, and crashes: its note stays
        CHECK(Unfinished::MayBuild(0) && !Unfinished::MayBuild(note));
        note = Unfinished::Next(note);
        CHECK(Unfinished::MayBuild(note));        // one more try
        note = Unfinished::Next(note);            // that ended in the middle too
        for (int launch = 0; launch < 9; ++launch, note = Unfinished::Next(note)) CHECK(!Unfinished::MayBuild(note));
        CHECK(Unfinished::MayBuild(note));
    }},
}); }
