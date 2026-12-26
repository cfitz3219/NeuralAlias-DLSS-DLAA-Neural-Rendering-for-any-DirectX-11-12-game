// Native DX11 route: mip bias + anisotropic filtering on the game's samplers (see samplers.hpp).
#include "host_dx12/native11/samplers.hpp"
#include "host_dx12/native11/call_timer.hpp"
#include "host_dx12/native11/input_provider.hpp"

#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/native11/sampler_policy.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace na::native11 {
namespace {

using Microsoft::WRL::ComPtr;

enum : uint32_t { kCreateSamplerState = 23 };                 // ID3D11Device
enum : uint32_t { kPSSetSamplers = 10, kCSSetSamplers = 70 }; // ID3D11DeviceContext

enum : uint32_t { kPSGetSamplers = 75, kCSGetSamplers = 108 }; // ID3D11DeviceContext

using PFN_CreateSampler = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**);
using PFN_SetSamplers = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);

using PFN_GetSamplers = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState**);

PFN_CreateSampler g_create = nullptr;
PFN_SetSamplers g_ps[2] = {}, g_cs[2] = {}; // [0] immediate class, [1] deferred class

PFN_GetSamplers g_ps_get[2] = {}, g_cs_get[2] = {};

SamplerBiasFn g_bias_fn = nullptr;
SamplerAfFn g_af_fn = nullptr;
std::atomic<ID3D11Device*> g_device{nullptr};
std::atomic<bool> g_installed{false};
std::mutex g_install_mu;

// A game sampler: its description and the variants made for it, keyed by (bias, af).
struct Entry {
    D3D11_SAMPLER_DESC desc{};
    ComPtr<ID3D11SamplerState> original;
    bool wants_bias = false, wants_af = false;
    std::mutex mu;
    std::vector<std::pair<uint64_t, ComPtr<ID3D11SamplerState>>> variants; // never released while the game runs
};
// Keyed by the sampler object. D3D11 returns the same object for an identical description, and a
// reused address is re-recorded at the CreateSamplerState that returned it, so the key stays exact.
std::shared_mutex g_mu;
std::unordered_map<ID3D11SamplerState*, std::shared_ptr<Entry>> g_entries;

std::atomic<uint64_t> g_created{0}, g_elig_bias{0}, g_elig_af{0}, g_variants{0}, g_variant_failures{0};
std::atomic<uint64_t> g_binds{0}, g_swapped{0}, g_unknown{0};
// Game samplers first met at a bind, not at their creation: the game made them before these hooks
// were installed (the hooks go in at the first present when the graphics API is detected
// automatically, after an engine has built its whole sampler table).
std::atomic<uint64_t> g_adopted{0};
std::atomic<float> g_last_bias{0.0f};
std::atomic<uint32_t> g_last_af{0};
std::atomic<uint64_t> g_material_binds{0};
// The frame's picture has been handed to DLSS: until Present the game draws its post-processing,
// map overlays and HUD, which keep the game's own samplers. Texture detail and filtering are for
// the scene that DLSS resolves; later passes are never resolved by it. Immediate context only: a
// deferred list's place in the frame is not known when it is recorded.
std::atomic<bool> g_scene_handed{false};
std::atomic<uint64_t> g_after_scene{0}; // eligible binds left as the game's own for that reason
std::atomic<float> g_original_bias{0};

uint64_t Key(float bias, uint32_t af)
{
    uint32_t b = 0;
    static_assert(sizeof b == sizeof bias, "float bits");
    std::memcpy(&b, &bias, sizeof b);
    return (uint64_t(b) << 32) | af;
}

SamplerFacts Facts(const D3D11_SAMPLER_DESC& d)
{
    SamplerFacts s;
    s.filter = uint32_t(d.Filter);
    s.address_u = uint32_t(d.AddressU);
    s.address_v = uint32_t(d.AddressV);
    s.max_anisotropy = d.MaxAnisotropy;
    s.mip_lod_bias = d.MipLODBias;
    s.max_lod = d.MaxLOD;
    return s;
}

