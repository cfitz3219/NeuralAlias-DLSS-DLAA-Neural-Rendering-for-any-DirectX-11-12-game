// Watching DirectX 12 games: sharper texture levels, by giving the game's samplers and root signatures a twin with another setting.
#include "host_dx12/observe/producers_parts.hpp"

namespace na::observe {

namespace producers12 {
// Background warm-up (the tester 2026-11-06: "mip does nothing"; a choice not built at load took
// 25-30 s, so a quick A/B never switched). After the chosen level is live, the worker builds the
// menu's levels (0, -0.5, -1) and the DLSS modes' automatic levels at the in-use filtering, one
// at a time at below-normal priority, so a later switch is immediate. [j2] mip_prewarm=0 = off.
std::atomic<bool> g_mip_prewarm{true};

std::atomic<bool> g_var_missing{false};    // a lookup met an object without the live variant: refill
std::condition_variable& g_var_cv = *new std::condition_variable();
std::atomic<uint64_t> g_mip_twin_rs{0}, g_mip_twin_pso{0}, g_mip_untwinned{0}, g_mip_fallbacks{0}, g_mip_twin_fail{0};
std::atomic<void (*)(ID3D12GraphicsCommandList*)> g_reset_listener{nullptr};
bool g_reset_registered = false; // installation thread only
bool g_barriers_registered=false;
std::atomic<void (*)(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*)> g_barrier_listener{nullptr};
std::atomic<bool> g_full_list_tracking{false};
} // namespace producers12

namespace {
std::atomic<uint64_t> g_mip_shared_skips{0}; // twin levels dropped: D3D12 returned one of the game's own root signatures

// Anisotropic index of a variant = af::Action (core/anisotropic_auto.hpp): 0 the game's own,
// 1 automatic (world samplers below 8x -> 16x), 2 forced 16x; 3 is unused. Levels for readouts.
constexpr uint32_t kAfLevels[4] = {0, 16, 16, 0};

std::atomic<uint32_t> g_mip_level_mask{0x7u}; // levels built at creation (bit i = kMipLevels[i])
std::atomic<uint64_t> g_mip_warmed{0}; // levels completed by warm-up (statistics)
std::atomic<uint64_t> g_mip_parallel_passes{0}; // passes whose pipelines were shared with the background pool
std::atomic<int> g_pre_af{0};              // anisotropic index built at creation (the saved one)
std::atomic<int> g_pre_level{0};           // the saved mip level

// 0 = not following (explicit calls only), 1 = load: creation follows the detector, 2 = live.
std::atomic<int> g_af_follow{0};

std::atomic<uint32_t> g_var_live{0};       // in use: what recordings latch at Reset
std::atomic<uint64_t> g_var_request_tick{0}; // event log: when the current choice was asked for
std::atomic<uint64_t> g_var_done{0}, g_var_total{0};

// Never destroyed (the worker is detached and may still wait at process exit).
std::mutex& g_var_m = *new std::mutex();   // the worker's wake-up and the want/live hand-over

bool g_var_started = false;
std::atomic<uint64_t> g_var_static_changed[kMipCount * 4]; // static samplers changed, per variant
std::atomic<uint64_t> g_var_aniso_changed[kMipCount * 4]; // AF changes only, not mip-bias changes

// Draw-time proof: binds that really went to the
// driver as twins vs kept the game's object, summed once per recording at its next Reset.
std::atomic<uint64_t> g_mip_bound_pso_twin{0}, g_mip_bound_pso_game{0}, g_mip_bound_rs_twin{0}, g_mip_bound_rs_game{0};

uint32_t var_pack(int level, int af) { return static_cast<uint32_t>(level) | static_cast<uint32_t>(af) << 4; }
int af_index(uint32_t action) { return action == na::af::kAuto16 ? 1 : action == na::af::kForce16 ? 2 : 0; }

int nearest_mip_level(float b)
{
    int best = 0;
    for (int i = 1; i < kMipCount; ++i)
        if (std::fabs(b - kMipLevels[i]) < std::fabs(b - kMipLevels[best])) best = i;
    return best;
}

// The game's static samplers as variant (level, af) wants them; returns how many changed.
uint32_t variant_samplers(std::vector<D3D12_STATIC_SAMPLER_DESC>& ss, int level, int af,uint32_t* aniso_changed=nullptr)
{
    uint32_t changed = 0;
    for (auto& x : ss) {
        const bool bias=sampler_wants_bias(x),aniso=sampler_wants_aniso(x);
        if(!bias&&!aniso)continue;
        bool c = false;
        const float nb = bias?biased(x.MipLODBias, kMipLevels[level]):x.MipLODBias;
        if (nb != x.MipLODBias) { x.MipLODBias = nb; c = true; }
        if (aniso&&aniso_to(x, uint32_t(af))) { c = true;if(aniso_changed)++*aniso_changed; }
        if (c) ++changed;
    }
    return changed;
}

std::mutex g_code_m;

std::unordered_map<uint64_t, std::vector<std::weak_ptr<const std::vector<uint8_t>>>>& g_code =
    *new std::unordered_map<uint64_t, std::vector<std::weak_ptr<const std::vector<uint8_t>>>>();

D3D12_SHADER_BYTECODE own_code(VariantRecipe& r, const D3D12_SHADER_BYTECODE& b)
{
    if (!b.pShaderBytecode || !b.BytecodeLength) return {};
    const auto* bytes = static_cast<const uint8_t*>(b.pShaderBytecode);
    // DXBC/DXIL containers carry their content digest right after the magic; the size and
    // the first bytes key the cache, and a hit is compared in full before it is shared.
    const uint64_t k = fnv1a(bytes, b.BytecodeLength < 64 ? b.BytecodeLength : 64) ^ (static_cast<uint64_t>(b.BytecodeLength) * 0x9E3779B97F4A7C15ull);
    std::shared_ptr<const std::vector<uint8_t>> sp;
    {
        std::lock_guard<std::mutex> lk(g_code_m);
        auto& bucket = g_code[k];
        bucket.erase(std::remove_if(bucket.begin(), bucket.end(), [](const auto& w) { return w.expired(); }), bucket.end());
        for (const auto& w : bucket)
            if (auto hit = w.lock())
                if (hit->size() == b.BytecodeLength && std::memcmp(hit->data(), bytes, b.BytecodeLength) == 0) { sp = hit; break; }
        if (!sp) {
            sp = std::make_shared<const std::vector<uint8_t>>(bytes, bytes + b.BytecodeLength);
            bucket.push_back(sp);
        }
    }
    r.code.push_back(sp);
    return {sp->data(), sp->size()};
}

D3D12_INPUT_LAYOUT_DESC own_layout(VariantRecipe& r, const D3D12_INPUT_LAYOUT_DESC& d)
{
    if (!d.NumElements || !d.pInputElementDescs) return {nullptr, 0};
    r.elems.assign(d.pInputElementDescs, d.pInputElementDescs + d.NumElements);
    for (auto& e : r.elems)
        if (e.SemanticName) { r.names.emplace_back(e.SemanticName); e.SemanticName = r.names.back().c_str(); }
    return {r.elems.data(), d.NumElements};
}

D3D12_STREAM_OUTPUT_DESC own_so(VariantRecipe& r, const D3D12_STREAM_OUTPUT_DESC& d)
{
    D3D12_STREAM_OUTPUT_DESC o = d;
    if (d.NumEntries && d.pSODeclaration) {
        r.so.assign(d.pSODeclaration, d.pSODeclaration + d.NumEntries);
        for (auto& e : r.so)
            if (e.SemanticName) { r.names.emplace_back(e.SemanticName); e.SemanticName = r.names.back().c_str(); }
        o.pSODeclaration = r.so.data();
    } else { o.pSODeclaration = nullptr; o.NumEntries = 0; }
    if (d.NumStrides && d.pBufferStrides) { r.strides.assign(d.pBufferStrides, d.pBufferStrides + d.NumStrides); o.pBufferStrides = r.strides.data(); }
    else { o.pBufferStrides = nullptr; o.NumStrides = 0; }
    return o;
}

// Pipeline twins matching a root-signature set: one per level that set prepared and `base`
// has not. Same root signature -> the game's pipeline is right; no root twin -> none.
template <typename Make>
std::shared_ptr<Obj::Twins> build_pso_set(Make&& make, const Obj::Twins& rs_set, const Obj::Twins* base,uint32_t levels)
{
    auto set = base ? std::make_shared<Obj::Twins>(*base) : std::make_shared<Obj::Twins>();
    bool added = false;
    for (int level = 0; level < kMipCount; ++level) {
        if (!(levels>>level&1u) || !rs_set.built[level] || set->built[level]) continue;
        set->built[level] = true;
        added = true;
        if (rs_set.same[level]) { set->same[level] = true; continue; }
        if (!rs_set.obj[level]) continue; // the root twin failed: recordings at this level fall back
        IUnknown* t = make(static_cast<ID3D12RootSignature*>(rs_set.obj[level]));
        if (t) { set->obj[level] = t; g_mip_twin_pso.fetch_add(1, std::memory_order_relaxed); }
        else g_mip_twin_fail.fetch_add(1, std::memory_order_relaxed);
    }
    return added ? set : nullptr;
}

// ---- Live sampler variants: the background worker. A chosen variant that some objects
// lack is built here (root signatures first, then the pipelines on them), outside g_m,
// and published per object; recordings switch to it (g_var_live, latched at Reset) only
// once every object that can have it has it, so a frame never mixes old and new.
struct FillItem {
    const void* key = nullptr;
    na_object_id id = 0;
    std::shared_ptr<const VariantRecipe> recipe;
    std::shared_ptr<Obj::Twins> base;
};

// One pass for variant (level, af). Returns how many objects lacked it, or SIZE_MAX when
// the choice changed meanwhile (the caller starts over with the new one).
// Background pool for pipeline compiles. Set by the
// host after it starts na::background; unset (tests, early boot) = everything on this thread.
std::atomic<BackgroundSubmit> g_bg_submit{nullptr};

void publish_variant(const FillItem& it, int af, std::shared_ptr<Obj::Twins> built)
{
    if (built) {
        std::unique_lock<RegistryLock> lock(g_m);
        const auto f = g_objs.find(it.key);
        if (f != g_objs.end() && f->second.id == it.id && f->second.af_sets[af] == it.base) f->second.af_sets[af].swap(built);
    }
    // `built` now holds the replaced set (or an unused new one): released here, outside g_m
    built.reset();
    g_var_done.fetch_add(1, std::memory_order_relaxed);
}

void fill_pso_item(const FillItem& it, int level, int af)
{
    std::shared_ptr<Obj::Twins> rs_set;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        const auto f = g_objs.find(it.recipe->rs_key);
        if (f != g_objs.end() && f->second.id == it.recipe->rs_id) rs_set = f->second.af_sets[af];
    }
    if (!rs_set || !rs_set->built[level]) { g_var_done.fetch_add(1, std::memory_order_relaxed); return; } // next pass
    const VariantRecipe& r = *it.recipe;
    // Static root variants are cheap and may already cover several levels.
    // Compile only the requested PSO level before making this choice live.
    publish_variant(it, af, build_pso_set([&r](ID3D12RootSignature* trs) { return r.make(trs); }, *rs_set, it.base.get(), 1u << level));
}

// Pipelines of one pass, shared out item by item between this thread and up to two pool jobs
// (D3D12 pipeline creation is free-threaded). Owned by a shared_ptr so a job that starts late,
// or one still running when this thread gives up at process exit, never touches a dead frame.
struct PsoBatch {
    std::vector<FillItem> items;
    std::atomic<size_t> next{0};
    std::atomic<bool> stopped{false};
    std::mutex m;
    std::condition_variable cv;
    int running = 0;
    int level = 0, af = 0;
    uint32_t v = 0;
    void run()
    {
        for (;;) {
            if (g_var_want.load(std::memory_order_relaxed) != v || g_process_exiting.load(std::memory_order_acquire)) { stopped = true; return; }
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= items.size()) return;
            fill_pso_item(items[i], level, af);
        }
    }
};

