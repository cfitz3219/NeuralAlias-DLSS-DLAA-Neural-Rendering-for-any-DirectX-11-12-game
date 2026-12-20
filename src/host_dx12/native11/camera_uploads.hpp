#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace na::native11 {

// Per context. A successful Map holds the buffer live through Unmap.
// Remember its immutable ByteWidth only for that interval. Most games have
// just one open mapping here, so that pair needs no hash node.
class CameraMappings {
public:
    struct Mapping { void* data = nullptr; uint32_t size = 0; };

    void Remember(uint64_t id, Mapping m)
    {
        if (id == first_id_ || (!first_id_ && (others_.empty() || !others_.count(id)))) {
            first_id_ = id;
            first_ = m;
        } else others_[id] = m;
    }
    const Mapping* Find(uint64_t id) const
    {
        if (first_id_ == id && id) return &first_;
        if (others_.empty()) return nullptr;
        const auto it = others_.find(id);
        return it == others_.end() ? nullptr : &it->second;
    }
    void Forget(uint64_t id)
    {
        if (first_id_ == id) { first_id_ = 0; first_ = {}; }
        else if (!others_.empty()) others_.erase(id);
    }

private:
    uint64_t first_id_ = 0;
    Mapping first_;
    std::unordered_map<uint64_t, Mapping> others_;
};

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
