#include "host_dx12/nvof/flow_expand.hpp"

#include <d3dcompiler.h>
#include "core/shader_cache.hpp"

using Microsoft::WRL::ComPtr;

namespace na::nvof {
namespace {
const char kSource[] = R"(
Texture2D<int2>  t_grid  : register(t0);
Texture2D<float> t_depth : register(t1);
RWTexture2D<float2> u_out   : register(u0);
RWTexture2D<float>  u_valid : register(u1);
cbuffer C : register(b0) { uint grid; uint out_w; uint out_h; uint sky; float depth_clear; float depth_tol; float consistency_px; float vector_scale; float2 image_to_raster; uint separate_far; uint trace_offset; };

Texture2D<float4> t_now : register(t2);
Texture2D<float4> t_old : register(t3);
RWTexture2D<int2> u_grid : register(u2);
RWByteAddressBuffer u_trace : register(u3);
SamplerState s_linear : register(s0);
float luma(float3 c) { return dot(c, float3(.299,.587,.114)); }
float before(float2 p, float2 v) {
    return luma(t_old.SampleLevel(s_linear, (p+v)/float2(out_w,out_h), 0).rgb);
}
// In motion units only. Slow movement can be fractional even when the
// winning distant match is many cells away. Preserve this precision instead
// of quantizing a nearby motion vector to the nearest whole pixel.
float2 translation(uint k) {
    if (k<289u) return float2(int2(k%17u,k/17u)-8);
    k-=289u;
    return 0.5*float2(int2(k%15u,k/15u)-7);
}
groupshared uint best_key;
groupshared uint jumps;
groupshared uint old_score;
// A jittered layout avoids sampling the same part of a regular pattern.
int2 probe_position(uint i, uint2 extent) {
    uint2 cell=uint2(i&7u,i>>3);
    uint2 d=uint2((i*13u+3u)%17u,(i*7u+9u)%19u);
    return int2(16+(cell*32u+d+7u)*(extent-32u)/uint2(256,128));
}
// A coarse search can lock on a distant repeat everywhere. A single group
// offers a nearby translation even if the engine never voted for it. Validity
// is about to be written in full by expand_depth. Borrow its first word here.
[numthreads(16,16,1)]
void propose(uint lane : SV_GroupIndex) {
    if (!lane) { best_key=0; jumps=0; old_score=0; }
    GroupMemoryBarrierWithGroupSync();
    uint gw, gh; t_grid.GetDimensions(gw,gh);
    if (lane<32u) {
        uint2 cell=uint2(lane & 7u,lane >> 3);
        int2 v=t_grid[(2*cell+1)*uint2(gw,gh)/uint2(16,8)];
        if (any(abs(float2(v)*vector_scale/32.0)>=32.0)) InterlockedAdd(jumps,1u);
    }
    GroupMemoryBarrierWithGroupSync();
    // Search only when multiple 8px cells jump by at least four cells.
    // Search one cell either way, with finer steps for small displacements.
    if (jumps>=2) {
        uint ew, eh; t_now.GetDimensions(ew,eh);
        float2 size=float2(ew,eh), scale=float2(out_w,out_h)/size;
        // Preserve good fast pans. Require a win over what the engine already
        // explains across the picture, as well as in each individual cell.
        if (lane<32u) {
            int2 q=probe_position(lane,uint2(ew,eh));
            float2 p=(q+0.5)*scale;
            float2 v=t_grid[uint2(p)/grid]*(vector_scale/32.0);
            float e=abs(luma(t_now.Load(int3(q,0)).rgb)-before(p,v));
            InterlockedAdd(old_score,uint(1000000.0*min(0.045,e)));
        }
        [loop] for(uint k=lane;k<514u;k+=256u) {
            float2 v=translation(k);
            float error=0;
            [loop] for(uint i=0;i<32u;++i) {
                int2 q=probe_position(i,uint2(ew,eh));
                float a=luma(t_now.Load(int3(q,0)).rgb);
                // Limit each vote so an unrelated foreground cannot veto the background.
                error+=min(0.045,abs(a-before((q+0.5)*scale,v)));
            }
            if (error<=0.018*32) {
                uint score=65535u-uint(error*(1000000.0/32));
                InterlockedMax(best_key,(score<<16)|(k+1));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!lane) {
        uint score=65535u-(best_key>>16);
        u_valid[uint2(0,0)]=score*32u < 0.85*old_score ? float(best_key & 65535u) : 0;
    }
}
// The sparse comparison only nominates. Keep the original subpixel vector
// unless the new translation explains this cell's texture substantially better.
[numthreads(8,8,1)]
void recheck(uint3 id : SV_DispatchThreadID) {
    uint gw, gh; t_grid.GetDimensions(gw,gh);
    if (id.x>=gw||id.y>=gh) return;
    int2 original=t_grid[id.xy],chosen=original;
    float2 own=original*(vector_scale/32.0);
    uint key=(uint)u_valid[uint2(0,0)];
    // A one-cell margin below the trigger allows for differing estimates
    // on the same pattern. Never shorten a small, credible displacement.
    [branch] if (key && any(abs(own)>=24.0)) {
        uint k=key-1;
        float2 v=translation(k);
        float2 p=(float2(id.xy)+0.5)*grid, size=float2(out_w,out_h);
        if (all(p+v>=4.0) && all(p+v<=size-4.0) && all(p<=size-4.0)) {
            float old_error=0, new_error=0, lo=1, hi=0;
            // Five samples: centre and the four corners of this cell.
            [unroll] for(int y=-3;y<=3;y+=3) {
                [unroll] for(int x=-3;x<=3;x+=3) {
                    if ((x==0)!=(y==0)) continue;
                    float2 q=p+float2(x,y);
                    float c=luma(t_now.SampleLevel(s_linear,q/size,0).rgb);
                    lo=min(lo,c);hi=max(hi,c);
                    old_error+=abs(c-before(q,own));
                    new_error+=abs(c-before(q,v));
                }
            }
            if (hi-lo>=0.012 && new_error<=0.025*5 && new_error<=0.75*old_error && old_error-new_error>=0.001*5)
                chosen=int2(round(float2(v)*(32.0/vector_scale)));
        }
    }
    u_grid[id.xy]=chosen;
    if (trace_offset && any(chosen!=original)) u_trace.InterlockedAdd(trace_offset,1u);
}

float2 cell(int2 c, int2 dim) {
    c = clamp(c, int2(0, 0), dim - 1);
    // S10.5 -> engine pixels (NVOFA-specific), then x vector_scale when the
    // engine ran on a downscaled image (A58): output pixels = engine px * scale.
    return float2(t_grid[c]) / 32.0 * vector_scale;
}
// Raw depth at a block centre (clamped to the frame).
float cell_depth(int2 c, int2 dim) {
    c = clamp(c, int2(0, 0), dim - 1);
    int2 p = int2(floor((float2(c) + 0.5) * float(grid) + image_to_raster));
    p = clamp(p,int2(0,0),int2(out_w - 1, out_h - 1));
    return t_depth[p];
}
// A39-DEPTH-EXPAND-REVIEW R1: the same finite / [0,1] / not-clear rule for
// the destination depth AND every neighbouring block-centre depth.
bool depth_ok(float d) {
    return (asuint(d) & 0x7fffffffu) < 0x7f800000u && d != depth_clear && d >= 0.0 && d <= 1.0;
}
// sky != 0: clear depth is a surface of its own (sky, distant
// layers), so objects against it are not rejected for having no depth-written neighbours.
bool depth_fin(float d) { return (asuint(d) & 0x7fffffffu) < 0x7f800000u && d >= 0.0 && d <= 1.0; }
bool same_surface(float d, float cd, float tol) {
    if (sky == 0) return depth_ok(d) && depth_ok(cd) && abs(cd - d) <= tol;
    if (!depth_fin(d) || !depth_fin(cd)) return false;
    const bool dc = d == depth_clear, cc = cd == depth_clear;
    return dc == cc && (dc || abs(cd - d) <= tol);
}
void neighbours(uint2 id, int2 dim, out int2 c0, out float2 f) {
    float2 g = (float2(id) + 0.5 - image_to_raster) / float(grid) - 0.5;
    c0 = int2(floor(g));
    f = g - float2(c0);
}

[numthreads(8, 8, 1)]
void expand_plain(uint3 id : SV_DispatchThreadID) {
    if (id.x >= out_w || id.y >= out_h) return;
    uint gw, gh; t_grid.GetDimensions(gw, gh);
    int2 dim = int2(gw, gh), c0; float2 f;
    neighbours(id.xy, dim, c0, f);
    float2 v00 = cell(c0, dim), v10 = cell(c0 + int2(1, 0), dim);
    float2 v01 = cell(c0 + int2(0, 1), dim), v11 = cell(c0 + int2(1, 1), dim);
    u_out[id.xy] = lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);
}

[numthreads(8, 8, 1)]
void expand_depth(uint3 id : SV_DispatchThreadID) {
    if (id.x >= out_w || id.y >= out_h) return;
    uint gw, gh; t_grid.GetDimensions(gw, gh);
    int2 dim = int2(gw, gh), c0; float2 f;
    neighbours(id.xy, dim, c0, f);
    float d = t_depth[id.xy];
    bool d_ok = depth_ok(d);
    int2 cs[4] = { c0, c0 + int2(1, 0), c0 + int2(0, 1), c0 + int2(1, 1) };
    float bw[4] = { (1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y };
    float2 acc = 0; float wsum = 0;
    float2 vmin = 1e9, vmax = -1e9;
    // Nearness is independent of whether the depth buffer uses forward or reversed Z.
    float tol = depth_tol * (abs(d - depth_clear) + 0.01);
    // Read each donor once. The nearest matching depth sets the local tolerance.
    // Only split off a more distant layer from a foreground pixel. A newly
    // exposed background pixel must not inherit the foreground's motion.
    float4 depths;
    bool4 valid;
    [unroll] for (int j = 0; j < 4; ++j) {
        depths[j] = cell_depth(cs[j], dim);
        valid[j] = same_surface(d, depths[j], tol);
    }
    bool separated = false;
    float relative = max(2e-6, 0.15 * abs(d - depth_clear));
    float4 diff = abs(depths - d);
    [branch] if (separate_far && d_ok && relative < tol) {
        bool4 usable = valid && (float4(bw[0], bw[1], bw[2], bw[3]) > 0);
        float4 gaps = usable ? diff : tol;
        float closest = min(min(gaps.x,gaps.y),min(gaps.z,gaps.w));
        float limit = max(relative, 4.0 * closest);
        separated = closest <= relative &&
            any(usable && (abs(d - depth_clear) - abs(depths - depth_clear) > limit));
        if (separated) valid = valid && (diff <= limit);
    }
    [unroll] for (int i = 0; i < 4; ++i) {
        float2 v = cell(cs[i], dim);
        bool same = valid[i];
        float w = same ? bw[i] : 0.0;
        acc += v * w; wsum += w;
        if (w > 0.0) { vmin = min(vmin, v); vmax = max(vmax, v); }
    }
    if (wsum > 0.0) {
        float2 spread = vmax - vmin;
        bool consistent = max(spread.x, spread.y) <= consistency_px;
        u_out[id.xy] = acc / wsum;
        u_valid[id.xy] = consistent ? (separated ? 0.5 : 1.0) : 0.0;
    } else if (sky != 0 && depth_fin(d)) {
        // A thin object whose neighbouring block centres all hit another surface: take the
        // blocks as they are, valid only when they agree with each other.
        float2 v = 0, lo = 1e9, hi = -1e9;
        [unroll] for (int j = 0; j < 4; ++j) {
            if (bw[j] > 0.0) {
                float2 donor = cell(cs[j], dim);
                v += bw[j] * donor;
                lo = min(lo, donor);
                hi = max(hi, donor);
            }
        }
        u_out[id.xy] = v;
        u_valid[id.xy] = max(hi.x - lo.x, hi.y - lo.y) <= consistency_px ? 1.0 : 0.0;
    } else {
        // No block shares this pixel's surface (or invalid depth): not usable.
        u_out[id.xy] = 0;
        u_valid[id.xy] = 0.0;
    }
}
)";
// Keep the expansion's table immutable while its optional grid producer
// reads the original grid through a second table in the same recording.
constexpr uint32_t kTable = 8, kPerSlot = 2*kTable;
struct Constants { uint32_t grid, out_w, out_h, sky; float depth_clear, depth_tol, consistency_px, vector_scale; float image_to_raster[2]{}; uint32_t separate_far=0, trace_offset=0; };

bool compile(ID3D12Device* dev, ID3D12RootSignature* root, const char* entry, ComPtr<ID3D12PipelineState>& pso)
{
    ComPtr<ID3DBlob> code, err;
    if (FAILED(::na::shader_cache::Compile(kSource, sizeof(kSource) - 1, "flow_expand.hlsl", nullptr, nullptr, entry, "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root;
    pd.CS.pShaderBytecode = code->GetBufferPointer();
    pd.CS.BytecodeLength = code->GetBufferSize();
    return SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
}
} // namespace

bool FlowExpand::Init(ID3D12Device* device, uint32_t max_frames_in_flight)
{
    if (!device || !max_frames_in_flight) return false;
    device_ = device;
    slots_ = max_frames_in_flight;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 4;
    ranges[1].OffsetInDescriptorsFromTableStart = 4;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = sizeof(Constants) / 4;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    rs.NumStaticSamplers = 1; rs.pStaticSamplers = &smp;
    rs.NumParameters = 2;
    rs.pParameters = params;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_)))) return false;
    if (!compile(device, root_.Get(), "expand_plain", pso_plain_) || !compile(device, root_.Get(), "expand_depth", pso_depth_)) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    compile(device, root_.Get(), "propose", proposal_);
    compile(device, root_.Get(), "recheck", recheck_);
    hd.NumDescriptors = kPerSlot * slots_;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) return false;
    stride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    // 1x1 dummies for unused slots.
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 1; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = DXGI_FORMAT_R32_FLOAT; d.SampleDesc.Count = 1;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&dummy_srv_))))
        return false;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&dummy_uav_)));
}

