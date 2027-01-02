// How long a constant block stays bound (host_dx12/observe/bind_time.hpp). Synthetic recordings only.
#include "test_support.hpp"
#include "host_dx12/observe/bind_time.hpp"

#include <map>
#include <vector>

using na::observe::BindTime;

namespace {
struct Binding { uint32_t param = 0, compute = 0; uint64_t op_index = 0; int block = 0; };
struct Recording {
    std::vector<Binding> bindings;
    uint64_t op = 0;
    void Bind(uint32_t param, int block, uint32_t compute = 0) { bindings.push_back({param, compute, ++op, block}); }
    void Table(uint32_t param, std::initializer_list<int> blocks)
    {
        ++op;
        for (const int block : blocks) bindings.push_back({param, 0, op, block});
    }
    void Draw() { ++op; }
    std::map<int, uint64_t> Held() const
    {
        std::map<int, uint64_t> held;
        BindTime time(op);
        for (auto it = bindings.rbegin(); it != bindings.rend(); ++it) held[it->block] += time.InPlace(*it);
        return held;
    }
};
int Longest(const Recording& r)
{
    const auto held = r.Held();
    int best = -1;
    uint64_t most = 0;
    for (const auto& [block, time] : held) if (time > most) { most = time; best = block; }
    return best;
}
constexpr int kCamera = 5000, kWeapon = 5001;
} // namespace

int main()
{
    return test::run({
        {"a camera bound once before many objects comes first", [] {
            Recording r;
            r.Bind(0, kCamera);
            for (int object = 0; object < 331; ++object) { r.Bind(1, object); r.Draw(); }
            CHECK(Longest(r) == kCamera);
            const auto held = r.Held();
            CHECK(held.at(kCamera) == 1 + 331 * 2);
            for (int object = 0; object < 331; ++object) CHECK(held.at(object) == 2);
        }},
        {"a camera bound again for every draw comes first as well", [] {
            Recording r;
            for (int object = 0; object < 331; ++object) { r.Bind(0, kCamera); r.Bind(1, object); r.Draw(); }
            CHECK(Longest(r) == kCamera);
            CHECK(r.Held().at(kCamera) == 331 * 3);
        }},
        {"a held weapon's camera counts for the weapon's draws alone, however both are bound", [] {
            for (const bool once : {true, false}) {
                Recording r;
                const auto pass = [&](int camera, int first, int draws) {
                    if (once) r.Bind(0, camera);
                    for (int i = 0; i < draws; ++i) { if (!once) r.Bind(0, camera); r.Bind(1, first + i); r.Draw(); }
                };
                pass(kCamera, 0, 300);
                pass(kWeapon, 300, 10);
                const auto held = r.Held();
                CHECK(held.at(kCamera) >= 25 * held.at(kWeapon));
            }
        }},
        {"the blocks of one table are replaced together, and compute bindings replace no graphics ones", [] {
            Recording r;
            r.Table(2, {1, 2, 3});
            r.Bind(2, 9, 1);
            r.Draw();
            r.Draw();
            r.Table(2, {4, 2, 3});
            r.Draw();
            const auto held = r.Held();
            CHECK(held.at(1) == 4);
            CHECK(held.at(2) == 4 + 2);
            CHECK(held.at(4) == 2);
            CHECK(held.at(9) == 5);
        }},
        {"a parameter no root signature has says nothing", [] {
            Recording r;
            r.Bind(4000000000u, 1);
            for (int i = 0; i < 50; ++i) r.Draw();
            CHECK(r.Held().at(1) == 1);
        }},
    });
}
