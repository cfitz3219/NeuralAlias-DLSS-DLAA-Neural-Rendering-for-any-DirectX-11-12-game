// Watching DirectX 12 games: one plain sample per pixel in games that draw with MSAA, so that DLAA can take the picture.
#include "host_dx12/observe/producers_parts.hpp"

namespace na::observe {

namespace {
// Which counts this card can place: asked once, of the first list that needs it.
bool centred_possible(GL* l, UINT samples)
{
    static std::atomic<int> tier{-1};
    int have = tier.load(std::memory_order_relaxed);
    if (have < 0) {
        have = 0;
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&device))) && device) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS2 o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o, sizeof o)))
                have = static_cast<int>(o.ProgrammableSamplePositionsTier);
            device->Release();
        }
        tier.store(have, std::memory_order_relaxed);
        na::eventlog::Emit("game_msaa", "api=dx12 sample_positions_tier=%d samples=%u %s", have, samples,
                           have ? "the game's MSAA can be turned off" : "this graphics card or driver cannot place samples: the game's MSAA stays on");
    }
    const bool ok = have >= 2 || (have == 1 && samples < 16);
    if (!ok) na::game_msaa::Impossible();
    return ok;
}

// A depth picture drawn under placed samples has to leave its depth state under those same positions before the list
// goes on to other positions: only then does the card write it out as it was drawn. A game knows nothing of the
// positions we place, so it clears or draws another depth picture first and reads the scene's afterwards, and the
// scene's depth then came back wrong in about a fifth of its pixels (RTX 5070 Ti, 2, 4 and 8 samples). So, before a
// recording leaves the centred positions and before it closes, the scene depth it drew makes that step here: out of
// its depth-write state and back, 0.03 ms. A depth the game moved itself needs nothing.
std::atomic<bool> g_centred_layouts{false}; // the game moves its depth pictures with the newer call (Barrier)

// The positions the list holds from here on: all `samples` at the pixel centre, or (0) the standard ones.
// Returns what it held before.
thread_local const GL* t_centred_unlisted = nullptr; // a list the registry does not know (our own)

thread_local UINT t_centred_unlisted_samples = 0;
} // namespace

namespace producers12 {
// VARIANT: referee/centred-samples (host_dx12/game_msaa.hpp says why). The rules this follows are Direct3D 12's own:
// the count given to SetSamplePositions is the count of the targets drawn to (none for plain targets), and a depth
// picture leaves its depth state, is cleared, copied and resolved under the positions it was drawn with.
UINT centred_wanted_locked(na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64) return 0;
    const auto key = g_res_keys.find(id);
    if (key == g_res_keys.end()) return 0;
    const auto o = g_objs.find(key->second);
    if (o == g_objs.end() || o->second.created.size() < sizeof(na_ev_resource_created)) return 0;
    const auto* e = reinterpret_cast<const na_ev_resource_created*>(o->second.created.data());
    if (e->hdr.kind != NA_EV_RESOURCE_CREATED || e->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return 0;
    if (e->sample_count < 2 || e->sample_count > 16 || !na::game_msaa::Wanted(static_cast<uint32_t>(e->width), e->height)) return 0;
    return e->sample_count;
}

// The positions a call on this picture has to run under: its samples (all at the centre) for a multisampled depth of the
// scene's size, 0 (the standard ones) for any other multisampled depth, -1 for a picture that positions mean nothing to.
int centred_need_locked(na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64) return -1;
    const auto key = g_res_keys.find(id);
    if (key == g_res_keys.end()) return -1;
    const auto o = g_objs.find(key->second);
    if (o == g_objs.end() || o->second.created.size() < sizeof(na_ev_resource_created)) return -1;
    const auto* e = reinterpret_cast<const na_ev_resource_created*>(o->second.created.data());
    if (e->hdr.kind != NA_EV_RESOURCE_CREATED || e->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || e->sample_count < 2 ||
        !(e->resource_flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return -1;
    return e->sample_count <= 16 && na::game_msaa::Wanted(static_cast<uint32_t>(e->width), e->height) ? static_cast<int>(e->sample_count) : 0;
}

void centred_settle(GL* l)
{
    na_object_id id = 0;
    ID3D12Resource* depth = nullptr;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id list_id = 0;
        ListState* ls = list_state_locked(l, &list_id);
        if (!ls) return;
        id = ls->centred_unsettled.exchange(0, std::memory_order_relaxed);
        if (!id || centred_need_locked(id) <= 0) return;
        ls->centred_resume.store(id, std::memory_order_relaxed);
        const auto key = g_res_keys.find(id);
        if (key == g_res_keys.end() || !key->second) return;
        auto* object = static_cast<IUnknown*>(const_cast<void*>(key->second));
        if (FAILED(object->QueryInterface(IID_PPV_ARGS(&depth)))) depth = nullptr;
    }
    if (!depth) return;
    const HostWorkScope own;
    ID3D12GraphicsCommandList7* l7 = nullptr;
    if (g_centred_layouts.load(std::memory_order_relaxed) && SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l7))) && l7) {
        D3D12_TEXTURE_BARRIER out{};
        out.SyncBefore = D3D12_BARRIER_SYNC_DEPTH_STENCIL;
        out.SyncAfter = D3D12_BARRIER_SYNC_PIXEL_SHADING;
        out.AccessBefore = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
        out.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        out.LayoutBefore = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
        out.LayoutAfter = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
        out.pResource = depth;
        out.Subresources.IndexOrFirstMipLevel = 0xffffffffu;
        D3D12_TEXTURE_BARRIER back = out;
        back.SyncBefore = out.SyncAfter; back.SyncAfter = out.SyncBefore;
        back.AccessBefore = out.AccessAfter; back.AccessAfter = out.AccessBefore;
        back.LayoutBefore = out.LayoutAfter; back.LayoutAfter = out.LayoutBefore;
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &out;
        l7->Barrier(1, &group);
        group.pTextureBarriers = &back;
        l7->Barrier(1, &group);
    } else {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = depth;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        l->ResourceBarrier(1, &b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
    }
    if (l7) l7->Release();
    depth->Release();
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed))
        na::eventlog::Emit("game_msaa", "api=dx12 the scene depth is settled under its own sample positions before a recording leaves them");
}

