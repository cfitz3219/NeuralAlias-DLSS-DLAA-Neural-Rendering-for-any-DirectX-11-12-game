#pragma once
#include <cstdint>

namespace na::fold {
// VARIANT: fold/performance-centre. A shading rate is a request. Require
// two informative frames and evidence across at least half the regions.
// Hysteresis keeps moving edges from switching conventions every frame.
class BlockEvidence {
    uint64_t record_ = 0, source_ = 0, last_ = 0, prior_ = 0;
public:
    void Clear(uint64_t record)
    {
        record_ = record;
        source_ = last_ = prior_ = 0;
    }

    void Observe(uint64_t record, uint64_t source, uint64_t frame, const uint32_t (&votes)[8])
    {
        if (record <= record_) return; // leases can retire out of order
        record_ = record;
        if (source != source_ || frame <= last_ || frame - last_ > 8) Clear(record);
        if (!source) return;
        unsigned sites = 0, matches = 0, regions = 0;
        for (uint32_t v : votes) {
            sites += v >> 16;
            matches += v & 65535u;
            regions += (v & 65535u) >= 4;
        }
        // Flat or insufficient evidence can be a return to full-rate
        // shading. Do not keep applying the previous scene's convention.
        if (sites < 64) { Clear(record); return; }
        if (regions < 4 || matches * 4 < sites * (prior_ ? 2u : 3u)) {
            Clear(record);
            return;
        }
        source_ = source;
        prior_ = last_;
        last_ = frame;
    }

    bool Use(uint64_t source, uint64_t frame, uint64_t rate_since) const
    {
        return prior_ > rate_since && source == source_ && frame > last_ && frame - last_ <= 8;
    }
};
}
