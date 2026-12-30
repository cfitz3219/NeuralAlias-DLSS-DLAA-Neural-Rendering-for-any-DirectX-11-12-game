#include "host_dx12/observe/producers_parts.hpp"
#include "host_dx12/observe/late_pipelines.hpp"
#include "host_dx12/settings.hpp"
#include "core/late_overlay.hpp"

namespace na::observe {
namespace {

constexpr size_t kMostPipelines = 4096, kMostCopies = 1024;

struct Copies {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> quiet, layer;
    LateCopy state = LateCopy::Building;
};
struct Entry {
    std::shared_ptr<const VariantRecipe> recipe;
    uint8_t src = 0, dst = 0, op = 0, reads = 0, writes = 0, colours = 7;
    bool marks = false, uses_depth = false;
    std::vector<std::shared_ptr<Copies>> copies;
};
std::mutex g_late_m;
std::condition_variable g_late_cv;
std::unordered_map<na_object_id, Entry>& g_late = *new std::unordered_map<na_object_id, Entry>();
std::deque<std::pair<std::shared_ptr<const VariantRecipe>, std::shared_ptr<Copies>>>& g_late_queue =
    *new std::deque<std::pair<std::shared_ptr<const VariantRecipe>, std::shared_ptr<Copies>>>();
size_t g_late_copies = 0;
bool g_late_worker = false;
std::atomic<uint32_t> g_late_pieces{0};
std::atomic<uint64_t> g_late_filter[64]{};
std::atomic<LateReadCallback> g_late_read{nullptr};

uint32_t filter_bit(uint64_t id) { return uint32_t((id * 0x9E3779B97F4A7C15ull) >> 52); } // 0 .. 4095

void late_worker()
{
    na::background::PreferEfficiencyCores();
    for (;;) {
        std::pair<std::shared_ptr<const VariantRecipe>, std::shared_ptr<Copies>> job;
        {
            std::unique_lock<std::mutex> lk(g_late_m);
            g_late_cv.wait(lk, [] { return !g_late_queue.empty(); });
            job = std::move(g_late_queue.front());
            g_late_queue.pop_front();
        }
        const HostWorkScope host;
        const VariantRecipe& r = *job.first;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = r.g;
        d.pRootSignature = job.second->root.Get();
        d.CachedPSO = {};
        const D3D12_BLEND_DESC game = d.BlendState;
        for (auto& t : d.BlendState.RenderTarget) t.RenderTargetWriteMask &= D3D12_COLOR_WRITE_ENABLE_ALPHA;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> quiet, layer;
        const auto& own = game.RenderTarget[0];
        const bool covers = (own.RenderTargetWriteMask & 7) && !neural_alias::LateSeeThrough(own.BlendEnable != FALSE, uint8_t(own.SrcBlend), uint8_t(own.DestBlend), uint8_t(own.BlendOp));
        HRESULT hr = covers ? S_OK : o_CreateGraphicsPipelineState(r.dev.Get(), &d, IID_PPV_ARGS(&quiet));
        d.BlendState = game;
        auto& t = d.BlendState.RenderTarget[0];
        const bool adds = t.DestBlend == D3D12_BLEND_ONE; // light: it covers nothing
        t.SrcBlendAlpha = adds ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
        t.DestBlendAlpha = adds ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
        t.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        if (covers) {
            t.BlendEnable = TRUE;
            t.SrcBlend = t.DestBlend = t.SrcBlendAlpha = t.DestBlendAlpha = D3D12_BLEND_ZERO;
            t.BlendOp = D3D12_BLEND_OP_ADD;
        }
        t.RenderTargetWriteMask = d.NumRenderTargets && (t.RenderTargetWriteMask & 7) ? D3D12_COLOR_WRITE_ENABLE_ALL : 0; // none: a draw that only marks
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (!d.DepthStencilState.DepthEnable && !d.DepthStencilState.StencilEnable) d.DSVFormat = DXGI_FORMAT_UNKNOWN;
        if (SUCCEEDED(hr)) hr = o_CreateGraphicsPipelineState(r.dev.Get(), &d, IID_PPV_ARGS(&layer));
        if (FAILED(hr)) na::eventlog::Emit("late_overlays_pipeline", "api=dx12 failed hr=0x%08x", unsigned(hr));
        std::lock_guard<std::mutex> lk(g_late_m);
        job.second->quiet = quiet;
        job.second->layer = layer;
        job.second->state = SUCCEEDED(hr) ? LateCopy::Ready : LateCopy::None;
    }
}
} // namespace

namespace producers12 {
void late_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d)
{
    const auto& t = d.BlendState.RenderTarget[0];
    // The draws of core/late_overlay.hpp: laid over one target or added to it, and those that only mark the stencil, and opaque ones that
    // leave no depth behind. What is not
    // noted here has no known blend for the rule, and no copies.
    const auto& s = d.DepthStencilState;
    const uint8_t colours = d.NumRenderTargets ? uint8_t(t.RenderTargetWriteMask & 7) : uint8_t(0);
    const bool blends = d.NumRenderTargets && t.BlendEnable && !t.LogicOpEnable;
    const bool opaque = colours == 7 && !t.LogicOpEnable && !(s.DepthEnable && s.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO) &&
                        !neural_alias::LateSeeThrough(blends, uint8_t(t.SrcBlend), uint8_t(t.DestBlend), uint8_t(t.BlendOp));
    if (t_host_work || !pso || !d.pRootSignature || !d.VS.pShaderBytecode || (colours && !d.PS.pShaderBytecode) || d.StreamOutput.NumEntries ||
        d.NumRenderTargets > 1 || d.SampleDesc.Count != 1 || (colours && !blends && !opaque) || !na::settings::Get().j2_late_overlays.load(std::memory_order_relaxed)) return;
    const na_object_id id = lookup(pso);
    if (!id) return;
    Entry e;
    if (blends) { e.src = uint8_t(t.SrcBlend); e.dst = uint8_t(t.DestBlend); e.op = uint8_t(t.BlendOp); }
    e.colours = colours;
    e.uses_depth = s.DepthEnable || s.StencilEnable;
    if (s.StencilEnable) {
        e.reads = s.StencilReadMask;
        const auto changes = [](const D3D12_DEPTH_STENCILOP_DESC& f) { return f.StencilPassOp != D3D12_STENCIL_OP_KEEP || f.StencilFailOp != D3D12_STENCIL_OP_KEEP || f.StencilDepthFailOp != D3D12_STENCIL_OP_KEEP; };
        e.marks = s.StencilWriteMask && (s.FrontFace.StencilPassOp != D3D12_STENCIL_OP_KEEP || s.BackFace.StencilPassOp != D3D12_STENCIL_OP_KEEP);
        e.writes = changes(s.FrontFace) || changes(s.BackFace) ? s.StencilWriteMask : UINT8(0);
    }
    const bool fits = opaque ? true : colours == 7 ? (e.src == neural_alias::kBlendOne || e.src == neural_alias::kBlendSrcAlpha) &&
                                         (e.dst == neural_alias::kBlendInvSrcAlpha || e.dst == neural_alias::kBlendOne) && e.op == neural_alias::kBlendOpAdd : !colours && e.marks;
    const bool piece = fits && !opaque && colours && !s.DepthEnable && e.marks && s.FrontFace.StencilFunc != D3D12_COMPARISON_FUNC_ALWAYS;
    if (fits && (!e.uses_depth || d.DSVFormat == DXGI_FORMAT_D24_UNORM_S8_UINT || d.DSVFormat == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)) e.recipe = recipe_of(dev, d);
    {
        std::lock_guard<std::mutex> lk(g_late_m);
        if (g_late.size() >= kMostPipelines) return;
        g_late[id] = std::move(e);
    }
    if (!piece) return;
    const uint32_t bit = filter_bit(id);
    g_late_filter[bit >> 6].fetch_or(1ull << (bit & 63), std::memory_order_relaxed);
    g_late_pieces.fetch_add(1, std::memory_order_release);
}

void late_scene_read(GL* l)
{
    if (const auto cb = g_late_read.load(std::memory_order_acquire)) { const HostWorkScope own; cb(l); }
}
} // namespace producers12