size_t fill_pass(int level, int af, uint32_t v)
{
    std::vector<FillItem> rs_items, pso_items;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        for (const auto& kv : g_objs) {
            const Obj& o = kv.second;
            if (o.variant_kind != 1 || !o.recipe) continue;
            const auto& set = o.af_sets[af];
            if (set && set->built[level]) continue;
            auto& to = o.recipe->kind == VariantRecipe::RootSignature ? rs_items : pso_items;
            to.push_back({kv.first, o.id, o.recipe, set});
        }
    }
    const size_t found = rs_items.size() + pso_items.size();
    g_var_total.store(found, std::memory_order_relaxed);
    g_var_done.store(0, std::memory_order_relaxed);
    for (const auto& it : rs_items) { // root signatures: cheap, kept in order on this thread
        if (g_var_want.load(std::memory_order_relaxed) != v) return SIZE_MAX;
        publish_variant(it, af, build_rs_set(*it.recipe, af, 1u << level, it.base.get()));
    }
    if (pso_items.empty()) return found;
    auto batch = std::make_shared<PsoBatch>();
    batch->items = std::move(pso_items);
    batch->level = level; batch->af = af; batch->v = v;
    if (const BackgroundSubmit submit = g_bg_submit.load(std::memory_order_acquire); submit && batch->items.size() >= 16) {
        for (int k = 0; k < 2; ++k) {
            { std::lock_guard<std::mutex> l(batch->m); ++batch->running; }
            const bool queued = submit([batch] {
                batch->run();
                { std::lock_guard<std::mutex> l(batch->m); --batch->running; }
                batch->cv.notify_all();
            });
            if (!queued) { std::lock_guard<std::mutex> l(batch->m); --batch->running; }
        }
    }
    batch->run(); // this thread takes items too
    {
        std::unique_lock<std::mutex> l(batch->m);
        while (batch->running > 0) {
            batch->cv.wait_for(l, std::chrono::seconds(1));
            if (g_process_exiting.load(std::memory_order_acquire)) return SIZE_MAX;
        }
    }
    g_mip_parallel_passes.fetch_add(batch->items.size() >= 16 && g_bg_submit.load(std::memory_order_relaxed) ? 1 : 0, std::memory_order_relaxed);
    return batch->stopped.load() ? SIZE_MAX : found;
}

