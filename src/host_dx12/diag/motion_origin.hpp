#pragma once
#include <cstdint>
#include <atomic>
#include <chrono>

namespace na::diag {
// Process IDs and frame counters can be reused between two comparison runs.
inline unsigned long long MotionSession() {
    using namespace std::chrono;
    static const auto start=duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    return static_cast<unsigned long long>(start);
}

// Assigned under the compute-flow recording lock. The process and this ID
// distinguish multiple recordings for the same present (including primes).
// Zero ID means there was no such recording. The capture carries the exact
// ticket rather than the latest global counters from a different frame.
struct MotionOrigin {
    uint64_t id=0, source=0, previous=0, frame=0;
    uint32_t checks=0, active=0;
    uint8_t api=0, no_pair=0, block_x=0, block_y=0;
};
// Captures request the corresponding retired decision automatically. A late
// capture can miss retirement, but it can never match another recording.
inline std::atomic<uint64_t> motion_capture_ids[256]{};
inline void RequestMotionTrace(uint64_t id) {
    if (id) motion_capture_ids[id % 256].store(id, std::memory_order_relaxed);
}
inline bool MotionTraceRequested(uint64_t id) {
    return id && motion_capture_ids[id % 256].load(std::memory_order_relaxed)==id;
}
} // namespace na::diag