HRESULT STDMETHODCALLTYPE CreateSamplerState_d(ID3D11Device* dev, const D3D11_SAMPLER_DESC* d, ID3D11SamplerState** out)
{
    const HRESULT hr = g_create(dev, d, out);
    if (SUCCEEDED(hr) && d && out && *out && dev == g_device.load(std::memory_order_acquire) && !IsOwnWork()) {
        g_created.fetch_add(1, std::memory_order_relaxed);
        auto e = std::make_shared<Entry>();
        e->desc = *d;
        e->original = *out;
        const SamplerFacts f = Facts(*d);
        e->wants_bias = WantsBias(f);
        e->wants_af = WantsAniso(f);
        std::unique_lock<std::shared_mutex> l(g_mu);
        auto& slot = g_entries[*out];
        // Its record holds the object, so a known address is the same sampler asked for again: the record stays, and with it
        // the variants made for it (contexts keep what they were told of them, AnswerFor).
        const bool fresh = !slot;
        if (fresh) {
            if (e->wants_bias) g_elig_bias.fetch_add(1, std::memory_order_relaxed);
            if (e->wants_af) g_elig_af.fetch_add(1, std::memory_order_relaxed);
            slot = std::move(e);
        }
        l.unlock();
        // Automatic AF: the game's own description, before any variant of ours (one detector, both APIs).
        if (fresh) af::Global().Observe(AfFacts(f));
    }
    return hr;
}

// VARIANT: samplers/adopt-at-bind
// A sampler the game binds that was never seen at CreateSamplerState: record it from its own
// description. This also handles a sampler that was already bound when the hooks were installed,
// because the draw-time policy refresh reads each context's bound slots.
std::shared_ptr<Entry> Adopt(ID3D11SamplerState* sampler)
{
    if (!sampler || IsOwnWork()) return nullptr;
    ComPtr<ID3D11Device> owner;
    sampler->GetDevice(&owner);
    if (!owner || owner.Get() != g_device.load(std::memory_order_acquire)) return nullptr;
    auto e = std::make_shared<Entry>();
    sampler->GetDesc(&e->desc);
    e->original = sampler;
    const SamplerFacts f = Facts(e->desc);
    e->wants_bias = WantsBias(f);
    e->wants_af = WantsAniso(f);
    {
        std::unique_lock<std::shared_mutex> l(g_mu);
        const auto [it, fresh] = g_entries.emplace(sampler, e);
        if (!fresh) return it->second; // another thread met it first
    }
    if (e->wants_bias) g_elig_bias.fetch_add(1, std::memory_order_relaxed);
    if (e->wants_af) g_elig_af.fetch_add(1, std::memory_order_relaxed);
    const uint64_t n = g_adopted.fetch_add(1, std::memory_order_relaxed) + 1;
    // Says why, once per sampler for the first few and then at round counts.
    if (n <= 8 || (n & (n - 1)) == 0)
        na::eventlog::Emit("native11_samplers", "adopted=%llu why=\"bound by the game but created before the sampler hooks were "
                           "installed\" filter=0x%x address=%u,%u max_aniso=%u bias=%.3f material=%d world=%d",
                           static_cast<unsigned long long>(n), unsigned(e->desc.Filter), unsigned(e->desc.AddressU),
                           unsigned(e->desc.AddressV), unsigned(e->desc.MaxAnisotropy), e->desc.MipLODBias,
                           e->wants_bias ? 1 : 0, e->wants_af ? 1 : 0);
    af::Global().Observe(AfFacts(f)); // automatic AF judges the game by all its samplers
    return e;
}

// The variant of `e` for (bias, af), made on first use; null = bind the game's own.
ID3D11SamplerState* VariantOf(Entry& e, float bias, uint32_t af)
{
    if (!(e.wants_bias && bias != 0.0f) && !(e.wants_af && af)) return nullptr;
    const uint64_t key = Key(bias, af);
    std::lock_guard<std::mutex> l(e.mu);
    for (auto& v : e.variants)
        if (v.first == key) return v.second.Get();
    SamplerFacts f = Facts(e.desc);
    ComPtr<ID3D11SamplerState> made;
    if (ApplyPolicy(f, bias, af)) {
        D3D11_SAMPLER_DESC d = e.desc;
        d.Filter = D3D11_FILTER(f.filter);
        d.MaxAnisotropy = f.max_anisotropy;
        d.MipLODBias = f.mip_lod_bias;
        ID3D11Device* dev = g_device.load(std::memory_order_acquire);
        // Through the original: our own variants are not game samplers.
        if (!dev || FAILED(g_create(dev, &d, &made)) || !made) {
            g_variant_failures.fetch_add(1, std::memory_order_relaxed);
            made.Reset();
        } else {
            g_variants.fetch_add(1, std::memory_order_relaxed);
        }
    }
    e.variants.emplace_back(key, made); // a null entry remembers "nothing to change" for this key
    return made.Get();
}