void variant_worker()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // compiles yield to the game's threads
    for (;;) {
        uint32_t v = 0;
        bool refill = false;
        {
            std::unique_lock<std::mutex> lk(g_var_m);
            while (!g_var_cv.wait_for(lk, std::chrono::seconds(1), [] {
                return g_var_want.load(std::memory_order_relaxed) != g_var_live.load(std::memory_order_relaxed) ||
                       g_var_missing.load(std::memory_order_relaxed);
            })) {
                if (g_process_exiting.load(std::memory_order_acquire)) return;
            }
            if (g_process_exiting.load(std::memory_order_acquire)) return;
            v = g_var_want.load(std::memory_order_relaxed);
            refill = v == g_var_live.load(std::memory_order_relaxed);
            g_var_missing.store(false, std::memory_order_relaxed);
        }
        bool aborted = false;
        if (v && g_mip_live_enabled.load(std::memory_order_relaxed)) {
            for (int pass = 0; pass < 6; ++pass) { // objects created during a pass are caught by the next
                const size_t found = fill_pass(var_level(v), var_af(v), v);
                if (found == SIZE_MAX) { aborted = true; break; }
                if (!found) break;
            }
        }
        if (aborted) continue;
        if (!v && g_af_follow.load(std::memory_order_acquire) == 1) {
            // The game is still loading and nothing is activated yet: build the one variant the saved
            // settings will activate, so it is complete at the first frame. The other levels wait until
            // then; built now they would be made for the game's own filtering, which nobody will use.
            const int level = g_pre_level.load(std::memory_order_relaxed), af = g_pre_af.load(std::memory_order_relaxed);
            if ((level || af) && g_mip_live_enabled.load(std::memory_order_relaxed)) fill_pass(level, af, v);
            std::unique_lock<std::mutex> lk(g_var_m);
            g_var_cv.wait_for(lk, std::chrono::seconds(1), [] {
                return g_var_want.load(std::memory_order_relaxed) != 0 || g_process_exiting.load(std::memory_order_acquire);
            });
            continue;
        }
        if (refill) {
            // Idle: warm the other selectable levels (see g_mip_prewarm) so a switch is immediate.
            // fill_pass gives up as soon as a new choice arrives; the loop above then serves it.
            if (g_mip_live_enabled.load(std::memory_order_relaxed) && g_mip_prewarm.load(std::memory_order_relaxed)) {
                const int af = var_af(v);
                const uint32_t levels = (0x7u | g_mip_level_mask.load(std::memory_order_relaxed)) & ~(af == 0 ? 1u : 0u);
                for (int level = 0; level < kMipCount; ++level) {
                    if (!(levels >> level & 1u) || level == var_level(v)) continue;
                    bool built_any = false, stop = false;
                    for (int pass = 0; pass < 6; ++pass) {
                        const size_t found = fill_pass(level, af, v);
                        if (found == SIZE_MAX || g_process_exiting.load(std::memory_order_acquire)) { stop = true; break; }
                        if (!found) break;
                        built_any = true;
                    }
                    if (stop) break;
                    if (built_any) g_mip_warmed.fetch_add(1, std::memory_order_relaxed);
                }
                // the in-use level's own counters for the menu/status line
                g_var_total.store(0, std::memory_order_relaxed);
                g_var_done.store(0, std::memory_order_relaxed);
            }
            // Rate-limit refill notifications, but let a user's new choice preempt immediately.
            std::unique_lock<std::mutex> lk(g_var_m);
            g_var_cv.wait_for(lk, std::chrono::seconds(1), [v] {
                return g_var_want.load(std::memory_order_relaxed) != v || g_process_exiting.load(std::memory_order_acquire);
            });
            continue;
        } // never spin on stragglers
        {
            std::lock_guard<std::mutex> lk(g_var_m);
            if (g_var_want.load(std::memory_order_relaxed) == v) {
                if (v && g_mip_live_enabled.load(std::memory_order_relaxed)) g_mip_switched.store(true, std::memory_order_release);
                const uint32_t was_live = g_var_live.load(std::memory_order_relaxed);
                g_var_live.store(v, std::memory_order_release);
                if (was_live != v)
                    na::eventlog::Emit("mip_af", "live bias=%.3f af=%u was{bias=%.3f af=%u} took_ms=%llu objects=%llu/%llu static_changed=%llu",
                                       kMipLevels[var_level(v)], kAfLevels[var_af(v)], kMipLevels[var_level(was_live)], kAfLevels[var_af(was_live)],
                                       (unsigned long long)(GetTickCount64() - g_var_request_tick.load(std::memory_order_relaxed)),
                                       (unsigned long long)g_var_done.load(std::memory_order_relaxed), (unsigned long long)g_var_total.load(std::memory_order_relaxed),
                                       (unsigned long long)g_var_static_changed[var_level(v) * 4 + var_af(v)].load(std::memory_order_relaxed));
                // Activation is itself an idle-work request. No subsequent game draw or
                // missing-object lookup is required to start warming the other choices.
                if (g_mip_prewarm.load(std::memory_order_relaxed)) g_var_missing.store(true, std::memory_order_relaxed);
            }
        }
        g_var_cv.notify_all();
    }
}