// The game's own transitions of a scene depth: into its depth-write state (there is something to settle from here on),
// or out of it (the game made the step itself).
void centred_moved(GL* l, na_object_id id, bool into_write)
{
    if (!id || t_host_work) return;
    with_list_state(l, [&](ListState& ls) {
        if (into_write) {
            ls.centred_moved_out.store(0, std::memory_order_relaxed);
            if (ls.centred_samples.load(std::memory_order_relaxed)) ls.centred_unsettled.store(id, std::memory_order_relaxed);
        } else {
            ls.centred_unsettled.store(0, std::memory_order_relaxed);
            ls.centred_resume.store(0, std::memory_order_relaxed);
            ls.centred_moved_out.store(id, std::memory_order_relaxed);
        }
    });
}

// The game binds or clears the scene depth through a view that writes depth: from here on it is drawn under the
// centred positions this recording holds.
void centred_drawn(GL* l, const D3D12_CPU_DESCRIPTOR_HANDLE* view, bool cleared)
{
    if (!view || t_host_work || !na::game_msaa::Working()) return;
    {
        const std::lock_guard<std::mutex> lock(g_depth_read_only_m);
        if (g_depth_read_only.count(view->ptr)) return;
    }
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* heap = heap_for_cpu_locked(view->ptr, &slot);
    const na_object_id id = view_ref_locked(heap, slot).resource;
    if (centred_need_locked(id) <= 0) return;
    na_object_id list_id = 0;
    ListState* ls = list_state_locked(l, &list_id);
    if (!ls || !ls->centred_samples.load(std::memory_order_relaxed)) return;
    if (cleared) ls->centred_moved_out.store(0, std::memory_order_relaxed); // a clear proves the depth-write state
    else if (ls->centred_moved_out.load(std::memory_order_relaxed) == id) return;
    ls->centred_unsettled.store(id, std::memory_order_relaxed);
}

UINT centred_hold(GL* l, UINT samples)
{
    UINT before = 0;
    bool listed = false;
    with_list_state(l, [&](ListState& ls) { listed = true; before = ls.centred_samples.load(std::memory_order_relaxed); });
    if (!listed) before = t_centred_unlisted == l ? t_centred_unlisted_samples : 0;
    if (before == samples || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return before;
    if (before && listed) centred_settle(l);
    if (samples && !centred_possible(l, samples)) return before;
    ID3D12GraphicsCommandList1* l1 = nullptr;
    if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l1))) || !l1) {
        if (samples) na::game_msaa::Impossible();
        return before;
    }
    {
        const HostWorkScope own;
        D3D12_SAMPLE_POSITION centre[16]{}; // {0, 0} is the pixel centre
        if (samples) l1->SetSamplePositions(samples, 1, centre);
        else l1->SetSamplePositions(0, 0, nullptr);
    }
    l1->Release();
    if (listed) with_list_state(l, [&](ListState& ls) {
        ls.centred_samples.store(static_cast<uint8_t>(samples), std::memory_order_relaxed);
        // Back on the positions after a moment away (a clear or a transition of another depth): the scene depth is
        // still the one drawn to.
        if (const uint64_t resume = ls.centred_resume.exchange(0, std::memory_order_relaxed); resume && samples)
            ls.centred_unsettled.store(resume, std::memory_order_relaxed);
    });
    else { t_centred_unlisted = l; t_centred_unlisted_samples = samples; }
    return before;
}