// VARIANT: samplers/answers-kept. What is bound for one of the game's samplers under this policy: asked once, then read
// from the context's own short table (a game binds the same few samplers thousands of times a picture). Both states stay
// alive with their record. Null: not a sampler of this game's device.
const SamplerShadow::Known* AnswerFor(SamplerShadow& shadow, ID3D11SamplerState* asked, bool own, float bias, uint32_t af)
{
    const auto p = reinterpret_cast<uintptr_t>(asked);
    auto& k = shadow.known[(p >> 4 ^ p >> 9) % std::size(shadow.known)];
    const uint64_t key = Key(bias, af);
    if (k.asked == asked && (own || k.key == key)) return &k;
    std::shared_ptr<Entry> e;
    {
        std::shared_lock<std::shared_mutex> lock(g_mu);
        if (const auto it = g_entries.find(asked); it != g_entries.end()) e = it->second;
    }
    if (!e) e = Adopt(asked);
    if (!e) return nullptr;
    k.asked = asked;
    k.key = key;
    k.give = asked;
    if (auto* v = VariantOf(*e, bias, af)) k.give = v;
    k.wants_bias = e->wants_bias;
    k.wants_af = e->wants_af;
    k.own_bias = e->desc.MipLODBias;
    D3D11_SAMPLER_DESC applied{};
    k.give->GetDesc(&applied);
    k.bias = applied.MipLODBias;
    k.af = sampler_bits::Anisotropic(applied.Filter) ? applied.MaxAnisotropy : 1u;
    return &k;
}

void Bind(PFN_SetSamplers original, ID3D11DeviceContext* c, UINT start, UINT n,
          ID3D11SamplerState* const* s, bool compute, bool refresh = false)
{
    if (!s || !n || start >= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ||
        n > D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - start) return original(c, start, n, s);
    CallTimer timer(CallKind::Samplers, IsOwnWork());
    auto* shadow = SamplerShadowOf(c);
    if (!shadow) return original(c, start, n, s);
    auto* slots = (compute ? shadow->compute : shadow->pixel) + start;
    const bool after_scene = g_scene_handed.load(std::memory_order_relaxed) && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    const float bias = after_scene ? 0.0f : g_bias_fn ? g_bias_fn() : 0.0f;
    const uint32_t af = after_scene ? 0u : g_af_fn ? g_af_fn() : 0u;
    ID3D11SamplerState* give[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    uint64_t unknown = 0, changed = 0, kept_own = 0, material = 0;
    float own_bias = 0.f, last_bias = 0.f;
    uint32_t last_af = 0;
    for (UINT i = 0; i < n; ++i) {
        auto& slot = slots[i];
        // Refreshes read physical bindings. An explicit game bind always
        // takes its own argument, even if another slot shares that object.
        ID3D11SamplerState* const asked = refresh && s[i] && s[i] == slot.applied ? slot.original.Get() : s[i];
        const auto* k = asked ? AnswerFor(*shadow, asked, after_scene, bias, af) : nullptr;
        give[i] = k && !after_scene ? k->give : asked;
        if (give[i] != asked) {
            if (slot.original.Get() != asked) slot.original = asked;
            slot.applied = give[i];
            ++changed;
        } else if (slot.applied) slot = {};
        if (!k) { unknown += asked != nullptr; continue; }
        if (after_scene) {
            if (k->wants_bias || k->wants_af) ++kept_own;
            continue; // the menu's "applied" readout stays the scene's
        }
        if (k->wants_bias) { ++material; own_bias = k->own_bias; last_bias = k->bias; }
        if (k->wants_af) last_af = k->af;
    }
    if (material) {
        g_original_bias.store(own_bias, std::memory_order_relaxed);
        g_last_bias.store(last_bias, std::memory_order_relaxed);
        g_material_binds.fetch_add(material, std::memory_order_relaxed);
    }
    if (last_af) g_last_af.store(last_af, std::memory_order_relaxed);
    g_binds.fetch_add(n, std::memory_order_relaxed);
    if (unknown) g_unknown.fetch_add(unknown, std::memory_order_relaxed);
    if (changed) g_swapped.fetch_add(changed, std::memory_order_relaxed);
    if (kept_own) g_after_scene.fetch_add(kept_own, std::memory_order_relaxed);
    timer.Pass();
    original(c, start, n, give);
}

// Immediate-class detours (also serve the deferred class when both share these functions).
void STDMETHODCALLTYPE PSSetSamplers_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11SamplerState* const* s)
{
    Bind(g_ps[0], c, start, n, s, false);
}
void STDMETHODCALLTYPE CSSetSamplers_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11SamplerState* const* s)
{
    Bind(g_cs[0], c, start, n, s, true);
}
// Deferred-class detours (separate trampolines when the two classes have different functions).
void STDMETHODCALLTYPE PSSetSamplersDeferred_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11SamplerState* const* s)
{
    Bind(g_ps[1], c, start, n, s, false);
}
void STDMETHODCALLTYPE CSSetSamplersDeferred_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11SamplerState* const* s)
{
    Bind(g_cs[1], c, start, n, s, true);
}