template <typename F>
void request_variant(F&& change)
{
    {
        std::lock_guard<std::mutex> lk(g_var_m);
        const uint32_t w = g_var_want.load(std::memory_order_relaxed);
        g_var_want.store(change(w), std::memory_order_relaxed);
        g_var_request_tick.store(GetTickCount64(), std::memory_order_relaxed);
        if (!g_var_started) {
            g_var_started = true;
            g_var_missing.store(true, std::memory_order_relaxed); // original/Off can warm alternatives too
            std::thread(variant_worker).detach();
        }
    }
    g_var_cv.notify_all();
}

constexpr uint32_t kNoAfRequest = UINT32_MAX;
std::atomic<uint32_t> g_af_request{kNoAfRequest};
std::mutex g_af_request_mutex;

void af_detector_changed(uint32_t action)
{
    const int stage = g_af_follow.load(std::memory_order_acquire);
    if (stage == 1) SetSamplerAfActionPrebuild(action);
    if (stage >= 2) {
        g_af_request.store(action, std::memory_order_release);
        // Startup and tools can create and use a sampler before their first
        // Present. Try here and let Present retry anything still waiting.
        TickSamplerAf();
    }
}

void af_detector_report(const char* line)
{
    na::eventlog::Emit("af", "%s", line);
}
} // namespace

namespace producers12 {
// Pipelines built ahead (observe/pipelines_ahead.hpp): the game's first root signature says its device is in
// use; every pipeline the game makes is told with the description the driver really got.
void ahead_device(ID3D12Device* dev, bool made_a_pipeline)
{
    if (!na::pipelines::Enabled()) return;
    na::pipelines::DeviceReady(dev, {
        [](ID3D12Device* d, const void* blob, SIZE_T size, ID3D12RootSignature** out) { return o_CreateRootSignature(d, 0, blob, size, IID_PPV_ARGS(out)); },
        [](ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, ID3D12PipelineState** out) { return o_CreateGraphicsPipelineState(d, desc, IID_PPV_ARGS(out)); },
        [](ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, ID3D12PipelineState** out) { return o_CreateComputePipelineState(d, desc, IID_PPV_ARGS(out)); },
        [](ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, ID3D12PipelineState** out) -> HRESULT {
            Microsoft::WRL::ComPtr<ID3D12Device2> d2;
            if (!o_CreatePipelineState || FAILED(d->QueryInterface(IID_PPV_ARGS(&d2)))) return E_NOINTERFACE;
            return o_CreatePipelineState(d2.Get(), desc, IID_PPV_ARGS(out));
        }}, made_a_pipeline);
}

std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d)
{
    auto r = std::make_shared<VariantRecipe>();
    r->kind = VariantRecipe::Graphics;
    r->dev = dev;
    r->g = d;
    r->g.VS = own_code(*r, d.VS); r->g.PS = own_code(*r, d.PS); r->g.DS = own_code(*r, d.DS);
    r->g.HS = own_code(*r, d.HS); r->g.GS = own_code(*r, d.GS);
    r->g.StreamOutput = own_so(*r, d.StreamOutput);
    r->g.InputLayout = own_layout(*r, d.InputLayout);
    r->g.CachedPSO = {};
    r->g.pRootSignature = nullptr;
    return r;
}

std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d)
{
    auto r = std::make_shared<VariantRecipe>();
    r->kind = VariantRecipe::Compute;
    r->dev = dev;
    r->c = d;
    r->c.CS = own_code(*r, d.CS);
    r->c.CachedPSO = {};
    r->c.pRootSignature = nullptr;
    return r;
}