// A new recording, or ClearState: the runtime is back on the standard positions.
void centred_forget(GL* l)
{
    if (!na::game_msaa::Ever()) return;
    with_list_state(l, [](ListState& ls) {
        ls.centred_samples.store(0, std::memory_order_relaxed);
        ls.centred_unsettled.store(0, std::memory_order_relaxed);
        ls.centred_resume.store(0, std::memory_order_relaxed);
        ls.centred_moved_out.store(0, std::memory_order_relaxed);
    });
    if (t_centred_unlisted == l) t_centred_unlisted = nullptr;
}

// The same for the newer call (ID3D12GraphicsCommandList7::Barrier, layouts in place of states): its texture barriers
// on depth pictures run under those pictures' positions, in parts where one call holds pictures of different kinds.
void centred_enhanced(ID3D12GraphicsCommandList7* l, UINT count, const D3D12_BARRIER_GROUP* groups, na::nr::states::EnhancedNative native)
{
    // A game that moves its pictures by layout: from its first such call on, also before the MSAA is turned off, so
    // that the first settle already speaks the game's language.
    if (groups && !t_host_work && !g_centred_layouts.load(std::memory_order_relaxed))
        for (UINT g = 0; g < count; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].NumBarriers) { g_centred_layouts.store(true, std::memory_order_relaxed); break; }
    if (!groups || !count || !na::game_msaa::Ever() || !na::game_msaa::Working()) { native(l, count, groups); return; }
    std::vector<int> need; // one for each texture barrier, in the call's order
    int first = -1;
    bool mixed = false;
    na_object_id moved = 0;
    bool moved_into_write = false;
    {
        std::vector<na_object_id> ids;
        std::vector<bool> into_write;
        for (UINT g = 0; g < count; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].pTextureBarriers)
                for (UINT i = 0; i < groups[g].NumBarriers; ++i) {
                    ID3D12Resource* const r = groups[g].pTextureBarriers[i].pResource;
                    ids.push_back(r ? lookup(r) : na_object_id{0});
                    into_write.push_back(groups[g].pTextureBarriers[i].LayoutAfter == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
                }
        if (ids.empty()) { native(l, count, groups); return; }
        need.resize(ids.size());
        std::shared_lock<RegistryLock> lock(g_m);
        for (size_t i = 0; i < ids.size(); ++i) {
            need[i] = ids[i] ? centred_need_locked(ids[i]) : -1;
            if (need[i] < 0) continue;
            if (need[i] > 0) { moved = ids[i]; moved_into_write = into_write[i]; }
            if (first < 0) first = need[i];
            else if (need[i] != first) mixed = true;
        }
    }
    if (first < 0) { native(l, count, groups); return; }
    const UINT before = centred_hold(l, static_cast<UINT>(first));
    centred_moved(l, moved, moved_into_write);
    if (!mixed) native(l, count, groups);
    else {
        int now = first;
        size_t at = 0;
        for (UINT g = 0; g < count; ++g) {
            if (groups[g].Type != D3D12_BARRIER_TYPE_TEXTURE || !groups[g].pTextureBarriers) { native(l, 1, &groups[g]); continue; }
            D3D12_BARRIER_GROUP part = groups[g];
            UINT start = 0;
            for (UINT i = 0; i < groups[g].NumBarriers; ++i, ++at) {
                if (need[at] < 0 || need[at] == now) continue;
                if (i > start) {
                    part.NumBarriers = i - start;
                    part.pTextureBarriers = groups[g].pTextureBarriers + start;
                    native(l, 1, &part);
                }
                start = i;
                now = need[at];
                centred_hold(l, static_cast<UINT>(now));
            }
            if (groups[g].NumBarriers > start) {
                part.NumBarriers = groups[g].NumBarriers - start;
                part.pTextureBarriers = groups[g].pTextureBarriers + start;
                native(l, 1, &part);
            }
        }
    }
    centred_hold(l, before);
}
} // namespace producers12

} // namespace na::observe
