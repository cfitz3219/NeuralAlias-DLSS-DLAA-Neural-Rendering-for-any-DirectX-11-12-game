#include "host_dx12/diag/coverage_motion.hpp"
#include "core/door.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/diag/camera_trust.hpp"
#include "providers/camera/scene_selection.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/flow_shaders.hpp"
#include "host_dx12/j2/pair_light_log.hpp"
#include "host_dx12/j2/flow_shader_entries.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "core/first_setup.hpp"
#include "host_dx12/ffx_flow/ffx_flow.hpp"
#include "host_dx12/ffx_flow/ffx_flow_shaders.hpp"
#include "host_dx12/nvof/flow_expand.hpp"
#include "host_dx12/gpu/keep_on_card.hpp"
#include "host_dx12/gpu/recordings.hpp"
#include "host_dx12/observe/texture_operation.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/release_trace.hpp"
#include <windows.h>
#include <string>
#include "core/motion_arbiter_gpu.hpp"
#include "core/camera_fit_gpu.hpp"
#include "core/jitter_probe_gpu.hpp"
#include "core/screen_motion.hpp"
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include <mutex>
#include <thread>
#include <utility>
#include <atomic>
#include <memory>
#include <array>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace na::j2::compute_flow {
std::atomic<uint32_t> g_loosen{settings::kObjectFlowLoosen}; // tests can exercise other thresholds
std::atomic<bool> g_candidates{true}; // SetFrameCandidates; read at each Record
std::atomic<bool> g_candidates_nvidia{true}; // SetFrameCandidatesForNvidia (variant flow/frame-candidates-for-nvidia)
std::atomic<bool> g_screen_fit{true}; // SetScreenFit; read at each Record
std::atomic<bool> g_undecided_engine{true}; // SetEngineAnswerWhereUndecided (variant motion/engine-answer-where-undecided); read at each Record
std::atomic<bool> g_neighbour_motion{true}; // SetNeighbourMotion (variant motion/neighbour-motion); read at each Record
std::atomic<bool> g_two_grid{false}; // SetNeighbourTwoGrid (variant motion/neighbour-two-grid); read at each Record
std::atomic<bool> g_withheld_recovery{true}; // SetWithheldEngineRecovery (variant motion/withheld-engine-recovery); read at each Record
std::atomic<bool> g_block_centres{true}; // SetBlockCentres (variant motion/screen-fit/block-centres); read at each Record
std::atomic<bool> g_region_confirmed{true}; // SetRegionConfirmed (variant motion/region-confirmed-by-pictures); read at each Record
std::atomic<bool> g_still_means_still{true}; // SetStillMeansStill (variant motion/still-means-still); read at each Record
std::atomic<bool> g_input_prefilter{false}; // SetFlowInputPrefilter (variant motion/flow-input-prefilter); read at each Record
using Microsoft::WRL::ComPtr;using Lease=na::recordings::RecordingLease;
namespace {
// Kept motion pictures made up front: at most two were ever in use at once in the fixtures (this frame's and the last;
// the GPU finishes a pair before the next is recorded); one more for a frame in flight. More are made on demand
// (Record), so fewer up front changes no output (2026-11-27: 8 -> 3, about 5 x 59 MB less at 3440x1440).
constexpr unsigned warm_images=3;
// What a size measured for the first time needs beyond the working set, made on the thread that builds the set (made_ahead)
// instead of one piece a picture on the game's thread: recordings (the DX12 ring holds six; DX11 uses three of them) and kept
// pictures (this one, the last and what the card still works on). A picture not needed is given back as before.
constexpr unsigned ahead_slots=6,ahead_images=3;
constexpr auto S=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,U=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
// Preserve small luminance differences at the same 32-bit storage cost as RGBA8. Alpha is
// always 1 and motion reads RGB only. Query once per context, not from the per-frame hot path.
DXGI_FORMAT stabilized_format(ID3D12Device* device){
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};support.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr UINT required=D3D12_FORMAT_SUPPORT1_TEXTURE2D|D3D12_FORMAT_SUPPORT1_SHADER_LOAD|
        D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE|D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
    if(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support)) &&
       (support.Support1&required)==required && (support.Support2&D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
        return support.Format;
    return DXGI_FORMAT_R8G8B8A8_UNORM; // retain the existing path if packed10 is unsupported
}
D3D12_RESOURCE_BARRIER tr(ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b){D3D12_RESOURCE_BARRIER x{};x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;x.Transition={r,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,a,b};return x;}
void move(ID3D12GraphicsCommandList* l,ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b){auto x=tr(r,a,b);l->ResourceBarrier(1,&x);}
void order(ID3D12GraphicsCommandList* l){D3D12_RESOURCE_BARRIER x{};x.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;l->ResourceBarrier(1,&x);}
// Same layout and gate values as j2_flow.cpp's Constants/k* (the Anno-run tuning):
// snap 0.26 px, image ratio 0.5, temporal agreement (one previous pair, 60 deg, 3 px).
struct Constants {unsigned w,h,ew,eh,mode,block,cost,cost_max,offset,gw,gh;float ratio=.5f;float snap=.26f,margin=0.f,absolute=.08f,texture=.03f;
    unsigned have_hist=0,agree_min=1;float dj_x=0,dj_y=0;float agree_px=3.f,agree_cos=.5f,jitter_x=0,jitter_y=0;
    float history_dx=0,history_dy=0;unsigned frame_now=0,frame_reset=0;}; // frame_*: the scene-cut state pass (flow_shaders.hpp cut_state)
static_assert(sizeof(Constants)==28*4,"root constants");
constexpr unsigned kTable=16,kUav=12; // descriptors per table: SRVs t0..t11, then UAVs u0..u3
constexpr unsigned kStillTileTable=18,kStillRegionsTable=19,kSameTilesTable=20,kSameStillTable=21,kSettleTable=22,kRefineTable=23,kAskTable=24,kRefineAskTable=25,kRefineJoinTable=26,kRefineSettleTable=27,kRefineHandAskTable=28,kRefineHandTable=29,kTables=30;
enum Asked:unsigned{kAskApply,kAskSettle,kAskRefine,kAskHand,kAsks}; // the lists in Context::asked
constexpr D3D12_RESOURCE_STATES R=D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; // a list being read
constexpr unsigned kCutTile=32; // pixels per group axis in flow_shaders.hpp cut_show
constexpr unsigned kFitHead=20,kFitValues=na::motion::screen::kValues; // flow_shaders.hpp FIT_HEAD, FIT_VALUES
constexpr unsigned kGridBytes=sizeof(na::camera::scene::Grid);
// Log only: card timestamps at the step boundaries of one recording (motion_stage_split says where its time went).
enum Mark:unsigned{kMarkEncode,kMarkProbe,kMarkSearch,kMarkStill,kMarkCandidates,kMarkExpand,kMarkCameraFit,kMarkScreenFit,kMarkSameSums,kMarkMeasure,kMarkNeighbour,kMarkSamePicture,kMarkDerive,kMarkRefineAsk,kMarkRefine,kMarkAccept,kMarks};
constexpr const char* kMarkNames[kMarks+1]={"encode","jitter_probe","search","stillness","candidates","expand","camera_fit","screen_fit","same_sums","measure","neighbour","same_picture","derive","refine_ask","refine","accept","rest"};
constexpr unsigned kMarkAt=(272+kGridBytes+7u)&~7u,kMarkBytes=kMarks*8;
constexpr unsigned kSameAt=kMarkAt+kMarkBytes; // flow_shaders.hpp SAME_VIEW and the three words after it
constexpr unsigned kPairAt=kSameAt+16; // pair_light's four words (pair_light_shader.inc)
constexpr unsigned kReadback=kPairAt+16; // counters 0..47, timestamps 48..63, candidates 64..111, screen fit 112..271, the scene grid, the stage marks, the still view, the pair's light
constexpr unsigned kWithheld=4; // Context::withheld
constexpr unsigned kFitTile=18; // flow_shaders.hpp FIT_TILE
static_assert(kFitValues==81,"flow_shaders.hpp FIT_VALUES");
// VARIANT: motion/still-means-still. One more frame's sums than the longest jitter cycle (32), so the frame with the
// same sample is still there when its turn comes round. 24 bytes per 16x16 tile and frame: 15 MB at 3440x1440.
constexpr unsigned kSameFrames=33,kSameTile=16,kSameBytes=24; // flow_shaders.hpp kSameBytes
constexpr unsigned kCounterWords=20; // Context::counters: 12 zeroed for every pair and read back, then flow_shaders.hpp SAME_VIEW .. SAME_GONE, which stay, then PAIR_WORDS
constexpr uint64_t kSameApart=8; // frames; without jitter every frame has the same sample, and slow motion needs time to show
// How a picture was drawn and read: only pictures made alike are compared.
uint32_t same_space(const Frame& f){return unsigned(f.block_x)|(unsigned(f.block_y)<<8)|(unsigned(f.picture_scale_x)<<16)|(unsigned(f.picture_scale_y)<<20)|(f.hdr?1u<<24:0u);}
struct SameFrame{bool ready=false;float x=0,y=0;uint64_t frame=0;unsigned generation=0;uint32_t space=0;uint64_t source=0;uint64_t pair=0;}; // pair: its place in the run
struct Image {
    ComPtr<ID3D12Resource> scene;
    bool has_scene=false;
    // The picture's brightness pyramid as our search made it: the next pair reads it as its previous picture's. In
    // UNORDERED_ACCESS between recordings. has_luma: this picture's own recording wrote it.
    std::array<ComPtr<ID3D12Resource>,na::ffx_flow::PairFlow::kLumaLevels> luma;
    bool has_luma=false;
    std::array<ID3D12Resource*,na::ffx_flow::PairFlow::kLumaLevels> luma_views()const{std::array<ID3D12Resource*,na::ffx_flow::PairFlow::kLumaLevels> r{};for(size_t i=0;i<r.size();++i)r[i]=luma[i].Get();return r;}
    uint64_t coverage_trial=0;ComPtr<ID3D12Resource> tex,raw_color;std::vector<Lease> uses;Lease producer;uint64_t frame=0,colour_epoch=0;unsigned generation=0;float jitter[2]{},raster_jitter[2]{};bool raster_confirmed=false;
    uint64_t source_generation=0;
    CameraLane lane=CameraLane::None;
    uint8_t depth_encoding=0;
    uint32_t motion_checks=0;
    bool verify_stillness=false;uint8_t block_x=1,block_y=1,picture_scale_x=1,picture_scale_y=1;};