// A stream with a subobject this build does not know cannot be copied safely: no recipe
// (its twins at creation still work; a background build falls back for it).
std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_PIPELINE_STATE_STREAM_DESC& d)
{
    if (!d.pPipelineStateSubobjectStream || !d.SizeInBytes) return nullptr;
    auto r = std::make_shared<VariantRecipe>();
    r->kind = VariantRecipe::Stream;
    r->dev = dev;
    const auto* p = static_cast<const uint8_t*>(d.pPipelineStateSubobjectStream);
    r->stream.assign(p, p + d.SizeInBytes);
    uint8_t* q = r->stream.data();
    size_t at = 0;
    while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= d.SizeInBytes) {
        const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(q + at);
        const size_t n = sub_size(type);
        if (!n || at + n > d.SizeInBytes) return nullptr;
        uint8_t* s = q + at;
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: r->rs_offset = at; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: {
            auto& b = reinterpret_cast<Sub<D3D12_SHADER_BYTECODE>*>(s)->inner;
            b = own_code(*r, b);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
            auto& so = reinterpret_cast<Sub<D3D12_STREAM_OUTPUT_DESC>*>(s)->inner;
            so = own_so(*r, so);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
            auto& il = reinterpret_cast<Sub<D3D12_INPUT_LAYOUT_DESC>*>(s)->inner;
            il = own_layout(*r, il);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            reinterpret_cast<Sub<D3D12_CACHED_PIPELINE_STATE>*>(s)->inner = {};
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
            auto& vi = reinterpret_cast<Sub<D3D12_VIEW_INSTANCING_DESC>*>(s)->inner;
            if (vi.ViewInstanceCount && vi.pViewInstanceLocations) {
                r->vil.assign(vi.pViewInstanceLocations, vi.pViewInstanceLocations + vi.ViewInstanceCount);
                vi.pViewInstanceLocations = r->vil.data();
            } else vi.pViewInstanceLocations = nullptr;
            break;
        }
        default: break;
        }
        at += n;
    }
    if (r->rs_offset == SIZE_MAX) return nullptr; // no root-signature subobject: nothing to swap
    return r;
}

IUnknown* VariantRecipe::make(ID3D12RootSignature* trs) const
{
    const HostWorkScope host;
    ID3D12PipelineState* t = nullptr;
    switch (kind) {
    case Graphics: {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = g;
        d.pRootSignature = trs;
        return SUCCEEDED(o_CreateGraphicsPipelineState(dev.Get(), &d, IID_PPV_ARGS(&t))) ? t : nullptr;
    }
    case Compute: {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = c;
        d.pRootSignature = trs;
        return SUCCEEDED(o_CreateComputePipelineState(dev.Get(), &d, IID_PPV_ARGS(&t))) ? t : nullptr;
    }
    case Stream: {
        Microsoft::WRL::ComPtr<ID3D12Device2> d2;
        if (FAILED(dev.As(&d2))) return nullptr;
        std::vector<uint8_t> copy(stream);
        std::memcpy(copy.data() + rs_offset + offsetof(Sub<ID3D12RootSignature*>, inner), &trs, sizeof(trs));
        D3D12_PIPELINE_STATE_STREAM_DESC sd{copy.size(), copy.data()};
        return SUCCEEDED(o_CreatePipelineState(d2.Get(), &sd, IID_PPV_ARGS(&t))) ? t : nullptr;
    }
    default: return nullptr;
    }
}

// Root-signature twins for anisotropic index `af` at the mip levels in `levels` that `base`
// (the current set, may be null) has not prepared yet. Level 0 at index 0 is the game's own.
// Returns null when nothing new was prepared.
std::shared_ptr<Obj::Twins> build_rs_set(const VariantRecipe& r, int af, uint32_t levels, const Obj::Twins* base)
{
    ID3D12VersionedRootSignatureDeserializer* rd = nullptr;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* u = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(r.blob.data(), r.blob.size(), IID_PPV_ARGS(&rd))) || !rd ||
        !(u = rd->GetUnconvertedRootSignatureDesc()) ||
        (u->Version != D3D_ROOT_SIGNATURE_VERSION_1_0 && u->Version != D3D_ROOT_SIGNATURE_VERSION_1_1)) {
        if (rd) rd->Release();
        return nullptr;
    }
    const UINT ns = u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? u->Desc_1_0.NumStaticSamplers : u->Desc_1_1.NumStaticSamplers;
    const D3D12_STATIC_SAMPLER_DESC* src = u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? u->Desc_1_0.pStaticSamplers : u->Desc_1_1.pStaticSamplers;
    auto set = base ? std::make_shared<Obj::Twins>(*base) : std::make_shared<Obj::Twins>();
    bool added = false;
    for (int level = 0; level < kMipCount; ++level) {
        if (!(levels >> level & 1u) || set->built[level]) continue;
        set->built[level] = true;
        added = true;
        std::vector<D3D12_STATIC_SAMPLER_DESC> ss(src, src + ns);
        uint32_t aniso_changed=0;
        const uint32_t changed = (level == 0 && af == 0) ? 0u : variant_samplers(ss, level, af,&aniso_changed);
        if (!changed) { set->same[level] = true; continue; }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy = *u;
        if (u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) copy.Desc_1_0.pStaticSamplers = ss.data();
        else copy.Desc_1_1.pStaticSamplers = ss.data();
        ID3DBlob* b = nullptr;
        ID3DBlob* err = nullptr;
        ID3D12RootSignature* twin = nullptr;
        if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&copy, &b, &err)) && b) {
            const HostWorkScope host;
            if (FAILED(o_CreateRootSignature(r.dev.Get(), r.node_mask, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&twin)))) twin = nullptr;
        }
        if (twin && b) remember_replay_root(twin, b->GetBufferPointer(), b->GetBufferSize());
        if (b) b->Release();
        if (err) err->Release();
        if (!twin) { g_mip_twin_fail.fetch_add(1, std::memory_order_relaxed); continue; }
        // D3D12 returns the same object for identical bytes: a twin that is one of the game's
        // own root signatures is not kept (holding it could make two game root signatures own
        // each other). That level has no twin: recordings at it fall back to the game's objects.
        bool game_obj = false;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            game_obj = g_objs.find(canon(twin)) != g_objs.end();
        }
        if (game_obj) {
            twin->Release();
            g_mip_shared_skips.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        set->obj[level] = twin;
        g_mip_twin_rs.fetch_add(1, std::memory_order_relaxed);
        g_var_static_changed[level * 4 + af].fetch_add(changed, std::memory_order_relaxed);
        g_var_aniso_changed[level * 4 + af].fetch_add(aniso_changed, std::memory_order_relaxed);
    }
    rd->Release();
    return added ? set : nullptr;
}

// Levels to prepare at creation for anisotropic index `af`: the saved choice's levels
// (g_mip_level_mask at g_pre_af) plus the chosen and the in-use variants.
uint32_t creation_levels(int af)
{
    uint32_t m = 0;
    if (af == g_pre_af.load(std::memory_order_relaxed)) m |= g_mip_level_mask.load(std::memory_order_relaxed);
    for (const uint32_t v : {g_var_want.load(std::memory_order_relaxed), g_var_live.load(std::memory_order_relaxed)})
        if (var_af(v) == af) m |= 1u << var_level(v);
    if (af == 0) m &= ~1u; // the game's own
    return m;
}

