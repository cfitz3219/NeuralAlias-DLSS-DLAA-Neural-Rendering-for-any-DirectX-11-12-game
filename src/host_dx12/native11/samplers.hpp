// Native DX11 route: DLAA texture detail (mip bias) and anisotropic filtering on
// the game's own D3D11 samplers, live (no restart). AF is automatic (no menu control):
// every sampler the game creates feeds the shared detector in core/anisotropic_auto.hpp.
//
// The game's sampler states are recorded at CreateSamplerState, and one made before
// the hooks existed is recorded from its own description the first time the game
// binds it (samplers/adopt-at-bind). When the policy
// is on, each eligible sampler bound with PSSetSamplers / CSSetSamplers is
// swapped for a variant (same state, policy bias / AF) created on demand and
// kept for the process. Policy changes also refresh existing bindings at the
// next draw; off restores the original sampler. Rules:
// sampler_policy.hpp (the DX12 host's rules on D3D11's fields).
#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::native11 {

// The wanted bias target (0 = game's own) and AF action (af::Action, core/anisotropic_auto.hpp), read on each bind.
using SamplerBiasFn = float (*)();
using SamplerAfFn = uint32_t (*)();

// Hooks CreateSamplerState and PS/CS sampler set and get. The game reads its own state back.
// Idempotent. May be installed after the game has made its samplers: those are adopted at their first bind.
bool InstallSamplers(void* device, SamplerBiasFn bias, SamplerAfFn af);

// A sampler state may be shared by our replacement and a game-created state.
// Remember the original per bound slot, with the reference the context would hold.
struct SamplerShadow {
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11SamplerState> original;
        ID3D11SamplerState* applied = nullptr;
    };
    Slot pixel[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    Slot compute[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    // What was last found for the game's samplers this context binds (samplers.cpp, AnswerFor).
    struct Known {
        ID3D11SamplerState* asked = nullptr; // the game's
        ID3D11SamplerState* give = nullptr;  // what goes in for it under `key`: itself, or its variant
        uint64_t key = 0;                    // the bias and filtering wanted then
        float own_bias = 0.f, bias = 0.f;    // the game's, and that of `give`
        uint32_t af = 1;                     // the filtering of `give` (1: not anisotropic)
        bool wants_bias = false, wants_af = false;
    } known[32];
};
SamplerShadow* SamplerShadowOf(ID3D11DeviceContext* context);

uint64_t SamplerPolicyKey();
void RefreshSamplers(void* context);
// True from the moment the frame's picture is handed to DLSS until Present: binds on the immediate
// context then keep the game's own samplers (post-processing, overlays and HUD are not the scene).
void SetSceneHanded(bool handed);
bool SceneHanded();

struct SamplerStats {
    uint64_t created = 0;          // game CreateSamplerState calls seen
    uint64_t eligible_bias = 0;    // of the distinct game samplers: material samplers (bias rule)
    uint64_t eligible_af = 0;      // of the distinct game samplers: AF rule
    uint64_t variants = 0;         // variant sampler states we created
    uint64_t variant_failures = 0;
    uint64_t binds = 0;            // observed game sampler slots bound
    uint64_t swapped = 0;          // of those, bound as our variant
    uint64_t unknown = 0;          // bound samplers that could not be recorded (passed through)
    uint64_t adopted = 0;          // game samplers first met at a bind: created before the hooks existed
    uint64_t material_binds = 0;
    uint64_t after_scene = 0;      // eligible binds left as the game's own after the scene was handed to DLSS
    float original_bias = 0.0f;
    float bias = 0.0f;             // actual total bias at the last eligible material bind
    uint32_t af = 0;               // level of the last eligible world sampler bound (1 = not anisotropic)
    bool installed = false;
    bool BiasApplied(int32_t target_x100) const
    {
        const float target = target_x100 ? float(target_x100) / 100.f : original_bias;
        return material_binds && bias >= target - 0.005f && bias <= target + 0.005f;
    }
};
SamplerStats GetSamplerStats();
int FormatSamplerStatus(char* out, unsigned long n); // "native11_samplers{...}"

} // namespace na::native11
