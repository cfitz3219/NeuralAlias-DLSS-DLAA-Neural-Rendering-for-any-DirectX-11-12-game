// Where the graphics card's time goes in one whole frame of the game (log only; nothing the game draws changes).
// VARIANT: diag/gpu-frame-split
// Question it answers, for any DX11 game: of the game's own work, how much falls when its scene is shaded in
// blocks, and what is the rest made of: shadows, geometry, passes left per pixel (and why), compute, or what
// comes after the hand-over? One frame about every 30 s carries a timestamp wherever the KIND of work changes,
// so the parts add up to the whole frame, with the pixels shaded and corners processed in each part. Results
// are read frames later, without flushing or waiting. [diagnostics] dx11_gpu_frame_split=0 switches it off.
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace na::native11::gpu_split {

enum class Part : uint8_t {
    BeforeFirst,   // from the last Present to the game's first draw
    Shadow,        // no colour target, or a depth picture that is not the scene's
    SceneDepth,    // the scene's own depth, no colour
    Scene,         // scene draws that take the level's blocks (at DLAA: that would)
    OtherTarget,   // per pixel: drawn into a picture that is not the scene's colour
    NoDepthTest,   // per pixel: into the scene without a depth test
    SeveralTargets,// per pixel: several colour targets at once
    OtherScene,    // per pixel: none of the reasons above
    Screen,        // full-screen passes before the hand-over
    Lists,         // command lists recorded on other threads
    Compute,       // compute before the hand-over
    Ours,          // NeuralAlias's own work and waits at the hand-over
    AfterDraws,    // the game's draws after the hand-over
    AfterCompute,
    NotSplit,      // more changes of kind than one timed frame holds
    Count
};
inline const char* Name(Part p)
{
    static const char* const names[] = {"before_first_draw", "shadow_depth", "scene_depth", "scene_in_blocks", "other_target", "no_depth_test",
        "several_targets", "other_scene", "screen_passes", "recorded_lists", "compute", "neuralalias", "after_draws", "after_compute", "not_split"};
    return names[size_t(p)];
}

class Split {
public:
    struct Sum { double ms = 0; uint64_t calls = 0, pixels = 0, vertices = 0; uint32_t runs = 0; };
    // The card's own counters over the whole timed frame (D3D11 pipeline statistics, all parts summed).
    struct Counters { uint64_t ia_vertices = 0, ia_primitives = 0, vs = 0, ps = 0, c_invocations = 0, c_primitives = 0, cs = 0; };
    struct Result {
        Sum part[size_t(Part::Count)];
        Counters counters;
        Counters scene;   // the same, for the scene_in_blocks part only
        double whole_ms = 0, apart_ms = 0;
        uint32_t marks = 0;
        const char* failed = nullptr; // why nothing was measured
    };

    bool Active() const { return state_.load(std::memory_order_relaxed) == kActive; }
    bool Idle() const { return state_.load(std::memory_order_relaxed) == kIdle; }

    // All calls below are on the game's immediate context, our own hooks passed by.
    bool Begin(ID3D11Device* dev, ID3D11DeviceContext* c)
    {
        if (!Idle() || !dev || !c) return false;
        if (!disjoint_ && !Make(dev, D3D11_QUERY_TIMESTAMP_DISJOINT, disjoint_)) return false;
        dev_ = dev;
        n_ = 0;
        polls_ = 0;
        QueryPerformanceCounter(&began_);
        c->Begin(disjoint_.Get());
        if (!Open(c, Part::BeforeFirst)) { c->End(disjoint_.Get()); dev_ = nullptr; return false; }
        state_.store(kActive, std::memory_order_relaxed);
        return true;
    }
    void Mark(ID3D11DeviceContext* c, Part part, uint64_t calls = 1)
    {
        if (!Active()) return;
        if (seg_[n_].part != part && seg_[n_].part != Part::NotSplit) {
            c->End(seg_[n_].stats.Get());
            ++n_;
            if (!Open(c, n_ + 1 >= kMost ? Part::NotSplit : part)) { --n_; Drop(c); return; }
        }
        seg_[n_].calls += calls;
    }
    // Before the game's Present.
    void End(ID3D11DeviceContext* c)
    {
        if (!Active()) return;
        c->End(seg_[n_].stats.Get());
        if (!last_ && !Make(dev_, D3D11_QUERY_TIMESTAMP, last_)) { Drop(c); return; }
        c->End(last_.Get());
        c->End(disjoint_.Get());
        LARGE_INTEGER now, f;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&f);
        apart_ms_ = double(now.QuadPart - began_.QuadPart) * 1000.0 / double(f.QuadPart);
        ++n_;
        dev_ = nullptr;
        state_.store(kWaiting, std::memory_order_relaxed);
    }
    // Once a frame afterwards. True when `out` holds a result (or the reason there is none).
    bool Poll(ID3D11DeviceContext* c, Result& out)
    {
        if (state_.load(std::memory_order_relaxed) != kWaiting) return false;
        out = {};
        const auto done = [&](const char* failed) { out.failed = failed; state_.store(kIdle, std::memory_order_relaxed); return true; };
        if (++polls_ > 600) return done("the graphics card did not return the timestamps");
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        constexpr UINT kQuiet = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (c->GetData(disjoint_.Get(), &dj, sizeof dj, kQuiet) != S_OK) return false;
        uint64_t last = 0;
        if (c->GetData(last_.Get(), &last, sizeof last, kQuiet) != S_OK) return false;
        std::vector<uint64_t> t(n_ + 1);
        std::vector<D3D11_QUERY_DATA_PIPELINE_STATISTICS> s(n_);
        for (uint32_t i = 0; i < n_; ++i)
            if (c->GetData(seg_[i].stamp.Get(), &t[i], sizeof(uint64_t), kQuiet) != S_OK ||
                c->GetData(seg_[i].stats.Get(), &s[i], sizeof s[i], kQuiet) != S_OK) return false;
        t[n_] = last;
        if (dj.Disjoint || !dj.Frequency) return done("the card's clock was interrupted during the frame");
        for (uint32_t i = 0; i < n_; ++i) {
            Sum& to = out.part[size_t(seg_[i].part)];
            const double ms = t[i + 1] > t[i] ? double(t[i + 1] - t[i]) * 1000.0 / double(dj.Frequency) : 0.0;
            to.ms += ms;
            to.calls += seg_[i].calls;
            to.pixels += s[i].PSInvocations;
            to.vertices += s[i].VSInvocations;
            const auto add = [&](Counters& k) {
                k.ia_vertices += s[i].IAVertices; k.ia_primitives += s[i].IAPrimitives; k.vs += s[i].VSInvocations;
                k.ps += s[i].PSInvocations; k.c_invocations += s[i].CInvocations; k.c_primitives += s[i].CPrimitives; k.cs += s[i].CSInvocations;
            };
            add(out.counters);
            if (seg_[i].part == Part::Scene) add(out.scene);
            ++to.runs;
            out.whole_ms += ms;
        }
        out.apart_ms = apart_ms_;
        out.marks = n_;
        return done(nullptr);
    }
    // The device went away: nothing of it is kept.
    void Forget()
    {
        seg_.clear();
        disjoint_.Reset();
        last_.Reset();
        dev_ = nullptr;
        n_ = 0;
        state_.store(kIdle, std::memory_order_relaxed);
    }

private:
    enum : uint8_t { kIdle, kActive, kWaiting };
    static constexpr uint32_t kMost = 1500;
    struct Segment { Part part = Part::BeforeFirst; uint64_t calls = 0; Microsoft::WRL::ComPtr<ID3D11Query> stamp, stats; };
    static bool Make(ID3D11Device* dev, D3D11_QUERY kind, Microsoft::WRL::ComPtr<ID3D11Query>& q)
    {
        const D3D11_QUERY_DESC d{kind, 0};
        return dev && SUCCEEDED(dev->CreateQuery(&d, &q));
    }
    bool Open(ID3D11DeviceContext* c, Part part)
    {
        if (n_ >= seg_.size()) {
            Segment s;
            if (!Make(dev_, D3D11_QUERY_TIMESTAMP, s.stamp) || !Make(dev_, D3D11_QUERY_PIPELINE_STATISTICS, s.stats)) return false;
            seg_.push_back(std::move(s));
        }
        Segment& s = seg_[n_];
        s.part = part;
        s.calls = 0;
        c->End(s.stamp.Get());
        c->Begin(s.stats.Get());
        return true;
    }
    void Drop(ID3D11DeviceContext* c)
    {
        c->End(disjoint_.Get());
        dev_ = nullptr;
        state_.store(kIdle, std::memory_order_relaxed);
    }
    std::atomic<uint8_t> state_{kIdle};
    ID3D11Device* dev_ = nullptr; // only during one frame
    std::vector<Segment> seg_;
    Microsoft::WRL::ComPtr<ID3D11Query> disjoint_, last_;
    uint32_t n_ = 0, polls_ = 0;
    LARGE_INTEGER began_{};
    double apart_ms_ = 0;
};

// "shadow_depth{ms=1.234 calls=200 pixels_m=3.210 corners_m=0.500}" for every part that held work.
inline std::string Describe(const Split::Result& r)
{
    std::string s;
    char one[160];
    for (size_t i = 0; i < size_t(Part::Count); ++i) {
        const auto& p = r.part[i];
        if (!p.runs) continue;
        std::snprintf(one, sizeof one, "%s%s{ms=%.3f calls=%llu pixels_m=%.3f corners_m=%.3f}", s.empty() ? "" : " ", Name(Part(i)), p.ms,
                      static_cast<unsigned long long>(p.calls), double(p.pixels) / 1e6, double(p.vertices) / 1e6);
        s += one;
    }
    return s;
}

}