void mip_on_pso(GL* l, ID3D12PipelineState*& p)
{
    if (!g_mip_switched.load(std::memory_order_relaxed) || !p) return;
    bool fallback = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id lid = 0;
        ListState* ls = list_state_locked(l, &lid);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (ls->mip_level < 0) return;
        bool untwinned = false;
        ID3D12PipelineState* t = mip_swap_locked(ls->mip_level, ls->af_latched, p, true, &untwinned);
        if (untwinned) { ls->mip_level = -1; fallback = true; }
        else { if (t != p) ++ls->mip_pso_twin; else ++ls->mip_pso_game; p = t; }
    }
    if (fallback) {
        g_mip_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const HostWorkScope host;
        RestoreListState(l); // re-binds the game's own root signatures + arguments (latch now -1)
    }
}

void mip_on_rs(GL* l, ID3D12RootSignature*& r)
{
    if (!g_mip_switched.load(std::memory_order_relaxed) || !r) return;
    bool fallback = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id lid = 0;
        ListState* ls = list_state_locked(l, &lid);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (ls->mip_level < 0) return;
        bool untwinned = false;
        ID3D12RootSignature* t = mip_swap_locked(ls->mip_level, ls->af_latched, r, false, &untwinned);
        if (untwinned) { ls->mip_level = -1; fallback = true; } // r (the game's) is bound as is
        else { if (t != r) ++ls->mip_rs_twin; else ++ls->mip_rs_game; r = t; }
    }
    if (fallback) {
        // A pipeline twin may be bound: switch the whole recording to the game's objects
        // (as mip_on_pso does) before the game's root signature goes in.
        g_mip_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const HostWorkScope host;
        RestoreListState(l);
    }
}

void mip_on_reset(GL* l, ID3D12PipelineState*& p)
{
    if (!g_mip_switched.load(std::memory_order_relaxed)) return;
    const uint32_t v = g_var_live.load(std::memory_order_acquire);
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id lid = 0;
    ListState* ls = list_state_locked(l, &lid);
    if (!ls) return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    // The previous recording's binds into the totals (one add per counter per recording).
    if (ls->mip_pso_twin) g_mip_bound_pso_twin.fetch_add(std::exchange(ls->mip_pso_twin, 0u), std::memory_order_relaxed);
    if (ls->mip_pso_game) g_mip_bound_pso_game.fetch_add(std::exchange(ls->mip_pso_game, 0u), std::memory_order_relaxed);
    if (ls->mip_rs_twin) g_mip_bound_rs_twin.fetch_add(std::exchange(ls->mip_rs_twin, 0u), std::memory_order_relaxed);
    if (ls->mip_rs_game) g_mip_bound_rs_game.fetch_add(std::exchange(ls->mip_rs_game, 0u), std::memory_order_relaxed);
    ls->mip_level = static_cast<int8_t>(v ? var_level(v) : -1); // 0 = the game's own objects
    ls->af_latched = static_cast<int8_t>(var_af(v));
    if (ls->mip_level >= 0 && p) {
        bool untwinned = false;
        ID3D12PipelineState* t = mip_swap_locked(ls->mip_level, ls->af_latched, p, true, &untwinned);
        if (untwinned) ls->mip_level = -1; // nothing bound yet: simply record with the game's objects
        else { if (t != p) ++ls->mip_pso_twin; else ++ls->mip_pso_game; p = t; }
    }
}
} // namespace producers12

void SetSamplerMipBias(float bias)
{
    const int level = nearest_mip_level(bias);
    {
        static na::eventlog::Edge e;
        int64_t was = 0;
        if (e.Changed(level, &was))
            na::eventlog::Emit("mip", "requested bias=%.3f level=%d asked=%.3f was_level=%lld", kMipLevels[level], level, bias, (long long)was);
    }
    g_mip_bias.store(kMipLevels[level], std::memory_order_relaxed); // sampler descriptors created from now on
    request_variant([level](uint32_t w) { return var_pack(level, var_af(w)); });
}

float SamplerMipBias() { return kMipLevels[var_level(g_var_want.load(std::memory_order_relaxed))]; }
void SetSamplerMipBiasLive(float bias) { SetSamplerMipBias(bias); }
void SetSamplerMipBiasLiveEnabled(bool on) { g_mip_live_enabled.store(on, std::memory_order_relaxed); }

void SetSamplerMipPrewarm(bool on) {
    if (g_mip_prewarm.exchange(on, std::memory_order_relaxed) || !on) return;
    g_var_missing.store(true, std::memory_order_relaxed);
    g_var_cv.notify_one();
}

void SetBackgroundSubmitter(BackgroundSubmit submit) { g_bg_submit.store(submit, std::memory_order_release); }

void SetSamplerMipLevelsWanted(const float* biases, int n)
{
    uint32_t mask = 0;
    for (int i = 0; i < n; ++i) mask |= 1u << nearest_mip_level(biases[i]);
    g_mip_level_mask.store(mask, std::memory_order_relaxed);
    if (n > 0) g_pre_level.store(nearest_mip_level(biases[0]), std::memory_order_relaxed);
}

bool WaitSamplerVariant(uint32_t timeout_ms)
{
    std::unique_lock<std::mutex> lk(g_var_m);
    return g_var_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [] {
        return g_var_want.load(std::memory_order_relaxed) == g_var_live.load(std::memory_order_relaxed);
    });
}

void SetComparisonRecording(bool enabled)
{
    g_comparison_recording.store(enabled ? g_comparison_next.fetch_add(1) + 1 : 0, std::memory_order_release);
}