struct Slot {
    na::referee::CoverageFit coverage_fit{};
    CameraLane camera_lane = CameraLane::None;
    uint64_t camera_source = 0, grid_previous = 0;
    uint64_t previous=0,record_id=0;
    uint32_t requested=0,active=0;
    bool repeat_recorded=false, repeat_trace=false;
    unsigned engine_block=0, fractions=0;
    uint8_t depth_encoding=0,block_x=1,block_y=1;
    float raster_dx=0,raster_dy=0;
    na::referee::ShadowCamera camera; // Frame::camera of this recording
    Lease lease;bool pair=false,submitted=false,fit_only=false,probe=false;uint64_t frame=0;
    bool total=false,cut_seed=false; // a measured-total recording; it also zeroes the scene-cut state for the first time
    bool candidates=false; // the frame-candidates pass ran in this recording (its words are in the readback)
    bool screen=false; // the screen fit ran in this recording (its head is in the readback)
    bool neighbour=false; // the neighbour motion ran in this recording (word 9 of the counters: the pixels it moved)
    uint32_t marks=0;bool marks_other_engine=false; // log only: the stage marks this recording reached, and whether the other engine's grid fed it
    Lease after; // RecordCutShow on another list than Record's: the descriptors stay this recording's until that one has run
    ComPtr<ID3D12DescriptorHeap> heap,engine_heap,expand_heap,derive_heap;
    ComPtr<ID3D12Resource> readback;ComPtr<ID3D12QueryHeap> timestamps;
    ComPtr<ID3D12Resource> color_input,depth_input;
    int same_written=-1;bool same_compared=false; // where this recording keeps its tiles' sums (Context::same, published at Committed); it was held against an earlier frame
    int hist_written=-1; // temporal history this recording's pair writes (published at Committed)
    // Read by the graphics card each time this recording runs: 1 it may measure, 0 one of its pictures was given to
    // a newer recording since, so a repeat must leave every kept picture alone (see MayRun). The slot stays this
    // recording's until the list is recorded anew, so the word never speaks for two recordings at once.
    ComPtr<ID3D12Resource> permit;volatile uint64_t* permit_word=nullptr;bool withdrawn=false;
};
struct Context {
    na::referee::CoverageFitHistory coverage_history[2];
    uint64_t last_motion_warning[2]{};
    // Video memory (diag/vram_ledger.hpp): this context's item, and when it last measured a frame (an
    // unused context of another size is given back after kDropAfterMs).
    unsigned keep_images=0;ULONGLONG gave_back_at=0; // a picture given back and needed again soon after: that many are kept
    std::string vram_name;ULONGLONG used_ms=0,spare_since=0; // spare_since: since when a kept picture has gone unneeded (0: none is spare)
    ~Context(){if(!vram_name.empty())na::vram::Set(vram_name.c_str(),0,"measured motion at this size is no longer used: released");}
    void note_vram(const char* why);
    ComPtr<ID3D12Device> device;ComPtr<ID3D12CommandQueue> queue;unsigned w=0,h=0,stride=0;int last=-1;
    DXGI_FORMAT image_format=DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12RootSignature> root;ComPtr<ID3D12PipelineState> pso_encode,pso_light,pso_accept;
    ComPtr<ID3D12PipelineState> pso_measure,pso_cut_state,pso_cut_show;
    ComPtr<ID3D12PipelineState> pso_refine_ask,pso_refine_tiles,pso_refine_join,pso_refine_settle; // VARIANT: motion/residual-below-a-pixel (flow_shaders.hpp refine_tiles); none: the search's vector as before
    // One texel per 8 x 8 tile each. refine_tiles: the vector, depth key and weight accept reads. Working memory of the steps
    // before it: the tile's detail and error, the vector the tiles of a surface share, and the slope of the error there.
    ComPtr<ID3D12Resource> refine_tiles,refine_detail,refine_joined,refine_slope;
    // The finer residual goes into the search's residual picture, only where there is one (flow_shaders.hpp refine_hand).
    // None (the card cannot read and write that picture in one step): accept writes every pixel into `total` instead.
    ComPtr<ID3D12PipelineState> pso_refine_hand_ask,pso_refine_hand;
    // The blocks and tiles that need the pictures (flow_shaders.hpp cand_ask, cand_settle_ask, refine_ask): one list each in
    // one buffer, UAV between uses. Only their groups are started; the others cost one thread instead of a group.
    ComPtr<ID3D12Resource> asked;ComPtr<ID3D12CommandSignature> start_asked;unsigned ask_bytes=0,ask_tail=0; // ask_tail: in a list, the words that start refine_settle (flow_shaders.hpp ask_tail)
    ComPtr<ID3D12PipelineState> pso_cand_ask,pso_cand_settle_ask;
    ComPtr<ID3D12PipelineState> pso_still_tile,pso_still_regions;
    ComPtr<ID3D12PipelineState> pso_same_sums,pso_same_tiles,pso_same_view,pso_same_still; // VARIANT: motion/still-means-still. All or none.
    ComPtr<ID3D12Resource> same_sums,same_map; // kSameFrames x tiles x kSameBytes, always UAV; R32F, one verdict a tile
    SameFrame same[kSameFrames];unsigned same_next=0,same_w=0,same_h=0; // what each kept frame is; the next one to overwrite; tiles
    uint64_t same_viewed=0; // the last submitted pair that was held against an earlier frame (flow_shaders.hpp same_judged)
    uint64_t same_from=0; // the first frame of the unbroken run of measured pairs: nothing older is compared with
    ComPtr<ID3D12Resource> still_tiles,still_regions,scene_grid;
    ComPtr<ID3D12Resource> raw,expanded,residual,valid,mask,counters,zero,hist[2];
    ComPtr<ID3D12Resource> total,cut_state; // measured total motion (RG32F); the scene cut's 16-byte state, always UAV
    // VARIANT: flow/frame-candidates (flow_shaders.hpp kCandidateShader). All these programs or none.
    ComPtr<ID3D12PipelineState> pso_cand_clear,pso_cand_count,pso_cand_pick,pso_cand_apply,pso_cand_settle;
    // VARIANT: flow/frame-candidates-for-nvidia
    // The frame candidates also reconsider NVIDIA's grid (it locks onto a repeating texture as the AMD search does:
    // a 5 px pan of a repeating map came back ~220 px wrong on most blocks, 2026-12-10). Needs an 8 px grid cell.
    ComPtr<ID3D12PipelineState> pso_cand_engine_in,pso_cand_engine_out;
    ComPtr<ID3D12Resource> engine_whole,engine_fixed; // R16G16_SINT: NVIDIA's grid in whole pixels (gw x gh); its reconsidered copy (the engine's size)
    unsigned engine_fixed_w=0,engine_fixed_h=0;
    ComPtr<ID3D12Resource> votes,evidence,grid,settled,top; // 256x256 and 512x512 R32_UINT, always UAV; cand_apply's grid and the grid handed on (R16G16_SINT, one vector per 8x8 block); 80 bytes, always UAV
    // VARIANT: motion/screen-fit (flow_shaders.hpp fit_sample / fit_accum / fit_solve). All three programs or none.
    ComPtr<ID3D12PipelineState> pso_fit_sample,pso_fit_accum,pso_fit_solve,pso_fit_reduce;
    // VARIANT: motion/neighbour-motion (flow_shaders.hpp nb_*). All four programs or none.
    ComPtr<ID3D12PipelineState> pso_nb_down,pso_nb_anchor,pso_nb_weight,pso_nb_apply;
    // measure's per-pixel hypothesis and decision (RGBA16F, w x h); the two pictures' luma at 1/2, 1/4 and 1/8 size
    // (R32F, [0] current, [1] previous); the anchors' vectors and hypotheses, their checks, their weights (RGBA32F, one per 16 px).
    ComPtr<ID3D12Resource> nb_aux,nb_level[3][2],nb_anchor_v,nb_anchor_c,nb_weight;
    // VARIANT: motion/neighbour-two-grid: the same three for anchors every 8 px, and their weight alone (R32F).
    ComPtr<ID3D12Resource> nb8_anchor_v,nb8_anchor_c,nb8_weight,nb8_wplane;
    unsigned nb_size[3][2]{},nb_anchors[2]{},nb8_anchors[2]{};
    ComPtr<ID3D12Resource> fit_grid,fit_model,fit_state; // RGBA32F, one sample per 8x8 block; RG32F 9x2, the model `measure` reads (a row per group of depths); the terms, the tiles' sums and the tiles' own words, always UAV
    unsigned fit_words=0; // fit_state's size in words
    bool cut_seeded=false; // cut_state has been zeroed by a submitted recording
    unsigned hist_read=0;uint64_t hist_frame=0;unsigned hist_generation=0; // last committed pair's candidates
    UINT64 frequency=0;
    bool any_lanes=false,timed=false,slow=false,camera_alone=false;double timed_ms=0;unsigned timed_pairs=0,camera_right=0,alone_frames=0,verify_left=0,verify_wrong=0;uint64_t alone_source=0; // VARIANT: flow/camera-alone-on-slow-chips
    na::ffx_flow::PairFlow engine;na::nvof::FlowExpand expand;na::motion::gpu::Arbiter derive;na::motion::gpu::CameraFit fit;
    na::jitter::gpu::Probe jitter_probe;na::jitter::ColourDomain colour_jitter{na::jitter::kStageFlow};
    na::jitter::Evidence jitter_window{};uint32_t jitter_window_frames=0;uint64_t jitter_last_frame=0;bool raster_confirmed=false;
    std::vector<std::unique_ptr<Image>> images;std::vector<std::unique_ptr<Slot>> leases;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(unsigned slot,unsigned table,unsigned i){auto a=leases[slot]->heap->GetCPUDescriptorHandleForHeapStart();a.ptr+=SIZE_T(table*kTable+i)*stride;return a;}
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(unsigned slot,unsigned table){auto a=leases[slot]->heap->GetGPUDescriptorHandleForHeapStart();a.ptr+=UINT64(table*kTable)*stride;return a;}
    ComPtr<ID3D12DescriptorHeap> withheld_views; // the four answers of a pair, for the clears of MayRun
    ID3D12Resource* withheld(unsigned i){ID3D12Resource* r[kWithheld]{residual.Get(),valid.Get(),mask.Get(),total.Get()};return r[i];}
    bool tex(DXGI_FORMAT f,ComPtr<ID3D12Resource>& r){return tex(f,r,w,h,S);}
    bool tex(DXGI_FORMAT f,ComPtr<ID3D12Resource>& r,unsigned width,unsigned height,D3D12_RESOURCE_STATES state){
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=width;d.Height=height;d.DepthOrArraySize=d.MipLevels=1;d.SampleDesc.Count=1;d.Format=f;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const na::stall::Step making("DX12: making DLAA's working pictures");
        if(FAILED(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,state,nullptr,IID_PPV_ARGS(&r))))return false;
        na::gpu::KeepOnCard(device.Get(),r.Get());return true;
    }
    bool allocate_image(Image& image){
        if(!tex(image_format,image.tex) || !tex(DXGI_FORMAT_R8G8B8A8_UNORM,image.raw_color))return false;
        // Optional, owned by the same recording as the encoded picture. A
        // missing histogram simply means the next pair measures both images.
        tex(DXGI_FORMAT_R32_FLOAT,image.scene,na::ffx_flow::PairFlow::kHistogramBins,1,D3D12_RESOURCE_STATE_COPY_SOURCE);
        return true;
    }
    // Made with the first search on this picture (NVIDIA's engine needs none). Without it the search makes both again.
    bool allocate_luma(Image& image){
        if(image.luma[0])return true;
        for(unsigned i=0;i<na::ffx_flow::PairFlow::kLumaLevels;++i)
            if(!tex(DXGI_FORMAT_R8_UINT,image.luma[i],(std::max)(1u,w>>i),(std::max)(1u,h>>i),U)){for(auto& level:image.luma)level.Reset();return false;}
        return true;
    }
    bool buffer(unsigned bytes,D3D12_HEAP_TYPE type,D3D12_RESOURCE_STATES state,ComPtr<ID3D12Resource>& r){
        D3D12_HEAP_PROPERTIES hp{};hp.Type=type;D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;d.Width=bytes;d.Height=d.DepthOrArraySize=d.MipLevels=1;d.SampleDesc.Count=1;d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if(type==D3D12_HEAP_TYPE_DEFAULT)d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const na::stall::Step making("DX12: making DLAA's working pictures");
        if(FAILED(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,state,nullptr,IID_PPV_ARGS(&r))))return false;
        if(type==D3D12_HEAP_TYPE_DEFAULT)na::gpu::KeepOnCard(device.Get(),r.Get());
        return true;
    }
    void srv(unsigned slot,unsigned table,unsigned i,ID3D12Resource* r,DXGI_FORMAT f){D3D12_SHADER_RESOURCE_VIEW_DESC d{};d.Format=f;d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;d.Texture2D.MipLevels=1;device->CreateShaderResourceView(r,&d,cpu(slot,table,i));}
    void uav(unsigned slot,unsigned table,unsigned i,ID3D12Resource* r,DXGI_FORMAT f){D3D12_UNORDERED_ACCESS_VIEW_DESC d{};d.Format=f;d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;device->CreateUnorderedAccessView(r,nullptr,&d,cpu(slot,table,i));}
    void camera_decision(unsigned slot,unsigned table,ID3D12Resource* fix){
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format=DXGI_FORMAT_R32_TYPELESS;d.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.NumElements=64;d.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(fix,&d,cpu(slot,table,8));
    }
    void defaults(unsigned slot,unsigned table){
        camera_decision(slot,table,nullptr);
        srv(slot,table,9,nullptr,DXGI_FORMAT_R8G8B8A8_UNORM);
        srv(slot,table,10,nullptr,DXGI_FORMAT_R32_FLOAT);
        srv(slot,table,11,nullptr,DXGI_FORMAT_R32G32B32A32_FLOAT);
        srv(slot,table,0,nullptr,DXGI_FORMAT_R8G8B8A8_UNORM);srv(slot,table,1,nullptr,DXGI_FORMAT_R32G32_FLOAT);
        srv(slot,table,2,nullptr,DXGI_FORMAT_R32G32_FLOAT);srv(slot,table,3,nullptr,DXGI_FORMAT_R32_FLOAT);
        srv(slot,table,4,nullptr,DXGI_FORMAT_R8_UINT);srv(slot,table,5,nullptr,DXGI_FORMAT_R8G8B8A8_UNORM);srv(slot,table,6,nullptr,DXGI_FORMAT_R8G8B8A8_UNORM);
        srv(slot,table,7,nullptr,DXGI_FORMAT_R16G16B16A16_FLOAT);
        uav(slot,table,kUav+0,nullptr,DXGI_FORMAT_R8G8B8A8_UNORM);uav(slot,table,kUav+1,nullptr,DXGI_FORMAT_R32_FLOAT);uav(slot,table,kUav+3,nullptr,DXGI_FORMAT_R16G16B16A16_FLOAT);
        raw_uav(slot,table,kUav+2,counters.Get(),kCounterWords);
    }
    void raw_srv(unsigned slot,unsigned table,unsigned i,ID3D12Resource* r,unsigned words,unsigned first){
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};d.Format=DXGI_FORMAT_R32_TYPELESS;d.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement=first;d.Buffer.NumElements=words;d.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;device->CreateShaderResourceView(r,&d,cpu(slot,table,i));
    }
    void dispatch_asked(ID3D12GraphicsCommandList* l,unsigned slot,unsigned table,ID3D12PipelineState* pso,const Constants& c,Asked list,bool tail=false){
        bind_compute(l,slot,table);l->SetPipelineState(pso);l->SetComputeRoot32BitConstants(1,sizeof(Constants)/4,&c,0);
        l->ExecuteIndirect(start_asked.Get(),1,asked.Get(),UINT64(list)*ask_bytes+(tail?ask_tail:0),nullptr,0);
    }
    void raw_uav(unsigned slot,unsigned table,unsigned i,ID3D12Resource* r,unsigned words,unsigned first=0){
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};d.Buffer.FirstElement=first;d.Format=DXGI_FORMAT_R32_TYPELESS;d.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;d.Buffer.NumElements=words;d.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(r,nullptr,&d,cpu(slot,table,i));
    }
    // Consecutive internal passes may keep the same heap and root signature.
    // Entry points that follow an external pass must bind them again.
    void bind_compute(ID3D12GraphicsCommandList* l,unsigned slot,unsigned table){
        ID3D12DescriptorHeap* heaps[]={leases[slot]->heap.Get()};
        l->SetDescriptorHeaps(1,heaps);
        l->SetComputeRootSignature(root.Get());
        l->SetComputeRootDescriptorTable(0,gpu(slot,table));
    }
    // one=true: a single group. With groups_x supplied, use that explicit grid.
    void dispatch_bound(ID3D12GraphicsCommandList* l,ID3D12PipelineState* pso,const Constants& c,bool one=false,unsigned groups_x=0,unsigned groups_y=0){
        l->SetPipelineState(pso);
        l->SetComputeRoot32BitConstants(1,sizeof(Constants)/4,&c,0);
        if(one)l->Dispatch(1,1,1);else if(groups_x)l->Dispatch(groups_x,groups_y,1);else l->Dispatch((w+7)/8,(h+7)/8,1);
    }
    void dispatch(ID3D12GraphicsCommandList* l,unsigned slot,unsigned table,ID3D12PipelineState* pso,const Constants& c,bool one=false,unsigned groups_x=0,unsigned groups_y=0){
        bind_compute(l,slot,table);
        dispatch_bound(l,pso,c,one,groups_x,groups_y);
    }
    // Before the first step of a pair, beside the encode: everything the candidates and the lists start from.
    void start_pair(ID3D12GraphicsCommandList* l,unsigned slot,const Constants& cc,bool candidates){
        if(!asked)return;
        constexpr auto C=D3D12_RESOURCE_STATE_COPY_DEST;
        D3D12_RESOURCE_BARRIER b[2]{tr(asked.Get(),U,C)};if(candidates)b[1]=tr(top.Get(),U,C);
        l->ResourceBarrier(candidates?2:1,b);
        for(unsigned i=0;i<kAsks;++i)l->CopyBufferRegion(asked.Get(),UINT64(i)*ask_bytes,zero.Get(),0,16);
        l->CopyBufferRegion(asked.Get(),UINT64(kAskRefine)*ask_bytes+ask_tail,zero.Get(),0,16);
        if(candidates)l->CopyBufferRegion(top.Get(),0,zero.Get(),0,80);
        b[0]=tr(asked.Get(),C,U);if(candidates)b[1]=tr(top.Get(),C,U);
        l->ResourceBarrier(candidates?2:1,b);
        if(candidates)dispatch(l,slot,4,pso_cand_clear.Get(),cc,false,64,64); // read only after the search's barriers
    }
    // VARIANT: flow/frame-candidates. `own` (one vector per 8x8 block, whole pixels) reconsidered into `settled`, which can
    // be read afterwards. After start_pair. Entry points after it bind their own table.
    void record_candidates(ID3D12GraphicsCommandList* l,unsigned slot,const Constants& cc,ID3D12Resource* own,ID3D12Resource* now,ID3D12Resource* before){
        const unsigned groups_x=(cc.gw+7)/8,groups_y=(cc.gh+7)/8;
        D3D12_RESOURCE_BARRIER all{};all.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
        for(unsigned table:{4u,kAskTable,kSettleTable})srv(slot,table,0,own,DXGI_FORMAT_R16G16_SINT);
        for(unsigned table:{4u,kSettleTable}){srv(slot,table,5,now,image_format);srv(slot,table,6,before,image_format);}
        {const D3D12_RESOURCE_BARRIER b[]{all,tr(grid.Get(),S,U)};l->ResourceBarrier(2,b);}
        bind_compute(l,slot,4);
        dispatch_bound(l,pso_cand_count.Get(),cc,false,groups_x,groups_y);order(l);
        dispatch_bound(l,pso_cand_pick.Get(),cc,false,32,32);order(l); // visit each of the 256x256 vote bins once
        dispatch(l,slot,kAskTable,pso_cand_ask.Get(),cc,false,groups_x,groups_y);
        {const D3D12_RESOURCE_BARRIER b[]{all,tr(asked.Get(),U,R)};l->ResourceBarrier(2,b);}
        dispatch_asked(l,slot,4,pso_cand_apply.Get(),cc,kAskApply); // one thread group per listed block, one thread per pixel
        // Its grid becomes the grid handed on (flow_shaders.hpp cand_settle).
        {const D3D12_RESOURCE_BARRIER b[]{all,tr(asked.Get(),R,U),tr(grid.Get(),U,S),tr(settled.Get(),S,U)};l->ResourceBarrier(4,b);}
        dispatch(l,slot,kSettleTable,pso_cand_settle_ask.Get(),cc,false,groups_x,groups_y);
        {const D3D12_RESOURCE_BARRIER b[]{all,tr(asked.Get(),U,R)};l->ResourceBarrier(2,b);}
        dispatch_asked(l,slot,kSettleTable,pso_cand_settle.Get(),cc,kAskSettle);
        {const D3D12_RESOURCE_BARRIER b[]{all,tr(asked.Get(),R,U),tr(settled.Get(),U,S)};l->ResourceBarrier(3,b);}
    }
};
std::mutex mutex;std::shared_ptr<Context> current;Stats stats;uint64_t last_submit_tick=0,sample_tick=0;
// The contexts of other picture sizes on the same device and queue, kept whole (a folded DLSS level
// measures at its own size; switching levels must not build programs on the frame's own time), and
// the sizes Prepare is building on its own thread.
std::vector<std::shared_ptr<Context>> cached;std::vector<std::pair<unsigned,unsigned>> building;
constexpr size_t kCachedContexts=3;
constexpr ULONGLONG kDropAfterMs=5000; // a context of another size not used this long is released
constexpr ULONGLONG kDropWhenTightMs=500; // ... and this soon while the card is nearly full
struct FailedSize{unsigned w,h;na::door::Door door;}; // a working set that could not be made: tried again (core/door.hpp)
std::vector<FailedSize> failed_sizes; // under mutex
FailedSize* failed_size(unsigned w,unsigned h){for(auto& f:failed_sizes)if(f.w==w && f.h==h)return &f;return nullptr;}
void size_failed(unsigned w,unsigned h){
    if(!failed_size(w,h)){if(failed_sizes.size()>=8)failed_sizes.erase(failed_sizes.begin());failed_sizes.push_back({w,h,{}});}
    auto& f=*failed_size(w,h);f.door.Fail(GetTickCount64());
    na::eventlog::Emit("first_setup","motion working set %ux%u: failures_in_a_row=%u next=\"%s\"",w,h,f.door.Failures(),f.door.Next());
}
void size_made(unsigned w,unsigned h){failed_sizes.erase(std::remove_if(failed_sizes.begin(),failed_sizes.end(),[&](const FailedSize& f){return f.w==w && f.h==h;}),failed_sizes.end());}
// The size the game was just asked to draw at (PrepareNext): kept until it had time to rebuild itself.
unsigned next_w=0,next_h=0;ULONGLONG next_until=0;
constexpr ULONGLONG kNextKeptMs=10000;
// The context's video memory as one item (its own textures; AMD's flow pyramids are a few MB more).
void Context::note_vram(const char* why){
    uint64_t bytes=0;
    for(auto* r:{raw.Get(),expanded.Get(),residual.Get(),valid.Get(),mask.Get(),counters.Get(),zero.Get(),hist[0].Get(),hist[1].Get(),total.Get(),cut_state.Get(),nb_aux.Get(),nb_level[0][0].Get(),nb_level[0][1].Get(),nb_level[1][0].Get(),nb_level[1][1].Get(),nb_level[2][0].Get(),nb_level[2][1].Get(),nb_anchor_v.Get(),nb_anchor_c.Get(),nb_weight.Get(),nb8_anchor_v.Get(),nb8_anchor_c.Get(),nb8_weight.Get(),nb8_wplane.Get(),
                  votes.Get(),evidence.Get(),grid.Get(),settled.Get(),top.Get(),fit_grid.Get(),fit_model.Get(),fit_state.Get(),same_sums.Get(),same_map.Get(),refine_tiles.Get(),refine_detail.Get(),refine_joined.Get(),refine_slope.Get(),asked.Get()})bytes+=na::vram::SizeOf(r);
    for(const auto& i:images)if(i)bytes+=na::vram::SizeOf(i->tex.Get())+na::vram::SizeOf(i->raw_color.Get())+na::vram::SizeOf(i->scene.Get());
    for(const auto& i:images)if(i)for(const auto& level:i->luma)if(level)bytes+=na::vram::SizeOf(level.Get());
    if(vram_name.empty()){char n[48];std::snprintf(n,sizeof n,"motion_context_%ux%u",w,h);vram_name=n;}
    na::vram::Set(vram_name.c_str(),bytes,why);
}
// Released on a thread of their own: freeing a whole working set (dozens of textures) took a frame's worth of time on the
// frame (the measured DX11 fixture: a 66 ms frame against 35 ms). just_used: recordings the card still works on hold the
// set themselves. They are waited for, so that it is freed here and not with the last of them on the game's thread; a list
// the game keeps for longer than 5 s frees it when it is recorded anew.
std::atomic<int> g_freeing{0};
void free_beside(std::vector<std::shared_ptr<Context>> dropped,bool just_used){
    if(dropped.empty())return;
    ++g_freeing;
    // Normal priority (2026-11-27): a release below normal priority can hold the driver's lock while it is
    // pre-empted, and the game's thread then waits behind it. Timed for the log (release_trace).
    std::thread([d=std::move(dropped),just_used]() mutable {
        for(auto& ctx:d){
            if(just_used){
                const auto recorded=[&]{std::lock_guard<std::mutex> lock(mutex);for(const auto& s:ctx->leases)if(s->lease && !s->lease.Retired())return true;return false;};
                for(int i=0;i<500 && recorded();++i){na::recordings::Maintain();Sleep(10);}
            }
            char what[64];std::snprintf(what,sizeof what,"motion_context_%ux%u",ctx->w,ctx->h);
            const long others=ctx.use_count()-1; // recordings that still hold it: it goes with the last of them, not here
            const ULONGLONG t0=GetTickCount64();LARGE_INTEGER q0{},q1{},hz{};QueryPerformanceCounter(&q0);
            ctx.reset();
            QueryPerformanceCounter(&q1);QueryPerformanceFrequency(&hz);
            const double ms=double(q1.QuadPart-q0.QuadPart)*1000.0/double(hz.QuadPart);
            na::diag::release_trace::Note(what,ms,t0);
            na::eventlog::Emit("release_trace","what=%s thread=background ms=%.2f at_tick=%llu still_held_by=%ld",what,ms,static_cast<unsigned long long>(t0),others);
        }
        --g_freeing;
    }).detach();
}
// Contexts of other sizes nobody measured with for kDropAfterMs (a level left, an old picture size) are
// released: the GPU finished with them long before.
void drop_unused_locked(ULONGLONG now){
    const ULONGLONG after=na::memory_watch::Tight()?kDropWhenTightMs:kDropAfterMs;
    std::vector<std::shared_ptr<Context>> dropped;
    for(auto it=cached.begin();it!=cached.end();){if(now-(*it)->used_ms>after && !(now<next_until && (*it)->w==next_w && (*it)->h==next_h)){dropped.push_back(std::move(*it));it=cached.erase(it);}else ++it;}
    free_beside(std::move(dropped),false);
}
void reason(const char* r){strncpy_s(stats.reason,r,_TRUNCATE);}
#include "flow_programs_built.inc" // kBuiltPrograms, made by cmake/built_shaders.cmake in the build folder
bool compile_flow_shader(const char* source,size_t bytes,const char* name,const char* entry,ComPtr<ID3DBlob>& result){
    // Fixed source strings and entry point names. Bytecode has no dependency on
    // the device, queue, or extent. Each context still owns its own pipelines.
    // Called under the flow mutex, and by Prepare's thread without it: the cache has its own lock.
    static std::mutex cache_mutex;
    std::lock_guard<std::mutex> cache_lock(cache_mutex);
    struct Shader {
        const char* source;
        const char* entry;
        ComPtr<ID3DBlob> bytes;
    };
    static std::vector<Shader> cache;
    for(const auto& shader:cache){
        if(shader.source!=source||std::strcmp(shader.entry,entry)!=0)continue;
        result=shader.bytes;
        return true;
    }
    // Compiled when the program was built (flow_shader_entries.hpp): nothing is compiled while a game runs.
    {const int which=source==na::j2::kCandidateShader?1:source==na::j2::kFlowShader?0:-1;
     for(const BuiltProgram& built:kBuiltPrograms){
        if(built.source!=which||std::strcmp(built.name,entry)!=0)continue;
        if(FAILED(D3DCreateBlob(built.size,&result)))break;
        memcpy(result->GetBufferPointer(),built.bytes,built.size);
        cache.push_back({source,entry,result});
        return true;
     }}
    // A program the build step does not know: compiled now, and said, because it costs the first set-up seconds.
    const ULONGLONG began=GetTickCount64();
    if(FAILED(::na::shader_cache::Compile(source,bytes,name,nullptr,nullptr,entry,"cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&result,nullptr)))return false;
    na::eventlog::Emit("first_setup","motion program %s was not built with the program: compiled now in %llu ms (add it to flow_shader_entries.hpp)",entry,
                       static_cast<unsigned long long>(GetTickCount64()-began));
    cache.push_back({source,entry,result});
    return true;
}
bool programs(Context& g){
#include "compute_flow_programs.inc"
}
bool build(Context& c,ID3D12Device* device,ID3D12CommandQueue* queue,unsigned w,unsigned h){
    c.device=device;c.queue=queue;c.w=w;c.h=h;c.stride=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    c.image_format=stabilized_format(device);
    if(!c.engine.Init(device,w,h,1)){reason(c.engine.Error());return false;}
    c.any_lanes=na::ffx_flow::NeedsAnyLanes(device);
    if(!programs(c) || !c.expand.Init(device,1) || !c.derive.Init(device,1,na::motion::gpu::Arbiter::Passes::DeriveResidual))return false;
    c.fit.Init(device); // optional: without it the camera motion is used unchanged (Ready() false)
    c.jitter_probe.Init(device);
    if(c.pso_still_regions)c.buffer(kGridBytes,D3D12_HEAP_TYPE_DEFAULT,U,c.scene_grid);
    if(c.pso_still_regions &&
       !(c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.still_tiles,64,16,S) &&
         c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.still_regions,4,2,S)))c.pso_still_regions.Reset();
    c.same_w=(w+kSameTile-1)/kSameTile;c.same_h=(h+kSameTile-1)/kSameTile;
    if(c.pso_same_still && !(c.buffer(kSameFrames*c.same_w*c.same_h*kSameBytes,D3D12_HEAP_TYPE_DEFAULT,U,c.same_sums) &&
                             c.tex(DXGI_FORMAT_R32_FLOAT,c.same_map,c.same_w,c.same_h,S)))c.pso_same_still.Reset();
    for(unsigned i=0;i<warm_images;++i){
        auto image=std::make_unique<Image>();
        if(!c.allocate_image(*image))return false;
        c.images.push_back(std::move(image));
    }
    if(!c.tex(DXGI_FORMAT_R32G32_FLOAT,c.raw) || !c.tex(DXGI_FORMAT_R32_FLOAT,c.expanded) || !c.tex(DXGI_FORMAT_R32G32_FLOAT,c.residual) || !c.tex(DXGI_FORMAT_R32_FLOAT,c.valid) || !c.tex(DXGI_FORMAT_R32_FLOAT,c.mask) ||
       !c.tex(DXGI_FORMAT_R32G32_FLOAT,c.total) || !c.buffer(16,D3D12_HEAP_TYPE_DEFAULT,U,c.cut_state) ||
       !c.tex(DXGI_FORMAT_R16G16B16A16_FLOAT,c.hist[0]) || !c.tex(DXGI_FORMAT_R16G16B16A16_FLOAT,c.hist[1]) ||
       !c.buffer(kCounterWords*4,D3D12_HEAP_TYPE_DEFAULT,U,c.counters) || !c.buffer(96,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ,c.zero))return false;
    // VARIANT: motion/residual-below-a-pixel: four texels per 8 x 8 tile (about 5 MB at 3440 x 1440). Without them the search's vector goes on.
    const auto tile_texels=[&](ComPtr<ID3D12Resource>& r){return c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,r,(c.w+7)/8,(c.h+7)/8,S);};
    if(c.pso_refine_tiles && !(tile_texels(c.refine_tiles) && tile_texels(c.refine_detail) && tile_texels(c.refine_joined) && tile_texels(c.refine_slope)))c.pso_refine_tiles.Reset();
    c.ask_tail=16+4*((w+7)/8)*((h+7)/8);c.ask_bytes=(c.ask_tail+16+255)&~255u;
    if((c.pso_refine_tiles || c.pso_cand_apply) && !c.buffer(kAsks*c.ask_bytes,D3D12_HEAP_TYPE_DEFAULT,U,c.asked)){
        c.pso_refine_tiles.Reset();c.pso_cand_clear.Reset();c.pso_cand_count.Reset();c.pso_cand_pick.Reset();c.pso_cand_apply.Reset();c.pso_cand_settle.Reset();}
    void* p=nullptr;if(FAILED(c.zero->Map(0,nullptr,&p)))return false;memset(p,0,96);c.zero->Unmap(0,nullptr);
    // The screen fit is optional: without its programs or working memory `measure` has no model to
    // follow, pixels the pictures cannot measure are not known, and the j2screenfit line says on=0.
    {const unsigned gw=(w+7)/8,gh=(h+7)/8;c.fit_words=kFitHead+((gw+7)/8)*((gh+7)/8)*(kFitValues+kFitTile)+3*kFitValues;} // a thread group is one tile of 8 x 8 samples (flow_shaders.hpp fit_tiles)
    if(c.pso_fit_solve && !(c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.fit_grid,(w+7)/8,(h+7)/8,S) && c.tex(DXGI_FORMAT_R32G32_FLOAT,c.fit_model,(std::max)(9u,((w+7)/8+7)/8),2+10*(((h+7)/8+7)/8),S) && // two model rows, eight region planes and two local support planes (flow_shaders.hpp)
       
        c.buffer(c.fit_words*4,D3D12_HEAP_TYPE_DEFAULT,U,c.fit_state))){
        c.pso_fit_sample.Reset();c.pso_fit_accum.Reset();c.pso_fit_solve.Reset();}
    // The neighbour motion is optional: without its programs or working memory the total field is measure's alone.
    if(c.pso_nb_apply){
        bool made=c.tex(DXGI_FORMAT_R16G16B16A16_FLOAT,c.nb_aux,w,h,S);
        unsigned lw=w,lh=h;
        for(unsigned level=0;level<3 && made;++level){lw/=2;lh/=2;c.nb_size[level][0]=lw;c.nb_size[level][1]=lh;
            made=lw>0 && lh>0 && c.tex(DXGI_FORMAT_R32_FLOAT,c.nb_level[level][0],lw,lh,S) && c.tex(DXGI_FORMAT_R32_FLOAT,c.nb_level[level][1],lw,lh,S);}
        c.nb_anchors[0]=(w+7)/16;c.nb_anchors[1]=(h+7)/16;
        made=made && c.nb_anchors[0]>0 && c.nb_anchors[1]>0 && c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.nb_anchor_v,c.nb_anchors[0],c.nb_anchors[1],S) &&
             c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.nb_anchor_c,c.nb_anchors[0],c.nb_anchors[1],S) && c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.nb_weight,c.nb_anchors[0],c.nb_anchors[1],S);
        c.nb8_anchors[0]=(w+3)/8;c.nb8_anchors[1]=(h+3)/8; // flow_shaders.hpp nb_anchors_at(8)
        made=made && c.nb8_anchors[0]>0 && c.nb8_anchors[1]>0 && c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.nb8_anchor_v,c.nb8_anchors[0],c.nb8_anchors[1],S) &&
             c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.nb8_anchor_c,c.nb8_anchors[0],c.nb8_anchors[1],S) && c.tex(DXGI_FORMAT_R32G32B32A32_FLOAT,c.nb8_weight,c.nb8_anchors[0],c.nb8_anchors[1],S) &&
             c.tex(DXGI_FORMAT_R32_FLOAT,c.nb8_wplane,c.nb8_anchors[0],c.nb8_anchors[1],S);
        if(!made){c.pso_nb_down.Reset();c.pso_nb_anchor.Reset();c.pso_nb_weight.Reset();c.pso_nb_apply.Reset();}}
    // The frame candidates are optional: without their programs or working memory the search's grid is used as it is.
    if(c.pso_cand_apply && !(c.tex(DXGI_FORMAT_R32_UINT,c.votes,256,256,U) && c.tex(DXGI_FORMAT_R32_UINT,c.evidence,512,512,U) && c.tex(DXGI_FORMAT_R16G16_SINT,c.grid,(w+7)/8,(h+7)/8,S) && c.tex(DXGI_FORMAT_R16G16_SINT,c.settled,(w+7)/8,(h+7)/8,S) && c.buffer(80,D3D12_HEAP_TYPE_DEFAULT,U,c.top))){
        c.pso_cand_clear.Reset();c.pso_cand_count.Reset();c.pso_cand_pick.Reset();c.pso_cand_apply.Reset();c.pso_cand_settle.Reset();}
    if(c.pso_cand_engine_in && !(c.pso_cand_apply && c.tex(DXGI_FORMAT_R16G16_SINT,c.engine_whole,(w+7)/8,(h+7)/8,S))){c.pso_cand_engine_in.Reset();c.pso_cand_engine_out.Reset();}
    queue->GetTimestampFrequency(&c.frequency);c.used_ms=GetTickCount64();
    c.note_vram("measured motion at this picture size (8 kept pictures and the measuring textures)");return true;
}
// VARIANT: motion/neighbour-motion (flow_shaders.hpp nb_*; core/neighbour_motion.hpp is the same on the CPU and says
// why). After `measure`, with the total field and nb_aux still unordered-access: both pictures three levels down,
// the anchors, their weights, then the eligible pixels moved. Tables 10..17 of the recording.
void record_neighbour(Context& c,ID3D12GraphicsCommandList* l,unsigned work,const Constants& mc,ID3D12Resource* cur_picture,ID3D12Resource* previous){
    move(l,c.nb_aux.Get(),U,S);
    c.srv(work,10,5,cur_picture,c.image_format);
    c.srv(work,10,6,previous,c.image_format);
    for(unsigned level=0;level<3;++level){
        Constants dc=mc;dc.mode=level==0?1u:0u; // flow_shaders.hpp nb_down: 1 = the source is the stabilised colour picture
        dc.w=level==0?c.w:c.nb_size[level-1][0];dc.h=level==0?c.h:c.nb_size[level-1][1];
        dc.ew=c.nb_size[level][0];dc.eh=c.nb_size[level][1];
        move(l,c.nb_level[level][0].Get(),S,U);move(l,c.nb_level[level][1].Get(),S,U);
        c.dispatch(l,work,10+level,c.pso_nb_down.Get(),dc,false,(dc.ew+7)/8,(dc.eh+7)/8);order(l);
        move(l,c.nb_level[level][0].Get(),U,S);move(l,c.nb_level[level][1].Get(),U,S);
    }
    // The anchors and their weights, every 16 px (tables 13, 14) and, for the two-grid evidence, every 8 px (16, 17).
    const bool two_grid=g_two_grid.load(std::memory_order_relaxed);
    const auto grid=[&](unsigned step,unsigned ta,unsigned tw,ID3D12Resource* av,ID3D12Resource* ac,ID3D12Resource* wt,ID3D12Resource* wplane,const unsigned n[2]){
        Constants gc=mc;gc.frame_reset=step; // flow_shaders.hpp nb_grid
        const unsigned ax=(n[0]+7)/8,ay=(n[1]+7)/8;
        move(l,av,S,U);move(l,ac,S,U);
        c.dispatch(l,work,ta,c.pso_nb_anchor.Get(),gc,false,ax,ay);order(l);
        move(l,av,U,S);move(l,ac,U,S);
        move(l,wt,S,U);
        if(wplane)move(l,wplane,S,U);
        c.dispatch(l,work,tw,c.pso_nb_weight.Get(),gc,false,ax,ay);order(l);move(l,wt,U,S);if(wplane)move(l,wplane,U,S);
    };
    grid(16,13,14,c.nb_anchor_v.Get(),c.nb_anchor_c.Get(),c.nb_weight.Get(),nullptr,c.nb_anchors);
    if(two_grid)grid(8,16,17,c.nb8_anchor_v.Get(),c.nb8_anchor_c.Get(),c.nb8_weight.Get(),c.nb8_wplane.Get(),c.nb8_anchors);
    // flow_shaders.hpp nb_grid: 1 the two-grid evidence and the neighbours, 2 the withheld places' engine recovery.
    Constants ac=mc;ac.frame_reset=(two_grid?1u:0u)|(g_withheld_recovery.load(std::memory_order_relaxed)?2u:0u);
    // The pixels `measure` measured: every one, or the kept pixel of each block (flow_shaders.hpp sample_code, sample_size).
    if(mc.have_hist)c.dispatch(l,work,15,c.pso_nb_apply.Get(),ac,false,((mc.agree_min&0xffffu)+7)/8,((mc.agree_min>>16)+7)/8);
    else c.dispatch(l,work,15,c.pso_nb_apply.Get(),ac);
}
// VARIANT: motion/still-means-still (flow_shaders.hpp same_sums, same_tiles, same_view, same_still)
// `f.raster_jitter` is the sample this picture was really drawn with. The newest kept frame with that sample is the one
// to compare with; which frame that is needs no knowledge of the sequence. It must belong to the same unbroken run of
// measured pairs: a reset, a scene cut, another source, size or way of drawing, or one frame missed starts a new run,
// because what the tiles did in between is then not known.
struct SamePicture{Constants tiles{};bool on=false,compared=false;}; // compared: there is a frame to hold this one against
// Before the pair is measured: are the pictures the same, and does the view stand still? `measure` goes by both.
SamePicture record_same_sums(Context& c,ID3D12GraphicsCommandList* l,unsigned work,const Constants& mc,const Frame& f,ID3D12Resource* picture){
    auto& slot=*c.leases[work];
    const uint32_t space=same_space(f);
    int then=-1,last=-1;
    for(unsigned i=0;i<kSameFrames;++i){const auto& s=c.same[i];
        if(s.ready && s.frame==f.previous && s.generation==f.generation && s.space==space && s.source==f.source_generation)last=static_cast<int>(i);}
    if(last<0)c.same_from=f.frame;
    c.same_from=(std::max)({c.same_from,f.last_reset_frame,stats.total_cut_frame});
    if(last>=0 && c.same[last].frame<c.same_from)last=-1;
    for(unsigned i=0;last>=0 && i<kSameFrames;++i){const auto& s=c.same[i];
        if(s.ready && s.generation==f.generation && s.space==space && s.frame>=c.same_from && s.frame+kSameApart<=f.frame &&
           std::fabs(s.x-f.raster_jitter[0])<=1.f/2048.f && std::fabs(s.y-f.raster_jitter[1])<=1.f/2048.f && (then<0 || s.frame>c.same[then].frame))then=static_cast<int>(i);}
    while(static_cast<int>(c.same_next)==then || static_cast<int>(c.same_next)==last)c.same_next=(c.same_next+1)%kSameFrames;
    const unsigned now=c.same_next;c.same_next=(now+1)%kSameFrames;
    c.same[now].ready=false;slot.same_written=static_cast<int>(now); // until this recording is submitted
    c.same[now].pair=last>=0?c.same[last].pair+1:0;
    const unsigned bytes=c.same_w*c.same_h*kSameBytes;
    SamePicture out;out.on=true;out.compared=slot.same_compared=then>=0;
    auto& sc=out.tiles;
    sc=mc;sc.gw=c.same_w;sc.gh=c.same_h;sc.offset=now*bytes;sc.have_hist=then>=0?unsigned(c.same[now].pair-c.same[then].pair):0u;sc.frame_now=then>=0?unsigned(then)*bytes:0u;
    sc.agree_min=last>=0?1u:0u;sc.frame_reset=last>=0?unsigned(last)*bytes:0u; // flow_shaders.hpp same_linked, same_last
    c.srv(work,kSameTilesTable,1,c.total.Get(),DXGI_FORMAT_R32G32_FLOAT);c.srv(work,kSameTilesTable,3,c.mask.Get(),DXGI_FORMAT_R32_FLOAT);
    c.srv(work,kSameTilesTable,5,picture,DXGI_FORMAT_R8G8B8A8_UNORM);
    c.uav(work,kSameTilesTable,kUav+1,c.same_map.Get(),DXGI_FORMAT_R32_FLOAT);c.raw_uav(work,kSameTilesTable,kUav+2,c.same_sums.Get(),kSameFrames*bytes/4);
    c.srv(work,kSameStillTable,3,c.same_map.Get(),DXGI_FORMAT_R32_FLOAT);
    move(l,c.same_map.Get(),S,U);order(l); // an earlier recording wrote the words compared with
    c.dispatch(l,work,kSameTilesTable,c.pso_same_sums.Get(),sc,false,c.same_w,c.same_h);order(l);
    move(l,c.same_map.Get(),U,S);
    if(out.compared){
        Constants vc=sc;vc.mode=0;vc.have_hist=c.same_viewed && c.same_viewed==f.previous?1u:0u; // flow_shaders.hpp same_judged
        c.dispatch(l,work,kSameStillTable,c.pso_same_view.Get(),vc,false,1,1);order(l);
    }
    return out;
}
// After it: what the tiles did, and the tiles that stood still. The total field and its validity come and go as UAVs.
void record_same_picture(Context& c,ID3D12GraphicsCommandList* l,unsigned work,const Constants& mc,const SamePicture& same,ID3D12Resource* depth,ID3D12Resource* model){
    move(l,c.total.Get(),U,S);move(l,c.mask.Get(),U,S);move(l,c.same_map.Get(),S,U);
    c.dispatch(l,work,kSameTilesTable,c.pso_same_tiles.Get(),same.tiles,false,c.same_w,c.same_h);order(l);
    move(l,c.same_map.Get(),U,S);move(l,c.total.Get(),S,U);move(l,c.mask.Get(),S,U);
    if(!same.compared)return;
    c.srv(work,kSameStillTable,0,depth,DXGI_FORMAT_R32_FLOAT);c.srv(work,kSameStillTable,2,model,DXGI_FORMAT_R32G32_FLOAT);
    c.uav(work,kSameStillTable,kUav+0,c.total.Get(),DXGI_FORMAT_R32G32_FLOAT);c.uav(work,kSameStillTable,kUav+1,c.mask.Get(),DXGI_FORMAT_R32_FLOAT);
    Constants vc=same.tiles;vc.mode=1;
    c.dispatch(l,work,kSameStillTable,c.pso_same_view.Get(),vc,false,1,1);order(l);
    c.dispatch(l,work,kSameStillTable,c.pso_same_still.Get(),mc,false,c.same_w,c.same_h);order(l);
}
// VARIANT: motion/kept-pictures-return-when-the-gpu-is-done
// A kept picture is needed by a recording until that recording can no longer run. The strict proof is the game
// recording its list anew (Retired). A game that keeps many lists and comes back to each only after a long
// round held a picture per list all that time (the tester's DX12 run: 14 pictures of 40 MB where the pair being
// measured needs two). So a recording the graphics card has finished, handed over exactly once, gives its
// pictures back at once, and loses its permit in the same step: should the game run that same list again, the
// graphics card skips its measurement, so it can neither overwrite nor compare pictures that belong to others by
// then. A second hand-over is seen at the next recording (RecordingLease::Submissions); from then on, for the rest
// of the run, pictures wait for the strict proof as before.
std::atomic<bool> g_lists_run_again{false};
bool give_up(Context& c,const Lease& l){
    if(g_lists_run_again.load(std::memory_order_relaxed) || l.Submissions()!=1 || !l.Completed())return false;
    for(auto& s:c.leases){
        if(!s->lease.SameRecording(l))continue;
        if(!s->permit_word)return false;
        if(s->withdrawn)return true;
        *s->permit_word=0;std::atomic_thread_fence(std::memory_order_seq_cst);
        // Handed over again in between: that run may have read either value, so its pictures stay its own.
        if(l.Submissions()!=1 || !l.Completed()){*s->permit_word=1;return false;}
        return s->withdrawn=true;
    }
    return false;
}
bool free(Context& c,Image& i){
    i.uses.erase(std::remove_if(i.uses.begin(),i.uses.end(),[&c](const Lease& l){return l.Retired() || give_up(c,l);}),i.uses.end());
    return i.uses.empty();}
