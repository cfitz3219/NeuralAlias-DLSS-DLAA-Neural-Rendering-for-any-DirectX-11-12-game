// Offline only. From the repo root: cl /O2 /EHsc /std:c++17 /Isrc tools\cpu_timing_check.cpp
#include "host_dx12/native11/cpu_timing.hpp"
#include <cstdio>
#include <initializer_list>
#include <cstdint>
#include <vector>

int main()
{
    using namespace na::native11::cpu_timing;
    for (unsigned block = 0; block < 256; ++block) {
        unsigned seen[8]{};
        for (unsigned start = 0; start < kCycle; start += kFrameStride) {
            unsigned count = 0;
            for (unsigned i = 0; i < kFrameStride; ++i) {
                const unsigned f = block * kCycle + start + i;
                if (SampleFrame(f)) { ++seen[f % 8]; ++count; }
            }
            if (count != 1) return 7;
        }
        for (auto n : seen) if (n != 1) return 8;
    }
    // A stable 128-frame burst must not permanently miss every sample.
    for (unsigned slot = 0; slot < 128; ++slot) {
        unsigned count = 0;
        for (unsigned f = slot; f < 128 * 256; f += 128) count += SampleFrame(f);
        if (count < 60 || count > 68) return 9;
    }
    for (unsigned draws : {1000u, 7853u, 8000u}) {
        Sampler s;
        s.seed = 314159;
        uint64_t total = 0, by_draw[8]{}, by_frame[8]{};
        std::vector<unsigned> visits(draws);
        for (unsigned frame = 0; frame < 1920; ++frame) {
            unsigned hits = 0;
            if (SampleFrame(frame)) {
                for (unsigned j = 0; j < draws; ++j) {
                    const unsigned w = s.Next(frame / kFrameStride);
                    if (w != 0 && w != kGroup) return 1;
                    visits[j] += w != 0;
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
            if (hits > 1) return 5;
            if ((frame + 1) % kCycle == 0) {
                for (auto& count : visits) {
                    if (count != 1) return 6;
                    count = 0;
                }
            }
        }
        // Production divides by timed frames. Scale back to the entire
        // interval only here, for comparison with the all-frame reference.
        if (total * kFrameStride != 1920ull * draws) return 3;
        // A repeating task used to be seen every time or never. Exercise all
        // eight positions, both across frames and within a draw stream.
        for (unsigned k = 0; k < 8; ++k) {
            for (auto sum : {by_frame[k], by_draw[k]}) {
                const double ratio = double(sum) / double(total);
                if (ratio < .115 || ratio > .135) return 4;
            }
        }
        std::printf("%u draws per frame, %llu weighted across 480 sampled frames\n", draws, static_cast<unsigned long long>(total));
    }
    return 0;
}