bool TakeComparisonScene(ID3D12CommandQueue* queue)
{
    if (!queue) return false;
    na_object_id id = 0;
    const auto q = queue_state(queue, &id);
    const auto epoch = g_comparison_recording.load(std::memory_order_acquire);
    if (!epoch || !q || q->comparison_epoch.load() != epoch) return false;
    std::unique_lock<std::mutex> submit(q->submit_m, std::try_to_lock);
    const auto work = q->comparison_work.exchange(0, std::memory_order_acq_rel);
    return submit.owns_lock() && work == SceneDraw;
}

bool ComparisonSamplerBaselineAvailable()
{
    // Descriptors copied into game-owned heaps and baked static samplers can outlive the setting.
    // Never rewrite a heap that may be in flight or certify it by waiting an arbitrary number of frames.
    if (g_untracked_sampler_edit.load() || g_biased_static.load() || g_aniso_static.load()) return false;
    if (!g_edited_heap_sampler.load(std::memory_order_relaxed)) return true;
    std::shared_lock<RegistryLock> registry(g_m);
    std::lock_guard<std::mutex> changes(g_sampler_changes);
    for (const auto& heap : g_heaps)
        if (heap->gpu_start && heap->changed_sampler_count) return false;
    return true;
}

MipLiveStats GetMipLiveStats()
{
    MipLiveStats m;
    const uint32_t want = g_var_want.load(std::memory_order_relaxed), live = g_var_live.load(std::memory_order_relaxed);
    m.enabled = g_mip_live_enabled.load(std::memory_order_relaxed);
    m.game_bias = 0.0f;
    m.live_bias = kMipLevels[var_level(live)];
    m.visible_sampler_uploads = g_visible_sampler_uploads.load(std::memory_order_acquire);
    m.visible_sampler_bias = g_visible_sampler_bias.load(std::memory_order_relaxed);
    m.want_bias = kMipLevels[var_level(want)];
    m.want_aniso = kAfLevels[var_af(want)];
    m.live_aniso = kAfLevels[var_af(live)];
    m.preparing = want != live;
    m.prepare_done = g_var_done.load(std::memory_order_relaxed);
    m.prepare_total = g_var_total.load(std::memory_order_relaxed);
    m.live_static_changed = g_var_static_changed[var_level(live) * 4 + var_af(live)].load(std::memory_order_relaxed);
    m.twin_root_signatures = g_mip_twin_rs.load(std::memory_order_relaxed);
    m.twin_pipelines = g_mip_twin_pso.load(std::memory_order_relaxed);
    m.untwinned_pipelines = g_mip_untwinned.load(std::memory_order_relaxed);
    m.fallbacks = g_mip_fallbacks.load(std::memory_order_relaxed);
    m.bound_pso_twin = g_mip_bound_pso_twin.load(std::memory_order_relaxed);
    m.bound_pso_game = g_mip_bound_pso_game.load(std::memory_order_relaxed);
    m.bound_rs_twin = g_mip_bound_rs_twin.load(std::memory_order_relaxed);
    m.bound_rs_game = g_mip_bound_rs_game.load(std::memory_order_relaxed);
    m.twin_failures = g_mip_twin_fail.load(std::memory_order_relaxed);
    m.shared_skips = g_mip_shared_skips.load(std::memory_order_relaxed);
    m.warmed_levels = g_mip_warmed.load(std::memory_order_relaxed);
    m.parallel_passes = g_mip_parallel_passes.load(std::memory_order_relaxed);
    return m;
}

void NativeMipBiases(NativeBiasStats* s)
{
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_native_m);
    s->negative = g_native_neg; s->zero = g_native_zero; s->positive = g_native_pos;
    s->min = g_native_min; s->max = g_native_max;
}

std::string FormatSamplerTable(uint64_t* total)
{
    if (total) *total = g_sampler_table_total.load(std::memory_order_relaxed);
    std::vector<SamplerRow> rows;
    {
        std::lock_guard<std::mutex> lk(g_sampler_table_m);
        rows = g_sampler_table;
    }
    std::sort(rows.begin(), rows.end(), [](const SamplerRow& a, const SamplerRow& b) { return a.count > b.count; });
    static const char* kinds[] = {"heap", "heap2", "static"};
    std::string out;
    char line[320];
    snprintf(line, sizeof line, "sampler_table distinct=%zu created=%llu overflow=%llu (kind filter aniso address bias lod cmp count)\r\n", rows.size(),
             (unsigned long long)g_sampler_table_total.load(std::memory_order_relaxed),
             (unsigned long long)g_sampler_table_overflow.load(std::memory_order_relaxed));
    out += line;
    for (const SamplerRow& r : rows) {
        snprintf(line, sizeof line, "sampler_row kind=%s filter=0x%X anisotropic=%u max_aniso=%u address=%u/%u/%u bias=%.3f lod=%.2f..%.2f cmp=%u count=%llu\r\n",
                 kinds[r.kind < 3 ? r.kind : 0], r.filter, D3D12_DECODE_IS_ANISOTROPIC_FILTER(D3D12_FILTER(r.filter)) ? 1u : 0u, r.aniso,
                 r.u, r.v, r.w, r.bias, r.min_lod, r.max_lod, r.cmp, (unsigned long long)r.count);
        out += line;
    }
    return out;
}

void MipBiasCounts(uint64_t* samplers, uint64_t* static_samplers)
{
    if (samplers) *samplers = g_biased_samplers.load(std::memory_order_relaxed);
    // Static samplers: changed in the game's objects (live switching off), or in the twins
    // of the variant in use (live switching on: the game's own objects are never changed).
    const uint32_t live = g_var_live.load(std::memory_order_relaxed);
    if (static_samplers)
        *static_samplers = g_biased_static.load(std::memory_order_relaxed) +
                           (var_level(live) ? g_var_static_changed[var_level(live) * 4 + var_af(live)].load(std::memory_order_relaxed) : 0);
}

void SetSamplerAfAction(uint32_t action)
{
    const int af = af_index(action);
    {
        static na::eventlog::Edge e;
        int64_t was = 0;
        if (e.Changed(af, &was))
            na::eventlog::Emit("af", "requested action=%s was_index=%lld", na::af::ActionName(uint32_t(af)), (long long)was);
    }
    g_aniso_level.store(uint32_t(af), std::memory_order_relaxed); // sampler descriptors created from now on
    request_variant([af](uint32_t w) { return var_pack(var_level(w), af); });
}