// The same object can be a replacement in one slot and the game's own
// sampler in another. Report what the game bound using this context's slot.
template<unsigned Kind, bool Compute>
void STDMETHODCALLTYPE GetSamplers_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11SamplerState** out)
{
    const auto original = Compute ? g_cs_get[Kind] : g_ps_get[Kind];
    original(c, start, n, out);
    constexpr unsigned count = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
    if (!out || start >= count || n > count - start) return;
    const auto* shadow = SamplerShadowOf(c);
    if (!shadow) return;
    const auto* slots = (Compute ? shadow->compute : shadow->pixel) + start;
    for (UINT i = 0; i < n; ++i) {
        if (!out[i] || out[i] != slots[i].applied || !slots[i].original) continue;
        auto* game = slots[i].original.Get();
        game->AddRef();
        out[i]->Release();
        out[i] = game;
    }
}

} // namespace

bool InstallSamplers(void* device, SamplerBiasFn bias, SamplerAfFn af)
{
    std::lock_guard<std::mutex> g(g_install_mu);
    auto* dev = static_cast<ID3D11Device*>(device);
    if (!dev) return false;
    g_bias_fn = bias;
    g_af_fn = af;
    g_device.store(dev, std::memory_order_release);
    if (g_installed.load()) return true;
    if (!na::hooking::Initialize()) return false;
    ComPtr<ID3D11DeviceContext> imm, def;
    dev->GetImmediateContext(&imm);
    dev->CreateDeferredContext(0, &def);
    bool ok = imm && na::hooking::BeginInstallWait("native11_samplers");
    ok = ok && na::hooking::PrepareVTableSlot(dev, kCreateSamplerState, reinterpret_cast<void*>(&CreateSamplerState_d),
                                              reinterpret_cast<void**>(&g_create));
    ok = ok && na::hooking::PrepareVTableSlot(imm.Get(), kPSSetSamplers, reinterpret_cast<void*>(&PSSetSamplers_d),
                                              reinterpret_cast<void**>(&g_ps[0]));
    ok = ok && na::hooking::PrepareVTableSlot(imm.Get(), kCSSetSamplers, reinterpret_cast<void*>(&CSSetSamplers_d),
                                              reinterpret_cast<void**>(&g_cs[0]));
    ok = ok && na::hooking::PrepareVTableSlot(imm.Get(), kPSGetSamplers, reinterpret_cast<void*>(&GetSamplers_d<0, false>),
                                              reinterpret_cast<void**>(&g_ps_get[0]));
    ok = ok && na::hooking::PrepareVTableSlot(imm.Get(), kCSGetSamplers, reinterpret_cast<void*>(&GetSamplers_d<0, true>),
                                              reinterpret_cast<void**>(&g_cs_get[0]));
    if (ok && def) {
        // The deferred class may share the immediate class's functions; the core then returns the
        // existing trampoline and the immediate detour serves both.
        void** vt_imm = *reinterpret_cast<void***>(imm.Get());
        void** vt_def = *reinterpret_cast<void***>(def.Get());
        if (vt_def[kPSSetSamplers] != vt_imm[kPSSetSamplers])
            ok = na::hooking::PrepareVTableSlot(def.Get(), kPSSetSamplers, reinterpret_cast<void*>(&PSSetSamplersDeferred_d),
                                                reinterpret_cast<void**>(&g_ps[1]));
        if (ok && vt_def[kCSSetSamplers] != vt_imm[kCSSetSamplers])
            ok = na::hooking::PrepareVTableSlot(def.Get(), kCSSetSamplers, reinterpret_cast<void*>(&CSSetSamplersDeferred_d),
                                                reinterpret_cast<void**>(&g_cs[1]));
        if (ok && vt_def[kPSGetSamplers] != vt_imm[kPSGetSamplers])
            ok = na::hooking::PrepareVTableSlot(def.Get(), kPSGetSamplers, reinterpret_cast<void*>(&GetSamplers_d<1, false>),
                                                reinterpret_cast<void**>(&g_ps_get[1]));
        if (ok && vt_def[kCSGetSamplers] != vt_imm[kCSGetSamplers])
            ok = na::hooking::PrepareVTableSlot(def.Get(), kCSGetSamplers, reinterpret_cast<void*>(&GetSamplers_d<1, true>),
                                                reinterpret_cast<void**>(&g_cs_get[1]));
    }
    if (ok) ok = na::hooking::CommitInstall();
    else na::hooking::AbandonInstall();
    if (!g_ps[1]) g_ps[1] = g_ps[0];
    if (!g_cs[1]) g_cs[1] = g_cs[0];
    g_installed.store(ok);
    na::eventlog::Emit("native11_samplers", "install ok=%d deferred=%d", ok ? 1 : 0, def ? 1 : 0);
    return ok;
}

