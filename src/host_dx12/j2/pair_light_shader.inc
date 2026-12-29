R"(
// VARIANT: flow/pair-light-and-noise. One group before `accept`, in both motion programs (flow_shaders.hpp and
// j2_flow.cpp include this one text; each says before it where the words go and how far above the noise a detail must be).
// 32 x 32 places over the picture say, for this pair, by how much the whole picture became lighter or darker, and how
// large its own noise is. Only places whose measured motion is the camera's are asked: a large thing moving by itself
// would otherwise be read as noise. Too few such places, or all in one half of the picture: the words say "no light
// change, the fixed limit", and `accept` decides as it did without them.
#define LIGHT_BINS 1024
#define LIGHT_STEP 0.00025 // luma, a quarter of a 10-bit step; reaches +-0.128
#define DETAIL_BINS 512
#define DETAIL_STEP 0.0005
groupshared float pl_d[1024]; // current - previous along the camera's motion; 9: not asked
groupshared float pl_k[1024]; // local contrast
groupshared uint pl_light[LIGHT_BINS];
groupshared uint pl_detail[DETAIL_BINS];
groupshared uint pl_noise[LIGHT_BINS];
groupshared uint pl_part[4];
groupshared float pl_off;
groupshared float pl_plain;
[numthreads(32, 32, 1)]
void pair_light(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    pl_d[gi] = 9.0; pl_k[gi] = 0.0; pl_light[gi] = 0u; pl_noise[gi] = 0u;
    if (gi < DETAIL_BINS) pl_detail[gi] = 0u;
    if (gi < 4u) pl_part[gi] = 0u;
    GroupMemoryBarrierWithGroupSync();
    const int2 at = min(int2((float2(id.xy) + 0.5) * float2(w, h) / 32.0), int2(int(w) - 1, int(h) - 1));
    const float seen = t_valid[at];
    const float2 raw = t_raw[at], r = t_res[at], camera = raw - r;
    const float2 size = float2(w, h), p = float2(at) + 0.5 - float2(jitter_x, jitter_y), q = p + camera;
    const float follows = max(snap_px, 0.5); // half a step of a whole-pixel search
    if (seen > 0.0 && seen <= 1.0 && all(isfinite(raw)) && all(isfinite(r)) && all(abs(r) <= follows) &&
        all(min(p, q) >= 4.0) && all(max(p, q) <= size - 4.0)) {
        float lo = 1e9, hi = -1e9, now = 0;
        [unroll] for (int j = -1; j <= 1; ++j) [unroll] for (int i = -1; i <= 1; ++i) {
            const float l = luma(t_cur.SampleLevel(s_lin, (p + float2(i * float(w) / float(ew), j * float(h) / float(eh))) / size, 0).rgb);
            lo = min(lo, l); hi = max(hi, l);
            if (i == 0 && j == 0) now = l;
        }
        const float before = luma(t_prev.SampleLevel(s_lin, q / size, 0).rgb);
        // Black and white are cut off there: they say nothing about light or noise.
        const float end = 1.5 * PAIR_STEP;
        if (min(now, before) > end && max(now, before) < 1.0 - end) {
            pl_d[gi] = now - before; pl_k[gi] = hi - lo;
            InterlockedAdd(pl_light[uint(clamp((now - before) / LIGHT_STEP + 0.5 * LIGHT_BINS, 0.0, LIGHT_BINS - 1.0))], 1u);
            InterlockedAdd(pl_detail[uint(min((hi - lo) / DETAIL_STEP, DETAIL_BINS - 1.0))], 1u);
            InterlockedAdd(pl_part[(id.x >> 4) + 2u * (id.y >> 4)], 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        const uint n = pl_part[0] + pl_part[1] + pl_part[2] + pl_part[3];
        const uint parts = (pl_part[0] >= 4u ? 1u : 0u) + (pl_part[1] >= 4u ? 1u : 0u) + (pl_part[2] >= 4u ? 1u : 0u) + (pl_part[3] >= 4u ? 1u : 0u);
        pl_off = 0; pl_plain = -1;
        if (n >= 48u && parts >= 3u) {
            uint sum = 0, bin = 0;
            [loop] for (bin = 0; bin < LIGHT_BINS; ++bin) { sum += pl_light[bin]; if (2u * sum >= n) break; }
            // At either end the change is larger than this can say (a flash, a cut): leave it to the limits.
            if (bin > 0u && bin < LIGHT_BINS - 1u) {
                pl_off = (float(bin) + 0.5 - 0.5 * LIGHT_BINS) * LIGHT_STEP;
                if (abs(pl_off) <= LIGHT_STEP) pl_off = 0; // no light change: do not add the bins' own rounding
                sum = 0; // the plainest sixth, 24 places at least: edges leave errors that are not noise
                [loop] for (bin = 0; bin < DETAIL_BINS; ++bin) { sum += pl_detail[bin]; if (sum >= max(n / 6u, 24u)) break; }
                pl_plain = (float(bin) + 1.0) * DETAIL_STEP;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (pl_d[gi] < 8.0 && pl_k[gi] < pl_plain)
        InterlockedAdd(pl_noise[uint(min(abs(pl_d[gi] - pl_off) / LIGHT_STEP, LIGHT_BINS - 1.0))], 1u);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        float detail = texture_min;
        uint n = 0;
        if (pl_plain >= 0) {
            uint bin = 0, sum = 0;
            [loop] for (bin = 0; bin < LIGHT_BINS; ++bin) n += pl_noise[bin];
            [loop] for (bin = 0; bin < LIGHT_BINS; ++bin) { sum += pl_noise[bin]; if (2u * sum >= n) break; }
            // 1.4826: a median to a standard deviation. Rounding alone is a step / sqrt(12).
            const float noise = max(1.4826 * (float(bin) + 0.5) * LIGHT_STEP, 0.288675 * PAIR_STEP);
            detail = min(texture_min, max(PAIR_DETAIL * noise, 0.0015));
        }
        u_cnt.Store4(cnt_off + PAIR_WORDS, uint4(asuint(pl_off), asuint(detail), n, 0u));
    }
}
)"
