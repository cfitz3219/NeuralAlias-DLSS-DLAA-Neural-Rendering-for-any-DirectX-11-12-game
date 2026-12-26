// How sharp the game's textures are asked for at each level. A trial gave Performance under block shading -1.00, coarser
// than DLAA at twice the resolution needed; d05feb68 put the one table back for every way of drawing a level.
#include "test_support.hpp"
#include "host_dx12/settings.hpp"
using namespace na::settings;

int main() { return test::run({
    {"automatic: the lower the level draws, the finer the textures it asks for (d05feb68)", [] {
        Settings s;
        s.j2_texture_detail_x100.store(1);
        const auto shown = [&](uint32_t level) { s.j2_level_shown.store(level); return LodBiasX100(s); };
        const int dlaa = shown(0), quality = shown(1), performance = shown(2), balanced = shown(3);
        CHECK(quality < dlaa && balanced < quality && performance < balanced);
        CHECK(dlaa == -100 && quality == -158 && balanced == -200 && performance == -225);
    }},
    {"a value picked by hand is used at every level, down to -3.00", [] {
        Settings s;
        for (uint32_t level : {0u, 1u, 2u, 3u}) {
            s.j2_level_shown.store(level);
            s.j2_texture_detail_x100.store(-120); CHECK(LodBiasX100(s) == -120);
            s.j2_texture_detail_x100.store(0); CHECK(LodBiasX100(s) == 0);
            s.j2_texture_detail_x100.store(-900); CHECK(LodBiasX100(s) == -300);
        }
    }},
}); }
