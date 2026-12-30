#include "host_dx12/observe/producers_parts.hpp"
#include "host_dx12/observe/flat_draw.hpp"

namespace na::observe {

bool ListFlatDraw(ID3D12GraphicsCommandList* l, uint64_t scene, FlatDraw& out)
{
    FlatDraw r;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = l ? list_state_locked(l, &id) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->generation_known.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    const Obj* o = pso_obj_locked(*ls);
    const auto* p = pso_created_locked(*ls);
    if (!o || !p) return false;
    r.pipeline = o->id;
    r.graphics = p->pipeline_kind == NA_PIPELINE_GRAPHICS || (p->pipeline_kind == NA_PIPELINE_STREAM && p->stage_hash[NA_STAGE_CS] == 0);
    r.writes_depth = p->depth_enable == 1 && p->depth_write == 1;
    r.target = ls->cur_rt; r.targets = ls->cur_nrt;
    r.viewport_count = ls->raster_viewports_known ? ls->raster_viewport_count : 0;
    if (r.viewport_count) r.viewport = ls->raster_viewports[0];
    uint32_t format = 0;
    if (!r.target || !resource_dims_locked(r.target, &r.width, &r.height, &format) || !resource_dims_locked(scene, &r.scene_width, &r.scene_height, &format)) return false;
    const Obj* sig = root_sig_obj_locked(*ls, 0);
    const auto block = [&](uint64_t resource, uint64_t offset, uint32_t size) {
        if (resource && resource != NA_UNKNOWN_U64 && r.block_count < std::size(r.blocks)) r.blocks[r.block_count++] = {resource, offset, size};
    };
    for (size_t i = 0; i < ls->args[0].size(); ++i) {
        const auto& a = ls->args[0][i];
        if (a.type == 2) {
            na_object_id resource = 0;
            uint64_t offset = 0;
            if (resolve_va_locked(a.value, &resource, &offset)) block(resource, offset, neural_alias::kFlatBytes);
        } else if (a.type == 5 && a.consts.size() >= 16 && !r.own_size) {
            r.own_size = uint32_t((std::min)(a.consts.size() * 4, sizeof r.own));
            std::memcpy(r.own, a.consts.data(), r.own_size);
        } else if (a.type == 1 && sig && i < sig->root_params.size() && sig->root_params[i].param_type == NA_ROOT_TABLE) {
            uint32_t slot = 0;
            auto* heap = bound_heap_for_gpu_locked(*ls, a.value, &slot);
            const auto& param = sig->root_params[i];
            for (uint32_t k = 0; heap && k < param.count && param.first_range + k < sig->root_ranges.size(); ++k) {
                const auto& range = sig->root_ranges[param.first_range + k];
                const bool constants = range.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                if (range.table_offset == NA_UNKNOWN_U32 || !(constants || (range.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && !r.picture))) continue;
                for (uint32_t n = 0; n < (std::min)(range.num_descriptors, constants ? 4u : 1u); ++n) {
                    const uint64_t index = uint64_t(slot) + range.table_offset + n;
                    if (index >= heap->count) break;
                    SlotShared stripe;
                    stripe.lock(heap, index);
                    const auto& info = heap->info[size_t(index)];
                    if (constants && info.kind == NA_DESC_CBV) block(info.resource, info.cbv_offset, info.cbv_size);
                    else if (!constants && info.kind == NA_DESC_SRV && info.resource != NA_UNKNOWN_U64) r.picture = info.resource;
                }
            }
        }
    }
    if (const auto& v = ls->vertex_buffers[0]; (ls->vertex_mask & 1) && v.BufferLocation && v.StrideInBytes) {
        na_object_id resource = 0;
        uint64_t offset = 0;
        if (resolve_va_locked(v.BufferLocation, &resource, &offset)) { r.vertices = resource; r.vertices_offset = offset; r.vertices_size = v.SizeInBytes; r.stride = v.StrideInBytes; }
    }
    out = r;
    return true;
}

} // namespace na::observe
