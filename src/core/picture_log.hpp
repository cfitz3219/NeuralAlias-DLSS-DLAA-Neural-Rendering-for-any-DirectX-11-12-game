#pragma once
// What was noted about each picture, kept under the picture's number. A part that judges a picture later (the graphics card
// answers a few pictures behind) asks for the note of THAT picture, not for the newest one: scene, counts and answer must
// describe the same picture (docs/architecture.md, rule 2). Thread-safe; no DirectX in it.
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace na {

template <class T, std::size_t Kept = 64> class PictureLog {
public:
    void Note(uint64_t picture, const T& value)
    {
        std::lock_guard<std::mutex> lock(m_);
        at_[picture % Kept] = {picture, true, value};
    }
    // False: nothing was noted for this picture, or it is too long ago.
    bool Find(uint64_t picture, T& value) const
    {
        std::lock_guard<std::mutex> lock(m_);
        const Entry& e = at_[picture % Kept];
        if (!e.used || e.picture != picture) return false;
        value = e.value;
        return true;
    }
    void Clear()
    {
        std::lock_guard<std::mutex> lock(m_);
        at_ = {};
    }

private:
    struct Entry { uint64_t picture = 0; bool used = false; T value{}; };
    mutable std::mutex m_;
    std::array<Entry, Kept> at_{};
};

} // namespace na