bool FlowExpand::Dispatch(ID3D12GraphicsCommandList* list, ID3D12Resource* grid_tex, uint32_t grid, ID3D12Resource* out,
                          uint32_t out_w, uint32_t out_h, uint32_t frame_slot)
{
    return dispatch(list, grid_tex, grid, nullptr, out, out_w, out_h, frame_slot);
}

bool FlowExpand::DispatchDepthAware(ID3D12GraphicsCommandList* list, ID3D12Resource* grid_tex, uint32_t grid,
                                    const ExpandParams& params, ID3D12Resource* out, uint32_t out_w, uint32_t out_h,
                                    uint32_t frame_slot, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>* recording_heap)
{
    if (params.repeat_recorded) *params.repeat_recorded=false;
    if (!params.depth) return false;
    // A39-DEPTH-EXPAND-REVIEW R2: reject bad numeric configuration before recording.
    auto finite = [](float v) { return v == v && v - v == 0.0f; };
    if (!finite(params.depth_tolerance) || params.depth_tolerance < 0.0f) return false;
    if (!finite(params.consistency_px) || params.consistency_px < 0.0f) return false;
    if (!finite(params.depth_clear) || params.depth_clear < 0.0f || params.depth_clear > 1.0f) return false;
    if (!finite(params.image_to_raster_px[0]) || !finite(params.image_to_raster_px[1])) return false;
    return dispatch(list, grid_tex, grid, &params, out, out_w, out_h, frame_slot, recording_heap);
}