constexpr ULONGLONG kTrimAfterMs=5000; // a kept picture nobody needed for this long is given back
// VARIANT: flow/camera-alone-on-slow-chips
// With a camera the search only adds the motion of objects. A small built-in chip can spend more on that than on the
// game's own picture, so on chips where only the passes without wave operations run (NeedsAnyLanes: they had no search
// before) it is timed first, per picture size. Over kTooSlowMs on average the camera is used alone, but only once it
// has earned it: in kCameraRight pairs in which it says the picture moved, the pictures had to correct little of what
// could be judged. A wrong camera, one that stands still while the picture moves above all, never earns it (seen in
// DX11 on a UHD 770: the search had been covering for such a camera), and another scene has to earn it anew.
// It is the camera as the game gave it that has to be right: a pair on which the fit corrected the camera (M3, before
// the residual is taken) shows a camera that needed it, and counts against it. The trust ends with the scene, with a
// cut or reset, and when it fails a check: every kVerifyEvery frames the search runs for kVerifyFrames, and two such
// pairs in a row that needed correcting bring it back for good, until the camera has earned it again.
// Without a camera the search is the only motion there is and always runs.
constexpr unsigned kVerifyEvery=900,kVerifyFrames=4;
constexpr double kTooSlowMs=8.0;constexpr unsigned kTimedPairs=30,kCameraRight=20;
constexpr float kCameraMoved=0.5f,kCorrectedMost=0.25f;
constexpr float kJudgedLeast=0.05f; // below what a vote against a camera needs (0.20): smooth surfaces leave 13 to 17% judged beside a right camera
void weigh_camera_alone(Context& c,const Slot& s,const unsigned* counts,double ms,bool fit_corrected){
    if(!c.any_lanes || s.total)return;
    if(c.camera_alone){ // a pair of a check
        if(s.camera_source!=c.alone_source)return;
        uint64_t all=0;for(unsigned j=0;j<7;++j)all+=counts[j];
        const uint64_t moved=counts[0],told=moved+counts[2];
        const bool says=all && float(told)>=kJudgedLeast*float(all);
        if(!fit_corrected && !says)return;
        if(!fit_corrected && float(moved)<=kCorrectedMost*float(told)){c.verify_wrong=0;return;}
        if(++c.verify_wrong<2)return;
        c.camera_alone=false;c.camera_right=0;c.alone_frames=c.verify_left=c.verify_wrong=0;
        na::eventlog::Emit("flow_engine","the camera no longer moves as the picture does at %ux%u: the search runs again until it does",c.w,c.h);
        return;
    }
    if(!c.timed && ++c.timed_pairs>kTimedPairs/2){ // the first ones run while the chip is still waking up
        c.timed_ms+=ms;
        if(c.timed_pairs>=kTimedPairs+kTimedPairs/2){
            const double each=c.timed_ms/kTimedPairs;c.timed=true;c.slow=each>kTooSlowMs;
            na::eventlog::Emit("flow_engine","AMD search beside a camera at %ux%u costs %.1f ms on this chip: %s",c.w,c.h,each,
                c.slow?"too much, it is left out once the camera has been seen to move as the picture does":"it stays on");
        }
    }
    if(s.camera_source!=c.alone_source){c.alone_source=s.camera_source;c.camera_right=0;}
    uint64_t pixels=0;for(unsigned j=0;j<7;++j)pixels+=counts[j];
    const uint64_t corrected=counts[0],judged=corrected+counts[2];
    if(fit_corrected){c.camera_right=0;return;} // the camera as given was not right on this pair
    if(!pixels || float(judged)<kJudgedLeast*float(pixels))return; // the pair says nothing about the camera
    if(float(corrected)>kCorrectedMost*float(judged)){c.camera_right=0;return;}
    if(na::referee::CameraMovement(s.camera,c.w,c.h).camera_px<kCameraMoved)return; // still: right or not, it shows nothing
    if(++c.camera_right<kCameraRight || !c.slow)return;
    c.camera_alone=true;c.alone_frames=c.verify_left=c.verify_wrong=0;
    na::eventlog::Emit("flow_engine","the camera moved as the picture did in %u pairs at %ux%u: its motion is used alone from now on",c.camera_right,c.w,c.h);
}
// Log only: where one recording's card time went, step by step, from the marks Record left. Told every few seconds
// for each kind of recording (behind a camera or measured with none, on our search or fed the other engine's grid),
// so that a dear step is named by the card's own clock instead of guessed.
struct StageSums{double ms[kMarks+1]{};double whole=0;uint64_t pairs=0;};
StageSums g_stage[4];ULONGLONG g_stage_told=0; // under `mutex`, like stats
void note_stages(Context& c,const Slot& s,const UINT64* t){
    if(!s.marks || !c.frequency || t[1]<t[0])return;
    void* p=nullptr;D3D12_RANGE range{kMarkAt,kMarkAt+kMarkBytes};
    if(FAILED(s.readback->Map(0,&range,&p)) || !p)return;
    UINT64 m[kMarks]{};memcpy(m,static_cast<const uint8_t*>(p)+kMarkAt,sizeof m);
    D3D12_RANGE none{};s.readback->Unmap(0,&none);
    const double ms=1000.0/double(c.frequency);
    StageSums& a=g_stage[(s.total?1u:0u)|(s.marks_other_engine?2u:0u)];
    UINT64 last=t[0];
    for(unsigned k=0;k<kMarks;++k){
        if(!(s.marks & (1u<<k)) || m[k]<last || m[k]>t[1])continue; // a step that did not run, or a clock that went backwards
        a.ms[k]+=double(m[k]-last)*ms;last=m[k];}
    a.ms[kMarks]+=double(t[1]-last)*ms;a.whole+=double(t[1]-t[0])*ms;++a.pairs;
    const ULONGLONG now=GetTickCount64();
    if(now-g_stage_told<5000)return;
    g_stage_told=now;
    for(unsigned kind=0;kind<4;++kind){
        StageSums& g=g_stage[kind];
        if(!g.pairs)continue;
        char parts[512];int n=0;
        for(unsigned k=0;k<=kMarks && n<int(sizeof parts)-40;++k)
            n+=std::snprintf(parts+n,sizeof parts-size_t(n),"%s%s=%.3f",k?" ":"",kMarkNames[k],g.ms[k]/double(g.pairs));
        na::eventlog::Emit("motion_stage_split",
            "api=%s kind=%s engine=%s size=%ux%u pairs=%llu whole_ms=%.3f | ms_per_pair{%s} why=\"the card's own clock at the end of each step of the motion measurement, averaged over the pairs since the last line; rest = accepting the residual and its history behind a camera, the scene cut's state with none; a step that did not run counts 0\"",
            s.camera_lane==CameraLane::Dx11?"dx11":s.camera_lane==CameraLane::Dx12?"dx12":"offline",
            (kind&1u)?"measured_no_camera":"behind_camera",(kind&2u)?"other_engine_grid":"own_search",
            c.w,c.h,static_cast<unsigned long long>(g.pairs),g.whole/double(g.pairs),parts);
        g=StageSums{};}
}
// Log only: what `same_view` and `same_still` found, summed over the pairs since the last line. A line at fixed intervals of one
// pair each would show the same few samples of the jitter cycle for ever.
struct StillView{uint32_t pairs=0,still=0,least=~0u;uint64_t least_frame=0,cleared=0,tiles=0,differ=0,gone=0;};
StillView g_still_view;
void note_still_view(const Slot& s,uint32_t cleared,uint32_t tiles,const uint32_t (&word)[4]){ // word: flow_shaders.hpp SAME_VIEW ..
    stats.same_still=cleared;stats.same_tiles=tiles;++stats.same_pairs;
    auto& g=g_still_view;
    ++g.pairs;g.cleared+=cleared;g.tiles+=tiles;g.differ+=word[2];g.gone+=word[3];
    if(word[0]){++g.still;if(cleared<g.least){g.least=cleared;g.least_frame=s.frame;}}
    if(g.pairs<600 && stats.same_pairs!=1)return;
    na::eventlog::Emit("still_screen","api=%s frame=%llu pairs=%u view_still=%u tiles=%u | per_pair{still=%.0f differ=%.0f same_but_moved=%.0f} least_in_a_still_view=%d at_frame=%llu "
        "what=\"each part of the picture held against the frame with the same jitter sample; a part that is the same is handed to DLSS as standing still\"",
        s.camera_lane==CameraLane::Dx11?"dx11":s.camera_lane==CameraLane::Dx12?"dx12":"offline",static_cast<unsigned long long>(s.frame),
        g.pairs,g.still,tiles,double(g.cleared)/g.pairs,double(g.differ)/g.pairs,double(g.gone)/g.pairs,g.still?int(g.least):-1,static_cast<unsigned long long>(g.least_frame));
    g={};
}
PairLightLog g_pair_light;
void collect(Context& c){for(size_t index=0;index<c.leases.size();++index){auto& s=*c.leases[index];if((!s.pair && !s.probe) || !s.lease.Retired())continue;
    if(!s.submitted){s.pair=s.probe=false;c.jitter_probe.Discard(static_cast<uint32_t>(index));na::motion::gpu::FitResult drop;c.fit.Collect(static_cast<uint32_t>(index),&drop);continue;} // discarded commands never wrote telemetry
    if(s.probe){na::jitter::Source key;na::jitter::Evidence e;
        if(c.jitter_probe.Collect(static_cast<uint32_t>(index),key,e) && key==c.colour_jitter.Key() && e.frame>c.jitter_last_frame){
            c.jitter_last_frame=e.frame;auto& w=c.jitter_window;w.frame=e.frame;w.tested+=e.tested;
            w.unshifted+=e.unshifted;w.raster+=e.raster;w.opposite+=e.opposite;
            if(++c.jitter_window_frames>=60){
                if(c.colour_jitter.Observe(key,w))++stats.colour_jitter_changes;
                c.jitter_window={};c.jitter_window_frames=0;
            }
        }s.probe=false;
    }
    if(!s.pair)continue;
    if(s.grid_previous){
        D3D12_RANGE range{272,272+kGridBytes};void* data=nullptr;
        if(SUCCEEDED(s.readback->Map(0,&range,&data))){
            na::camera::scene::Evidence evidence{s.camera_source,s.frame,s.grid_previous,c.w,c.h,{}};
            memcpy(evidence.sites.data(),static_cast<const unsigned char*>(data)+272,kGridBytes);
            D3D12_RANGE none{};s.readback->Unmap(0,&none);
            na::camera::scene::Retired(s.camera_lane==CameraLane::Dx11).Publish(evidence);
        }
    }
    na::motion::gpu::FitResult r{};
    const bool fit_read=c.fit.Collect(static_cast<uint32_t>(index),&r);
    if(fit_read){++stats.fit_collected;
        memcpy(stats.fit_theta,r.theta,sizeof r.theta);stats.fit_e0=r.energy0;stats.fit_e=r.energy;stats.fit_n0=r.samples0;stats.fit_n=r.samples;stats.fit_last_accepted=r.accepted;
        if(r.accepted){++stats.fit_accepted;stats.fit_e0_sum+=r.energy0;stats.fit_e_sum+=r.energy;}
        if (r.accepted && s.coverage_fit.FollowsSample(r.correction, c.w, c.h)) {
            const unsigned lane = s.camera_lane == CameraLane::Dx12 ? 1u : 0u;
            auto& motion = na::referee::CoverageMotion(lane);
            if (motion.Current() == s.coverage_fit.trial &&
                c.coverage_history[lane].Observe(s.coverage_fit, s.camera_source, s.frame)) {
                if (s.coverage_fit.trial) motion.Reject(s.coverage_fit.trial);
                else {
                    // Diagnostic only. A suspect fit outside an experiment does
                    // not establish that any movement reached the player.
                    auto& last = c.last_motion_warning[lane];
                    if (!last || s.frame < last || s.frame - last >= 300) {
                        last = s.frame;
                        ++stats.jitter_fit_warnings;
                        na::eventlog::Emit("referee_camera_fit", "path=%s frame=%llu correction_follows_jitter=1 trial=none action=observe",
                                           lane ? "dx12" : "native11", static_cast<unsigned long long>(s.frame));
                    }
                }
            }
        }
        if (r.depth_veto || (r.depth_local_only && !s.fit_only)) {
            auto& count = r.depth_veto ? stats.fit_rejected_depth : stats.fit_depth_local_only;
            ++count;
            if (count <= 4 || count % 120 == 0)
                na::eventlog::Emit("referee_camera_fit",
                    "path=%s frame=%llu action=%s depth_votes{camera=%u alternative=%u regions=%u} rejected=%llu",
                    s.camera_lane == CameraLane::Dx12 ? "dx12" : "native11", static_cast<unsigned long long>(s.frame),
                    r.depth_veto ? "keep_projection" : "reject_sample_motion", r.depth_camera, r.depth_fit, r.depth_regions,
                    static_cast<unsigned long long>(count));
        }
        if(r.flow_accepted){++stats.fit_flow_passed;if(!r.accepted && !r.depth_veto)++stats.fit_rejected_image;}
        else if(r.samples>=256 && r.samples0>=256 && r.energy0>.05f && r.energy<.7f*r.energy0)++stats.fit_rejected_jitter; // plain test passed, quantised/jitter test refused
        stats.fit_e_alt=r.energy_alt;stats.fit_photo_tested=r.photo_tested;stats.fit_photo_better=r.photo_better;stats.fit_photo_worse=r.photo_worse;
        stats.fit_photo_regions=r.photo_regions;stats.fit_photo_good=r.photo_regions_good;stats.fit_photo_e_fit=r.photo_e_fit;stats.fit_photo_e_cam=r.photo_e_cam;}
    int repeat_changed=-1; // neither an unread counter nor disabled tracing means "no changes"
    const auto trace=[&](const unsigned* v){
        if(!settings::Get().motion_trace.load(std::memory_order_relaxed) && !na::diag::MotionTraceRequested(s.record_id))return;
        na::eventlog::Emit("motion_origin",
            "v=1 session=%llu pid=%lu id=%llu api=%s source=%llu pair=%llu/%llu size=%ux%u block=%ux%u path=%s checks=%u active=%u depth=%u delta=%.5f,%.5f "
            "fit=%s camera_votes=%u fit_votes=%u regions=%u far=%u edge_reject=%u edge_restore=%u accepted=%d repeat_run=%u repeat_changed=%d engine_block=%u fractions=%u",
            na::diag::MotionSession(),GetCurrentProcessId(),(unsigned long long)s.record_id,
            s.camera_lane==CameraLane::Dx11?"dx11":s.camera_lane==CameraLane::Dx12?"dx12":"offline",
            (unsigned long long)s.camera_source,(unsigned long long)s.previous,(unsigned long long)s.frame,
            c.w,c.h,unsigned(s.block_x),unsigned(s.block_y),s.total?"total":s.fit_only?"camera":"residual",
            s.requested,s.active,unsigned(s.depth_encoding),s.raster_dx,s.raster_dy,
            !fit_read?"none":r.depth_veto?"depth_veto":r.depth_local_only?"depth_local":r.accepted?"accepted":"rejected",
            r.depth_camera,r.depth_fit,r.depth_regions,v?v[7]:0,v?v[10]:0,v?v[11]:0,v?int(v[0]):-1,
            unsigned(s.repeat_recorded),repeat_changed,s.engine_block,s.fractions);
    };
    na::camera_trust::PairFacts facts;facts.camera=s.camera;facts.width=c.w;facts.height=c.h;
    if(s.screen){void* p=nullptr;D3D12_RANGE range{112,272}; // the screen fit of this pair (flow_shaders.hpp FIT_HEAD: the fit buffer's first words), far group then near group
        if(SUCCEEDED(s.readback->Map(0,&range,&p))){unsigned v[kFitHead],nv[kFitHead];float f[kFitHead],nf[kFitHead];memcpy(v,static_cast<const unsigned char*>(p)+112,sizeof v);memcpy(f,v,sizeof f);
            memcpy(nv,static_cast<const unsigned char*>(p)+112+kFitHead*4,sizeof nv);memcpy(nf,nv,sizeof nf);const bool split=nf[19]>0;
            const na::motion::screen::Params fp;
            // The far group's fit (or the one fit of every depth) for the Referee's vote on a dropped camera.
            for(unsigned k=0;k<na::motion::screen::kTerms;++k)facts.fit.theta[k]=f[k];
            facts.fit.nearness_limit=f[11];facts.fit.valid=v[12]!=0;facts.fit_not_one=((v[18]>>8)&1u)!=0;facts.split=split;
            ++stats.screen_pairs;
            // Why a pair has no model, in the order the fit decides it.
            if(split)++stats.screen_split;if(split && nv[12])++stats.screen_near_valid;
            if(v[12] || (split && nv[12]))++stats.screen_valid;else if(f[13]<fp.min_samples)++stats.screen_few;else if(v[16])++stats.screen_unsolved;else ++stats.screen_disagree;
            if(s.frame>=stats.screen_frame){stats.screen_frame=s.frame;memcpy(stats.screen_theta,f,sizeof stats.screen_theta);stats.screen_nearness_limit=f[11];
                stats.screen_last_valid=v[12]!=0;stats.screen_samples=f[13];stats.screen_agree=f[14];stats.screen_energy=f[15];stats.screen_last_unsolved=v[16]!=0;stats.screen_steps=v[17]&255u;
                stats.screen_split_nearness=nf[19];memcpy(stats.screen_near_theta,nf,sizeof stats.screen_near_theta);stats.screen_near_last_valid=split && nv[12]!=0;
                stats.screen_near_samples=nf[13];stats.screen_near_agree=nf[14];stats.screen_near_energy=nf[15];stats.screen_near_steps=nv[17]&255u;
                // flow_shaders.hpp word 18 above its low byte: what the picture's regions said about each group's fit.
                stats.screen_not_one=(v[18]>>8)&1u;stats.screen_tiles_out=(v[18]>>9)&2047u;stats.screen_tiles_speak=v[18]>>20;
                stats.screen_near_not_one=(nv[18]>>8)&1u;stats.screen_near_tiles_out=(nv[18]>>9)&2047u;stats.screen_near_tiles_speak=nv[18]>>20;
                // flow_shaders.hpp word 17 above its low byte: tiles whose vectors contradicted the fit and whose pictures did not confirm it.
                stats.screen_tiles_unconfirmed=v[17]>>8;stats.screen_near_tiles_unconfirmed=split?nv[17]>>8:0u;}
            stats.screen_unconfirmed_sum+=(v[17]>>8)+(split?nv[17]>>8:0u);
            if((v[18]>>8)&1u || (split && ((nv[18]>>8)&1u)))++stats.screen_pairs_not_one;
            D3D12_RANGE none{};s.readback->Unmap(0,&none);}}
    if(s.candidates){void* p=nullptr;D3D12_RANGE range{64,112}; // the frame candidates of this pair (flow_shaders.hpp kCandidateShader, u2)
        if(SUCCEEDED(s.readback->Map(0,&range,&p))){unsigned v[12];memcpy(v,static_cast<const unsigned char*>(p)+64,sizeof v);
            if(s.repeat_recorded && s.repeat_trace) repeat_changed=int(v[10]);
            ++stats.cand_pairs;if(v[8])++stats.cand_pairs_changed;stats.cand_changed+=v[8];stats.cand_offered+=v[9];stats.cand_settled+=v[11];
            if(s.frame>=stats.cand_frame){stats.cand_frame=s.frame;memcpy(stats.cand_top,v,sizeof stats.cand_top);stats.cand_last_changed=v[8];stats.cand_last_offered=v[9];stats.cand_last_settled=v[11];}
            D3D12_RANGE none{};s.readback->Unmap(0,&none);}}
    if(s.fit_only||s.total)trace(nullptr);
    if(!s.fit_only){void* p=nullptr;D3D12_RANGE range{0,s.same_compared || !s.total?kReadback:64};
        if(SUCCEEDED(s.readback->Map(0,&range,&p))){const auto* b=static_cast<const unsigned char*>(p);const auto* v=reinterpret_cast<const unsigned*>(b);
            na::camera_trust::Observe(s.camera_lane, s.camera_source, s.frame, s.total, v, &facts);
            if(s.total){for(unsigned j=0;j<8;++j)stats.total_sum[j]+=v[j];++stats.total_sum_pairs;
                if(s.neighbour){stats.neighbour_moved+=v[9];stats.neighbour_last_moved=v[9];s.neighbour=false;}
                if(s.same_compared){s.same_compared=false;uint32_t view[4];memcpy(view,b+kSameAt,sizeof view);note_still_view(s,v[10],v[11],view);}
                if(v[8]){++stats.total_cuts;if(s.frame>stats.total_cut_frame)stats.total_cut_frame=s.frame;}} // a scene cut, learned here with no wait
            else {for(unsigned j=0;j<7;++j)stats.sum[j]+=v[j];stats.sum_plain+=v[9];++stats.sum_pairs;
                if(s.active & settings::Settings::kFarLayers)++stats.far_pairs;
                if(s.active & settings::Settings::kDepthEdges)++stats.edge_pairs;
                {float f[2];uint32_t places;memcpy(f,b+kPairAt,sizeof f);memcpy(&places,b+kPairAt+8,4);
                    g_pair_light.Note(s.camera_lane==CameraLane::Dx11?"own_program/dx11":"own_program/dx12",f[0],f[1],places,GatesFor(stats.loosen).texture_min);}
                stats.far_separated+=v[7];stats.edge_rejected+=v[10];stats.edge_restored+=v[11];
                trace(v);
            }
            if(s.frame<stats.sample_frame){D3D12_RANGE none0{};s.readback->Unmap(0,&none0);s.pair=false;continue;}
            if(s.total){ // the last sample in the menu's terms: measured, nothing known, following the screen's motion
                stats.accepted=v[0]+v[7];stats.rejected_invalid=v[1]+v[6];stats.rejected_small=stats.rejected_cost=stats.rejected_flicker=0;stats.rejected_offscreen=v[4];stats.rejected_image=v[2]+v[3]+v[5]; // 3: follows its region; 6: told nothing, the picture's regions contradict the fit
                stats.total=0;for(unsigned j=0;j<8;++j)stats.total+=v[j];}
            else {stats.accepted=v[0];stats.rejected_invalid=v[1];stats.rejected_small=v[2];stats.rejected_cost=v[3];stats.rejected_offscreen=v[4];stats.rejected_image=v[5];stats.rejected_flicker=v[6];
                stats.total=0;for(unsigned j=0;j<7;++j)stats.total+=v[j];}
            stats.sample_frame=s.frame;sample_tick=GetTickCount64();++stats.samples;
            if(s.timestamps && c.frequency){UINT64 t[2]{};memcpy(t,b+48,16);stats.ms=t[1]>=t[0]?double(t[1]-t[0])*1000.0/double(c.frequency):0;
                weigh_camera_alone(c,s,v,stats.ms,fit_read && r.accepted);note_stages(c,s,t);}
            D3D12_RANGE none{};s.readback->Unmap(0,&none);}}
    s.pair=false;
}}
// Each recording slot owns a heap for the life of its context. These views
// name only that context's fixed scratch resources, never the rotating image
// pool, the depth, the engine's current grid, or a resizable output.
// Table 1 is shared between measured and residual motion: only their three
// identical bindings belong here. Optional programs have optional resources.
void fixed_views(Context& c,unsigned slot){
    constexpr auto f=DXGI_FORMAT_R32_FLOAT, rg=DXGI_FORMAT_R32G32_FLOAT;
    constexpr auto rgba=DXGI_FORMAT_R32G32B32A32_FLOAT, xy=DXGI_FORMAT_R16G16_SINT;
    c.srv(slot,1,1,c.raw.Get(),rg);
    c.srv(slot,1,4,c.engine.SceneChange(),DXGI_FORMAT_R32_UINT);
    c.uav(slot,1,kUav+1,c.mask.Get(),f);
    c.srv(slot,2,4,c.engine.SceneChange(),DXGI_FORMAT_R32_UINT);
    c.raw_uav(slot,2,kUav+2,c.cut_state.Get(),4);
    c.raw_uav(slot,3,kUav+2,c.cut_state.Get(),4);
    if(c.pso_refine_tiles){
        const unsigned words=c.ask_bytes/4;
        for(unsigned table:{kRefineAskTable,kRefineTable,kRefineJoinTable,kRefineSettleTable}){
            c.srv(slot,table,1,c.raw.Get(),rg);
            if(table==kRefineAskTable)c.raw_uav(slot,table,kUav+2,c.asked.Get(),words,kAskRefine*words);
            else c.raw_srv(slot,table,8,c.asked.Get(),words,kAskRefine*words);
            c.srv(slot,table,2,c.residual.Get(),rg);c.srv(slot,table,3,c.valid.Get(),f);
        }
        c.uav(slot,kRefineAskTable,kUav+3,c.refine_tiles.Get(),rgba);c.uav(slot,kRefineAskTable,kUav,c.refine_joined.Get(),rgba);
        c.uav(slot,kRefineTable,kUav+3,c.refine_tiles.Get(),rgba);c.uav(slot,kRefineTable,kUav,c.refine_detail.Get(),rgba);
        c.srv(slot,kRefineJoinTable,11,c.refine_tiles.Get(),rgba);c.srv(slot,kRefineJoinTable,7,c.refine_detail.Get(),rgba);
        c.uav(slot,kRefineJoinTable,kUav+3,c.refine_joined.Get(),rgba);c.uav(slot,kRefineJoinTable,kUav,c.refine_slope.Get(),rgba);
        c.srv(slot,kRefineSettleTable,11,c.refine_joined.Get(),rgba);c.srv(slot,kRefineSettleTable,7,c.refine_detail.Get(),rgba);
        c.srv(slot,kRefineSettleTable,9,c.refine_slope.Get(),rgba);c.uav(slot,kRefineSettleTable,kUav+3,c.refine_tiles.Get(),rgba);
        if(c.pso_refine_hand){
            c.srv(slot,kRefineHandAskTable,11,c.refine_tiles.Get(),rgba);c.raw_uav(slot,kRefineHandAskTable,kUav+2,c.asked.Get(),words,kAskHand*words);
            c.srv(slot,kRefineHandTable,1,c.raw.Get(),rg);c.srv(slot,kRefineHandTable,3,c.valid.Get(),f);c.srv(slot,kRefineHandTable,11,c.refine_tiles.Get(),rgba);
            c.raw_srv(slot,kRefineHandTable,8,c.asked.Get(),words,kAskHand*words);c.uav(slot,kRefineHandTable,kUav+0,c.residual.Get(),rg);
        }
    }
    if(c.pso_cand_apply){
        c.raw_srv(slot,4,3,c.asked.Get(),c.ask_bytes/4,kAskApply*(c.ask_bytes/4));
        c.raw_uav(slot,kAskTable,kUav,c.asked.Get(),c.ask_bytes/4,kAskApply*(c.ask_bytes/4));
        c.uav(slot,kAskTable,kUav+1,c.grid.Get(),xy);
        c.raw_uav(slot,kAskTable,kUav+2,c.top.Get(),20);
        c.raw_uav(slot,kSettleTable,kUav,c.asked.Get(),c.ask_bytes/4,kAskSettle*(c.ask_bytes/4));
        c.raw_srv(slot,kSettleTable,3,c.asked.Get(),c.ask_bytes/4,kAskSettle*(c.ask_bytes/4));
        c.uav(slot,4,kUav,c.votes.Get(),DXGI_FORMAT_R32_UINT);
        c.uav(slot,4,kUav+1,c.grid.Get(),xy);
        c.raw_uav(slot,4,kUav+2,c.top.Get(),20);
        c.uav(slot,4,kUav+3,c.evidence.Get(),DXGI_FORMAT_R32_UINT);
        c.srv(slot,kSettleTable,2,c.grid.Get(),xy);
        c.uav(slot,kSettleTable,kUav+3,c.evidence.Get(),DXGI_FORMAT_R32_UINT);
        c.uav(slot,kSettleTable,kUav+1,c.settled.Get(),xy);
        c.raw_uav(slot,kSettleTable,kUav+2,c.top.Get(),20);
        if(c.pso_cand_engine_in){
            c.uav(slot,8,kUav+1,c.engine_whole.Get(),xy);
            c.srv(slot,9,1,c.engine_whole.Get(),xy);
            c.srv(slot,9,2,c.settled.Get(),xy);
        }
    }
    if(c.pso_fit_solve){
        c.srv(slot,5,1,c.raw.Get(),rg);
        c.srv(slot,5,3,c.expanded.Get(),f);
        c.srv(slot,5,4,c.engine.SceneChange(),DXGI_FORMAT_R32_UINT);
        c.uav(slot,5,kUav,c.fit_grid.Get(),rgba);
        for(unsigned table:{6u,7u}){
            c.srv(slot,table,7,c.fit_grid.Get(),rgba);
            c.raw_uav(slot,table,kUav+2,c.fit_state.Get(),c.fit_words);
        }
        c.uav(slot,7,kUav,c.fit_model.Get(),rg);
    }
    if(!c.pso_nb_apply)return;
    for(unsigned level=0;level<3;++level)for(unsigned i=0;i<2;++i){
        if(level)c.srv(slot,10+level,5+i,c.nb_level[level-1][i].Get(),f);
        c.uav(slot,10+level,kUav+i,c.nb_level[level][i].Get(),f);
    }
    const auto grid=[&](unsigned table,ID3D12Resource* v,ID3D12Resource* a,ID3D12Resource* weight){
        c.srv(slot,table,5,c.nb_level[0][0].Get(),f);c.srv(slot,table,6,c.nb_level[0][1].Get(),f);
        c.srv(slot,table,0,c.nb_level[2][0].Get(),f);c.srv(slot,table,2,c.nb_level[2][1].Get(),f);
        c.srv(slot,table,7,c.nb_aux.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT);
        c.srv(slot,table,1,c.raw.Get(),rg);
        c.uav(slot,table,kUav,v,rgba);c.uav(slot,table,kUav+3,a,rgba);
        c.srv(slot,table+1,7,v,rgba);c.srv(slot,table+1,5,a,rgba);
        c.uav(slot,table+1,kUav,weight,rgba);
    };
    grid(13,c.nb_anchor_v.Get(),c.nb_anchor_c.Get(),c.nb_weight.Get());
    grid(16,c.nb8_anchor_v.Get(),c.nb8_anchor_c.Get(),c.nb8_weight.Get());
    c.uav(slot,17,kUav+1,c.nb8_wplane.Get(),f);
    c.srv(slot,15,7,c.nb_aux.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT);
    c.srv(slot,15,5,c.nb_level[0][0].Get(),f);c.srv(slot,15,6,c.nb_level[0][1].Get(),f);
    c.srv(slot,15,0,c.nb_weight.Get(),rgba);c.srv(slot,15,1,c.raw.Get(),rg);
    c.srv(slot,15,2,c.nb8_weight.Get(),rgba);c.srv(slot,15,3,c.nb8_wplane.Get(),f);
    c.uav(slot,15,kUav,c.total.Get(),rg);c.uav(slot,15,kUav+1,c.mask.Get(),f);
}
bool prepare_slot(Context& c,unsigned index){
    auto& slot=*c.leases[index];
    if(slot.heap)return true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,kTables*kTable+kWithheld,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if(FAILED(c.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&slot.heap))) ||
       !c.buffer(kReadback,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,slot.readback)){slot.heap.Reset();return false;}
    D3D12_QUERY_HEAP_DESC qd{};qd.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;qd.Count=2+kMarks;
    c.device->CreateQueryHeap(&qd,IID_PPV_ARGS(&slot.timestamps));
    // Null views and the default counter binding are immutable for this slot.
    // Record writes the remaining dynamic views before dispatch.
    for(unsigned table=0;table<kTables;++table)c.defaults(index,table);
    fixed_views(c,index);
    // The permit. Without it this recording's pictures wait for the strict proof (give_up).
    if(!c.withheld_views){
        D3D12_DESCRIPTOR_HEAP_DESC wd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,kWithheld,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        if(FAILED(c.device->CreateDescriptorHeap(&wd,IID_PPV_ARGS(&c.withheld_views))))return true;
    }
    for(unsigned i=0;i<kWithheld;++i){
        auto* r=c.withheld(i);D3D12_UNORDERED_ACCESS_VIEW_DESC d{};d.Format=r->GetDesc().Format;d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        auto a=c.withheld_views->GetCPUDescriptorHandleForHeapStart();a.ptr+=SIZE_T(i)*c.stride;
        c.device->CreateUnorderedAccessView(r,nullptr,&d,a);c.device->CreateUnorderedAccessView(r,nullptr,&d,c.cpu(index,kTables,i));
    }
    void* word=nullptr;const D3D12_RANGE none{};
    if(c.buffer(8,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ,slot.permit) && SUCCEEDED(slot.permit->Map(0,&none,&word)))
        slot.permit_word=static_cast<volatile uint64_t*>(word);
    return true;
}
// The span of a recording that touches kept pictures: it runs only while the recording holds its permit. A repeat
// without one leaves this pair's answers empty (nothing measured: the camera's motion is used) instead of the
// answers of whichever frame ran last. The game's own predication is put back as it was.
struct MayRun {
    Context& c;Slot& slot;unsigned index;ID3D12GraphicsCommandList* l;bool answers=false;
    ID3D12Resource* buffer=nullptr;UINT64 offset=0;D3D12_PREDICATION_OP op=D3D12_PREDICATION_OP_EQUAL_ZERO;
    MayRun(Context& context,unsigned i,ID3D12GraphicsCommandList* list):c(context),slot(*context.leases[i]),index(i),l(list){
        if(!slot.permit_word)return;
        if(!na::observe::ListPredication(l,&buffer,&offset,&op))buffer=nullptr;
        l->SetPredication(slot.permit.Get(),0,D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    ~MayRun(){
        if(!slot.permit_word)return;
        if(answers){
            l->SetPredication(slot.permit.Get(),0,D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
            ID3D12DescriptorHeap* heaps[]{slot.heap.Get()};l->SetDescriptorHeaps(1,heaps);
            D3D12_RESOURCE_BARRIER b[kWithheld];const float zero[4]{};
            for(unsigned i=0;i<kWithheld;++i)b[i]=tr(c.withheld(i),S,U);
            l->ResourceBarrier(kWithheld,b);
            for(unsigned i=0;i<kWithheld;++i){
                auto g=c.gpu(index,kTables);g.ptr+=UINT64(i)*c.stride;auto a=c.withheld_views->GetCPUDescriptorHandleForHeapStart();a.ptr+=SIZE_T(i)*c.stride;
                l->ClearUnorderedAccessViewFloat(g,a,c.withheld(i),zero,0,nullptr);b[i]=tr(c.withheld(i),U,S);}
            l->ResourceBarrier(kWithheld,b);
        }
        l->SetPredication(buffer,offset,op);
    }
    MayRun(const MayRun&)=delete;MayRun& operator=(const MayRun&)=delete;
};
}
static std::atomic<bool> g_keep_bindings{true};
void SetKeepBindings(bool on){g_keep_bindings.store(on,std::memory_order_relaxed);}
// WHY log, under `mutex`: whether the motion passes found their descriptor heaps or had to create them on the game's thread.
static void SayBindings(const Ticket& t){
    if(t.frame.camera_lane==CameraLane::None)return;
    struct Count{uint32_t recordings=0,made=0,windows=0;};
    static Count counts[2];
    auto& n=counts[t.frame.camera_lane==CameraLane::Dx12?1:0];
    n.made+=t.bindings_made;
    if(++n.recordings<600)return;
    const bool kept=g_keep_bindings.load(std::memory_order_relaxed);
    if(n.windows<2 || n.windows%30==0)
        na::eventlog::Emit("motion_bindings","api=%s kept=%d recordings=%u made=%u why=\"%s\"",t.frame.camera_lane==CameraLane::Dx12?"dx12":"dx11",
            kept?1:0,n.recordings,n.made,
            !kept?"switched off ([diagnostics] keep_motion_bindings=0): the motion passes' binding tables are made anew every time"
            :n.made?"the motion passes' binding tables are kept and used again; these were the first ones of their slots"
                   :"the motion passes' binding tables are kept and used again; none had to be made");
    ++n.windows;n.recordings=n.made=0;
}
// A pass's own descriptor heap, kept in the slot. `&heap` would not do: WRL empties a ComPtr whose operator& is
// taken as a ComPtr*, so the pass would find none and create one on every frame (about 0.35 ms each, most of it waiting).
static ComPtr<ID3D12DescriptorHeap>* pass_heap(ComPtr<ID3D12DescriptorHeap>& heap,Ticket& t){
    if(!g_keep_bindings.load(std::memory_order_relaxed))heap.Reset();
    if(!heap)++t.bindings_made;
    return std::addressof(heap);
}
// On the thread that built `c`, before anyone else has it: the first use of each recording slot makes its descriptor heaps
// and buffers, in this file and inside the passes. Each slot is used once here, on a list that is closed and thrown away,
// so nothing runs on the card and nothing is measured; the game's first pictures at this size then find it all there
// (2026-12-29: 17 to 20 ms of one picture on DX12 at the first visit to a level). What cannot be made is made later, as before.
static void made_ahead(Context& c){
    if(na::memory_watch::Tight())return;
    ComPtr<ID3D12CommandAllocator> alloc;ComPtr<ID3D12GraphicsCommandList> list;
    const auto type=c.queue->GetDesc().Type;
    if(FAILED(c.device->CreateCommandAllocator(type,IID_PPV_ARGS(&alloc))) ||
       FAILED(c.device->CreateCommandList(0,type,alloc.Get(),nullptr,IID_PPV_ARGS(&list))))return;
    while(c.images.size()<ahead_images){
        auto image=std::make_unique<Image>();
        if(!c.allocate_image(*image))break;
        c.images.push_back(std::move(image));
    }
    auto* l=list.Get();
    auto &now=*c.images[0],&before=*c.images[1];
    const na::motion::gpu::FitBasis basis{};const float none[2]{};
    for(unsigned i=0;i<ahead_slots;++i){
        c.leases.push_back(std::make_unique<Slot>());
        if(!prepare_slot(c,i))break;
        auto& slot=*c.leases[i];
        const na::jitter::Source key{1,c.w,c.h,static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM)};
        c.jitter_probe.Record(l,i,now.raw_color.Get(),before.raw_color.Get(),key,1,{1.f,0.f},{});
        c.jitter_probe.Discard(i);
        if(g_keep_bindings.load(std::memory_order_relaxed)){
            c.engine.Record(l,now.tex.Get(),before.tex.Get(),0,std::addressof(slot.engine_heap),true,nullptr,now.scene.Get());
            na::nvof::ExpandParams ep;ep.depth=c.mask.Get();ep.validity_out=c.expanded.Get();
            c.expand.DispatchDepthAware(l,c.engine.Grid(),8,ep,c.raw.Get(),c.w,c.h,0,std::addressof(slot.expand_heap));
            na::motion::gpu::Inputs in;in.tier2_valid_flag=true;
            c.derive.DispatchDeriveResidual(l,c.raw.Get(),c.mask.Get(),in,none,c.residual.Get(),c.valid.Get(),c.w,c.h,0,c.expanded.Get(),std::addressof(slot.derive_heap));
        }
        if(c.fit.Ready())c.fit.Record(l,i,c.mask.Get(),c.raw.Get(),c.expanded.Get(),basis,none,1.f,c.w,c.h,nullptr);
        na::motion::gpu::FitResult drop;c.fit.Collect(i,&drop); // never ran: no result
    }
    list->Close();
    c.note_vram("measured motion at this picture size (kept pictures and the measuring textures)");
}
Ticket Record(ID3D12GraphicsCommandList* l,ID3D12CommandQueue* queue,ID3D12Resource* color,ID3D12Resource* depth,
              const na::motion::gpu::Inputs& camera,const Frame& f,Tier3& out){
    na::recordings::Maintain(); // nonblocking retirement collection, before our lock
    const na::diag::crumbs::Scope crumb(l,"NeuralAlias motion measurement");
    std::lock_guard<std::mutex> lock(mutex);out={};
    ++stats.attempts;
    if(!l || !queue || !color || !depth || !na::ffx_flow::Built()){++stats.unavailable;reason("AMD compute shaders unavailable or invalid frame");return {};}
    ComPtr<ID3D12Device> device;if(FAILED(l->GetDevice(IID_PPV_ARGS(&device))))return {};
    auto d=color->GetDesc();const unsigned w=static_cast<unsigned>(d.Width),h=d.Height;
    if(current && (current->device.Get()!=device.Get() || current->queue.Get()!=queue)){current.reset();cached.clear();failed_sizes.clear();}
    if(!current || current->w!=w || current->h!=h){
        // Another size: the context kept for it (its last picture pairs only with the frame it names), else a new one.
        std::shared_ptr<Context> next;
        for(auto it=cached.begin();it!=cached.end();++it)if((*it)->device.Get()==device.Get() && (*it)->queue.Get()==queue && (*it)->w==w && (*it)->h==h){next=*it;cached.erase(it);break;}
        if(next)++stats.context_swaps;
        else{
            reason("AMD working resources unavailable; camera motion used");
            // One that failed is made again beside the game (Warm), never here: each try would hold the game's thread.
            if(failed_size(w,h)){++stats.unavailable;return {};}
            const uint64_t began=GetTickCount64();
            next=std::make_shared<Context>();const bool built=build(*next,device.Get(),queue,w,h);
            na::eventlog::Emit("first_setup","motion working set %ux%u %s in %llu ms ON THE GAME'S THREAD (not warmed first)",w,h,built?"built":"FAILED to build",
                               static_cast<unsigned long long>(GetTickCount64()-began));
            if(!built){size_failed(w,h);return {};}
            ++stats.resets;
        }
        if(current){cached.push_back(std::move(current));if(cached.size()>kCachedContexts)cached.erase(cached.begin());}
        current=std::move(next);
    }
    auto c=current;
    {const ULONGLONG now=GetTickCount64();c->used_ms=now;drop_unused_locked(now);}
    if(c->camera_alone && (f.source_generation!=c->alone_source || f.reset)){c->camera_alone=false;c->camera_right=0;c->alone_frames=c->verify_left=c->verify_wrong=0;} // another scene, a cut or a reset: it has to earn it anew
    if(!f.total && c->camera_alone){
        if(!c->verify_left && ++c->alone_frames>=kVerifyEvery){c->alone_frames=0;c->verify_left=kVerifyFrames;} // a check is due
        if(!c->verify_left){collect(*c);++stats.unavailable;reason("AMD flow costs too much on this chip beside a camera; camera motion used");return {};}
        --c->verify_left;
    }
    if(f.total && (!c->pso_measure || !c->pso_cut_state || !c->pso_cut_show)){++stats.unavailable;reason("Measured motion: its GPU programs did not build on this device");return {};}
    const na::jitter::Source colour_key{f.source_generation,w,h,static_cast<uint32_t>(d.Format)};
    if(!(colour_key==c->colour_jitter.Key())){
        c->colour_jitter.Bind(colour_key);c->jitter_window={};c->jitter_window_frames=0;c->jitter_last_frame=0;
    }
    collect(*c);
    const na::jitter::Sample raster{f.raster_sample?f.raster_jitter[0]:f.jitter[0],f.raster_sample?f.raster_jitter[1]:f.jitter[1]};
    // An old cached verdict about the matrix writer is not evidence against actual
    // viewport writes in this recording. Stabilise those real samples immediately.
    const auto encode=f.raster_confirmed?raster:c->colour_jitter.Resolve(raster);
    const auto convention=f.raster_confirmed?na::jitter::Convention::Raster:c->colour_jitter.Get();
    c->raster_confirmed=f.raster_confirmed;
    stats.colour_jitter_convention=static_cast<uint32_t>(convention);stats.colour_jitter_epoch=c->colour_jitter.Epoch();
    // Retain context through every submission/replay or discard of this exact recording.
    auto lease=na::recordings::RetainRecording(l,c);if(!lease){++stats.unavailable;reason("AMD flow recording lifetime unavailable; camera motion used");return {};}
    for(const auto& s:c->leases)if(!s->lease.Retired() && s->lease.SameRecording(lease)){
        ++stats.busy;reason("AMD flow already belongs to this executable recording; camera motion used");return {};}
    if(!g_lists_run_again.load(std::memory_order_relaxed))for(const auto& s:c->leases)if(s->lease && !s->lease.Retired() && s->lease.Submissions()>1){
        // The game ran a recording a second time. Its permit kept it off the pictures given back early; a run that still held one wrote the same picture again.
        g_lists_run_again.store(true,std::memory_order_relaxed);c->last=-1;++stats.lists_run_again;
        na::eventlog::Emit("motion_pictures","the game handed the same recorded list to the graphics card %u times: kept pictures now wait until each list is recorded anew (as before), and the pair in progress starts again",s->lease.Submissions());
        break;}
    const auto in_use=[](const Slot& s){return (s.lease && !s.lease.Retired()) || (s.after && !s.after.Retired());};
    unsigned work=0;while(work<c->leases.size() && in_use(*c->leases[work]))++work;
    if(work==c->leases.size())c->leases.push_back(std::make_unique<Slot>());
    auto& slot=*c->leases[work];if(!prepare_slot(*c,work)){++stats.unavailable;reason("AMD recording descriptor allocation failed; camera motion used");return {};}
    {uint32_t busy=1;for(unsigned j=0;j<c->images.size();++j)if(static_cast<int>(j)==c->last || !free(*c,*c->images[j]))++busy; // +1: the one this recording takes
     if(busy>stats.images_busy_peak)stats.images_busy_peak=busy;}
    // A free picture that still has its textures first; then a place whose textures were given back; then a new place.
    int image=-1,empty=-1;unsigned spare=0,held=0;int spare_at=-1;
    for(unsigned j=0;j<c->images.size();++j){auto& i=*c->images[j];if(i.tex)++held;
        if(static_cast<int>(j)==c->last || !free(*c,i))continue;
        if(!i.tex){if(empty<0)empty=static_cast<int>(j);}
        else if(image<0)image=static_cast<int>(j);
        else{++spare;spare_at=static_cast<int>(j);}}
    if(image<0){
        if(empty<0){c->images.push_back(std::make_unique<Image>());empty=static_cast<int>(c->images.size())-1;}
        if(!c->allocate_image(*c->images[empty])){++stats.unavailable;reason("AMD history image allocation failed; camera motion used");return {};}
        image=empty;++held;
        if(c->gave_back_at && GetTickCount64()-c->gave_back_at<10000)c->keep_images=(std::max)(c->keep_images,held);
        c->note_vram("measured motion needed one more kept picture");}
    // Giving back: a picture beyond the one just taken that has been free at every recording for kTrimAfterMs is
    // not needed at this pace. Its textures are released on a thread of their own (never on the frame); the
    // place stays, so the numbers tickets carry keep their meaning. One at a time, never under the first few.
    {const ULONGLONG now=GetTickCount64();
     if(!spare || held<=warm_images || held<=c->keep_images)c->spare_since=0;
     else if(!c->spare_since)c->spare_since=now;
     else if(now-c->spare_since>(na::memory_watch::Tight()?kDropWhenTightMs:kTrimAfterMs)){
        auto& i=*c->images[spare_at];
        std::thread([a=std::move(i.tex),b=std::move(i.raw_color),s=std::move(i.scene),y=std::exchange(i.luma,{})]() mutable {a.Reset();b.Reset();s.Reset();for(auto& level:y)level.Reset();}).detach();
        i.tex.Reset();i.raw_color.Reset();i.scene.Reset();i.uses.clear();i.producer={};i.frame=0;i.has_scene=i.has_luma=false;
        --held;++stats.images_given_back;c->spare_since=c->gave_back_at=now;
        c->note_vram("a kept picture measured motion had not needed for a while was given back");}}
    slot.coverage_fit = {};
    slot.grid_previous=0; slot.camera_lane = f.camera_lane; slot.camera_source = f.source_generation; slot.camera = f.camera;
    slot.requested=settings::Get().motion_checks.load(std::memory_order_relaxed);
    slot.repeat_recorded=slot.repeat_trace=false;
    slot.engine_block=f.engine_grid ? f.engine_block : 0;
    slot.fractions=0;
    slot.active=0;slot.previous=f.previous;slot.block_x=f.block_x;slot.block_y=f.block_y;
    slot.depth_encoding=0;slot.raster_dx=slot.raster_dy=0;
    slot.lease=lease;slot.after={};slot.pair=slot.probe=false;slot.submitted=false;slot.fit_only=!f.residual && !f.total;slot.total=f.total;slot.cut_seed=false;slot.candidates=false;slot.screen=false;slot.hist_written=-1;slot.same_written=-1;slot.same_compared=false;slot.frame=f.frame;auto& im=*c->images[image];im.uses.push_back(lease);im.producer=lease;
    im.has_scene=im.has_luma=false;
    slot.color_input=color;slot.depth_input=depth;
    stats.recording_slots=static_cast<uint32_t>(c->leases.size());stats.image_slots=held;
    stats.stabilized_format=static_cast<uint32_t>(c->image_format);
    const int previous=c->last;
    const na::jitter::PictureSample sample_now{f.raster_confirmed,raster};
    const auto sample_of=[](const Image& i){return na::jitter::PictureSample{i.raster_confirmed,{i.raster_jitter[0],i.raster_jitter[1]}};};
    // Why there is no pair, in the order the conditions are tested (Ticket::no_pair).
    const auto no_pair=static_cast<uint8_t>(f.reset?1:previous<0?2:(c->images[previous]->frame!=f.previous || !f.previous)?3:c->images[previous]->generation!=f.generation?4:
        c->images[previous]->colour_epoch!=c->colour_jitter.Epoch()?5:!na::jitter::Comparable(sample_of(*c->images[previous]),sample_now)?6:!c->images[previous]->producer.Ready(queue)?7:0);
    const bool changed=!no_pair && c->images[previous]->motion_checks!=slot.requested;
    const bool pair=!no_pair && !changed;if(!pair)++stats.no_pair[changed?1:no_pair];
    Ticket t;t.no_pair=no_pair;t.context.held=c;t.image=static_cast<unsigned>(image);t.previous=previous<0?0u:static_cast<unsigned>(previous);t.slot=work;t.frame=f;t.pair=pair;
    if(changed)t.no_pair=1;
    static uint64_t next_record=0; // protected by the recording mutex, survives context resets
    slot.record_id=++next_record;
    t.origin={slot.record_id,f.source_generation,f.previous,f.frame,slot.requested,0,
        uint8_t(f.camera_lane==CameraLane::Dx11?11:f.camera_lane==CameraLane::Dx12?12:0),t.no_pair,f.block_x,f.block_y};
    t.frame.jitter[0]=encode.x;t.frame.jitter[1]=encode.y;t.frame.raster_jitter[0]=raster.x;t.frame.raster_jitter[1]=raster.y;
    t.frame.raster_sample=true;t.colour_epoch=c->colour_jitter.Epoch();t.colour_convention=static_cast<uint32_t>(convention);
    stats.camera_reconstruct=f.camera_reconstruct;if(f.camera_reconstruct)++stats.reconstruct_frames;
    stats.total_mode=f.total;
    if(f.total){++stats.total_frames;
        // A scene cut measured on a pair newer than the last submitted reset: this frame carries the reset.
        t.cut_reset=stats.total_cut_frame>f.last_reset_frame;if(t.cut_reset)++stats.total_cut_resets;}
    stats.loosen=g_loosen.load(std::memory_order_relaxed);
    const Gates gates=GatesFor(stats.loosen);
    Constants cb{};cb.ratio=gates.image_ratio;cb.absolute=gates.image_abs;cb.texture=gates.texture_min;
    cb.agree_px=gates.agree_px;cb.agree_cos=gates.agree_cos;cb.agree_min=gates.agree_min;
    cb.w=cb.ew=w;cb.h=cb.eh=h;cb.mode=f.hdr?1u:0u;cb.block=8;cb.gw=(w+7)/8;cb.gh=(h+7)/8;
    // Jitter-stabilised encode (j2_flow fe8ea3e): sample texel q at q + this frame's jitter so both
    // images of a pair sit in the unjittered frame and the engine never sees DLAA's shake.
    cb.jitter_x=encode.x;cb.jitter_y=encode.y;
    cb.cost=(f.block_x>1?2u:1u)|((f.block_y>1?2u:1u)<<8); // encode only: the block the picture was shaded in
    if(g_input_prefilter.load(std::memory_order_relaxed))cb.cost|=0x10000u; // VARIANT: motion/flow-input-prefilter
    // The image and its depth outline share the existing recording lease.
    // Never retain the game's depth resource as the previous frame.
    if (slot.requested && !f.total && f.raster_confirmed && !f.coverage_trial && f.camera_lane != CameraLane::None &&
        f.source_generation && camera.fit_basis && (camera.depth_clear == 0.f || camera.depth_clear == 1.f)) {
        t.depth_encoding = camera.depth_clear == 0.f ? 2 : 1;
        cb.cost |= 0x20000u;
        if (t.depth_encoding == 2) cb.cost |= 0x40000u;
    }
    slot.withdrawn=false;if(slot.permit_word)*slot.permit_word=1; // the slot's last recording can no longer run
    MayRun may_run(*c,work,l);may_run.answers=pair;
    if(slot.timestamps)l->EndQuery(slot.timestamps.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
    slot.marks=0;slot.marks_other_engine=false;
    // Log only. A mark is the card's clock where a step ends; a step that did not run leaves none.
    const auto mark=[&](Mark m){if(slot.timestamps){l->EndQuery(slot.timestamps.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2+m);slot.marks|=1u<<m;}};
    const auto stamp_end=[&]{if(!slot.timestamps)return;
        for(unsigned m=0;m<kMarks;++m)if(!(slot.marks & (1u<<m)))l->EndQuery(slot.timestamps.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2+m); // resolved with the rest, never read
        l->EndQuery(slot.timestamps.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);l->ResolveQueryData(slot.timestamps.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,slot.readback.Get(),48);
        l->ResolveQueryData(slot.timestamps.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2,kMarks,slot.readback.Get(),kMarkAt);};
    const bool candidates=c->pso_cand_apply && g_candidates.load(std::memory_order_relaxed);
    if(pair)c->start_pair(l,work,cb,candidates);
    move(l,im.tex.Get(),S,U);move(l,im.raw_color.Get(),S,U);
    c->srv(work,0,0,color,d.Format);c->uav(work,0,kUav+0,im.tex.Get(),c->image_format);
    c->srv(work,0,3,depth,DXGI_FORMAT_R32_FLOAT);
    c->uav(work,0,kUav+3,im.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM);
    c->dispatch(l,work,0,c->pso_encode.Get(),cb);cb.cost=0;order(l);move(l,im.tex.Get(),U,S);move(l,im.raw_color.Get(),U,S);++stats.recorded;mark(kMarkEncode);
    if(!pair){++stats.waiting_history;reason(f.total?"Measured motion: this is the first picture of a pair":"AMD flow capturing matching scene history; camera motion used");return t;}
    auto& prev=*c->images[previous];prev.uses.push_back(lease);
    const bool same_picture_space=!t.cut_reset &&
        f.frame==prev.frame+1 && f.camera_lane==prev.lane && f.source_generation==prev.source_generation &&
        f.block_x==prev.block_x && f.block_y==prev.block_y &&
        f.picture_scale_x==prev.picture_scale_x && f.picture_scale_y==prev.picture_scale_y;
    const bool depth_pair=same_picture_space && t.depth_encoding && prev.depth_encoding==t.depth_encoding;
    slot.depth_encoding=t.depth_encoding;
    slot.raster_dx=raster.x-prev.raster_jitter[0];slot.raster_dy=raster.y-prev.raster_jitter[1];
    using Policy = settings::Settings;
    if (depth_pair && f.residual) slot.active=slot.requested & (Policy::kFarLayers | Policy::kDepthEdges);
    // Calibration reads the unshifted source pair: comparing two differently
    // bilinear-resampled encodes would confound sampling blur with real jitter.
    slot.probe=c->jitter_probe.Record(l,work,im.raw_color.Get(),prev.raw_color.Get(),colour_key,f.frame,
        {raster.x-prev.raster_jitter[0],raster.y-prev.raster_jitter[1]},{});
    mark(kMarkProbe);
    const bool other_engine=f.engine_grid && f.engine_block;slot.marks_other_engine=other_engine;
    if(other_engine)++stats.engine_pairs;
    const bool keeps_luma=!other_engine && c->allocate_luma(im);
    const auto luma_now=im.luma_views(),luma_before=prev.luma_views();
    if(!c->engine.Record(l,im.tex.Get(),prev.tex.Get(),0,pass_heap(slot.engine_heap,t),!other_engine,
                          prev.has_scene?prev.scene.Get():nullptr,im.scene.Get(),
                          prev.has_luma?luma_before.data():nullptr,keeps_luma?luma_now.data():nullptr)){++stats.unavailable;reason("AMD flow refused image pair; camera motion used");return t;}
    mark(kMarkSearch);
    // Only Committed publishes this image. Its existing lease also owns
    // the histogram through every recording which reads the exact pair.
    im.has_scene=im.scene.Get()!=nullptr;
    im.has_luma=keeps_luma;
    // VARIANT: motion/fold-picture-stillness
    // The evidence for the choice of a camera (rank_camera) is made of the same tiles, with or without a level.
    const bool level_still=f.verify_stillness && prev.verify_stillness;
    if((level_still || f.rank_camera) && f.raster_confirmed && !t.cut_reset && c->pso_still_regions &&
       prev.block_x==f.block_x && prev.block_y==f.block_y &&
       prev.picture_scale_x==f.picture_scale_x && prev.picture_scale_y==f.picture_scale_y){
        Constants still=cb;
        still.dj_x=prev.raster_jitter[0]-raster.x;still.dj_y=prev.raster_jitter[1]-raster.y;
        still.ew=w*f.picture_scale_x;still.eh=h*f.picture_scale_y;
        move(l,c->still_tiles.Get(),S,U);
        c->srv(work,kStillTileTable,5,im.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM);
        c->srv(work,kStillTileTable,6,prev.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM);
        c->uav(work,kStillTileTable,kUav,c->still_tiles.Get(),DXGI_FORMAT_R32G32B32A32_FLOAT);
        c->dispatch(l,work,kStillTileTable,c->pso_still_tile.Get(),still,false,64,16);
        move(l,c->still_tiles.Get(),U,S);
        move(l,c->still_regions.Get(),S,U);
        c->srv(work,kStillRegionsTable,5,c->still_tiles.Get(),DXGI_FORMAT_R32G32B32A32_FLOAT);
        c->srv(work,kStillRegionsTable,0,depth,DXGI_FORMAT_R32_FLOAT);
        still.frame_reset=0;
        if(f.rank_camera && c->scene_grid && w>=256 && h>=128 && f.picture_scale_x==1 && f.picture_scale_y==1 &&
           prev.raster_confirmed && f.frame==prev.frame+1 && f.camera_lane!=CameraLane::None){
            still.frame_reset=1;
            still.jitter_x=raster.x;still.jitter_y=raster.y;
            c->srv(work,kStillRegionsTable,4,c->engine.SceneChange(),DXGI_FORMAT_R32_UINT);
            c->raw_uav(work,kStillRegionsTable,kUav+2,c->scene_grid.Get(),kGridBytes/4);
        }
        c->uav(work,kStillRegionsTable,kUav,c->still_regions.Get(),DXGI_FORMAT_R32G32B32A32_FLOAT);
        c->dispatch(l,work,kStillRegionsTable,c->pso_still_regions.Get(),still,false,still.frame_reset ? 24 : 4,2);
        move(l,c->still_regions.Get(),U,S);
        if(still.frame_reset){
            move(l,c->scene_grid.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);
            l->CopyBufferRegion(slot.readback.Get(),272,c->scene_grid.Get(),0,kGridBytes);
            move(l,c->scene_grid.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);
            slot.grid_previous=prev.frame;
        }
        if(level_still)out.still_regions=c->still_regions.Get();
        if(level_still && f.frame % 600 == 0)na::eventlog::Emit("flow_stillness",
            "api=%s frame=%llu checking paired pictures at %ux%u (full raster %ux%u)",
            f.camera_lane==CameraLane::Dx11?"dx11":f.camera_lane==CameraLane::Dx12?"dx12":"offline",
            static_cast<unsigned long long>(f.frame),w,h,still.ew,still.eh);
    }
    mark(kMarkStill);
    // VARIANT: flow/frame-candidates
    // The search's grid reconsidered against the frame's own most common vectors (core/flow_candidates.hpp),
    // before the expansion, the camera fit and `measure` read it. A block keeps its own vector unless a
    // candidate explains the two pictures clearly better; blocks the search called still are not touched.
    ID3D12Resource* grid=c->engine.Grid();
    // The other engine's grid has its own cell size: the candidates pass (8x8 cells) is the AMD search's.
    stats.cand_on=!other_engine && candidates;
    // NVIDIA's grid: the same candidates, when its cell is the search's 8 px (flow/frame-candidates-for-nvidia).
    bool engine_cand=false;
    if(other_engine && f.engine_block==8 && c->pso_cand_engine_in && c->pso_cand_engine_out && candidates && g_candidates_nvidia.load(std::memory_order_relaxed)){
        const auto gd=f.engine_grid->GetDesc();
        if(!c->engine_fixed || c->engine_fixed_w!=unsigned(gd.Width) || c->engine_fixed_h!=gd.Height){
            c->engine_fixed.Reset();
            if(c->tex(DXGI_FORMAT_R16G16_SINT,c->engine_fixed,unsigned(gd.Width),gd.Height,S)){c->engine_fixed_w=unsigned(gd.Width);c->engine_fixed_h=gd.Height;}
        }
        engine_cand=c->engine_fixed!=nullptr;
    }
    // Only a camera fit consumes these offsets. Leave the measured-only and
    // object-only paths on their original grid, including when fitting is unavailable.
    const bool can_fit = !f.total && camera.fit_basis && c->fit.Ready();
    const bool fine_pair = engine_cand && can_fit && same_picture_space &&
        f.raster_confirmed && prev.raster_confirmed && !f.coverage_trial && !prev.coverage_trial;
    const unsigned fractions = fine_pair ? settings::Get().motion_fraction.load(std::memory_order_relaxed) : 0u;
    slot.fractions=fractions;
    if(engine_cand){
        stats.cand_on=true;++stats.engine_candidates;
        Constants cc=cb;cc.cost_max=(std::max)(8u,cb.gw*cb.gh/100u);cc.snap=f.engine_scale/32.f;
        cc.mode=fractions & 1u; // candidate shader: half_steps, independent of HDR
        const unsigned groups_x=(cb.gw+7)/8,groups_y=(cb.gh+7)/8;
        const auto kCommon0=D3D12_RESOURCE_STATE_COMMON;
        move(l,f.engine_grid,kCommon0,S);move(l,c->engine_whole.Get(),S,U);
        c->srv(work,8,0,f.engine_grid,DXGI_FORMAT_R16G16_SINT);
        c->bind_compute(l,work,8);c->dispatch_bound(l,c->pso_cand_engine_in.Get(),cc,false,groups_x,groups_y);order(l);
        move(l,c->engine_whole.Get(),U,S);
        c->record_candidates(l,work,cc,c->engine_whole.Get(),im.tex.Get(),prev.tex.Get());
        move(l,c->engine_fixed.Get(),S,U);
        c->srv(work,9,0,f.engine_grid,DXGI_FORMAT_R16G16_SINT);
        c->uav(work,9,kUav+1,c->engine_fixed.Get(),DXGI_FORMAT_R16G16_SINT);
        c->bind_compute(l,work,9);c->dispatch_bound(l,c->pso_cand_engine_out.Get(),cc,false,(c->engine_fixed_w+7)/8,(c->engine_fixed_h+7)/8);order(l);
        move(l,c->engine_fixed.Get(),U,S);move(l,f.engine_grid,S,kCommon0);
        slot.candidates=true;
    }
    if(stats.cand_on && !engine_cand){
        Constants cc=cb;cc.mode=0;cc.cost_max=(std::max)(8u,cb.gw*cb.gh/100u); // the support a vector needs to be offered (flow_candidates.hpp MinimumSupport)
        c->record_candidates(l,work,cc,c->engine.Grid(),im.tex.Get(),prev.tex.Get());
        move(l,c->top.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);l->CopyBufferRegion(slot.readback.Get(),64,c->top.Get(),0,48);move(l,c->top.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);
        grid=c->settled.Get();slot.candidates=true;
    }
    move(l,c->raw.Get(),S,U);move(l,c->expanded.Get(),S,U);
    mark(kMarkCandidates);
    // AMD outputs integral pixels; FlowExpand decodes NVOFA S10.5. Cancel
    // its /32 here. Grid spacing and value scale are separate conventions.
    const auto kCommon=D3D12_RESOURCE_STATE_COMMON;
    if(engine_cand)grid=c->engine_fixed.Get(); // NVIDIA's grid, reconsidered (its own unit and cell)
    else if(other_engine){grid=f.engine_grid;move(l,grid,kCommon,S);}
    c->expand.SetVectorScale(other_engine?f.engine_scale:32.f);na::nvof::ExpandParams ep;ep.depth=depth;ep.validity_out=c->expanded.Get();ep.depth_clear=camera.depth_clear;ep.consistency_px=gates.consistency_px;ep.sky=gates.sky || f.total; // measured total: the sky moves too, and nothing else would give it a vector
    ep.image_to_raster_px[0]=encode.x;ep.image_to_raster_px[1]=encode.y;
    // The first candidate pass has finished with engine_whole. Reuse it for
    // this pair only, and only if the stabilized pictures share a raster.
    if (engine_cand && same_picture_space && f.raster_confirmed && prev.raster_confirmed &&
        !f.coverage_trial && !prev.coverage_trial && settings::Get().motion_repeat.load(std::memory_order_relaxed)) {
        ep.repeat_recorded=&slot.repeat_recorded;
        slot.repeat_trace=settings::Get().motion_trace.load(std::memory_order_relaxed);
        if (slot.repeat_trace) { ep.trace_counters=c->top.Get(); ep.trace_offset=40; }
        ep.current=im.tex.Get(); ep.previous=prev.tex.Get(); ep.rechecked=c->engine_whole.Get();
    }
    ep.separate_far_layers = (slot.active & Policy::kFarLayers) != 0;
    bool ok=c->expand.DispatchDepthAware(l,grid,other_engine?f.engine_block:8,ep,c->raw.Get(),w,h,0,pass_heap(slot.expand_heap,t));
    if (engine_cand) {
        // Same asynchronous copy as the first candidate pass, with a spare
        // word for replacements before depth expansion when tracing.
        move(l,c->top.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);
        l->CopyBufferRegion(slot.readback.Get(),64,c->top.Get(),0,48);
        move(l,c->top.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);
    }
    order(l);if(other_engine && !engine_cand)move(l,f.engine_grid,S,kCommon);move(l,c->raw.Get(),U,S);move(l,c->expanded.Get(),U,S);
    mark(kMarkExpand);
    // M3 (camera_fit_gpu.hpp): fit the rigid camera correction on this exact pair, on the GPU, before
    // the residual is derived, so the residual and the arbiter's tier 2 use the same corrected camera.
    ID3D12Resource* fix=nullptr;
    // The pair's images feed the fit's image check; dj = the stabilisation jitter delta of this
    // pair (current - previous), the shift the encode adds when the colour carries no jitter.
    const float dj[2]={encode.x-prev.jitter[0],encode.y-prev.jitter[1]};
    const bool exact_pair=na::jitter::Exact(sample_now) && na::jitter::Exact(sample_of(prev)); // the encode took exactly what each picture holds
    cb.dj_x=exact_pair?0.f:dj[0];cb.dj_y=exact_pair?0.f:dj[1];
    cb.history_dx=-dj[0];cb.history_dy=-dj[1];
    // VARIANT: motion/screen-fit/block-centres (core/screen_motion.hpp SampleShift): where the two fits compare the pictures.
    const bool centres=g_block_centres.load(std::memory_order_relaxed);
    const float block_shift[2]={centres?na::motion::screen::SampleShift(f.block_x):0.f,centres?na::motion::screen::SampleShift(f.block_y):0.f};
    if(ok && can_fit){
        na::motion::gpu::FitImages images;images.current=im.tex.Get();images.previous=prev.tex.Get();images.jitter_delta_px[0]=cb.dj_x;images.jitter_delta_px[1]=cb.dj_y;
        images.fine_fit=fractions & 6u;
        images.raster_to_image_px[0]=block_shift[0]-encode.x;images.raster_to_image_px[1]=block_shift[1]-encode.y;
        if (depth_pair && (slot.requested & Policy::kCameraDepth)) {
            images.raster_current = im.raw_color.Get();
            images.raster_previous = prev.raw_color.Get();
            images.raster_delta_px[0] = raster.x - prev.raster_jitter[0];
            images.raster_delta_px[1] = raster.y - prev.raster_jitter[1];
            ++stats.fit_depth_pairs;
        }
        fix=c->fit.Record(l,work,depth,c->raw.Get(),c->expanded.Get(),*camera.fit_basis,camera.jitter_current_px,camera.depth_clear,w,h,&images);
        if (fix) {
            if (images.raster_current) slot.active |= Policy::kCameraDepth;
            ++stats.fit_recorded;
            // A draw experiment can shift colour a second time without moving depth.
            // Score the fit after retirement, but never turn that experiment into a
            // global camera correction. Keep the measured local residuals running.
            if ((f.coverage_trial || settings::Get().referee_enabled.load(std::memory_order_relaxed)) &&
                f.coverage_trial == prev.coverage_trial && f.camera_lane != CameraLane::None &&
                f.raster_confirmed && prev.raster_confirmed && !t.cut_reset) {
                auto& probe = slot.coverage_fit;
                probe.trial = f.coverage_trial;
                probe.dx = raster.x - prev.raster_jitter[0];
                probe.dy = raster.y - prev.raster_jitter[1];
                memcpy(probe.camera, camera.fit_basis->C, sizeof probe.camera);
                probe.far_depth = camera.depth_clear;
            }
        }
    }
    const bool recorded_fit = fix != nullptr;
    mark(kMarkCameraFit);
    t.origin.active=slot.active;
    if (f.coverage_trial || prev.coverage_trial) fix = nullptr; // includes both boundary pairs
    if(f.total){
        // VARIANT: motion/measured-total
        // No camera: no fit, no residual, nothing derived against a reprojection, none of the residual
        // gates. `measure` refines the search's whole-pixel vector and "nothing moved" on the two
        // pictures and writes the total field and its validity; no temporal history is read or written.
        move(l,c->mask.Get(),S,U);move(l,c->total.Get(),S,U);
        move(l,c->counters.Get(),U,D3D12_RESOURCE_STATE_COPY_DEST);l->CopyBufferRegion(c->counters.Get(),0,c->zero.Get(),0,48);move(l,c->counters.Get(),D3D12_RESOURCE_STATE_COPY_DEST,U);
        cb.cost=2;cb.frame_now=static_cast<unsigned>(f.frame);cb.frame_reset=static_cast<unsigned>(t.cut_reset?f.frame:f.last_reset_frame);
        // `measure` and the fit read the depth's far end and the fit's step scale in these two words (flow_shaders.hpp depth_far, fit_scale).
        cb.history_dx=camera.depth_clear;cb.history_dy=0;
        // VARIANT: motion/screen-fit
        // The screen's own motion: one whole-picture camera movement fitted to the block centres the
        // two pictures can measure, with no camera and no lens from the game (core/screen_motion.hpp
        // is these programs on the CPU and says why). `measure` then follows it wherever the pictures
        // cannot measure, and the search's raw vector is never handed on. The tester's Sniper Elite
        // Resistance run of 2026-11-17 (3621e3a8): about two thirds of a real frame is in that case.
        ID3D12Resource* model=nullptr;
        stats.screen_on=c->pso_fit_solve && f.use_screen_fit && g_screen_fit.load(std::memory_order_relaxed);
        if(ok && stats.screen_on){
            const na::motion::screen::Params fp;
            Constants fc=cb;
            // The fit has no use for the stabilisation jitter delta: its two words carry flow_shaders.hpp fit_shift.
            fc.dj_x=block_shift[0];fc.dj_y=block_shift[1];
            move(l,c->fit_grid.Get(),S,U);
            c->srv(work,5,0,depth,DXGI_FORMAT_R32_FLOAT);
            c->srv(work,5,5,im.tex.Get(),c->image_format);c->srv(work,5,6,prev.tex.Get(),c->image_format);
            // VARIANT: motion/region-confirmed-by-pictures: fit_accum's final pass asks the same two pictures (flow_shaders.hpp fit_errors).
            c->srv(work,6,5,im.tex.Get(),c->image_format);c->srv(work,6,6,prev.tex.Get(),c->image_format);
            const unsigned confirm=g_region_confirmed.load(std::memory_order_relaxed)?2u:0u;
            fc.frame_reset=0; // flow_shaders.hpp fit_flags
            c->dispatch(l,work,5,c->pso_fit_sample.Get(),fc,false,(cb.gw+7)/8,(cb.gh+7)/8);order(l);move(l,c->fit_grid.Get(),U,S);
            // The terms start at zero; the head's other words are this pair's own.
            move(l,c->fit_state.Get(),U,D3D12_RESOURCE_STATE_COPY_DEST);l->CopyBufferRegion(c->fit_state.Get(),0,c->zero.Get(),0,kFitHead*4);move(l,c->fit_state.Get(),D3D12_RESOURCE_STATE_COPY_DEST,U);
            move(l,c->fit_model.Get(),S,U);
            const unsigned tiles=((cb.gw+7)/8)*((cb.gh+7)/8);
            // VARIANT: motion/screen-fit/depth-layers
            // Where the samples' depths fall into two groups with an empty stretch between them, each
            // group gets its own fit and a pixel its own group's (screen_motion.hpp FitLayers says why:
            // a large near figure moving by itself otherwise decides what the still far scene is handed).
            fc.mode=3;fc.offset=0;
            l->SetComputeRootDescriptorTable(0,c->gpu(work,7));
            c->dispatch_bound(l,c->pso_fit_solve.Get(),fc,false,(cb.gw*cb.gh+255u)/256u,1);order(l);
            fc.mode=2;
            l->SetComputeRootDescriptorTable(0,c->gpu(work,7));
            c->dispatch_bound(l,c->pso_fit_solve.Get(),fc,true);order(l);
            // Row 0: the far group, or the one fit of every depth. Row 1: the near group; with no split
            // it holds no samples and its row says "not valid".
            for(unsigned row=0;row<2;++row){
                if(row){ // the terms and the stop state start again; the split (word 19) stays
                    move(l,c->fit_state.Get(),U,D3D12_RESOURCE_STATE_COPY_DEST);l->CopyBufferRegion(c->fit_state.Get(),0,c->zero.Get(),0,(kFitHead-1)*4);move(l,c->fit_state.Get(),D3D12_RESOURCE_STATE_COPY_DEST,U);}
                fc.offset=row;
                // screen_motion.hpp Fit: one plain step, the reweighted ones, then the fitted terms against the samples once more.
                // A pass uses the tile weights the pass before it left (TileScaleFor).
                for(int step=0;step<=fp.steps;++step){const bool last=step==fp.steps;
                    fc.history_dy=last?fp.robust_px:step>0?na::motion::screen::ScaleAt(step,fp):0.f;fc.mode=0;
                    const float tile_now=na::motion::screen::TileScaleFor(step,fp);
                    fc.agree_px=fp.tile_px>0?(tile_now>0?tile_now:-1.f):0.f;fc.agree_cos=na::motion::screen::TileScaleFor(step+1,fp);
                    fc.frame_reset=(last?1u:0u)|confirm; // flow_shaders.hpp fit_flags
                    l->SetComputeRootDescriptorTable(0,c->gpu(work,6));
                    c->dispatch_bound(l,c->pso_fit_accum.Get(),fc,false,tiles,1);order(l);
                    fc.mode=last?1u:0u;
                    l->SetComputeRootDescriptorTable(0,c->gpu(work,7));
                    if(!row){c->dispatch_bound(l,c->pso_fit_reduce.Get(),fc,false,((kFitValues+7)/8)*3,1);order(l);}
                    c->dispatch_bound(l,c->pso_fit_solve.Get(),fc,true);order(l);}
                move(l,c->fit_state.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);l->CopyBufferRegion(slot.readback.Get(),112+row*kFitHead*4,c->fit_state.Get(),0,kFitHead*4);move(l,c->fit_state.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);}
            move(l,c->fit_model.Get(),U,S);
            model=c->fit_model.Get();slot.screen=true;
        }
        mark(kMarkScreenFit);
        c->srv(work,1,0,depth,DXGI_FORMAT_R32_FLOAT);c->srv(work,1,2,model,DXGI_FORMAT_R32G32_FLOAT);
        c->srv(work,1,3,c->expanded.Get(),DXGI_FORMAT_R32_FLOAT);
        c->srv(work,1,5,im.tex.Get(),c->image_format);c->srv(work,1,6,prev.tex.Get(),c->image_format);
        c->uav(work,1,kUav+0,c->total.Get(),DXGI_FORMAT_R32G32_FLOAT);
        SamePicture same;
        if(ok && c->pso_same_still && g_still_means_still.load(std::memory_order_relaxed)){
            same=record_same_sums(*c,l,work,cb,t.frame,im.raw_color.Get());
            c->srv(work,1,10,c->same_map.Get(),DXGI_FORMAT_R32_FLOAT); // flow_shaders.hpp view_stands
            mark(kMarkSameSums);
        }
        if(ok){
            const bool sampled=f.sample_x>1 || f.sample_y>1;
            // flow_shaders.hpp undecided_engine (accept's cost_max; accept does not run here).
            Constants mc=cb;mc.cost_max=g_undecided_engine.load(std::memory_order_relaxed)?1u:0u;
            // VARIANT: motion/neighbour-motion: measure also leaves each pixel's hypothesis and decision (flow_shaders.hpp neighbour_aux).
            const bool neighbour=c->pso_nb_apply && g_neighbour_motion.load(std::memory_order_relaxed);
            mc.frame_reset=same.compared ? 1u : 0u; // flow_shaders.hpp view_stands
            const bool decisions=neighbour || (out.still_regions && c->nb_aux);
            mc.margin=decisions?1.f:0.f;
            if(decisions){c->uav(work,1,kUav+3,c->nb_aux.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT);move(l,c->nb_aux.Get(),S,U);}
            if(sampled && f.sample_pick_x<f.sample_x && f.sample_pick_y<f.sample_y){
                // flow_shaders.hpp sample_code / sample_size (accept's two words; accept does not run here).
                const unsigned sw=(w-f.sample_pick_x+f.sample_x-1)/f.sample_x,sh=(h-f.sample_pick_y+f.sample_y-1)/f.sample_y;
                mc.have_hist=unsigned(f.sample_x)|(unsigned(f.sample_y)<<8)|(unsigned(f.sample_pick_x)<<16)|(unsigned(f.sample_pick_y)<<24);
                mc.agree_min=sw|(sh<<16);
                c->dispatch(l,work,1,c->pso_measure.Get(),mc,false,(sw+7)/8,(sh+7)/8);++stats.sampled_pairs;
            }else c->dispatch(l,work,1,c->pso_measure.Get(),mc);
            mark(kMarkMeasure);
            if(neighbour){order(l);record_neighbour(*c,l,work,mc,im.tex.Get(),prev.tex.Get());slot.neighbour=true;++stats.neighbour_pairs;mark(kMarkNeighbour);}
            else if(decisions)move(l,c->nb_aux.Get(),U,S);
            if(decisions)out.measured_decisions=c->nb_aux.Get();
        }
        order(l);
        if(same.on){record_same_picture(*c,l,work,cb,same,depth,model);mark(kMarkSamePicture);}
        move(l,c->mask.Get(),U,S);move(l,c->total.Get(),U,S);
        if(ok){
            // The scene cut's state, in execution order, for RecordCutShow after DLSS (flow_shaders.hpp cut_state).
            if(!c->cut_seeded){move(l,c->cut_state.Get(),U,D3D12_RESOURCE_STATE_COPY_DEST);l->CopyBufferRegion(c->cut_state.Get(),0,c->zero.Get(),0,16);
                move(l,c->cut_state.Get(),D3D12_RESOURCE_STATE_COPY_DEST,U);slot.cut_seed=true;}
            c->dispatch(l,work,2,c->pso_cut_state.Get(),cb,true);order(l);
        }
        c->engine.Finish(l);
        move(l,c->counters.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);l->CopyBufferRegion(slot.readback.Get(),0,c->counters.Get(),0,48);
        if(same.compared)l->CopyBufferRegion(slot.readback.Get(),kSameAt,c->counters.Get(),48,16);
        move(l,c->counters.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);
        stamp_end();
        if(ok){out.total=c->total.Get();out.total_valid=c->mask.Get();out.screen_model=model;slot.pair=true;++stats.pairs;++stats.total_pairs;reason("Measured motion recorded before DLAA (no camera used)");}
        else {++stats.unavailable;reason("Measured motion: the flow expansion failed for this pair");}
        return t;
    }
    if(!f.residual){ // camera reconstruction only: no residual, no acceptance, no temporal history
        c->engine.Finish(l);
        stamp_end();
        if(ok && recorded_fit){
            out.fix=fix;slot.pair=true;++stats.pairs;++stats.fit_only;
            reason(fix ? "AMD flow: camera motion reconstructed (object motion off)" : "Coverage trial: camera fit for diagnosis only");
        }
        else {++stats.unavailable;reason("AMD flow camera fit unavailable; camera motion used");}
        return t;
    }
    na::motion::gpu::Inputs fitted=camera;fitted.fix=fix;
    move(l,c->residual.Get(),S,U);move(l,c->valid.Get(),S,U);
    // Stabilised images: the raw flow carries no jitter shift, so (jitter_prev - jitter_cur) must be 0.
    ok=ok && c->derive.DispatchDeriveResidual(l,c->raw.Get(),depth,fitted,camera.jitter_current_px,c->residual.Get(),c->valid.Get(),w,h,0,c->expanded.Get(),pass_heap(slot.derive_heap,t));
    order(l);move(l,c->residual.Get(),U,S);move(l,c->valid.Get(),U,S);move(l,c->mask.Get(),S,U);mark(kMarkDerive);
    move(l,c->counters.Get(),U,D3D12_RESOURCE_STATE_COPY_DEST);l->CopyBufferRegion(c->counters.Get(),0,c->zero.Get(),0,48);move(l,c->counters.Get(),D3D12_RESOURCE_STATE_COPY_DEST,U);
    cb.cost=2;
    // VARIANT: motion/residual-below-a-pixel (flow_shaders.hpp refine_tiles): AMD's search answers in whole pixels, so one
    // finer answer per tile is found, and accept hands on each pixel's residual with it: into the camera-free path's total
    // field, which a pair with a camera never uses. NVIDIA's engine answers below a pixel by itself.
    const bool refining=ok && !other_engine && c->pso_refine_tiles && c->refine_tiles;
    const bool handing=refining && c->pso_refine_hand; // the finer residual written into the search's own picture, only where there is one
    ID3D12Resource* const residual=refining && !handing?c->total.Get():c->residual.Get(); // what the arbiter reads
    c->srv(work,1,2,c->residual.Get(),DXGI_FORMAT_R32G32_FLOAT);
    c->srv(work,1,3,c->valid.Get(),DXGI_FORMAT_R32_FLOAT);c->srv(work,1,5,im.tex.Get(),c->image_format);c->srv(work,1,6,prev.tex.Get(),c->image_format);
    // Temporal agreement (j2_flow 5c5fb0d/319e2ae): the previous pair's candidates, only when that
    // pair's current image is this pair's previous one (same generation); written here, published at Committed.
    const unsigned hist_out=c->hist_read^1u;
    c->camera_decision(work,1,fix);
    // accept only. Keep the raw depth pair in its original raster domain.
    cb.frame_now=slot.active|(refining?0x200u:0u)|(refining && !handing?0x400u:0u); // flow_shaders.hpp REFINE_ON, REFINE_WRITE
    c->srv(work,1,9,prev.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM);
    c->srv(work,1,10,c->expanded.Get(),DXGI_FORMAT_R32_FLOAT);
    c->srv(work,1,0,im.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM);
    cb.have_hist=(c->hist_frame!=0 && prev.frame==c->hist_frame && prev.generation==c->hist_generation)?1u:0u;
    c->srv(work,1,7,c->hist[c->hist_read].Get(),DXGI_FORMAT_R16G16B16A16_FLOAT);c->uav(work,1,kUav+3,c->hist[hist_out].Get(),DXGI_FORMAT_R16G16B16A16_FLOAT);
    move(l,c->hist[hist_out].Get(),S,U);
    cb.margin=1.f/(c->image_format==DXGI_FORMAT_R10G10B10A2_UNORM?1023.f:255.f); // flow_shaders.hpp PAIR_STEP
    if(ok){
        D3D12_RESOURCE_BARRIER all{};all.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
        if(refining){
            for(unsigned table:{kRefineAskTable,kRefineTable,kRefineJoinTable,kRefineSettleTable})
                c->srv(work,table,0,im.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM); // the depth key in alpha
            for(unsigned table:{kRefineAskTable,kRefineTable,kRefineJoinTable}){c->srv(work,table,5,im.tex.Get(),c->image_format);c->srv(work,table,6,prev.tex.Get(),c->image_format);}
            c->srv(work,1,11,c->refine_tiles.Get(),DXGI_FORMAT_R32G32B32A32_FLOAT);
            if(handing)c->srv(work,kRefineHandTable,0,im.raw_color.Get(),DXGI_FORMAT_R8G8B8A8_UNORM);
            else c->uav(work,1,kUav+0,c->total.Get(),DXGI_FORMAT_R32G32_FLOAT);
            {const D3D12_RESOURCE_BARRIER b[]{tr(c->refine_tiles.Get(),S,U),tr(c->refine_joined.Get(),S,U)};l->ResourceBarrier(2,b);}
            c->dispatch(l,work,kRefineAskTable,c->pso_refine_ask.Get(),cb,false,(cb.gw+7)/8,(cb.gh+7)/8);
            {const D3D12_RESOURCE_BARRIER b[]{all,tr(c->asked.Get(),U,R),tr(c->refine_detail.Get(),S,U)};l->ResourceBarrier(3,b);}
            mark(kMarkRefineAsk);
        }
        // This pair's light change and noise, which accept reads. The tiles read nothing of it: the two run side by side.
        c->dispatch(l,work,1,c->pso_light.Get(),cb,true);
        if(refining){
            c->dispatch_asked(l,work,kRefineTable,c->pso_refine_tiles.Get(),cb,kAskRefine);
            {const D3D12_RESOURCE_BARRIER b[]{all,tr(c->refine_tiles.Get(),U,S),tr(c->refine_detail.Get(),U,S),tr(c->refine_slope.Get(),S,U)};l->ResourceBarrier(4,b);}
            c->dispatch_asked(l,work,kRefineJoinTable,c->pso_refine_join.Get(),cb,kAskRefine);
            {const D3D12_RESOURCE_BARRIER b[]{all,tr(c->refine_joined.Get(),U,S),tr(c->refine_slope.Get(),U,S),tr(c->refine_tiles.Get(),S,U)};l->ResourceBarrier(4,b);}
            c->dispatch_asked(l,work,kRefineSettleTable,c->pso_refine_settle.Get(),cb,kAskRefine,true);
            {const D3D12_RESOURCE_BARRIER b[]{all,tr(c->refine_tiles.Get(),U,S),tr(c->asked.Get(),R,U),tr(c->total.Get(),S,U)};l->ResourceBarrier(handing?3:4,b);}
            // The tiles whose pixels may take a finer residual, listed beside accept: neither reads what the other writes.
            if(handing)c->dispatch(l,work,kRefineHandAskTable,c->pso_refine_hand_ask.Get(),cb,false,(cb.gw+7)/8,(cb.gh+7)/8);
            ++stats.refined_pairs;
            mark(kMarkRefine); // pair_light, the tiles, their joining and settling, and the list of tiles to hand on
        }else order(l);
        c->dispatch(l,work,1,c->pso_accept.Get(),cb);order(l);mark(kMarkAccept);
        if(handing){
            {const D3D12_RESOURCE_BARRIER b[]{all,tr(c->asked.Get(),U,R),tr(c->residual.Get(),S,U)};l->ResourceBarrier(3,b);}
            c->dispatch_asked(l,work,kRefineHandTable,c->pso_refine_hand.Get(),cb,kAskHand);
            {const D3D12_RESOURCE_BARRIER b[]{tr(c->asked.Get(),R,U),tr(c->residual.Get(),U,S)};l->ResourceBarrier(2,b);}
        }}order(l);if(refining && !handing)move(l,c->total.Get(),U,S);move(l,c->mask.Get(),U,S);move(l,c->hist[hist_out].Get(),U,S);c->engine.Finish(l);
    move(l,c->counters.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);l->CopyBufferRegion(slot.readback.Get(),0,c->counters.Get(),0,48);l->CopyBufferRegion(slot.readback.Get(),kPairAt,c->counters.Get(),64,16);move(l,c->counters.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);
    stamp_end();
    if(ok){out.residual=residual;out.valid=c->valid.Get();out.mask=c->mask.Get();out.fix=fix;
        slot.pair=true;slot.hist_written=static_cast<int>(hist_out);++stats.pairs;reason("AMD same-frame optical flow recorded before DLAA");}
    else {++stats.unavailable;reason("AMD flow expansion/residual unavailable; camera motion used");}
    return t;
}
Gates GatesFor(uint32_t percent){
    const float k=float(percent>100?100:percent)/100.f;
    Gates g{};
    g.image_ratio=.5f+.5f*k;      // flow must beat camera-only by this ratio: 0.5 -> 1.0 (just not worse)
    g.image_abs=.08f+.12f*k;      // absolute image error allowed: 0.08 -> 0.20
    g.texture_min=.03f-.02f*k;    // local contrast needed to trust a match: 0.03 -> 0.01
    g.agree_px=3.f+3.f*k;         // temporal agreement distance: 3 -> 6 px
    g.agree_cos=.5f-.4f*k;        // temporal agreement direction: 60 -> ~84 degrees
    g.agree_min=k>=.5f?0u:1u;     // from 50: a first sighting counts without a previous agreeing pair
    g.consistency_px=2.f+2.f*k;   // neighbouring-block spread: 2 -> 4 px
    g.sky=k>0.f;                  // objects against clear depth (sky) are no longer rejected
    return g;
}
CutShow CutShowOf(const Ticket& t){
    CutShow s;if(t.context && t.pair && t.frame.total){s.context=t.context.held;s.slot=t.slot;s.record=t.origin.id;}return s;
}
void RecordCutShow(ID3D12GraphicsCommandList* l,const Ticket& t,ID3D12Resource* colour,ID3D12Resource* output){RecordCutShow(l,CutShowOf(t),colour,output);}
void RecordCutShow(ID3D12GraphicsCommandList* l,const CutShow& t,ID3D12Resource* colour,ID3D12Resource* output){
    if(!l || !t.record || !colour || !output)return;
    std::lock_guard<std::mutex> lock(mutex);auto c=std::static_pointer_cast<Context>(t.context.lock());
    if(!c || c!=current || t.slot>=c->leases.size() || !c->pso_cut_show)return;
    auto& slot=*c->leases[t.slot];if(slot.record_id!=t.record || !slot.pair || !slot.total)return; // given to a newer recording, or this one measured nothing: its state word was not written
    // The companion route records what follows DLSS on a second list: this recording's descriptors
    // stay its own until that list has run too.
    auto lease=na::recordings::RetainRecording(l,c);if(!lease)return;
    if(!slot.lease.SameRecording(lease))slot.after=lease;
    const auto od=output->GetDesc();Constants cb{};cb.w=static_cast<unsigned>(od.Width);cb.h=od.Height;
    // As stored, both of them: the picture is copied, never converted.
    c->srv(t.slot,3,0,colour,na::color::ViewFormat(colour->GetDesc().Format));c->uav(t.slot,3,kUav+0,output,na::color::ViewFormat(od.Format));
    c->dispatch(l,t.slot,3,c->pso_cut_show.Get(),cb,false,(cb.w+kCutTile-1)/kCutTile,(cb.h+kCutTile-1)/kCutTile);
    order(l);
}
bool RecordCutWord(ID3D12GraphicsCommandList* l,const CutShow& t,ID3D12Resource* into){
    if(!l || !t.record || !into)return false;
    std::lock_guard<std::mutex> lock(mutex);auto c=std::static_pointer_cast<Context>(t.context.lock());
    if(!c || c!=current || t.slot>=c->leases.size() || !c->cut_state)return false;
    auto& slot=*c->leases[t.slot];if(slot.record_id!=t.record || !slot.pair || !slot.total)return false; // as RecordCutShow
    auto lease=na::recordings::RetainRecording(l,c);if(!lease)return false;
    if(!slot.lease.SameRecording(lease))slot.after=lease;
    order(l);
    move(l,c->cut_state.Get(),U,D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(into,0,c->cut_state.Get(),4,4);
    move(l,c->cut_state.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,U);
    return true;
}
void SetLoosen(uint32_t percent){g_loosen.store(percent>100?100u:percent,std::memory_order_relaxed);}
void SetFrameCandidates(bool on){g_candidates.store(on,std::memory_order_relaxed);}
void SetFrameCandidatesForNvidia(bool on){g_candidates_nvidia.store(on,std::memory_order_relaxed);}
void SetScreenFit(bool on){g_screen_fit.store(on,std::memory_order_relaxed);}
void SetEngineAnswerWhereUndecided(bool on){g_undecided_engine.store(on,std::memory_order_relaxed);}
void SetNeighbourMotion(bool on){g_neighbour_motion.store(on,std::memory_order_relaxed);}
void SetNeighbourTwoGrid(bool on){g_two_grid.store(on,std::memory_order_relaxed);}
void SetWithheldEngineRecovery(bool on){g_withheld_recovery.store(on,std::memory_order_relaxed);}
void SetBlockCentres(bool on){g_block_centres.store(on,std::memory_order_relaxed);}
void SetRegionConfirmed(bool on){g_region_confirmed.store(on,std::memory_order_relaxed);}
void SetStillMeansStill(bool on){g_still_means_still.store(on,std::memory_order_relaxed);}
void SetFlowInputPrefilter(bool on){g_input_prefilter.store(on,std::memory_order_relaxed);}
void Committed(const Ticket& t){if(!t.context)return;std::lock_guard<std::mutex> lock(mutex);SayBindings(t);auto c=std::static_pointer_cast<Context>(t.context.held.lock());if(!c)return;if(c!=current && std::find(cached.begin(),cached.end(),c)==cached.end())return;auto& im=*c->images[t.image];if(t.slot>=c->leases.size() || !im.tex || !im.producer.SameRecording(c->leases[t.slot]->lease)){++stats.late_commits;return;} // the picture has gone to a newer recording since: nothing of this one is in it
    im.coverage_trial=t.frame.coverage_trial;im.frame=t.frame.frame;im.generation=t.frame.generation;memcpy(im.jitter,t.frame.jitter,sizeof im.jitter);memcpy(im.raster_jitter,t.frame.raster_jitter,sizeof im.raster_jitter);im.colour_epoch=t.colour_epoch;im.raster_confirmed=t.frame.raster_confirmed;c->last=static_cast<int>(t.image);auto& slot=*c->leases[t.slot];slot.submitted=true;++stats.submitted;if(slot.pair)++stats.submitted_pairs;
    im.verify_stillness=t.frame.verify_stillness;im.block_x=t.frame.block_x;im.block_y=t.frame.block_y;
    im.motion_checks=t.origin.checks;
    im.depth_encoding=t.depth_encoding;im.lane=t.frame.camera_lane;im.source_generation=t.frame.source_generation;
    im.picture_scale_x=t.frame.picture_scale_x;im.picture_scale_y=t.frame.picture_scale_y;
    if(slot.cut_seed){c->cut_seeded=true;slot.cut_seed=false;}
    if(slot.same_written>=0){
        const auto& f=t.frame;
        c->same[slot.same_written]={true,f.raster_jitter[0],f.raster_jitter[1],f.frame,f.generation,
            same_space(f),f.source_generation,c->same[slot.same_written].pair};
        slot.same_written=-1;
    }
    c->same_viewed=slot.same_compared?t.frame.frame:0;
    if(slot.pair && slot.hist_written>=0){c->hist_read=static_cast<unsigned>(slot.hist_written);c->hist_frame=t.frame.frame;c->hist_generation=t.frame.generation;slot.hist_written=-1;}stats.last_submitted_frame=t.frame.frame;last_submit_tick=GetTickCount64();}
void Prepare(ID3D12Device* device,ID3D12CommandQueue* queue,unsigned w,unsigned h){
    if(!device || !queue || !w || !h || !na::ffx_flow::Built())return;
    std::lock_guard<std::mutex> lock(mutex);
    if(current && (current->device.Get()!=device || current->queue.Get()!=queue))return; // Record settles a new device first
    if(current && current->w==w && current->h==h)return;
    for(const auto& c:cached)if(c->w==w && c->h==h){c->used_ms=GetTickCount64();return;} // asked for: kept
    for(const auto& b:building)if(b.first==w && b.second==h)return;
    // A size whose working set could not be made (too small for the flow) is not tried again for a while: a new
    // build thread every frame would cost and would always look busy.
    if(auto* f=failed_size(w,h);f && !f->door.MayRun(GetTickCount64()))return;
    building.emplace_back(w,h);
    ComPtr<ID3D12Device> dev(device);ComPtr<ID3D12CommandQueue> q(queue);
    std::thread([dev,q,w,h]{
        const uint64_t began=GetTickCount64();
        auto next=std::make_shared<Context>();const bool ok=build(*next,dev.Get(),q.Get(),w,h);
        if(ok)made_ahead(*next);
        na::eventlog::Emit("first_setup","motion working set %ux%u %s in %llu ms on its own thread (the game kept drawing)",w,h,ok?"built":"FAILED to build",
                           static_cast<unsigned long long>(GetTickCount64()-began));
        std::lock_guard<std::mutex> lock(mutex);
        building.erase(std::remove(building.begin(),building.end(),std::make_pair(w,h)),building.end());
        if(!ok){++stats.prepare_failed;size_failed(w,h);return;}
        size_made(w,h);
        if(current && (current->device.Get()!=dev.Get() || current->queue.Get()!=q.Get()))return;
        cached.push_back(std::move(next));++stats.prepared;if(cached.size()>kCachedContexts)cached.erase(cached.begin());
    }).detach();
}
void WaitFreed(unsigned ms){for(const ULONGLONG t0=GetTickCount64();g_freeing.load()>0 && GetTickCount64()-t0<ms;)Sleep(1);}
void ScreenSizeChanged(unsigned w,unsigned h){
    if(na::memory_watch::RoomForFullSize(uint64_t(w)*h))return;
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::shared_ptr<Context>> dropped;
    for(auto it=cached.begin();it!=cached.end();){if((*it)->w!=w || (*it)->h!=h){dropped.push_back(std::move(*it));it=cached.erase(it);}else ++it;}
    if(current && (current->w!=w || current->h!=h))dropped.push_back(std::move(current));
    free_beside(std::move(dropped),true);
}
void PrepareNext(unsigned w,unsigned h){
    if(!na::memory_watch::RoomForFullSize(uint64_t(w)*h))return; // a nearly full card holds one size at a time: made when the size is there
    ComPtr<ID3D12Device> device;ComPtr<ID3D12CommandQueue> queue;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if(!current || GetTickCount64()-current->used_ms>1000)return; // nothing is being measured now
        device=current->device;queue=current->queue;
        next_w=w;next_h=h;next_until=GetTickCount64()+kNextKeptMs;
    }
    Prepare(device.Get(),queue.Get(),w,h);
}
// First-time set-up never runs on the game's thread.
// True: Record can take this size without building anything, or only Record can settle it (another
// device, no programs, or a build that failed here before: Record then says why, and it is made
// again beside the game when its door opens). False: the size is
// being built on its own thread; the caller leaves this frame as the game drew it and asks again.
bool Warm(ID3D12Device* device,ID3D12CommandQueue* queue,unsigned w,unsigned h){
    if(!device || !queue || !w || !h || !na::ffx_flow::Built() || na::first_setup::InlineForTests().load(std::memory_order_relaxed))return true;
    bool failed_before=false; // DLAA goes on without the size while it is made again
    {
        std::lock_guard<std::mutex> lock(mutex);
        if(current && (current->device.Get()!=device || current->queue.Get()!=queue))return true;
        if(current && current->w==w && current->h==h)return true;
        for(const auto& c:cached)if(c->w==w && c->h==h)return true; // same device: taken; another: Record settles it
        failed_before=failed_size(w,h)!=nullptr;
    }
    Prepare(device,queue,w,h);
    return failed_before;
}
bool Building(unsigned w,unsigned h){
    std::lock_guard<std::mutex> lock(mutex);
    for(const auto& b:building)if(b.first==w && b.second==h)return true;
    return false;
}
void Keep(unsigned w,unsigned h){
    std::lock_guard<std::mutex> lock(mutex);
    const ULONGLONG now=GetTickCount64();
    if(current && current->w==w && current->h==h)current->used_ms=now;
    for(const auto& c:cached)if(c->w==w && c->h==h)c->used_ms=now;
}
bool Ready(unsigned w,unsigned h){
    std::lock_guard<std::mutex> lock(mutex);
    if(current && current->w==w && current->h==h)return true;
    for(const auto& c:cached)if(c->w==w && c->h==h)return true;
    return false;
}
int FormatCutNumbers(char* out,size_t n){
    const Stats s=GetStats();
    const float agree=s.screen_samples>0?s.screen_agree/s.screen_samples:0.f;
    return std::snprintf(out,n,"screen_fit{frame=%llu model=%d samples=%.0f agree_share=%.3f energy_px2=%.3f translation_px=%.2f,%.2f} cuts_measured=%llu pairs=%llu",
        static_cast<unsigned long long>(s.screen_frame),s.screen_last_valid?1:0,s.screen_samples,agree,s.screen_energy,
        s.screen_theta[0],s.screen_theta[1],static_cast<unsigned long long>(s.total_cuts),static_cast<unsigned long long>(s.total_pairs));
}
void Reset(){std::lock_guard<std::mutex> lock(mutex);current.reset();cached.clear();last_submit_tick=sample_tick=0;stats={};}
Stats GetStats(){na::recordings::Maintain();std::lock_guard<std::mutex> lock(mutex);if(current){collect(*current);stats.colour_jitter_convention=static_cast<uint32_t>(current->raster_confirmed?na::jitter::Convention::Raster:current->colour_jitter.Get());stats.colour_jitter_epoch=current->colour_jitter.Epoch();}const auto now=GetTickCount64();stats.submit_age_ms=last_submit_tick?now-last_submit_tick:0;stats.sample_age_ms=sample_tick?now-sample_tick:0;return stats;}
void DescribeStats(const Stats& s,char* text,size_t capacity){
    if(!text || !capacity)return;
    if(s.total_mode){ // no camera: the picture pair is measured, nothing is "accepted" against a camera
        const double all=double(s.total_sum[0]+s.total_sum[1]+s.total_sum[2]+s.total_sum[3]+s.total_sum[4]+s.total_sum[5]+s.total_sum[6]+s.total_sum[7]); // 3: follows its own region; 6: told nothing (screen_motion.hpp "A guess only where the picture does not contradict it")
        if(!s.total_sum_pairs || all<=0){std::snprintf(text,capacity,"Measured motion (no camera): %llu pictures taken, %llu pairs measured. Waiting for the first completed pair. %s",
            (unsigned long long)s.total_frames,(unsigned long long)s.total_pairs,s.reason);return;}
        std::snprintf(text,capacity,"Measured motion (no camera): %llu pairs. Over all of them %.1f%% of the picture measured (%.1f%% moving by itself, %.1f%% with the screen), %.1f%% following the screen's motion, %.1f%% the engine's own vector where the pictures could not decide, %.1f%% following their own region's, %.1f%% not known. Screen motion fitted on %llu of %llu pairs. %llu scene cuts. Last pair %.2f ms.",
            (unsigned long long)s.total_sum_pairs,100.0*double(s.total_sum[0]+s.total_sum[7])/all,100.0*double(s.total_sum[0])/all,100.0*double(s.total_sum[7])/all,
            100.0*double(s.total_sum[2]+s.total_sum[4])/all,100.0*double(s.total_sum[5])/all,100.0*double(s.total_sum[3])/all,100.0*double(s.total_sum[1]+s.total_sum[6])/all,(unsigned long long)s.screen_valid,(unsigned long long)s.screen_pairs,(unsigned long long)s.total_cuts,s.ms);return;}
    if(!s.submitted || s.submit_age_ms>2000){std::snprintf(text,capacity,"AMD flow: no new submission%s. %s Frames submitted %llu, paired %llu, skipped %llu.",
        s.submitted?" recently":" yet",s.reason,(unsigned long long)s.submitted,(unsigned long long)s.submitted_pairs,(unsigned long long)(s.busy+s.unavailable));return;}
    if(!s.samples || !s.total){std::snprintf(text,capacity,"AMD flow: frames submitting. Paired %llu / %llu, skipped %llu. Waiting for a completed pixel sample.",
        (unsigned long long)s.submitted_pairs,(unsigned long long)s.submitted,(unsigned long long)(s.busy+s.unavailable));return;}
    std::snprintf(text,capacity,"AMD flow: paired %llu / %llu frames, skipped %llu. Last completed sample: %.2f%% moving pixels, %.2f ms (frame %llu, %llu frames behind). Motion refined below a pixel in %llu pairs.",
        (unsigned long long)s.submitted_pairs,(unsigned long long)s.submitted,(unsigned long long)(s.busy+s.unavailable),100.0*double(s.accepted)/double(s.total),s.ms,
        (unsigned long long)s.sample_frame,(unsigned long long)(s.last_submitted_frame>=s.sample_frame?s.last_submitted_frame-s.sample_frame:0),(unsigned long long)s.refined_pairs);
}
}
