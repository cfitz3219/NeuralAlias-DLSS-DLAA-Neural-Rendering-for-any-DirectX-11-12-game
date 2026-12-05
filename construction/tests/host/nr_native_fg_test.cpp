// Real DX12 execution, deterministic stand-in for the NR model. All waits and
// readbacks are test-only. This proves placement/lifetimes, not model quality.
#include "test_support.hpp"
#include "fake_ngx_params.hpp"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/nr/fg_contract.hpp"
#include "host_dx12/nr/sl_consumer.hpp"
#include "host_dx12/sl_boundary/sl_boundary.hpp"
#include "host_dx12/sl_boundary/sl_tags.hpp"
#include "host_dx12/sl_proxy/sl_abi.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/settings.hpp"
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <array>
#include <vector>
#include <cmath>
#include <set>
#include <thread>

namespace {
using test::ComPtr;
using Pixel=std::array<float,4>;
test::Device d;
ComPtr<ID3D12RootSignature> root;
ComPtr<ID3D12PipelineState> pso;
std::vector<ComPtr<ID3D12DescriptorHeap>> heaps;
uint32_t creates=0,releases=0,evaluates=0;
std::set<uint32_t> alive;
std::set<int*> handles;
std::set<test::FakeParams*> allocations;
uint32_t reentrant_forwards=0;
void STDMETHODCALLTYPE ReentrantForward(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*){++reentrant_forwards;}
float delta=.125f;
bool fail=false;
bool check_busy_status=false;
uint32_t last_nr_reset=~0u, last_nr_preset=0;
int core,fg;
constexpr uint32_t W=8,H=4;
auto ReadState=D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
D3D12_COMMAND_LIST_TYPE list_type=D3D12_COMMAND_LIST_TYPE_DIRECT;
bool native_identity=true,legacy_pair=false,explicit_frame=false;
int32_t __cdecl Alloc(void** p){auto* v=new test::FakeParams;*p=v;allocations.insert(v);return 1;}
int32_t __cdecl Destroy(void* p){allocations.erase(static_cast<test::FakeParams*>(p));delete static_cast<test::FakeParams*>(p);return 1;}
int32_t __cdecl Create(void*,uint32_t feature,void*,void** p){CHECK(feature==18);auto* h=new int(++creates);*p=h;alive.insert(creates);handles.insert(h);
    // A runtime's internal submission must not recursively lock the NR mutex.
    std::thread helper([]{na::nr::Execute(d.queue.Get(),0,nullptr,ReentrantForward);});helper.join();return 1;}
int32_t __cdecl Release(void* p){++releases;handles.erase(static_cast<int*>(p));alive.erase(*static_cast<int*>(p));delete static_cast<int*>(p);return 1;}
int32_t __cdecl Eval(void* list,const void*,const void* params,void*) {
    ++evaluates;
    if(check_busy_status){
        // Before holds the native context mutex while calling the model.
        // A simultaneous overlay poll must retain the last active snapshot.
        std::thread poll([]{const auto s=na::nr::native::GetStatus();CHECK(s.active==1);CHECK(s.evaluates>0);});poll.join();
    }
    if(fail)return static_cast<int32_t>(NVSDK_NGX_Result_Fail);
    auto* p=static_cast<const test::FakeParams*>(params);
    p->Get("DLSSNR.Hint.Render.Preset",&last_nr_preset);
    const auto& look = na::settings::Get();
    const float expected = look.nr_intensity.load() / 100.f;
    for (const char* key : {"DLSSNR.Intensity", "DLSSNR.LocalStructureStrength",
                            "DLSSNR.LocalToneStrength", "DLSSNR.SkinStructureStrength"}) {
        float value = -1.f;
        CHECK(NVSDK_NGX_SUCCEED(p->Get(key, &value)));
        CHECK(value == expected);
    }
    uint32_t style = 0;
    CHECK(NVSDK_NGX_SUCCEED(p->Get("DLSSNR.Style", &style)));
    CHECK(style == look.nr_style.load());

    p->Get("DLSSNR.Reset",&last_nr_reset);
    auto* l=static_cast<ID3D12GraphicsCommandList*>(list);
    ID3D12Resource *in=nullptr,*out=nullptr,*depth=nullptr;
    p->Get("DLSSNR.Color",&in);p->Get("DLSSNR.Output",&out);p->Get("DLSSNR.Depth",&depth);
    CHECK(in && out && depth);CHECK(out->GetDesc().Format==DXGI_FORMAT_R32G32B32A32_FLOAT);
    unsigned int x=0,y=0,w=0,h=0,dw=0;
    p->Get("DLSSNR.ColorSubrectBaseX",&x);p->Get("DLSSNR.ColorSubrectBaseY",&y);
    p->Get("DLSSNR.OutputSubrectWidth",&w);p->Get("DLSSNR.OutputSubrectHeight",&h);
    p->Get("DLSSNR.DepthSubrectWidth",&dw);CHECK(dw==3);
    float sx=0,sy=0;p->Get("DLSSNR.MVecScaleX",&sx);p->Get("DLSSNR.MVecScaleY",&sy);
    CHECK(std::fabs(sx-w/3.f)<.00001f);CHECK(std::fabs(sy-h/2.f)<.00001f);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,2,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    ComPtr<ID3D12DescriptorHeap> heap;CHECK(SUCCEEDED(d.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&heap))));
    auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=in->GetDesc().Format;sd.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels=1;sd.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.device->CreateShaderResourceView(in,&sd,cpu);cpu.ptr+=d.device->GetDescriptorHandleIncrementSize(hd.Type);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};ud.Format=out->GetDesc().Format;ud.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    d.device->CreateUnorderedAccessView(out,nullptr,&ud,cpu);
    struct C{uint32_t x,y,w,h;float delta;} c{x,y,w,h,delta};
    ID3D12DescriptorHeap* hs[]={heap.Get()};l->SetDescriptorHeaps(1,hs);
    l->SetComputeRootSignature(root.Get());l->SetPipelineState(pso.Get());
    l->SetComputeRootDescriptorTable(0,heap->GetGPUDescriptorHandleForHeapStart());
    l->SetComputeRoot32BitConstants(1,5,&c,0);l->Dispatch((w+7)/8,(h+7)/8,1);heaps.push_back(heap);
    return 1;
}
na::nr::Runtime Runtime(){return {reinterpret_cast<void*>(Create),reinterpret_cast<void*>(Eval),reinterpret_cast<void*>(Release),reinterpret_cast<void*>(Alloc),reinterpret_cast<void*>(Destroy),nullptr};}
void STDMETHODCALLTYPE Forward(ID3D12CommandQueue* q,UINT n,ID3D12CommandList* const* lists){q->ExecuteCommandLists(n,lists);}
int Prepare() {
    D3D12_DESCRIPTOR_RANGE ranges[]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0},{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,1}};
    D3D12_ROOT_PARAMETER rp[2]{};rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;rp[0].DescriptorTable={2,ranges};
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;rp[1].Constants={0,0,5};
    D3D12_ROOT_SIGNATURE_DESC rd{};rd.NumParameters=2;rd.pParameters=rp;
    ComPtr<ID3DBlob> blob,err;REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&err)));
    REQUIRE(SUCCEEDED(d.device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root))));
    const char* shader="Texture2D<float4> t:register(t0); RWTexture2D<float4> o:register(u0); cbuffer C:register(b0){uint x,y,w,h;float delta;} [numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID){if(id.x<w&&id.y<h){float4 a=t[id.xy+uint2(x,y)];o[id.xy]=float4(a.rgb+delta,a.a);}}";
    ComPtr<ID3DBlob> code;REQUIRE(SUCCEEDED(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"main","cs_5_0",0,0,&code,&err)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};pd.pRootSignature=root.Get();pd.CS={code->GetBufferPointer(),code->GetBufferSize()};
    REQUIRE(SUCCEEDED(d.device->CreateComputePipelineState(&pd,IID_PPV_ARGS(&pso))));return 0;
}
struct Image{ComPtr<ID3D12Resource> texture,upload,readback;D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};uint32_t x,y;DXGI_FORMAT format;};
uint32_t Bytes(DXGI_FORMAT f){return f==DXGI_FORMAT_R32G32B32A32_FLOAT?16:f==DXGI_FORMAT_R16G16B16A16_FLOAT?8:4;}
void Encode(void* dest,Pixel p,DXGI_FORMAT f){
    if(f==DXGI_FORMAT_R32G32B32A32_FLOAT)memcpy(dest,p.data(),16);
    else if(f==DXGI_FORMAT_R16G16B16A16_FLOAT){auto* v=static_cast<uint16_t*>(dest);for(int i=0;i<4;++i)v[i]=DirectX::PackedVector::XMConvertFloatToHalf(p[i]);}
    else {uint32_t v=static_cast<uint32_t>(std::lround(p[0]*1023))|(static_cast<uint32_t>(std::lround(p[1]*1023))<<10)|(static_cast<uint32_t>(std::lround(p[2]*1023))<<20)|(static_cast<uint32_t>(std::lround(p[3]*3))<<30);memcpy(dest,&v,4);}
}
Pixel Decode(const void* data,DXGI_FORMAT f){Pixel p{};if(f==DXGI_FORMAT_R32G32B32A32_FLOAT)memcpy(p.data(),data,16);
    else if(f==DXGI_FORMAT_R16G16B16A16_FLOAT){auto* v=static_cast<const uint16_t*>(data);for(int i=0;i<4;++i)p[i]=DirectX::PackedVector::XMConvertHalfToFloat(v[i]);}
    else {uint32_t v;memcpy(&v,data,4);p={float(v&1023)/1023,float((v>>10)&1023)/1023,float((v>>20)&1023)/1023,float(v>>30)/3};}return p;}
