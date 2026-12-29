// Game motion feed: scores the game's two-channel candidate textures against the picture and,
// once one is proven (game_motion_decide.hpp), converts it into the arbiter's tier 1 (engine
// motion, pixels, v = previous - current) with a mask of the pixels it wrote. Static pixels
// (zero in the texture) fall through to the camera tier.
//
// Recording: Record() runs inside J2's evaluation list after its colour/depth copies, with the
// colour copy in NON_PIXEL_SHADER_RESOURCE. It reads back the counters of this slot's previous
// recording (J2 reuses a slot only after its fence), never waits, and leaves every resource in
// the state it found it.
#pragma once
#include <d3d12.h>
#include "core/referee_ledger.hpp"
#include <wrl/client.h>
#include <cstdint>
#include <cstddef>
#include <memory>
#include "host_dx12/j2/game_motion_decide.hpp"

namespace na::j2::game_motion {

struct Candidate {
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; // its state in the list now
    uint64_t id = 0;
    DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN; // how the game itself reads it, when that is known (its own format may name no type)
};

struct Output {
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* valid = nullptr;
    int recipe = -1;
}; // NPSR when set

struct Stats {
    uint64_t recorded = 0, scored = 0, fed = 0, collected = 0, candidate_changes = 0, deferred = 0, pauses = 0; // pauses: the textures at hand were given up for a while
    uint64_t measured = 0, good = 0, locked = 0, dropped = 0, swapped = 0, quiet = 0;
    uint64_t gaps = 0; // not scored: a picture was missing in between
    uint32_t candidates = 0;
    int used_candidate = -1, used_encoding = -1;
    bool holds_shift = false;
    int last_best = -1; uint32_t last_candidate = 0;
    double last_ratio = 0, last_second = 0;
    uint64_t last_scored = 0, last_moving = 0, last_non_finite = 0;
    float last_max_x = 0, last_max_y = 0;
};

class Feed {
public:
    bool Init(ID3D12Device* device, uint32_t slots);
    // cands: up to kCandidates. reset: this frame does not continue the previous one (cut, resize,
    // gap): it is not scored. picture: the frame's number; only the picture right after the kept one is scored (motion is
    // for one step, a pair with a picture missing in between is two). rw/rh: active extent (top left). Returns the tier 1
    // inputs when a candidate is in use (converted in this list). drawn_at: where inside the pixel this picture was drawn
    // (x, y in pixels, +y down); null: not known, taken as the centre. block_x, block_y: the blocks it is shaded in.
    Output Record(ID3D12GraphicsCommandList* list, uint32_t slot, const Candidate* cands, uint32_t count,
                                    ID3D12Resource* color, uint32_t rw, uint32_t rh, bool reset, uint64_t picture,
                  int incumbent = -1, referee::TrialPermission permit = {}, const float* drawn_at = nullptr, uint32_t block_x = 1, uint32_t block_y = 1);
    Stats GetStats() const;
    void Describe(char* text, size_t capacity) const;
    // Its pictures of the scene's size (the card's work holds what it still reads). Called before the game changes size,
    // so that the old and the new ones never stand side by side; they are made again when a frame needs them.
    void LetPicturesGo();
    uint64_t PictureBytes() const;
    bool Ready() const { return pso_score_ != nullptr; }
    // Smear test: convert with the best encoding of the latest measured frame even before it is
    // proven (nothing is fed when no frame has a best encoding yet).
    void SetForce(bool on) { force_ = on; }

private:
    struct SlotState {
        Microsoft::WRL::ComPtr<ID3D12Resource> counters, readback;
        uint64_t candidate_id[kCandidates]{};
        bool recorded = false;
        int along_kind[kCandidates] = {-1, -1};
    };
    bool ensure_textures(ID3D12Resource* color, uint32_t rw, uint32_t rh);
    enum class Sample { None, Rejected, Promising };
    Sample collect(uint32_t slot);
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_score_, pso_convert_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> zeros_, prev_, xy_, valid_;
    std::shared_ptr<void> pictures_; // prev_, xy_ and valid_ once more: what a recording holds on to
    UINT stride_ = 0;
    uint32_t slots_ = 0;
    SlotState slot_[8];
    uint64_t current_id_[kCandidates]{};
    bool prev_valid_ = false;
    float prev_sample_[2] = {0.f, 0.f};
    uint32_t prev_block_[2] = {1, 1};
    uint64_t prev_picture_ = 0; // the picture prev_ was kept from
    bool force_ = false;
    uint32_t rejected_ = 0, quiet_frames_ = 0;
    DXGI_FORMAT prev_format_ = DXGI_FORMAT_UNKNOWN;
    uint32_t tw_ = 0, th_ = 0;
    Decider decider_;
    Stats stats_;
};

} // namespace na::j2::game_motion
