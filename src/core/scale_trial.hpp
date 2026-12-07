#pragma once
#include <cstdint>

namespace na::scale {
enum class Method : uint8_t { Native, World, Fold };
struct ScalePicture {
    Method method = Method::Native;
    uint32_t level = 0;
    uint64_t scene = 0;
    uint32_t width = 0, height = 0;
};

struct TrialReceipt {
    ScalePicture picture;
    uint32_t requested = 0, configuration = 0;
    bool enabled = false, menu = false;
};

// Each interval ends at an accepted real picture. Plain fallbacks count in the
// player's FPS, while only pictures delivered by the candidate can qualify it.
class ScaleTrial {
    struct Window {
        uint64_t start = 0;
        unsigned intervals = 0, matches = 0;
        void Start(uint64_t now) { *this = {}; start = now; }
        void Add(bool match) { ++intervals; if (match) ++matches; }
        double Fps(uint64_t now) const { return 1000000.0 * intervals / double(now - start); }
        bool Ready(uint64_t now) const { return intervals >= 12 && now - start >= 2000000; }
    };
    Window recent_, trial_;
    uint64_t last_ = 0, recent_at_ = 0, warm_until_ = 0, retry_at_ = 0;
    double recent_fps_ = 0, world_ = 0, fold_ = 0;
    unsigned attempts_ = 0;
    bool settled_ = false;
    void StartTrial(uint64_t now, Method m) {
        method = m;
        warm_until_ = now + 1000000;
        trial_ = {};
        ++attempts_;
    }
public:
    Method method = Method::World;
    uint32_t level = 0;
    double baseline = 0, measured = 0;
    enum class Result { None, Trying, TargetMet, TryOther, BestAvailable, NoDelivery };
    // Opening Home breaks the interval across it. Keep a completed pre-click
    // window long enough for the player to select a mode.
    void Gap() { last_ = 0; recent_ = {}; trial_ = {}; }
    Result Frame(uint64_t now, uint32_t requested, Method delivered, uint32_t shown) {
        if (requested != level) {
            baseline = recent_at_ && now - recent_at_ <= 120000000 ? recent_fps_ : 0;
            level = requested;
            attempts_ = 0; settled_ = false; measured = world_ = fold_ = 0;
            recent_at_ = 0;
            Gap();
            StartTrial(now, Method::World);
            return requested ? Result::Trying : Result::None;
        }
        if (!last_ || now <= last_ || now - last_ > 10000000) {
            Gap(); last_ = now; recent_.Start(now);
            return Result::None;
        }
        last_ = now;
        recent_.Add(true);
        if (recent_.Ready(now)) {
            recent_fps_ = recent_.Fps(now); recent_at_ = now; recent_.Start(now);
        }
        if (!level || now < warm_until_) return Result::None;
        if (!trial_.start) { trial_.Start(now); return Result::None; }
        const auto wanted = method == Method::Fold && level == 3 ? 1u : level;
        trial_.Add(delivered == method && shown == wanted);
        if (!trial_.Ready(now)) return Result::None;
        // Allow discovery eight seconds. Brief full-size comparison frames count
        // toward frame time without earning credit for the requested method.
        const bool running = trial_.matches * 2 > trial_.intervals;
        if (!running && now - trial_.start < 8000000) return Result::None;
        measured = running ? trial_.Fps(now) : 0;
        trial_.Start(now);
        (method == Method::World ? world_ : fold_) = measured;
        if (baseline > 0 && measured + 0.000001 >= baseline + 16) {
            const bool announce = !settled_ || retry_at_ != 0;
            settled_ = true; attempts_ = 1; retry_at_ = 0;
            return announce ? Result::TargetMet : Result::None;
        }
        if (settled_ && now < retry_at_) return Result::None;
        if (settled_) { attempts_ = 1; settled_ = false; }
        if (attempts_ == 1) {
            StartTrial(now, method == Method::World ? Method::Fold : Method::World);
            return Result::TryOther;
        }
        const auto better = fold_ > world_ ? Method::Fold : Method::World;
        StartTrial(now, better); settled_ = true; retry_at_ = now + 60000000;
        return world_ || fold_ ? Result::BestAvailable : Result::NoDelivery;
    }
    double WorldFps() const { return world_; }
    double FoldFps() const { return fold_; }
};
} // namespace na::scale