int Make(test::List& list,Image& im,uint32_t bx,uint32_t by,uint32_t w,bool hud,DXGI_FORMAT format) {
    im.x=bx;im.y=by;im.format=format;
    im.texture=test::CreateTexture(d.device.Get(),w+4,H+4,format,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_FLAG_NONE);REQUIRE(im.texture);
    auto desc=im.texture->GetDesc();UINT64 total=0;d.device->GetCopyableFootprints(&desc,0,1,0,&im.fp,nullptr,nullptr,&total);
    im.upload=test::CreateBuffer(d.device.Get(),total,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
    im.readback=test::CreateBuffer(d.device.Get(),total,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
    void* data=nullptr;REQUIRE(SUCCEEDED(im.upload->Map(0,nullptr,&data)));
    for(uint32_t y=0;y<desc.Height;++y)for(uint32_t x=0;x<desc.Width;++x){
        Pixel p{.875f,.875f,.875f,1};if(x>=bx&&x<bx+w&&y>=by&&y<by+H)p={.25f,.25f,.25f,1};
        if(hud&&x==bx&&y>=by&&y<by+H)p={.5f,.5f,.5f,1};
        Encode(static_cast<char*>(data)+y*im.fp.Footprint.RowPitch+x*Bytes(format),p,format);
    }im.upload->Unmap(0,nullptr);
    D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=im.upload.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;src.PlacedFootprint=im.fp;
    dst.pResource=im.texture.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;list.list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    auto b=test::Transition(im.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,ReadState);list.list->ResourceBarrier(1,&b);return 0;
}
void Read(test::List& list,Image& im,D3D12_RESOURCE_STATES state=ReadState){auto b=test::Transition(im.texture.Get(),state,D3D12_RESOURCE_STATE_COPY_SOURCE);list.list->ResourceBarrier(1,&b);
    D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=im.texture.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;dst.pResource=im.readback.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=im.fp;
    list.list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list.list->ResourceBarrier(1,&b);}
void CheckImage(Image& im,uint32_t w,bool hud,bool enhanced,bool padding=true){void* data=nullptr;CHECK(SUCCEEDED(im.readback->Map(0,nullptr,&data)));if(!data)return;
    auto desc=im.texture->GetDesc();bool all=true;
    for(uint32_t y=0;y<desc.Height;++y)for(uint32_t x=0;x<desc.Width;++x){if(!padding && !(x>=im.x&&x<im.x+w&&y>=im.y&&y<im.y+H))continue;float want=.875f;
        if(x>=im.x&&x<im.x+w&&y>=im.y&&y<im.y+H)want=x==im.x?(hud?.5f:.25f):enhanced?.375f:.25f;
        const auto got=Decode(static_cast<char*>(data)+y*im.fp.Footprint.RowPitch+x*Bytes(im.format),im.format);
        for(int c=0;c<3;++c)all &= std::fabs(got[c]-want)<.002f;all &= got[3]==1;
    }im.readback->Unmap(0,nullptr);CHECK(all);
}
void Params(test::FakeParams& p,Image& b,Image& h,ID3D12Resource* depth,ID3D12Resource* mv,uint64_t id,uint32_t w){
    p.Set("DLSSG.Backbuffer",b.texture.Get());p.Set("DLSSG.HUDLess",h.texture.Get());p.Set("DLSSG.Depth",depth);p.Set("DLSSG.MVecs",mv);
    if(native_identity)p.Set("DLSSG.BackbufferFrameID",static_cast<unsigned long long>(id));p.Set("DLSSG.ColorBuffersHDR",b.format==DXGI_FORMAT_R32G32B32A32_FLOAT?0u:1u);
    p.Set("DLSSG.MvecScaleX",1.f/3);p.Set("DLSSG.MvecScaleY",1.f/2);
    const char* names[]={"InputBackbuffer","HUDLess","Depth","MVecs"};const uint32_t xs[]={b.x,h.x,0,0},ys[]={b.y,h.y,0,0};
    for(int i=0;i<4;++i){char key[100];const char* suffix[]={"BaseX","BaseY","Width","Height"};const uint32_t v[]={xs[i],ys[i],i<2?w:3,i<2?H:2};
        for(int j=0;j<4;++j){snprintf(key,sizeof(key),"DLSSG.%sSubrect%s",names[i],suffix[j]);p.Set(key,v[j]);}}
}
int Frame(uint64_t id,uint32_t w= W,DXGI_FORMAT fmt=DXGI_FORMAT_R32G32B32A32_FLOAT,bool discard=false,bool backlog=false,bool enabled=true,bool toggle_inner=false){
    test::List list;REQUIRE(list.Create(d.device.Get(),list_type));Image b,h;REQUIRE(Make(list,b,1,2,w,true,fmt)==0);REQUIRE(Make(list,h,2,1,w,false,fmt)==0);
    auto depth=test::CreateTexture(d.device.Get(),3,2,DXGI_FORMAT_R32_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_NONE);
    auto mv=test::CreateTexture(d.device.Get(),3,2,DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_NONE);
    D3D12_RESOURCE_BARRIER guides[]={test::Transition(depth.Get(),D3D12_RESOURCE_STATE_COMMON,ReadState),test::Transition(mv.Get(),D3D12_RESOURCE_STATE_COMMON,ReadState)};
    const bool missing=id>=40 && id<=43;
    if(missing)for(auto& guide:guides)guide.Transition.StateAfter=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list.list->ResourceBarrier(2,guides);
    test::FakeParams p;Params(p,b,h,depth.Get(),mv.Get(),id,w);na::nr::native::Prepare(list.list.Get());
    na::nr::native::MarkSwapchainBuffer(b.texture.Get());
    na::settings::Get().nr_enabled=enabled;
    enabled = enabled && na::settings::Get().nr_intensity.load()!=0;
    const auto before=evaluates;
    if(id==0){
        // Diagnostic-only observations: do not submit these artificial barriers.
        using E=na::nr::states::Evidence;
        auto split=guides[0];split.Flags=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
        na::nr::states::Observe(list.list.Get(),1,&split);
        na::nr::native::Before(list.list.Get(),&core,&fg,&p,Runtime());
        const auto missing_status=na::nr::native::GetStatus();
        CHECK(evaluates==before && !missing_status.input_states_known);
        CHECK(missing_status.input_evidence[0]==static_cast<unsigned>(E::Known));
        CHECK(missing_status.input_evidence[2]==static_cast<unsigned>(E::SplitPending));
        CHECK(missing_status.input_evidence[3]==static_cast<unsigned>(E::Known));
        CHECK(missing_status.input_states[2]==~0u && missing_status.color_state==static_cast<unsigned>(ReadState));
        na::nr::states::InvalidateEnhanced(list.list.Get());
        D3D12_RESOURCE_STATES observed{};
        CHECK(na::nr::states::Inspect(list.list.Get(),depth.Get(),observed)==E::EnhancedInvalidated);
        CHECK(static_cast<unsigned>(observed)==~0u);
        na::nr::states::Reset(list.list.Get());
        CHECK(na::nr::states::Inspect(list.list.Get(),depth.Get(),observed)==E::NoTransition);
        D3D12_RESOURCE_BARRIER colors[]={test::Transition(b.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,ReadState),test::Transition(h.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,ReadState)};
        na::nr::states::Observe(list.list.Get(),2,colors);
        na::nr::states::Observe(list.list.Get(),2,guides);
    }
    Image fg_hud;
    if(missing){
        // Only color transition is observed. HUD really remains ALL_SHADER_READ
        // on DIRECT; guides really remain NON_PIXEL. Never guess equality.
        na::nr::states::Reset(list.list.Get());
        auto color=test::Transition(b.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,ReadState);
        na::nr::states::Observe(list.list.Get(),1,&color);
    }
    for(uint32_t m=1;m<=(legacy_pair?1u:3u);++m){
        if(toggle_inner && m==2)na::settings::Get().nr_enabled=!enabled;
        if(!legacy_pair){p.Set("DLSSG.MultiFrameCount",3u);p.Set("DLSSG.MultiFrameIndex",m);}
        {
            na::nr::native::InputOverride override;
            if(explicit_frame){
                auto f=na::nr::ReadFgContract(&p);
                na::nr::native::FrameStates states{};
                for(auto& state:states.values)state=ReadState;
                const bool recorded=na::nr::native::RecordFrame(list.list.Get(),&core,&fg,f,Runtime(),states);
                CHECK(recorded==(enabled&&!fail));
            } else na::nr::native::Before(list.list.Get(),&core,&fg,&p,Runtime(),&override);
            if(missing && enabled){
                ID3D12Resource* replacement=nullptr;p.Get("DLSSG.HUDLess",&replacement);
                CHECK(replacement && replacement!=h.texture.Get());
                const auto status=na::nr::native::GetStatus();
                CHECK(status.input_evidence[1]==static_cast<unsigned>(na::nr::states::Evidence::NgxReadContract));
                CHECK(status.input_states[1]==~0u); // permission to read, no fake exact state
                if(m==(legacy_pair?1u:3u)){
                    fg_hud.texture=replacement;fg_hud.x=h.x;fg_hud.y=h.y;fg_hud.format=h.format;fg_hud.fp=h.fp;
                    fg_hud.readback=test::CreateBuffer(d.device.Get(),h.readback->GetDesc().Width,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
                    Read(list,fg_hud,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
            }
        }
        ID3D12Resource* restored=nullptr;p.Get("DLSSG.HUDLess",&restored);CHECK(restored==h.texture.Get());
    }
    CHECK(evaluates==before+(enabled?1:0));
    if(enabled&&!fail)CHECK(na::nr::native::GetStatus().active);
    if(enabled){const auto status=na::nr::native::GetStatus();CHECK(status.backbuffer_is_swapchain && !status.output_real_present);
        CHECK(status.input_states_ready && status.input_states_known==!missing && status.color_state==static_cast<uint32_t>(ReadState) && status.hudless_state==(missing?~0u:static_cast<uint32_t>(ReadState)));}
    // Original FG sees the already-modified pair, on its own command list.
    Read(list,b);Read(list,h);REQUIRE(SUCCEEDED(list.list->Close()));
    if(discard){na::nr::OnCommandListReset(list.list.Get());na::nr::native::Maintain();return 0;}
    ComPtr<ID3D12Fence> gate;if(backlog){REQUIRE(SUCCEEDED(d.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))));REQUIRE(SUCCEEDED(d.queue->Wait(gate.Get(),1)));}
    ID3D12CommandList* ls[]={list.list.Get()};na::nr::Execute(d.queue.Get(),1,ls,Forward);
    if(backlog){const auto current=creates;na::nr::native::Release(&core,&fg);na::nr::OnCommandListReset(list.list.Get());na::nr::native::Maintain();CHECK(alive.count(current)==1);REQUIRE(SUCCEEDED(gate->Signal(1)));}
    d.WaitIdle();CHECK(d.device->GetDeviceRemovedReason()==S_OK);
    if(!fail){CheckImage(b,w,true,enabled&&delta!=0);CheckImage(h,w,false,enabled&&delta!=0&&!missing);if(missing && enabled)CheckImage(fg_hud,w,false,delta!=0,false);}
    na::nr::OnCommandListReset(list.list.Get());na::nr::native::Maintain();heaps.clear();return 0;
}
}
// This executable also supplies the tiny public SL API surface needed to
// exercise the real consumer and original-retag trampoline on a real GPU.
struct SlToken {
    virtual uint32_t Value()const{return value;}
    uint8_t header[32]{};uint32_t value=0;
    SlToken(){memcpy(header+8,na::sl::kFrameTokenGuid,16);uint64_t version=1;memcpy(header+24,&version,8);}
};
ComPtr<ID3D12Resource> sl_generated_source;
std::vector<ComPtr<ID3D12Resource>> sl_kept_copies;
extern "C" __declspec(dllexport) __declspec(noinline) int32_t slGetNewFrameToken(void** out,const uint32_t* index){
    static SlToken token;token.value=*index;*out=&token;return 0;
}
extern "C" __declspec(dllexport) __declspec(noinline) int32_t slSetConstants(const void*,const void*,const void*){return 0;}
extern "C" __declspec(dllexport) __declspec(noinline) int32_t slSetTagForFrame(const void*,const void*,const void* tags,uint32_t count,void* command){
    auto* list=static_cast<ID3D12GraphicsCommandList*>(command);
    for(uint32_t i=0;i<count;++i){
        const auto* bytes=static_cast<const uint8_t*>(tags)+64*i;
        na::slb::abi::RawTag tag;
        CHECK(na::slb::abi::DecodeTag(bytes,64,reinterpret_cast<const uint8_t*>(na::slb::abi::TagResourcePointer(bytes)),112,tag));
        if(tag.buffer_type!=na::slb::abi::kBufferHudlessColor || !tag.resource || tag.lifecycle==na::slb::abi::kValidUntilPresent)continue;
        auto* source=reinterpret_cast<ID3D12Resource*>(tag.resource);const auto desc=source->GetDesc();
        sl_generated_source=test::CreateTexture(d.device.Get(),static_cast<uint32_t>(desc.Width),desc.Height,desc.Format,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_FLAG_NONE);
        CHECK(!!sl_generated_source);sl_kept_copies.push_back(sl_generated_source);
        auto b=test::Transition(source,static_cast<D3D12_RESOURCE_STATES>(tag.state),D3D12_RESOURCE_STATE_COPY_SOURCE);list->ResourceBarrier(1,&b);
        list->CopyResource(sl_generated_source.Get(),source);std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
        b=test::Transition(sl_generated_source.Get(),D3D12_RESOURCE_STATE_COPY_DEST,ReadState);list->ResourceBarrier(1,&b);
    }
    return 0;
}
int StreamlineConsumerAudit(){
    d.WaitIdle();D3D12_COMMAND_QUEUE_DESC qd{};d.queue.Reset();
    REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&qd,IID_PPV_ARGS(&d.queue))));
    list_type=D3D12_COMMAND_LIST_TYPE_DIRECT;ReadState=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    REQUIRE(na::slb::InstallForModuleForTests(GetModuleHandleW(nullptr)));
    REQUIRE(na::nr::slconsumer::Start());na::nr::SetRuntime(Runtime());na::settings::Get().nr_enabled=1;
    using TagFn=int32_t(__cdecl*)(const void*,const void*,const void*,uint32_t,void*);
    using ConstFn=int32_t(__cdecl*)(const void*,const void*,const void*);
    auto tag_fn=reinterpret_cast<TagFn>(GetProcAddress(GetModuleHandleW(nullptr),"slSetTagForFrame"));
    auto const_fn=reinterpret_cast<ConstFn>(GetProcAddress(GetModuleHandleW(nullptr),"slSetConstants"));
    HWND window=test::CreateTestWindow(L"SL NR consumer",32,32);REQUIRE(window);
    DXGI_SWAP_CHAIN_DESC1 desc{};desc.Width=W+4;desc.Height=H+4;desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count=1;desc.BufferCount=2;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain;REQUIRE(SUCCEEDED(d.factory->CreateSwapChainForHwnd(d.queue.Get(),window,&desc,nullptr,nullptr,&chain)));
    for(uint32_t frame=1;frame<=24;++frame){
        if(frame==9){desc.Width=W+6;REQUIRE(SUCCEEDED(chain->ResizeBuffers(2,desc.Width,desc.Height,desc.Format,0)));}
        const uint32_t width=desc.Width-4;const bool enabled=frame!=5;
        na::settings::Get().nr_enabled=enabled;
        test::List producer;REQUIRE(producer.Create(d.device.Get()));Image full,hud;
        REQUIRE(Make(producer,full,0,0,width,true,desc.Format)==0);REQUIRE(Make(producer,hud,0,0,width,false,desc.Format)==0);
        auto original=full.texture;full.texture.Reset();REQUIRE(SUCCEEDED(chain->GetBuffer(0,IID_PPV_ARGS(&full.texture))));
        auto b=test::Transition(original.Get(),ReadState,D3D12_RESOURCE_STATE_COPY_SOURCE);producer.list->ResourceBarrier(1,&b);
        b=test::Transition(full.texture.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_DEST);producer.list->ResourceBarrier(1,&b);
        producer.list->CopyResource(full.texture.Get(),original.Get());
        b=test::Transition(full.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PRESENT);producer.list->ResourceBarrier(1,&b);
        auto depth=test::CreateTexture(d.device.Get(),3,2,DXGI_FORMAT_R32_FLOAT,ReadState,D3D12_RESOURCE_FLAG_NONE);
        auto motion=test::CreateTexture(d.device.Get(),3,2,DXGI_FORMAT_R16G16_FLOAT,ReadState,D3D12_RESOURCE_FLAG_NONE);
        alignas(8) uint8_t resources[4][112]{},tags[5][64]{},viewport[40]{},constants[464]{};
        auto put=[](uint8_t* data,size_t at,const auto& value){memcpy(data+at,&value,sizeof(value));};
        uint64_t version=1;memcpy(viewport+8,na::sl::kViewportGuid,16);put(viewport,24,version);
        memcpy(constants+8,na::sl::kConstantsGuid,16);put(constants,24,version);
        na::fg::Camera camera{};for(auto* matrix:{camera.view_to_clip,camera.clip_to_view,camera.clip_to_previous,camera.previous_to_clip})for(int i=0;i<4;++i)matrix[i*4+i]=1;
        camera.motion_scale[0]=1.f/3;camera.motion_scale[1]=1.f/2;
        memcpy(constants+32,&camera,412);constants[32+412+1]=1; // camera motion included
        SlToken token;token.value=frame;CHECK(const_fn(constants,&token,viewport)==0);
        ID3D12Resource* sources[]={hud.texture.Get(),depth.Get(),motion.Get()};uint32_t types[]={2,0,1};
        for(int i=0;i<3;++i){auto* r=resources[i];auto* t=tags[i];memcpy(r+8,na::slb::abi::kResourceGuid,16);put(r,24,version);
            put(r,40,sources[i]);uint32_t state=ReadState;put(r,64,state);auto rd=sources[i]->GetDesc();uint32_t resource_width=static_cast<uint32_t>(rd.Width);
            put(r,68,resource_width);put(r,72,rd.Height);put(r,76,rd.Format);memcpy(t+8,na::slb::abi::kResourceTagGuid,16);put(t,24,version);put(t,32,r);put(t,40,types[i]);}
        const bool subrect=frame>=17,immutable=frame>=10 && frame<17,ui_alpha=frame>=21;
        if(immutable){
            uint32_t lifecycle=1;put(tags[0],44,lifecycle);
            b=test::Transition(hud.texture.Get(),ReadState,D3D12_RESOURCE_STATE_COPY_SOURCE);producer.list->ResourceBarrier(1,&b);
        }
        if(subrect){
            uint32_t extent_width=width,extent_height=H,type=53;
            put(tags[0],56,extent_width);put(tags[0],60,extent_height);
            memcpy(tags[3]+8,na::slb::abi::kResourceTagGuid,16);put(tags[3],24,version);put(tags[3],40,type);
            put(tags[3],56,extent_width);put(tags[3],60,extent_height);
        }
        if(ui_alpha){
            auto* r=resources[3];auto* t=tags[4];memcpy(r+8,na::slb::abi::kResourceGuid,16);put(r,24,version);
            auto* source=original.Get();put(r,40,source);uint32_t state=D3D12_RESOURCE_STATE_COPY_SOURCE;put(r,64,state);
            memcpy(t+8,na::slb::abi::kResourceTagGuid,16);put(t,24,version);put(t,32,r);uint32_t type=23;put(t,40,type);
            put(t,56,width);put(t,60,H);
        }
        REQUIRE(tag_fn(&token,viewport,tags,ui_alpha?5u:subrect?4u:3u,producer.list.Get())==0);
        // The game overwrites its short-lived HUD-free texture immediately.
        if(immutable){b=test::Transition(hud.texture.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,ReadState);producer.list->ResourceBarrier(1,&b);}
        else {b=test::Transition(hud.texture.Get(),ReadState,D3D12_RESOURCE_STATE_COPY_DEST);producer.list->ResourceBarrier(1,&b);
        producer.list->CopyResource(hud.texture.Get(),original.Get());std::swap(b.Transition.StateBefore,b.Transition.StateAfter);producer.list->ResourceBarrier(1,&b);}
        REQUIRE(SUCCEEDED(producer.list->Close()));ID3D12CommandList* lists[]={producer.list.Get()};na::nr::Execute(d.queue.Get(),1,lists,Forward);
        na::slb::PresentEvent event;event.proxy_id=100;event.real_serial=frame;event.stream_epoch=frame<9?1:2;event.game_facing=chain.Get();event.base=chain.Get();
        event.association=na::slb::Association::Unique;event.frame_token=frame;event.viewport=0;
        const auto before=evaluates;
        na::nr::slconsumer::ConsumeForTests(event,d.queue.Get(),DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        CHECK(evaluates==before+(enabled?1:0));CHECK(na::nr::slconsumer::OwnsDevice(d.device.Get()));
        event.kind=na::slb::PresentKind::Retry;na::nr::slconsumer::ConsumeForTests(event,d.queue.Get(),DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);CHECK(evaluates==before+(enabled?1:0));
        test::List read;REQUIRE(read.Create(d.device.Get()));Image generated=full;generated.texture=sl_generated_source;
        generated.readback=test::CreateBuffer(d.device.Get(),full.readback->GetDesc().Width,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        Read(read,full,D3D12_RESOURCE_STATE_PRESENT);Read(read,generated,ReadState);
        test::FakeParams p;Params(p,full,hud,depth.Get(),motion.Get(),frame,W);
        na::nr::native::Before(read.list.Get(),&core,&fg,&p,Runtime());CHECK(evaluates==before+(enabled?1:0)); // no second NR inside FG
        REQUIRE(SUCCEEDED(read.list->Close()));ID3D12CommandList* reads[]={read.list.Get()};d.queue->ExecuteCommandLists(1,reads);d.WaitIdle();
        for(auto* image:{&full,&generated}){void* data=nullptr;REQUIRE(SUCCEEDED(image->readback->Map(0,nullptr,&data)));
            for(uint32_t y=0;y<desc.Height;++y)for(uint32_t x=0;x<desc.Width;++x){
                const bool scene=x<width && y<H;float expected=scene?.25f:.875f;
                if(image==&full && x==0 && y<H)expected=.5f;
                if(enabled && (!subrect || scene) && !(ui_alpha && image==&full))expected+=delta;
                const auto actual=Decode(static_cast<char*>(data)+y*image->fp.Footprint.RowPitch+x*8,desc.Format);
                for(int c=0;c<3;++c)CHECK(std::fabs(actual[c]-expected)<.002f);
            }image->readback->Unmap(0,nullptr);}
        na::nr::OnCommandListReset(producer.list.Get());na::nr::native::Maintain();heaps.clear();sl_kept_copies.clear();
    }
    na::nr::slconsumer::ForgetStream(100);CHECK(!na::nr::slconsumer::OwnsDevice(d.device.Get()));
    na::nr::native::Maintain();
    na::nr::slconsumer::Shutdown(Runtime());na::slb::SetCallbacks({});sl_generated_source.Reset();chain.Reset();DestroyWindow(window);
    return 0;
}
int SnapshotLeaseAudit(){
    test::List list;REQUIRE(list.Create(d.device.Get()));
    auto payload=std::make_shared<int>(7);std::weak_ptr<int> lifetime=payload;
    auto lease=na::nr::native::RetainRecording(list.list.Get(),payload);REQUIRE(!!lease);
    payload.reset();CHECK(!lifetime.expired());CHECK(!lease.Ready(d.queue.Get()));
    CHECK(lease.SubmissionOrder(d.queue.Get())==0);
    ComPtr<ID3D12CommandQueue> other;D3D12_COMMAND_QUEUE_DESC qd{};
    REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&qd,IID_PPV_ARGS(&other))));
    ComPtr<ID3D12Fence> gate;REQUIRE(SUCCEEDED(d.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))));
    REQUIRE(SUCCEEDED(d.queue->Wait(gate.Get(),1))); // test-only delayed producer
    REQUIRE(SUCCEEDED(list.list->Close()));ID3D12CommandList* lists[]={list.list.Get()};
    na::nr::Execute(d.queue.Get(),1,lists,Forward);
    CHECK(lease.Ready(d.queue.Get()));CHECK(!lease.Ready(other.Get()));CHECK(!lease.Retired());
    const auto submitted_order=lease.SubmissionOrder(d.queue.Get());CHECK(submitted_order>0);
    CHECK(lease.SubmissionOrder(other.Get())==0);
    na::nr::OnCommandListReset(list.list.Get());na::nr::native::Maintain();
    CHECK(!lease.Retired());CHECK(!lifetime.expired());
    REQUIRE(SUCCEEDED(gate->Signal(1)));d.WaitIdle();na::nr::native::Maintain();
    CHECK(lease.Ready(other.Get()));CHECK(lease.Retired());
    CHECK(lease.SubmissionOrder(d.queue.Get())==submitted_order);
    CHECK(lease.SubmissionOrder(other.Get())==0); // completion is not cross-queue ordering
    CHECK(lifetime.expired());lease={};
    list.Reset();auto discarded_payload=std::make_shared<int>(8);std::weak_ptr<int> discarded=discarded_payload;
    auto unused=na::nr::native::RetainRecording(list.list.Get(),discarded_payload);discarded_payload.reset();
    REQUIRE(SUCCEEDED(list.list->Close()));na::nr::OnCommandListReset(list.list.Get());na::nr::native::Maintain();
    CHECK(unused.Retired());CHECK(!unused.Ready(d.queue.Get()));unused={};CHECK(discarded.expired());
    // CPU Close and pointer/lock order must not replace actual GPU batch order.
    test::List a,b;REQUIRE(a.Create(d.device.Get()));REQUIRE(b.Create(d.device.Get()));
    auto la=na::nr::native::RetainRecording(a.list.Get(),std::make_shared<int>(1));
    auto lb=na::nr::native::RetainRecording(b.list.Get(),std::make_shared<int>(2));
    REQUIRE(la && lb);
    REQUIRE(SUCCEEDED(b.list->Close()));REQUIRE(SUCCEEDED(a.list->Close()));
    ID3D12CommandList* ab[]{a.list.Get(),b.list.Get()};
    na::nr::Execute(d.queue.Get(),2,ab,Forward);
    CHECK(la.SubmissionOrder(d.queue.Get())<lb.SubmissionOrder(d.queue.Get()));
    const auto first_b=lb.SubmissionOrder(d.queue.Get());
    d.WaitIdle();
    ID3D12CommandList* ba[]{b.list.Get(),a.list.Get()};
    na::nr::Execute(d.queue.Get(),2,ba,Forward);
    CHECK(lb.SubmissionOrder(d.queue.Get())>first_b);
    CHECK(lb.SubmissionOrder(d.queue.Get())<la.SubmissionOrder(d.queue.Get()));
    d.WaitIdle();
    na::nr::OnCommandListReset(a.list.Get());na::nr::OnCommandListReset(b.list.Get());na::nr::native::Maintain();
    return 0;
}
int ResizeRetentionAudit(bool enabled){
    na::nr::native::Release(&core,nullptr);na::nr::native::Maintain();
    HWND window=test::CreateTestWindow(L"NR audit",32,32);REQUIRE(window);
    DXGI_SWAP_CHAIN_DESC1 desc{};desc.Width=W+4;desc.Height=H+4;
    desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;desc.SampleDesc.Count=1;
    desc.BufferCount=2;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain;REQUIRE(SUCCEEDED(d.factory->CreateSwapChainForHwnd(d.queue.Get(),window,&desc,nullptr,nullptr,&chain)));
    test::List list;REQUIRE(list.Create(d.device.Get()));Image b,h;
    REQUIRE(Make(list,b,1,2,W,true,desc.Format)==0);REQUIRE(Make(list,h,2,1,W,false,desc.Format)==0);
    auto upload_color=b.texture;b.texture.Reset();REQUIRE(SUCCEEDED(chain->GetBuffer(0,IID_PPV_ARGS(&b.texture))));
    D3D12_RESOURCE_BARRIER init[]={test::Transition(upload_color.Get(),ReadState,D3D12_RESOURCE_STATE_COPY_SOURCE),
        test::Transition(b.texture.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_DEST)};
    list.list->ResourceBarrier(2,init);list.list->CopyResource(b.texture.Get(),upload_color.Get());
    auto color_ready=test::Transition(b.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,ReadState);list.list->ResourceBarrier(1,&color_ready);
    auto depth=test::CreateTexture(d.device.Get(),3,2,DXGI_FORMAT_R32_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_NONE);
    auto mv=test::CreateTexture(d.device.Get(),3,2,DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_NONE);
    D3D12_RESOURCE_BARRIER guides[]={test::Transition(depth.Get(),D3D12_RESOURCE_STATE_COMMON,ReadState),test::Transition(mv.Get(),D3D12_RESOURCE_STATE_COMMON,ReadState)};
    list.list->ResourceBarrier(2,guides);test::FakeParams p;Params(p,b,h,depth.Get(),mv.Get(),100,W);
    p.Set("DLSSG.MultiFrameCount",1u);p.Set("DLSSG.MultiFrameIndex",1u);
    na::settings::Get().nr_enabled=enabled;na::nr::native::Prepare(list.list.Get());
    na::nr::native::Before(list.list.Get(),&core,&fg,&p,Runtime());
    auto present=test::Transition(b.texture.Get(),ReadState,D3D12_RESOURCE_STATE_PRESENT);list.list->ResourceBarrier(1,&present);
    REQUIRE(SUCCEEDED(list.list->Close()));ID3D12CommandList* lists[]={list.list.Get()};
    ComPtr<ID3D12Fence> resize_gate;REQUIRE(SUCCEEDED(d.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&resize_gate))));
    REQUIRE(SUCCEEDED(d.queue->Wait(resize_gate.Get(),1)));
    na::nr::Execute(d.queue.Get(),1,lists,Forward);
    b.texture->AddRef();const auto refs_before=b.texture->Release();
    na::nr::native::RetireBackbuffer(b.texture.Get());
    b.texture->AddRef();const auto refs_after=b.texture->Release();
    CHECK(refs_after==refs_before); // blocked submission must keep game refs too
    REQUIRE(SUCCEEDED(resize_gate->Signal(1)));d.WaitIdle();
    na::nr::native::Release(&core,&fg);na::nr::native::Maintain();
    na::nr::native::RetireBackbuffer(b.texture.Get());
    // A failed resize leaves the old swapchain usable. Keep the injected
    // feature alive until its recording is reset, despite dropping game refs.
    const auto releases_before_resize=releases;
    CHECK(FAILED(chain->ResizeBuffers(2,W+6,H+6,desc.Format,0))); // our test still holds b
    CHECK(releases==releases_before_resize);
    CHECK(d.device->GetDeviceRemovedReason()==S_OK);
    na::nr::native::RetireBackbuffer(b.texture.Get());
    b.texture.Reset();h.texture.Reset();upload_color.Reset();depth.Reset();mv.Reset();heaps.clear();
    const auto before=chain->ResizeBuffers(2,W+6,H+6,desc.Format,0);
    // The exact same completed-but-not-reset command-list lifetime is tested
    // with NR off and on. Reset happens only after the first ResizeBuffers.
    list.Reset();REQUIRE(SUCCEEDED(list.list->Close()));na::nr::native::Maintain();
    const auto after=chain->ResizeBuffers(2,W+8,H+8,desc.Format,0);
    std::printf("resize nr=%u before_reset=0x%08lX after_reset=0x%08lX\n",enabled,static_cast<unsigned long>(before),static_cast<unsigned long>(after));
    CHECK(SUCCEEDED(before));CHECK(SUCCEEDED(after));
    chain.Reset();DestroyWindow(window);return 0;
}
int main(){
    na::settings::Get().nr_intensity = 37;
    na::settings::Get().nr_style = 2;
    CHECK(na::nr::states::CanTransitionOn(D3D12_COMMAND_LIST_TYPE_COMPUTE,D3D12_RESOURCE_STATE_COMMON));
    CHECK(na::nr::states::CanTransitionOn(D3D12_COMMAND_LIST_TYPE_COMPUTE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    CHECK(!na::nr::states::CanTransitionOn(D3D12_COMMAND_LIST_TYPE_COMPUTE,D3D12_RESOURCE_STATE_RENDER_TARGET));
    CHECK(!na::nr::states::CanTransitionOn(D3D12_COMMAND_LIST_TYPE_COMPUTE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    ComPtr<ID3D12Debug> debug;if(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))debug->EnableDebugLayer();
    if(!test::CreateDevice(d))return test::SkipNoDevice("nr_native_fg_test");ComPtr<ID3D12InfoQueue> info;d.device.As(&info);
    REQUIRE(na::nr::states::InstallEnhancedInvalidation());
    REQUIRE(na::observe::InstallListResetTracking(d.device.Get(),na::nr::OnCommandListReset,na::nr::states::Observe));
    REQUIRE(Prepare()==0);
    REQUIRE(ResizeRetentionAudit(false)==0);REQUIRE(ResizeRetentionAudit(true)==0);
    REQUIRE(Frame(40,W,DXGI_FORMAT_R32G32B32A32_FLOAT,false,false,true,true)==0);
    REQUIRE(Frame(41,W,DXGI_FORMAT_R32G32B32A32_FLOAT,false,false,false,true)==0);
    REQUIRE(Frame(42)==0); // re-enable at the next real-frame boundary
    REQUIRE(Frame(43)==0);CHECK(last_nr_reset==0);
    na::nr::native::After(&core,&fg,static_cast<int32_t>(NVSDK_NGX_Result_Fail));
    CHECK(!na::nr::native::GetStatus().active);
    REQUIRE(Frame(44)==0);CHECK(last_nr_reset==1);
    REQUIRE(Frame(45)==0);CHECK(last_nr_reset==0);
    na::nr::native::Release(&core,nullptr);na::nr::native::Maintain();
    na::nr::native::Release(&core,nullptr);
    REQUIRE(SnapshotLeaseAudit()==0);
    explicit_frame=true;REQUIRE(Frame(101)==0);REQUIRE(Frame(102)==0);
    explicit_frame=false;na::nr::native::Release(&core,nullptr);
    REQUIRE(Frame(0)==0); // zero identity, MFG evaluates NR once
    check_busy_status=true;
    CHECK(na::nr::native::GetStatus().gpu_samples>0);
    na::settings::Get().nr_model=1;
    REQUIRE(Frame(1,W,DXGI_FORMAT_R32G32B32A32_FLOAT,true)==0); // discard and retry same identity
    CHECK(last_nr_preset==1);
    check_busy_status=false;
    na::settings::Get().nr_model=2;
    REQUIRE(Frame(1)==0);
    CHECK(last_nr_preset==1);
    REQUIRE(Frame(2)==0);CHECK(last_nr_preset==2);
    for(uint64_t i=3;i<23;++i)REQUIRE(Frame(i,i<18 || i%2?W:W+2)==0); // stable feature pool recycling, then quality/extent changes
    REQUIRE(Frame(23,W,DXGI_FORMAT_R32G32B32A32_FLOAT,false,false,false)==0);
    na::settings::Get().nr_intensity=0;
    REQUIRE(Frame(24)==0); // enabled at zero must preserve both native FG inputs
    na::settings::Get().nr_intensity=37;
    REQUIRE(Frame(25)==0); // off/on
    fail=true;REQUIRE(Frame(26)==0);fail=false;REQUIRE(Frame(26)==0); // failed recorded evaluation retires before retry
    delta=0;REQUIRE(Frame(27,W,DXGI_FORMAT_R16G16B16A16_FLOAT)==0);REQUIRE(Frame(28,W,DXGI_FORMAT_R10G10B10A2_UNORM)==0);
    delta=.125f;REQUIRE(Frame(29,W,DXGI_FORMAT_R32G32B32A32_FLOAT,false,true)==0); // release while GPU blocked
    na::nr::native::Release(&core,nullptr);na::nr::native::Maintain();CHECK(creates==releases);
    REQUIRE(Frame(30)==0);const auto before_shutdown=releases;
    na::nr::native::CoreShutdown(&core);CHECK(releases==before_shutdown);
    const auto orphaned=handles.size();for(auto* h:handles){alive.erase(*h);delete h;}handles.clear();
    for(auto* p:allocations)delete p;allocations.clear(); // fake core owns shutdown cleanup
    REQUIRE(Frame(0)==0); // fresh core/feature incarnation may restart frame IDs
    na::nr::native::Release(&core,nullptr);na::nr::native::Maintain();CHECK(creates==releases+orphaned);
    CHECK(allocations.empty() && handles.empty() && reentrant_forwards==creates);
    native_identity=false;na::nr::native::Register(&core,&fg);CHECK(na::nr::native::OwnsRoute());
    REQUIRE(Frame(0)==0);REQUIRE(Frame(1)==0); // missing optional ID, explicit MFG group
    na::nr::native::Release(&core,nullptr);
    REQUIRE(Frame(40,W,DXGI_FORMAT_R32G32B32A32_FLOAT,false,true)==0);na::nr::native::Release(&core,nullptr);
    list_type=D3D12_COMMAND_LIST_TYPE_COMPUTE;ReadState=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    d.WaitIdle();D3D12_COMMAND_QUEUE_DESC q{};q.Type=list_type;d.queue.Reset();
    REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&q,IID_PPV_ARGS(&d.queue))));
    na::nr::native::Register(&core,&fg);CHECK(na::nr::native::OwnsRoute());
    REQUIRE(Frame(0)==0);REQUIRE(Frame(1)==0); // PBZ compute list, no optional ID
    REQUIRE(Frame(41)==0);
    delta=0; // HDR round-trip: the fake additive model is defined in normalized SDR space
    REQUIRE(Frame(42,W,DXGI_FORMAT_R10G10B10A2_UNORM)==0);
    REQUIRE(Frame(43,W+2,DXGI_FORMAT_R16G16B16A16_FLOAT)==0);delta=.125f;na::nr::native::Release(&core,nullptr);
    legacy_pair=true;na::nr::native::Release(&core,nullptr);
    REQUIRE(Frame(2)==0);REQUIRE(Frame(3)==0); // pre-MFG API defaults, one pair/evaluate
    na::nr::native::Release(&core,nullptr);na::nr::native::Maintain();
    REQUIRE(StreamlineConsumerAudit()==0);
    if(info)for(UINT64 i=0;i<info->GetNumStoredMessages();++i){SIZE_T n=0;info->GetMessage(i,nullptr,&n);std::vector<char> buf(n);auto* m=reinterpret_cast<D3D12_MESSAGE*>(buf.data());info->GetMessage(i,m,&n);
        if(m->Severity<=D3D12_MESSAGE_SEVERITY_ERROR){std::printf("D3D12: %s\n",m->pDescription);CHECK(false);}}
    return test::finish("nr_native_fg_test");
}
