#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace na::capture::retention {

struct Candidate {
    uint64_t created;
    uint64_t bytes;
};

// Subtraction avoids wrapping when a capture estimate or reserve is unusually large.
inline bool HasRoom(uint64_t free_bytes, uint64_t reserve, uint64_t capture_bytes)
{
    return free_bytes >= reserve && free_bytes - reserve >= capture_bytes;
}

inline bool CanReclaim(uint64_t free_bytes, uint64_t reserve, uint64_t capture_bytes,
                       const std::vector<Candidate>& candidates)
{
    for (const auto& candidate : candidates) {
        if (HasRoom(free_bytes, reserve, capture_bytes)) return true;
        free_bytes += (std::min)(UINT64_MAX - free_bytes, candidate.bytes);
    }
    return HasRoom(free_bytes, reserve, capture_bytes);
}

inline bool Older(const Candidate& a, const Candidate& b)
{
    return a.created < b.created;
}

} // namespace na::capture::retention