uint64_t SamplerPolicyKey()
{
    if (!g_installed.load(std::memory_order_relaxed)) return 0;
    // A value no (bias, af) pair has, so the first draw after the scene is handed over, and the first
    // draw of the next frame, each refresh what is bound.
    const uint64_t key = Key(g_bias_fn ? g_bias_fn() : 0.f, g_af_fn ? g_af_fn() : 0u);
    return key && g_scene_handed.load(std::memory_order_relaxed) ? ~uint64_t{1} : key;
}
void SetSceneHanded(bool handed) { g_scene_handed.store(handed, std::memory_order_relaxed); }
bool SceneHanded() { return g_scene_handed.load(std::memory_order_relaxed); }
void RefreshSamplers(void* context)
{
    auto* c = static_cast<ID3D11DeviceContext*>(context);
    if (!g_installed.load() || !IsGameWork(c)) return;
    ID3D11SamplerState* bound[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT]{};
    const int deferred = c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? 1 : 0;
    const auto get_ps = g_ps_get[deferred] ? g_ps_get[deferred] : g_ps_get[0];
    get_ps(c, 0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, bound);
    Bind(g_ps[deferred], c, 0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, bound, false, true);
    for (auto* s : bound) if (s) s->Release();
    const auto get_cs = g_cs_get[deferred] ? g_cs_get[deferred] : g_cs_get[0];
    get_cs(c, 0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, bound);
    Bind(g_cs[deferred], c, 0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, bound, true, true);
    for (auto* s : bound) if (s) s->Release();
}

SamplerStats GetSamplerStats()
{
    SamplerStats s;
    s.created = g_created.load();
    s.eligible_bias = g_elig_bias.load();
    s.eligible_af = g_elig_af.load();
    s.variants = g_variants.load();
    s.variant_failures = g_variant_failures.load();
    s.binds = g_binds.load();
    s.swapped = g_swapped.load();
    s.unknown = g_unknown.load();
    s.adopted = g_adopted.load();
    s.material_binds = g_material_binds.load();
    s.after_scene = g_after_scene.load();
    s.original_bias = g_original_bias.load();
    s.bias = g_last_bias.load();
    s.af = g_last_af.load();
    s.installed = g_installed.load();
    return s;
}

int FormatSamplerStatus(char* out, unsigned long n)
{
    const SamplerStats s = GetSamplerStats();
    const float want_bias = g_bias_fn ? g_bias_fn() : 0.0f;
    const uint32_t want_af = g_af_fn ? g_af_fn() : 0u;
    return std::snprintf(out, n,
                         "native11_samplers{installed=%d want_bias=%.3f want_af=%s applied_bias=%.3f applied_af=%u created=%llu "
                         "material=%llu af_eligible=%llu variants=%llu variant_failures=%llu binds=%llu swapped=%llu unknown=%llu "
                         "adopted=%llu after_scene_own=%llu}",
                         s.installed ? 1 : 0, want_bias, af::ActionName(want_af), s.bias, s.af, static_cast<unsigned long long>(s.created),
                         static_cast<unsigned long long>(s.eligible_bias), static_cast<unsigned long long>(s.eligible_af),
                         static_cast<unsigned long long>(s.variants), static_cast<unsigned long long>(s.variant_failures),
                         static_cast<unsigned long long>(s.binds), static_cast<unsigned long long>(s.swapped),
                         static_cast<unsigned long long>(s.unknown), static_cast<unsigned long long>(s.adopted),
                         static_cast<unsigned long long>(s.after_scene));
}

} // namespace na::native11