bool LatePieces() { return g_late_pieces.load(std::memory_order_acquire) != 0; }
bool LatePiece(uint64_t id)
{
    const uint32_t bit = filter_bit(id);
    return id && (g_late_filter[bit >> 6].load(std::memory_order_relaxed) >> (bit & 63) & 1);
}
void SetLateReadCallback(LateReadCallback cb) { g_late_read.store(cb, std::memory_order_release); }

bool ListLateDraw(ID3D12GraphicsCommandList* l, uint64_t scene_colour, LateDraw& out)
{
    LateDraw r;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        ListState* ls = l ? list_state_locked(l, &id) : nullptr;
        if (!ls || !ls->recording_observed.load() || !ls->generation_known.load()) return false;
        r.list = id;
        r.recording = ls->generation.load() + 1;
        const bool complete = ls->coverage_complete.load();
        std::lock_guard<std::mutex> bl(ls->bind_m);
        r.rt = ls->cur_rt; r.ds = ls->cur_ds; r.rt_sub = ls->cur_rt_sub; r.ds_sub = ls->cur_ds_sub; r.rt_count = ls->cur_nrt;
        const auto fits = [](const auto& args) {
            return args.size() <= 64 && std::all_of(args.begin(), args.end(), [](const auto& a) { return a.consts.size() <= 64; });
        };
        r.restorable = complete && ls->evidence_complete && ls->raster_tracking && ls->restorable && !ls->in_render_pass && ls->raster_targets_known &&
                       ls->raster_viewports_known && ls->raster_scissors_known && ls->raster_topology_known && ls->pso && ls->root_sig[0] &&
                       fits(ls->args[0]) && fits(ls->args[1]);
        r.counting = ls->active_pixel_counts != 0;
        r.stencil_ref = uint8_t(ls->stencil_ref);
        r.viewport_count = ls->raster_viewports_known ? ls->raster_viewport_count : 0;
        if (r.viewport_count) r.viewport = ls->raster_viewports[0];
        if (ls->native_depth && ls->native_depth->explicit_view) {
            r.depth_only_read = (ls->native_depth->dsv.Flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0;
            r.stencil_only_read = (ls->native_depth->dsv.Flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0;
        }
        const Obj* o = pso_obj_locked(*ls);
        const auto* p = pso_created_locked(*ls);
        if (!o || !p) return false;
        r.pipeline = o->id;
        r.pso = ls->pso;
        r.graphics = p->pipeline_kind == NA_PIPELINE_GRAPHICS || (p->pipeline_kind == NA_PIPELINE_STREAM && p->stage_hash[NA_STAGE_CS] == 0);
        r.depth_test = p->depth_enable == 1;
        r.depth_write = r.depth_test && p->depth_write == 1;
        r.depth_func = p->depth_func;
        r.rtv_format = p->rtv_formats[0];
        r.blended = o->blend_class > 1;
        r.stencil_marks = o->stencil_marks;
        r.stencil_func = o->stencil_func;
        r.stencil_test = o->stencil_func != 0;
        r.writes_elsewhere = !o->shader_readonly;
        r.reads_scene = scene_colour && late_reads_locked(*ls, scene_colour);
        bool untwinned = false;
        r.root = mip_swap_locked(ls->mip_level, ls->af_latched, static_cast<ID3D12RootSignature*>(const_cast<void*>(ls->root_sig[0])), false, &untwinned);
        if (untwinned) r.restorable = false;
    }
    {
        std::lock_guard<std::mutex> lk(g_late_m);
        if (const auto it = g_late.find(r.pipeline); it != g_late.end()) {
            r.over = true;
            r.src = it->second.src; r.dst = it->second.dst; r.op = it->second.op;
            r.colours = it->second.colours; r.uses_depth = it->second.uses_depth;
            r.stencil_reads = it->second.reads; r.stencil_writes = it->second.writes;
        }
    }
    out = r;
    return true;
}

LateCopy LateCopies(const LateDraw& d, ID3D12PipelineState** quiet, ID3D12PipelineState** layer)
{
    std::lock_guard<std::mutex> lk(g_late_m);
    const auto it = g_late.find(d.pipeline);
    if (it == g_late.end() || !it->second.recipe || !d.root) return LateCopy::None;
    for (const auto& c : it->second.copies) if (c->root.Get() == d.root) {
        *quiet = c->quiet.Get();
        *layer = c->layer.Get();
        return c->state;
    }
    if (g_late_copies >= kMostCopies) return LateCopy::None;
    ++g_late_copies;
    auto c = std::make_shared<Copies>();
    c->root = d.root;
    it->second.copies.push_back(c);
    g_late_queue.emplace_back(it->second.recipe, c);
    if (!g_late_worker) { g_late_worker = true; std::thread(late_worker).detach(); }
    g_late_cv.notify_one();
    return LateCopy::Building;
}

void LateNoBlocks(ID3D12GraphicsCommandList* l)
{
    late_no_blocks(l);
}

} // namespace na::observe