void SetSamplerAfActionPrebuild(uint32_t action)
{
    g_pre_af.store(af_index(action), std::memory_order_relaxed);
    // Descriptor-heap samplers are created once, at load, long before the saved settings are
    // activated: give them the action from the start (as the static twins get it), or a game
    // whose materials use heap samplers never gets the filtering at all.
    g_aniso_level.store(uint32_t(af_index(action)), std::memory_order_relaxed);
}

void SetSamplerAnisotropy(uint32_t level) { SetSamplerAfAction(level ? na::af::kForce16 : na::af::kKeep); }
void SetSamplerAnisotropyPrebuild(uint32_t level) { SetSamplerAfActionPrebuild(level ? na::af::kForce16 : na::af::kKeep); }

void SetSamplerAfFollow(int stage)
{
    auto& detector = na::af::Global();
    static std::once_flag connected;
    std::call_once(connected, [&detector] {
        detector.SetOnChange(&af_detector_changed);
        detector.SetOnReport(&af_detector_report);
        // A decision made before this point (samplers created at load) still reaches the log.
        if (detector.ReportCount()) {
            char line[700];
            detector.LastReport(line, sizeof line);
            na::eventlog::Emit("af", "%s (made before activation)", line);
        }
    });
    stage = stage < 0 ? 0 : (stage > 2 ? 2 : stage);
    if (g_af_follow.exchange(stage, std::memory_order_acq_rel) == 1 && stage != 1)
        g_var_missing.store(true, std::memory_order_relaxed); // loading is over: warm the other levels too
    // Re-read after applying: a decision made on another thread meanwhile must not be overwritten.
    for (uint32_t applied = ~0u;;) {
        const uint32_t action = stage ? detector.Current() : uint32_t(na::af::kKeep);
        if (action == applied) break;
        if (stage == 1) SetSamplerAfActionPrebuild(action);
        else if (stage == 2) af_detector_changed(action);
        else {
            std::lock_guard lock(g_af_request_mutex);
            g_af_request.store(kNoAfRequest, std::memory_order_release);
            SetSamplerAfAction(action); // the user's opt-out always returns the original samplers
        }
        applied = action;
    }
}

void TickSamplerAf()
{
    if (g_af_request.load(std::memory_order_acquire) == kNoAfRequest) return;
    std::lock_guard lock(g_af_request_mutex);
    if (g_af_follow.load(std::memory_order_acquire) != 2) return;
    auto wanted = g_af_request.load(std::memory_order_acquire);
    if (wanted == kNoAfRequest) return;
    using na::referee::Control;
    const uint32_t before = uint32_t(var_af(g_var_want.load(std::memory_order_relaxed)));
    // Going from Force to Auto only gives already-filtered samplers back
    // to the game. The experiment begins when we first add filtering.
    const bool trying = before == na::af::kKeep && wanted == na::af::kAuto16;
    if (trying && !na::referee_ledger::BeginChange(Control::Anisotropic, na::referee::kLaneShared, before,
            "the sampler evidence supports a different filtering action")) return;
    if (g_af_request.compare_exchange_strong(wanted, kNoAfRequest, std::memory_order_acq_rel)) {
        SetSamplerAfActionPrebuild(wanted);
        SetSamplerAfAction(wanted);
    }
    const uint32_t current = uint32_t(var_af(g_var_want.load(std::memory_order_relaxed)));
    if (trying || current != before) na::referee_ledger::JudgeShared(Control::Anisotropic, current, false, false);
}

uint32_t SamplerAfActionWanted() { return uint32_t(var_af(g_var_want.load(std::memory_order_relaxed))); }

AnisoStats GetAnisoStats()
{
    AnisoStats a;
    const uint32_t live = g_var_live.load(std::memory_order_relaxed);
    a.level = g_mip_live_enabled.load(std::memory_order_relaxed) ? kAfLevels[var_af(live)] : na::af::ActionLevel(g_aniso_level.load(std::memory_order_relaxed));
    a.action = g_mip_live_enabled.load(std::memory_order_relaxed) ? uint32_t(var_af(live)) : g_aniso_level.load(std::memory_order_relaxed);
    a.samplers = g_aniso_samplers.load(std::memory_order_relaxed);
    a.static_samplers = g_aniso_static.load(std::memory_order_relaxed) +
                        (var_af(live) ? g_var_aniso_changed[var_level(live) * 4 + var_af(live)].load(std::memory_order_relaxed) : 0);
    a.already = g_aniso_already.load(std::memory_order_relaxed);
    {std::lock_guard<std::mutex> lock(g_native_m);a.native_surface=g_native_surface;a.native_16=g_native_af16;}
    a.sampler_calls = g_sampler_calls.load(std::memory_order_relaxed);
    a.sampler2_calls = g_sampler2_calls.load(std::memory_order_relaxed);
    return a;
}

HostWorkScope::HostWorkScope() : prev_(t_host_work) { t_host_work = true; }
HostWorkScope::~HostWorkScope() { t_host_work = prev_; }
bool InHostWork() { return t_host_work; }
void SetOperationSnapshots(bool enabled) { g_operation_snapshots.store(enabled); }

bool NativeDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle,OperationDescriptor& out) {
    out={};DescriptorDetails details;uint64_t version=0;
    {
        std::shared_lock<RegistryLock> lock(g_m);uint32_t slot=0;
        const auto* heap=heap_for_cpu_locked(handle.ptr,&slot);if(!heap)return false;
        const SlotShared stripe(heap,slot);
        if(!heap->info[slot].details)return false;
        details=*heap->info[slot].details;version=heap->versions[slot];
    }
    OperationDescriptor next;next.view=details;next.version=version;
    if(details.resource){next.resource.Attach(AcquireResource(details.resource));if(!next.resource)return false;}
    if(details.counter){next.counter.Attach(AcquireResource(details.counter));if(!next.counter)return false;}
    out=std::move(next);return true;
}

} // namespace na::observe
