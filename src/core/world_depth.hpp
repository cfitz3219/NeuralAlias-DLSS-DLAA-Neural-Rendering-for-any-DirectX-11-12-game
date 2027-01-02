#pragma once
// VARIANT: depth/world-kept-through-a-clear. Some games draw the world, empty the depth, and draw what the player holds
// (or a cockpit) into the empty depth, so that it never cuts into a wall. At the hand-over the depth then holds the held
// thing alone and the world reads as infinitely far: DLSS and Frame Generation move everything behind it wrongly.
//
// Just before such a clear the depth is copied, and at the hand-over each pixel that is still empty gets the world's
// depth back. Whether a clear is of this kind is read from the two pictures of depth, not from the game: what was drawn
// after it covers less than half of the picture, and much less than what was there before. A small far-off scene drawn
// first (a sky with distant hills, cleared before the world itself) is the other way round and is left alone.
// Both APIs run the same program (host_dx12/world_depth_pass.hpp).
#include <cstdint>
#include <mutex>

namespace na::world_depth {

// Of `all` looked-at pixels, `after` hold depth drawn after the clear and `before` held depth before it. `was`: the last
// picture was put back; a weapon raised to the eye grows, and must not switch the world off.
inline bool PutBack(uint32_t after, uint32_t before, uint32_t all, bool was)
{
    if (!after || !before) return false; // a clear nothing was drawn after says nothing yet
    return was ? uint64_t(after) * 5 < uint64_t(all) * 4 && before >= after : uint64_t(after) * 2 < all && uint64_t(before) * 2 > uint64_t(after) * 3;
}

// Whether copying at such a clear is worth it in this game: looked at for a while, kept while pictures are put back, and
// looked at again now and then when they are not.
class Watch {
public:
    static constexpr uint32_t kLook = 60, kRest = 900, kMisses = 300;
    bool Want()
    {
        std::lock_guard lock(m_);
        if (used_ || looks_ < kLook) { ++looks_; return true; }
        if (++rested_ >= kRest) { rested_ = 0; looks_ = 0; }
        return false;
    }
    // One picture's answer from the graphics card, some pictures late. True when the way it works changed (for the log).
    bool Said(bool put_back)
    {
        std::lock_guard lock(m_);
        const bool before = used_;
        if (put_back) { used_ = true; misses_ = 0; }
        else if (used_ && ++misses_ >= kMisses) { used_ = false; misses_ = 0; rested_ = 0; looks_ = kLook; }
        return used_ != before;
    }
    bool Used() const { std::lock_guard lock(m_); return used_; }
private:
    mutable std::mutex m_;
    uint32_t looks_ = 0, rested_ = 0, misses_ = 0;
    bool used_ = false;
};

// numbers: 0 pixels with depth now, 4 with depth before the clear, 8 looked at, 12 the empty depth, 16 put back (kept
// from one picture to the next). STEP 0 begins (EMPTY 0 or 1), 1 counts every eighth pixel, 2 decides, 3 puts back.
constexpr char kHlsl[] = R"(
Texture2D<float> world : register(t0);
RWTexture2D<float> depth : register(u0);
RWByteAddressBuffer numbers : register(u1);
#if STEP == 0
[numthreads(1,1,1)] void main() { numbers.Store4(0, uint4(0, 0, 0, asuint(float(EMPTY)))); }
#elif STEP == 1
[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    depth.GetDimensions(w, h);
    const uint2 p = id.xy * 8 + 4;
    if (p.x >= w || p.y >= h) return;
    const float empty = asfloat(numbers.Load(12));
    uint was;
    numbers.InterlockedAdd(8, 1, was);
    if (depth[p] != empty) numbers.InterlockedAdd(0, 1, was);
    if (world.Load(int3(p, 0)) != empty) numbers.InterlockedAdd(4, 1, was);
}
#elif STEP == 2
[numthreads(1,1,1)] void main()
{
    const uint3 n = numbers.Load3(0);
    const bool was = numbers.Load(16) != 0;
    bool back = n.x != 0 && n.y != 0;
    if (was) back = back && n.x * 5 < n.z * 4 && n.y >= n.x;
    else back = back && n.x * 2 < n.z && n.y * 2 > n.x * 3;
    numbers.Store(16, back ? 1 : 0);
}
#else
[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID)
{
    if (numbers.Load(16) == 0) return;
    uint w, h;
    depth.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    if (depth[id.xy] == asfloat(numbers.Load(12))) depth[id.xy] = world.Load(int3(id.xy, 0));
}
#endif
)";
constexpr uint32_t kNumbersBytes = 32, kSteps = 5; // the programs: begin with 0, begin with 1, count, decide, put back

} // namespace na::world_depth
