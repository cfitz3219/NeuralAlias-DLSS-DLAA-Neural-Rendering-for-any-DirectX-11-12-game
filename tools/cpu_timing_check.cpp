// Offline only. From the repo root: cl /O2 /EHsc /std:c++17 /Isrc tools\cpu_timing_check.cpp
#include "host_dx12/native11/cpu_timing.hpp"
#include <cstdio>
#include <initializer_list>
#include <cstdint>

int main()
{
    using namespace na::native11::cpu_timing;
    for (unsigned draws : {1000u, 7853u, 8000u}) {
        Sampler s;
        s.seed = 314159;
        uint64_t total = 0, by_draw[8]{}, by_frame[8]{};
        unsigned hits = 0;
        for (unsigned frame = 0; frame < 1920; ++frame) {
            for (unsigned j = 0; j < draws; ++j) {
                const unsigned w = s.Next();
                if (w != 0 && w != kGroup) return 1;
                hits += w != 0;
                if (!s.slot) {
                    if (hits != 1) return 2;
                    hits = 0;
                }
                total += w;
                by_draw[j % 8] += w;
                by_frame[frame % 8] += w;
            }
        }
        if (total != 1920ull * draws) return 3;
        // A repeating task used to be seen every time or never. Exercise all
        // eight positions, both across frames and within a draw stream.
        for (unsigned k = 0; k < 8; ++k) {
            for (auto sum : {by_frame[k], by_draw[k]}) {
                const double ratio = double(sum) / double(total);
                if (ratio < .115 || ratio > .135) return 4;
            }
        }
        std::printf("%u draws per frame, %llu weighted across 1920 frames\n", draws, static_cast<unsigned long long>(total));
    }
    return 0;
}
