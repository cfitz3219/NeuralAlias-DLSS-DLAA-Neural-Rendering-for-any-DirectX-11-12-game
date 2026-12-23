#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace na::native11 {

// Only for immediate writes under the provider mutex. All consumers of
// these copies also hold that mutex. Fire copies out before dropping it.
// A slot still referenced by a draw, split vote or held camera must keep
// its old identity and contents. No weak references or raw views escape.
class CameraCopies {
public:
    static constexpr size_t kMaxBytes = 4096;
    using Bytes = std::vector<uint8_t>;

    struct Counts {
        uint64_t copied = 0, reused = 0;
    };
    std::shared_ptr<const Bytes> Copy(const void* data, size_t size, Counts& counts)
    {
        const auto* begin = static_cast<const uint8_t*>(data);
        if (size > kMaxBytes) return std::make_shared<const Bytes>(begin, begin + size);
        auto& slot = slots_[next_++ % slots_.size()];
        ++counts.copied;
        if (slot.use_count() == 1) {
            counts.reused += size <= slot->capacity();
            slot->assign(begin, begin + size);
        } else slot = std::make_shared<Bytes>(begin, begin + size);
        return slot;
    }

private:
    std::array<std::shared_ptr<Bytes>, 16> slots_;
    size_t next_ = 0;
};

} // namespace na::native11
