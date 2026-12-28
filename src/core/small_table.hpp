#pragma once
// A small fixed table of living things (a game's swap chains, its devices). A new one takes a free
// place; only when every place is in use does it take the one nobody has asked for the longest.
// Counting round the table instead gave away the place of the chain the game is playing on as soon
// as a launcher, a video or a browser window had made and dropped enough others.
#include <cstddef>
#include <cstdint>

namespace na {

template <size_t N>
class SmallTable {
public:
    // Entry `i` was made or asked for. The caller holds the table's lock.
    void Used(size_t i) { used_[i] = ++clock_; }
    // free(i): the place holds nothing.
    template <typename Free>
    size_t Take(Free free)
    {
        size_t place = N;
        for (size_t i = 0; i < N && place == N; ++i)
            if (free(i)) place = i;
        if (place == N) {
            place = 0;
            for (size_t i = 1; i < N; ++i)
                if (used_[i] < used_[place]) place = i;
        }
        Used(place);
        return place;
    }
private:
    uint64_t used_[N] = {}, clock_ = 0;
};

} // namespace na