bool FlowExpand::dispatch(ID3D12GraphicsCommandList* list, ID3D12Resource* grid_tex, uint32_t grid, const ExpandParams* p,
                          ID3D12Resource* out, uint32_t out_w, uint32_t out_h, uint32_t frame_slot,
                          Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>* recording_heap)
{
    if (!list || !pso_plain_ || !grid_tex || !out || !grid || !out_w || !out_h || frame_slot >= slots_) return false;
    if (p) {
        D3D12_RESOURCE_DESC dd = p->depth->GetDesc();
        if (dd.Width != out_w || dd.Height != out_h) return false;
        if (p->validity_out) {
            D3D12_RESOURCE_DESC vd = p->validity_out->GetDesc();
            if (vd.Width != out_w || vd.Height != out_h) return false;
        }
    }
    if(recording_heap && !*recording_heap){const auto hd=heap_->GetDesc();
        if(FAILED(device_->CreateDescriptorHeap(&hd,IID_PPV_ARGS(recording_heap->ReleaseAndGetAddressOf()))))return false;}
    auto* selected_heap=recording_heap?recording_heap->Get():heap_.Get();
    bool reconsider = proposal_ && recheck_ && p && p->current && p->previous && p->rechecked &&
        p->validity_out && grid==8 && out_w>=128 && out_h>=128 &&
        p->current!=p->previous && p->rechecked!=grid_tex && (vector_scale_==1 || vector_scale_==2 || vector_scale_==4);
    if (reconsider) {
        auto a=p->current->GetDesc(), b=p->previous->GetDesc();
        auto r=p->rechecked->GetDesc(), src=grid_tex->GetDesc();
        reconsider=a.Width>=64 && a.Height>=64 && a.Width==b.Width && a.Height==b.Height &&
            a.Format==b.Format && r.Width==src.Width && r.Height==src.Height && r.Format==src.Format &&
            src.Format==DXGI_FORMAT_R16G16_SINT && (r.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
            src.Width==(out_w+7)/8 && src.Height==(out_h+7)/8;
    }
    const bool trace = reconsider && p->trace_counters && p->trace_offset && !(p->trace_offset%4) &&
        p->trace_counters->GetDesc().Width >= uint64_t(p->trace_offset)+4;
    uint32_t base = frame_slot * kPerSlot;
    auto cpu = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = selected_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(base + i) * stride_;
        return h;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    auto table = [&](uint32_t at, ID3D12Resource* grid_in, bool probe) {
        sd.Format = DXGI_FORMAT_R16G16_SINT;
        device_->CreateShaderResourceView(grid_in, &sd, cpu(at));
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        device_->CreateShaderResourceView(probe ? nullptr : (p ? p->depth : dummy_srv_.Get()), &sd, cpu(at+1));
        sd.Format = probe ? p->current->GetDesc().Format : DXGI_FORMAT_R8G8B8A8_UNORM;
        device_->CreateShaderResourceView(probe ? p->current : nullptr, &sd, cpu(at+2));
        device_->CreateShaderResourceView(probe ? p->previous : nullptr, &sd, cpu(at+3));
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32G32_FLOAT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(probe ? nullptr : out, nullptr, &ud, cpu(at+4));
        ud.Format = DXGI_FORMAT_R32_FLOAT;
        device_->CreateUnorderedAccessView(p && p->validity_out ? p->validity_out : dummy_uav_.Get(), nullptr, &ud, cpu(at+5));
        ud.Format = DXGI_FORMAT_R16G16_SINT;
        device_->CreateUnorderedAccessView(probe ? p->rechecked : nullptr, nullptr, &ud, cpu(at+6));
        ud = {};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        ud.Buffer.NumElements = probe && trace ? p->trace_offset/4+1 : 1;
        device_->CreateUnorderedAccessView(probe && trace ? p->trace_counters : nullptr, nullptr, &ud, cpu(at+7));
    };
    table(0, reconsider ? p->rechecked : grid_tex, false);
    if (reconsider) table(kTable, grid_tex, true);
    Constants c{grid, out_w, out_h, p && p->sky ? 1u : 0u, p ? p->depth_clear : 1.0f, p ? p->depth_tolerance : 0.0f, p ? p->consistency_px : 0.0f, vector_scale_};
    if(p){c.image_to_raster[0]=p->image_to_raster_px[0];c.image_to_raster[1]=p->image_to_raster_px[1];}
    c.separate_far = p && p->separate_far_layers;
    if (trace) c.trace_offset=p->trace_offset;
    ID3D12DescriptorHeap* heaps[] = {selected_heap};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(p ? pso_depth_.Get() : pso_plain_.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE g = selected_heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += static_cast<UINT64>(base) * stride_;
    if (reconsider) {
        auto alt=g; alt.ptr+=uint64_t(kTable)*stride_;
        D3D12_RESOURCE_BARRIER tr{};
        tr.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tr.Transition.pResource=p->rechecked;
        tr.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        tr.Transition.StateBefore=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        tr.Transition.StateAfter=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list->ResourceBarrier(1,&tr);
        list->SetComputeRootDescriptorTable(0,alt);
        list->SetComputeRoot32BitConstants(1,sizeof(Constants)/4,&c,0);
        list->SetPipelineState(proposal_.Get());
        list->Dispatch(1,1,1);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource=p->validity_out;
        list->ResourceBarrier(1,&barrier);
        list->SetPipelineState(recheck_.Get());
        const auto gd=grid_tex->GetDesc();
        list->Dispatch((UINT(gd.Width)+7)/8,(gd.Height+7)/8,1);
        list->ResourceBarrier(1,&barrier);
        tr.Transition.StateBefore=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        tr.Transition.StateAfter=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1,&tr);
        if (p->repeat_recorded) *p->repeat_recorded=true;
        list->SetPipelineState(pso_depth_.Get());
    }
    list->SetComputeRootDescriptorTable(0, g);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->Dispatch((out_w + 7) / 8, (out_h + 7) / 8, 1);
    return true;
}

} // namespace na::nvof
