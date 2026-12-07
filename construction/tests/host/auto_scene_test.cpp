// Real DX12: automatic same-launch operation recognition -> owned smaller
// rendering -> full native fallback -> existing J2 with a test NGX runtime.
// Tests may wait/read back. This is not a neural-model image-quality test.
#include "test_support.hpp"
#include "fake_ngx_runtime.hpp"
#include "core/fold_shading.hpp"
#include "host_dx12/scale/auto_scene.hpp"
#include "host_dx12/scale/frame_trial.hpp"
#include <chrono>
#include <thread>
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/observe/texture_operation.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/overlay/overlay.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include <d3dcompiler.h>
#include <d3d12sdklayers.h>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
namespace {
void __cdecl sink(const na_event_batch*,void*){}
class TextureWitness final : public na::observe::TextureOperationHook {
public:
    unsigned before=0,after=0;
    bool unregister=false;
    na::observe::ShaderScope Before(ID3D12GraphicsCommandList*,const na::observe::TextureCall&) noexcept override {
        ++before;
        if(unregister)na::observe::SetTextureOperationHook({});
        return {};
    }
    void After(ID3D12GraphicsCommandList*,const na::observe::TextureCall&,na::observe::ShaderScope&) noexcept override {++after;}
};
using M=std::array<double,16>;
// Same reverse-Z perspective convention as the existing J2 end-to-end fixture.
M camera(){const double n=.5,f=5000,sy=1/std::tan(.45),sx=sy/2;
    const M p{sx,0,0,0,0,sy,0,0,0,0,n/(n-f),n*f/(f-n),0,0,1,0};
    const double c=std::cos(.3),s=std::sin(.3);M v{c,0,-s,0,0,1,0,0,s,0,c,0,0,0,0,1};
    const double pos[3]={500,20,-40};for(int r=0;r<3;++r)v[r*4+3]=-(v[r*4]*pos[0]+v[r*4+1]*pos[1]+v[r*4+2]*pos[2]);
    M o{};for(int r=0;r<4;++r)for(int j=0;j<4;++j)for(int k=0;k<4;++k)o[r*4+j]+=p[r*4+k]*v[k*4+j];return o;
}
M inverse(const M& m){double a[4][8]{};for(int r=0;r<4;++r)for(int c=0;c<4;++c){a[r][c]=m[r*4+c];a[r][c+4]=r==c;}
    for(int c=0;c<4;++c){int p=c;for(int r=c+1;r<4;++r)if(std::abs(a[r][c])>std::abs(a[p][c]))p=r;
        for(int k=0;k<8;++k)std::swap(a[c][k],a[p][k]);const double d=a[c][c];for(double& v:a[c])v/=d;
        for(int r=0;r<4;++r)if(r!=c){const double f=a[r][c];for(int k=0;k<8;++k)a[r][k]-=f*a[c][k];}}
    M out{};for(int r=0;r<4;++r)for(int c=0;c<4;++c)out[r*4+c]=a[r][c+4];return out;
}
void store(char* p,const M& m){for(size_t i=0;i<16;++i){const float f=float(m[i]);std::memcpy(p+4*i,&f,4);}}
std::vector<test::ComPtr<ID3D12DescriptorHeap>> model_heaps;
NVSDK_NGX_Result NVSDK_CONV model(ID3D12GraphicsCommandList* list,const NVSDK_NGX_Handle* handle,const NVSDK_NGX_Parameter* params,void* callback){
    const auto result=fake::Eval(list,handle,params,callback);if(NVSDK_NGX_FAILED(result))return result;
    ID3D12Resource* output=nullptr;params->Get(NVSDK_NGX_Parameter_Output,&output);if(!output)return NVSDK_NGX_Result_FAIL_InvalidParameter;
    test::ComPtr<ID3D12Device> dev;output->GetDevice(IID_PPV_ARGS(&dev));test::ComPtr<ID3D12DescriptorHeap> gpu,cpu;
    D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if(FAILED(dev->CreateDescriptorHeap(&h,IID_PPV_ARGS(&gpu))))return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
    h.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;if(FAILED(dev->CreateDescriptorHeap(&h,IID_PPV_ARGS(&cpu))))return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
    dev->CreateUnorderedAccessView(output,nullptr,nullptr,gpu->GetCPUDescriptorHandleForHeapStart());
    dev->CreateUnorderedAccessView(output,nullptr,nullptr,cpu->GetCPUDescriptorHandleForHeapStart());
    ID3D12DescriptorHeap* heap=gpu.Get();list->SetDescriptorHeaps(1,&heap);const float value[4]={55,66,9,.75f};
    list->ClearUnorderedAccessViewFloat(gpu->GetGPUDescriptorHandleForHeapStart(),cpu->GetCPUDescriptorHandleForHeapStart(),output,value,0,nullptr);
    model_heaps.push_back(gpu);model_heaps.push_back(cpu);return result;
}
void __stdcall forward(ID3D12CommandQueue* q,UINT n,ID3D12CommandList* const* lists){
    na::nr::native::Submission retained(q,n,lists);q->ExecuteCommandLists(n,lists);
}
float half(uint16_t h){const uint32_t e=(h>>10)&31,m=h&1023;const float v=e?std::ldexp(float(m|1024),int(e)-25):std::ldexp(float(m),-24);return h&0x8000?-v:v;}
int pixels(test::Device& device,ID3D12Resource* color,float expected_x,float expected_y,float expected_blue=9,
           bool native_hud=false,bool real_dlss=false){
    const na::observe::HostWorkScope own;const auto desc=color->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT64 bytes=0;
    device.device->GetCopyableFootprints(&desc,0,1,0,&footprint,nullptr,nullptr,&bytes);
    auto readback=test::CreateBuffer(device.device.Get(),bytes,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);test::List copy;REQUIRE(readback&&copy.Create(device.device.Get()));
    auto barrier=test::Transition(color,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);copy.list->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION source{},destination{};source.pResource=color;source.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.pResource=readback.Get();destination.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;destination.PlacedFootprint=footprint;
    copy.list->CopyTextureRegion(&destination,0,0,0,&source,nullptr);std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);copy.list->ResourceBarrier(1,&barrier);copy.list->Close();
    ID3D12CommandList* lists[]={copy.list.Get()};device.queue->ExecuteCommandLists(1,lists);device.WaitIdle();
    unsigned char* mapped=nullptr;REQUIRE(SUCCEEDED(readback->Map(0,nullptr,reinterpret_cast<void**>(&mapped))));unsigned wrong=0;
    for(UINT y=0;y<desc.Height;++y)for(UINT x=0;x<desc.Width;++x){const auto* p=reinterpret_cast<const uint16_t*>(mapped+footprint.Offset+y*footprint.Footprint.RowPitch+x*8);
        const bool hud=native_hud&&x+2>=desc.Width&&y+2>=desc.Height;
        if(real_dlss) {
            if(hud) wrong+=half(p[0])!=8||half(p[1])!=2||half(p[2])!=4||half(p[3])!=.75f;
            // The local debug driver draws its own NGX text at rows 252-331
            // on the 640x360 fixture. HUD pixels have their own exact check.
            else if(x>=4&&x+4<desc.Width&&y>=4&&y+4<desc.Height&&(y<252||y>=332)) {
                const float r=.25f+.25f*(float(x)+.5f)/float(desc.Width);
                const float g=.25f+.25f*(float(y)+.5f)/float(desc.Height);
                const bool differs=!(std::abs(half(p[0])-r)<.1f&&std::abs(half(p[1])-g)<.1f&&std::abs(half(p[2])-.4f)<.1f);
                if(differs&&wrong==0)
                    std::printf("First pixel outside tolerance at %u,%u: %f/%f/%f expected %f/%f/0.4\n",
                        x,y,half(p[0]),half(p[1]),half(p[2]),r,g);
                wrong+=differs;
            }
        } else wrong+=half(p[0])!=(hud?float(desc.Width):expected_x)||half(p[1])!=(hud?float(desc.Height):expected_y)||half(p[2])!=(hud?9:expected_blue)||half(p[3])!=.75f;}
    readback->Unmap(0,nullptr);std::printf("automatic native pixels %g/%g: wrong %u\n",expected_x,expected_y,wrong);CHECK(wrong==0);return 0;
}
}
int main(int argc,char** argv){
    // "--world-real-measured": the same levels with no camera looked for, so motion is measured, and
    // NVIDIA's optical flow offered first, as the host offers it (j2_flow.hpp): its vectors must feed the
    // measurement of the small picture, as on the DX11 route.
    const bool measured_flow=argc>1&&std::strcmp(argv[1],"--world-real-measured")==0;
    // The uncapped variant is a manual benchmark. Different machines can be CPU or GPU limited.
    const bool shader_load=argc>1&&std::strcmp(argv[1],"--world-real-load")==0;
    const bool timed_trial=shader_load||(argc>1&&std::strcmp(argv[1],"--world-real-trial")==0);
    const bool real_dlss=timed_trial||measured_flow||(argc>1&&std::strcmp(argv[1],"--world-real")==0);
    const bool stencil=argc>1&&std::strcmp(argv[1],"--stencil")==0;
    const bool vector4=argc>1&&std::strcmp(argv[1],"--vector4")==0;
    const bool boundary=argc>1&&std::strcmp(argv[1],"--boundary")==0;
    const bool split=real_dlss||(argc>1&&std::strcmp(argv[1],"--split")==0);
    const bool unsupported=argc>1&&std::strcmp(argv[1],"--unsupported")==0;
    const bool materials=argc>1&&std::strcmp(argv[1],"--materials")==0;
    const bool mrt=argc>1&&std::strcmp(argv[1],"--mrt")==0;
    const bool repeat=argc>1&&std::strcmp(argv[1],"--repeat")==0;
    const bool indirect=argc>1&&std::strcmp(argv[1],"--indirect")==0;
    const bool render_ahead=argc>1&&std::strcmp(argv[1],"--render-ahead")==0;
    const bool world_route=argc>1&&std::strcmp(argv[1],"--world-route")==0;
    const bool world_proxy=argc>1&&std::strcmp(argv[1],"--world-proxy-reject")==0;
    const bool wrong_picture=world_proxy||(argc>1&&std::strcmp(argv[1],"--world-reject")==0);
    const bool unified=world_route||wrong_picture||real_dlss;
    const bool proxy_present=argc>1&&std::strcmp(argv[1],"--proxy-present")==0;
    const bool real_present=unified||proxy_present;
    const bool post_native=real_present||render_ahead||(argc>1&&std::strcmp(argv[1],"--post-native")==0);
    if(proxy_present){SetEnvironmentVariableW(L"NA_TEST_FORCE_WARP",L"1");SetEnvironmentVariableW(L"NEURALALIAS_TEST_WARP",L"1");}
    setvbuf(stdout,nullptr,_IONBF,0);test::ComPtr<ID3D12Debug> debug;
    if(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))debug->EnableDebugLayer();
    test::Device d;if(!test::CreateDevice(d,!real_dlss))return test::SkipNoDevice("auto_scene_test");auto* dev=d.device.Get();
    if(real_dlss){
        test::ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        if(FAILED(d.factory->EnumAdapterByLuid(dev->GetAdapterLuid(),IID_PPV_ARGS(&adapter)))||
           FAILED(adapter->GetDesc1(&desc))||desc.VendorId!=0x10de) return test::kSkip;
    }
    test::ComPtr<ID3D12InfoQueue> info;dev->QueryInterface(IID_PPV_ARGS(&info));
    REQUIRE(na::observe::InstallProducers(dev,d.queue.Get(),true));
    REQUIRE(na::observe::InstallListResetTracking(dev,&na::nr::native::Reset));
    na_observe_config cfg{};cfg.size_bytes=sizeof cfg;REQUIRE(na_observe_start(&cfg,sink,nullptr)==NA_OK);
    na::j2::SetEnabled(true);na::j2::SetJitter(false);na::settings::Get().j2_route.store(1);na::settings::Get().j2_scale_mode.store(1);na::settings::Get().j2_sharpness.store(0);
    // HUD's clear/copy listener must survive the scene provider registering,
    // and registering HUD later must not silently remove that provider either.
    auto first_witness=std::make_shared<TextureWitness>();first_witness->unregister=true;
    na::observe::SetTextureOperationHook(first_witness);
    if(measured_flow){na::settings::Get().j2_camera.store(0);na::j2::flow::SetEnabled(true);}
    na::scale::ConfigureAutomaticScene(true,unified);
    if(unified)na::settings::Get().j2_fold_mode.store(1);
    auto witness=std::make_shared<TextureWitness>();
    if(!real_dlss)na::dlss::SetInitOwnOverrideForTests([](ID3D12Device* device,const wchar_t*){auto api=fake::MakeApi();api.evaluate_feature=reinterpret_cast<void*>(&model);return na::dlss::Attach(device,api);});
    const UINT w=real_dlss?640:64,h=real_dlss?360:32;
    auto color=test::CreateTexture(dev,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const auto depth_resource=stencil?DXGI_FORMAT_R32G8X24_TYPELESS:DXGI_FORMAT_R32_TYPELESS;
    const auto depth_view=stencil?DXGI_FORMAT_D32_FLOAT_S8X24_UINT:DXGI_FORMAT_D32_FLOAT;
    auto depth=test::CreateTexture(dev,w,h,depth_resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    auto auxiliary=mrt?test::CreateTexture(dev,w,h,DXGI_FORMAT_R32_UINT,
        D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET):nullptr;
    REQUIRE(!mrt||auxiliary);
    auto cb=test::CreateBuffer(dev,4096,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);REQUIRE(color&&depth&&cb);
    auto color_copy=test::CreateTexture(dev,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_NONE);
    auto depth_copy=test::CreateTexture(dev,w,h,depth_resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_NONE);REQUIRE(color_copy&&depth_copy);
    char* mapped=nullptr;REQUIRE(SUCCEEDED(cb->Map(0,nullptr,reinterpret_cast<void**>(&mapped))));std::memset(mapped,0,4096);
    float sizes[4]={float(w),float(h),9,0};std::memcpy(mapped,sizes,sizeof sizes);const auto vp=camera();store(mapped+80,vp);store(mapped+144,inverse(vp));
    if(unsupported){const float wrong_width=w-1.f;std::memcpy(mapped,&wrong_width,4);}
    if(vector4){const float values[8]={float(w),float(h),1.f/w,1.f/h,9,0,0,0};std::memcpy(mapped,values,sizeof values);}
    std::string code=vector4
        ? "cbuffer View:register(b0){float4 ScreenSize;float marker;float3 pad;float4 junk[3];float4x4 VP;float4x4 VPInv;};\n#define INVERSE_ERROR (abs(ScreenSize.x*ScreenSize.z-1)+abs(ScreenSize.y*ScreenSize.w-1))\n"
        : "cbuffer View:register(b0){float2 ScreenSize;float marker,pad;float4 junk[4];float4x4 VP;float4x4 VPInv;};\n#define INVERSE_ERROR 0\n";
    code+=R"(
Texture2D<float4> CopiedColor:register(t0);Texture2D<float> CopiedDepth:register(t1);
Texture2D<float4> Material:register(t2);
#ifdef MRT
Texture2D<uint> Attachment:register(t2);
#endif
float4 vs(uint i:SV_VertexID):SV_Position{return float4(float2((i<<1)&2,i&2)*2-1,.5,1);}
float4 hud():SV_Target{return float4(8,2,4,.75);}
#ifdef REAL_DLSS
float4 ps(float4 position:SV_Position):SV_Target{
    float blue=.38;
#ifdef SHADER_LOAD
    float4 phase=position.xyxy*.0031;
    [loop] for(uint i=0;i<4096;++i) phase=sin(phase*1.01+float4(.041,.053,.067,.071));
    blue+=.005*dot(phase,float4(.2,.3,.4,.1));
#endif
    return float4(.25+.25*position.xy/ScreenSize.xy,blue,.75);
}
float4 water(float4 position:SV_Position):SV_Target{uint2 p=uint2(position.xy);float4 c=CopiedColor.Load(int3(p,0));return float4(c.xy,c.b+.04*CopiedDepth.Load(int3(p,0)),.75);}
#else
float4 ps():SV_Target{return float4(ScreenSize.xy,marker+INVERSE_ERROR+MATERIAL,.75);}
#ifdef MRT
struct Mrt {float4 color:SV_Target0;uint auxiliary:SV_Target1;};
Mrt world_mrt(){Mrt output;output.color=ps();output.auxiliary=0x12345678u;return output;}
#endif
float4 water(float4 position:SV_Position):SV_Target{
    uint2 p=uint2(position.xy);float4 c=CopiedColor.Load(int3(p,0));float d=CopiedDepth.Load(int3(p,0));
#ifdef MRT
    if(Attachment.Load(int3(p,0))!=0x12345678u) return float4(0,0,0,1);
#endif
    return float4(c.xy+float2(d,0),marker+INVERSE_ERROR,.75);
}
#endif
)";
    code=std::string(materials?"#define MATERIAL Material.Load(int3(0,0,0)).x\n":"#define MATERIAL 0\n")+code;
    if(real_dlss)code="#define REAL_DLSS\n"+code;
    if(shader_load)code="#define SHADER_LOAD\n"+code;
    if(mrt)code="#define MRT\n"+code;
    test::ComPtr<ID3DBlob> vs,ps,blob,error;REQUIRE(SUCCEEDED(D3DCompile(code.data(),code.size(),nullptr,nullptr,nullptr,"vs","vs_5_0",0,0,&vs,&error)));
    REQUIRE(SUCCEEDED(D3DCompile(code.data(),code.size(),nullptr,nullptr,nullptr,mrt?"world_mrt":"ps","ps_5_0",0,0,&ps,&error)));
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,0,0,0};D3D12_ROOT_PARAMETER rp[2]{};rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_CBV;rp[0].Descriptor={0,0};
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;rp[1].DescriptorTable={1,&range};
    D3D12_ROOT_SIGNATURE_DESC rs{};rs.NumParameters=2;rs.pParameters=rp;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error)));
    test::ComPtr<ID3D12RootSignature> root;REQUIRE(SUCCEEDED(dev->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root))));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;pd.DepthStencilState.DepthEnable=TRUE;pd.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;
    // With no camera, which end of the depth is near is proven from depth-writing draws: the measured fixture
    // draws as a game does (nearer wins, cleared to the far end).
    pd.DepthStencilState.DepthFunc=measured_flow?D3D12_COMPARISON_FUNC_LESS_EQUAL:D3D12_COMPARISON_FUNC_ALWAYS;pd.DepthStencilState.FrontFace=pd.DepthStencilState.BackFace={D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    pd.SampleMask=UINT_MAX;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R16G16B16A16_FLOAT;pd.DSVFormat=depth_view;pd.SampleDesc.Count=1;
    if(mrt){pd.NumRenderTargets=2;pd.RTVFormats[1]=DXGI_FORMAT_R32_UINT;}
    test::ComPtr<ID3D12PipelineState> pso;REQUIRE(SUCCEEDED(dev->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&pso))));
    pd.NumRenderTargets=1;pd.RTVFormats[1]=DXGI_FORMAT_UNKNOWN;
    test::ComPtr<ID3DBlob> water;REQUIRE(SUCCEEDED(D3DCompile(code.data(),code.size(),nullptr,nullptr,nullptr,"water","ps_5_0",0,0,&water,&error)));
    pd.PS={water->GetBufferPointer(),water->GetBufferSize()};test::ComPtr<ID3D12PipelineState> water_pso;REQUIRE(SUCCEEDED(dev->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&water_pso))));
    test::ComPtr<ID3DBlob> hud_shader=ps;
    if(real_dlss||mrt)REQUIRE(SUCCEEDED(D3DCompile(code.data(),code.size(),nullptr,nullptr,nullptr,"hud","ps_5_0",0,0,&hud_shader,&error)));
    pd.PS={hud_shader->GetBufferPointer(),hud_shader->GetBufferSize()};pd.DepthStencilState.DepthEnable=FALSE;pd.DepthStencilState.StencilEnable=FALSE;pd.DSVFormat=DXGI_FORMAT_UNKNOWN;
    test::ComPtr<ID3D12PipelineState> hud_pso;REQUIRE(SUCCEEDED(dev->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&hud_pso))));
    test::ComPtr<ID3D12DescriptorHeap> rt,ds;D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
    hd.NumDescriptors=mrt?2u:1u;
    REQUIRE(SUCCEEDED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&rt))));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_DSV;hd.NumDescriptors=1;REQUIRE(SUCCEEDED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&ds))));
    const auto rtv=rt->GetCPUDescriptorHandleForHeapStart(),dsv=ds->GetCPUDescriptorHandleForHeapStart();dev->CreateRenderTargetView(color.Get(),nullptr,rtv);
    auto aux_rtv=rtv;
    if(mrt){
        aux_rtv.ptr+=dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        dev->CreateRenderTargetView(auxiliary.Get(),nullptr,aux_rtv);
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE targets[]{rtv,aux_rtv};
    D3D12_DEPTH_STENCIL_VIEW_DESC dd{};dd.Format=depth_view;dd.ViewDimension=D3D12_DSV_DIMENSION_TEXTURE2D;dev->CreateDepthStencilView(depth.Get(),&dd,dsv);
    hd={D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,3,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};test::ComPtr<ID3D12DescriptorHeap> texture_heap;REQUIRE(SUCCEEDED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&texture_heap))));
    auto view=texture_heap->GetCPUDescriptorHandleForHeapStart();D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=1;dev->CreateShaderResourceView(color_copy.Get(),&srv,view);
    view.ptr+=dev->GetDescriptorHandleIncrementSize(hd.Type);srv.Format=stencil?DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:DXGI_FORMAT_R32_FLOAT;dev->CreateShaderResourceView(depth_copy.Get(),&srv,view);
    view.ptr+=dev->GetDescriptorHandleIncrementSize(hd.Type);const auto material_slot=view;
    std::array<test::ComPtr<ID3D12Resource>,2> material_textures;
    for(auto& texture:material_textures){texture=test::CreateTexture(dev,4,4,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);REQUIRE(texture);}
    if(materials){const na::observe::HostWorkScope own;test::List init;REQUIRE(init.Create(dev));test::ComPtr<ID3D12DescriptorHeap> material_rt;
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,2,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};REQUIRE(SUCCEEDED(dev->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&material_rt))));
        auto target=material_rt->GetCPUDescriptorHandleForHeapStart();for(UINT i=0;i<2;++i){dev->CreateRenderTargetView(material_textures[i].Get(),nullptr,target);
            auto transition=test::Transition(material_textures[i].Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET);init.list->ResourceBarrier(1,&transition);
            const float values[4]={i?.75f:.25f,0,0,0};init.list->ClearRenderTargetView(target,values,0,nullptr);std::swap(transition.Transition.StateBefore,transition.Transition.StateAfter);init.list->ResourceBarrier(1,&transition);target.ptr+=dev->GetDescriptorHandleIncrementSize(desc.Type);}
        init.list->Close();ID3D12CommandList* lists[]={init.list.Get()};d.queue->ExecuteCommandLists(1,lists);d.WaitIdle();}
    srv.Format=mrt?DXGI_FORMAT_R32_UINT:DXGI_FORMAT_R16G16B16A16_FLOAT;
    dev->CreateShaderResourceView(mrt?auxiliary.Get():material_textures[0].Get(),&srv,material_slot);
    na::observe::SetLiveSelection(na::observe::IdOf(depth.Get()),na::observe::IdOf(color.Get()));
    test::ComPtr<ID3D12CommandSignature> indirect_signature;
    auto indirect_args=test::CreateBuffer(dev,256,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);REQUIRE(indirect_args);
    D3D12_INDIRECT_ARGUMENT_DESC indirect_draw{};indirect_draw.Type=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC indirect_desc{sizeof(D3D12_DRAW_ARGUMENTS),1,&indirect_draw,0};
    REQUIRE(SUCCEEDED(dev->CreateCommandSignature(&indirect_desc,nullptr,IID_PPV_ARGS(&indirect_signature))));
    void* arguments=nullptr;REQUIRE(SUCCEEDED(indirect_args->Map(0,nullptr,&arguments)));const D3D12_DRAW_ARGUMENTS draw{3,1,0,0};std::memcpy(arguments,&draw,sizeof draw);indirect_args->Unmap(0,nullptr);
    test::ComPtr<ID3D12CommandSignature> changing_signature;
    auto changing_args=test::CreateBuffer(dev,256,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);REQUIRE(changing_args);
    D3D12_INDIRECT_ARGUMENT_DESC changed[2]{};changed[0].Type=D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;changed[0].VertexBuffer.Slot=0;changed[1]=indirect_draw;
    D3D12_COMMAND_SIGNATURE_DESC changing_desc{sizeof(D3D12_VERTEX_BUFFER_VIEW)+sizeof(D3D12_DRAW_ARGUMENTS),2,changed,0};
    REQUIRE(SUCCEEDED(dev->CreateCommandSignature(&changing_desc,nullptr,IID_PPV_ARGS(&changing_signature))));
    REQUIRE(SUCCEEDED(changing_args->Map(0,nullptr,&arguments)));std::memset(arguments,0,256);std::memcpy(static_cast<char*>(arguments)+sizeof(D3D12_VERTEX_BUFFER_VIEW),&draw,sizeof draw);changing_args->Unmap(0,nullptr);
    test::List scene;REQUIRE(scene.Create(dev));REQUIRE(SUCCEEDED(scene.list->Close()));
    test::List tail;REQUIRE(tail.Create(dev));REQUIRE(SUCCEEDED(tail.list->Close()));
    test::List hud;REQUIRE(hud.Create(dev));REQUIRE(SUCCEEDED(hud.list->Close()));
    HWND window=nullptr;test::ComPtr<IDXGISwapChain1> chain;
    if(real_present){
        REQUIRE(na::overlay::StartCore("AUTOSOURCE",nullptr));na::present::SetEnabled(proxy_present||world_proxy);
        na::j2::SetRenderSmall(false);na::present::SetRenderScale(1.f,nullptr,nullptr);
        window=test::CreateTestWindow(L"Automatic source production presenter");REQUIRE(window);
        DXGI_SWAP_CHAIN_DESC1 desc{};desc.Width=w;desc.Height=h;desc.BufferCount=2;desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count=1;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
        REQUIRE(SUCCEEDED(d.factory->CreateSwapChainForHwnd(d.queue.Get(),window,&desc,nullptr,nullptr,&chain)));
    }
    unsigned actual_presents=0;
    const auto game_present=[&]{CHECK(SUCCEEDED(chain->Present(0,0)));d.WaitIdle();++actual_presents;
        CHECK(na::scale::GetAutomaticSceneStats().presents==actual_presents);};
    unsigned frame_number=0;float material_value=0;bool replayed=false;
    const auto frame=[&](bool reconstruct,bool advance=true){
        const auto physical_before=na::j2::GetStats().physical_evaluated;
        d.WaitIdle();if(materials){const auto index=frame_number++%2;material_value=index?.75f:.25f;dev->CreateShaderResourceView(material_textures[index].Get(),&srv,material_slot);}
        if(repeat){const float before_submit=7;std::memcpy(mapped+8,&before_submit,4);}
        if(advance&&!real_present){na::scale::AutomaticScenePresent();na::j2::OnPresent(d.queue.Get());}scene.Reset();auto* list=scene.list.Get();
        D3D12_RESOURCE_BARRIER start[]={test::Transition(color.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET),test::Transition(depth.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_DEPTH_WRITE)};list->ResourceBarrier(2,start);
        list->SetGraphicsRootSignature(root.Get());list->SetPipelineState(pso.Get());list->SetGraphicsRootConstantBufferView(0,cb->GetGPUVirtualAddress());
        ID3D12DescriptorHeap* heap=texture_heap.Get();list->SetDescriptorHeaps(1,&heap);list->SetGraphicsRootDescriptorTable(1,texture_heap->GetGPUDescriptorHandleForHeapStart());
        D3D12_RESOURCE_BARRIER aux_write{};
        if(mrt){
            aux_write=test::Transition(auxiliary.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET);
            list->ResourceBarrier(1,&aux_write);
        }
        list->OMSetRenderTargets(mrt?2u:1u,targets,FALSE,&dsv);D3D12_VIEWPORT viewport{0,0,float(w),float(h),0,1};D3D12_RECT scissor{0,0,LONG(w),LONG(h)};list->RSSetViewports(1,&viewport);list->RSSetScissorRects(1,&scissor);list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const float clear[4]={0,0,0,0};list->ClearRenderTargetView(rtv,clear,0,nullptr);
        if(mrt)list->ClearRenderTargetView(aux_rtv,clear,0,nullptr);
        list->ClearDepthStencilView(dsv,static_cast<D3D12_CLEAR_FLAGS>(D3D12_CLEAR_FLAG_DEPTH|(stencil?D3D12_CLEAR_FLAG_STENCIL:0)),1,0x5a,0,nullptr);
        if(indirect)list->ExecuteIndirect(indirect_signature.Get(),1,indirect_args.Get(),0,nullptr,0);else list->DrawInstanced(3,1,0,0);
        if(repeat)for(int i=0;i<31;++i)list->DrawInstanced(3,1,0,0);
        if(mrt){
            const auto sample_aux=test::Transition(auxiliary.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1,&sample_aux);
            list->OMSetRenderTargets(1,&rtv,FALSE,&dsv);
        }
        D3D12_RESOURCE_BARRIER copies[]={test::Transition(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE),test::Transition(depth.Get(),D3D12_RESOURCE_STATE_DEPTH_WRITE,D3D12_RESOURCE_STATE_COPY_SOURCE),
            test::Transition(color_copy.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST),test::Transition(depth_copy.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST)};
        list->ResourceBarrier(4,copies);list->CopyResource(color_copy.Get(),color.Get());list->CopyResource(depth_copy.Get(),depth.Get());
        for(auto& barrier:copies)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(4,copies);
        if(split){
            CHECK(SUCCEEDED(list->Close()));tail.Reset();list=tail.list.Get();
            list->SetGraphicsRootSignature(root.Get());list->SetGraphicsRootConstantBufferView(0,cb->GetGPUVirtualAddress());
            list->SetDescriptorHeaps(1,&heap);list->SetGraphicsRootDescriptorTable(1,texture_heap->GetGPUDescriptorHandleForHeapStart());
            list->OMSetRenderTargets(1,&rtv,FALSE,&dsv);list->RSSetViewports(1,&viewport);list->RSSetScissorRects(1,&scissor);list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
        D3D12_RESOURCE_BARRIER reads[]={test::Transition(color_copy.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),test::Transition(depth_copy.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
        list->ResourceBarrier(2,reads);list->SetPipelineState(water_pso.Get());
        if(indirect)list->ExecuteIndirect(indirect_signature.Get(),1,indirect_args.Get(),0,nullptr,0);else list->DrawInstanced(3,1,0,0);
        for(auto& barrier:reads)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(2,reads);
        if(boundary){
            // The unknown command must receive native bindings and a current
            // full-size scene, before its state effects invalidate observation.
            for(auto& barrier:reads)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(2,reads);
            list->ExecuteIndirect(changing_signature.Get(),1,changing_args.Get(),0,nullptr,0);
            for(auto& barrier:reads)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(2,reads);
        }
        if(mrt){
            const auto aux_end=test::Transition(auxiliary.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            list->ResourceBarrier(1,&aux_end);
        }
        D3D12_RESOURCE_BARRIER finish[]={test::Transition(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON),test::Transition(depth.Get(),D3D12_RESOURCE_STATE_DEPTH_WRITE,D3D12_RESOURCE_STATE_COMMON)};list->ResourceBarrier(2,finish);CHECK(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[]={scene.list.Get(),tail.list.Get()};const UINT count=split?2:1;
        const auto copies_before=na::scale::GetAutomaticSceneStats().constant_copies;
        // Render-ahead: the next scene was recorded before the previous
        // picture's Present, but is submitted only after that boundary.
        if(!advance){na::scale::AutomaticScenePresent();na::j2::OnPresent(d.queue.Get());}
        std::unique_ptr<na::scale::AutomaticSceneSubmission> receipt;
        if(!real_present)receipt=std::make_unique<na::scale::AutomaticSceneSubmission>(d.queue.Get(),count,lists);
        if(repeat){CHECK(na::scale::GetAutomaticSceneStats().constant_copies==copies_before);
            const float late_upload=9;std::memcpy(mapped+8,&late_upload,4);}
        if(real_present)d.queue->ExecuteCommandLists(count,lists); // real overlay submission/NGX path
        else if(reconstruct)na::j2::Execute(d.queue.Get(),count,lists,&forward);else forward(d.queue.Get(),count,lists);
        if(post_native){
            // The engine records a later native-resolution UI pass only after
            // its scene submission returned. It ignores all window requests,
            // keeps the exact original buffers, and draws just four HUD pixels.
            d.WaitIdle();hud.Reset();auto* ui=hud.list.Get();
            auto transition=test::Transition(color.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET);ui->ResourceBarrier(1,&transition);
            ui->SetGraphicsRootSignature(root.Get());ui->SetPipelineState(hud_pso.Get());ui->SetGraphicsRootConstantBufferView(0,cb->GetGPUVirtualAddress());
            ui->SetDescriptorHeaps(1,&heap);ui->SetGraphicsRootDescriptorTable(1,texture_heap->GetGPUDescriptorHandleForHeapStart());
            ui->OMSetRenderTargets(1,&rtv,FALSE,nullptr);ui->RSSetViewports(1,&viewport);const D3D12_RECT clip{LONG(w)-2,LONG(h)-2,LONG(w),LONG(h)};ui->RSSetScissorRects(1,&clip);ui->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);ui->DrawInstanced(3,1,0,0);
            std::swap(transition.Transition.StateBefore,transition.Transition.StateAfter);ui->ResourceBarrier(1,&transition);CHECK(SUCCEEDED(ui->Close()));
            ID3D12CommandList* ui_lists[]={ui};
            if(real_present)d.queue->ExecuteCommandLists(1,ui_lists);
            else{na::scale::AutomaticSceneSubmission ui_receipt(d.queue.Get(),1,ui_lists);forward(d.queue.Get(),1,ui_lists);}
        }
        if(real_present){
            // The game's finishing copy delivers J2's full native scene to its
            // game-facing backbuffer. No manual OnPresent/source tick occurs.
            d.WaitIdle();const na::observe::HostWorkScope host;
            test::ComPtr<IDXGISwapChain3> sc3;CHECK(SUCCEEDED(chain.As(&sc3)));test::ComPtr<ID3D12Resource> back;
            CHECK(SUCCEEDED(chain->GetBuffer(sc3->GetCurrentBackBufferIndex(),IID_PPV_ARGS(&back))));
            test::List copy;CHECK(copy.Create(dev));
            D3D12_RESOURCE_BARRIER transitions[]={test::Transition(color.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE),
                test::Transition(back.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_DEST)};
            copy.list->ResourceBarrier(2,transitions);copy.list->CopyResource(back.Get(),color.Get());
            for(auto& t:transitions)std::swap(t.Transition.StateBefore,t.Transition.StateAfter);copy.list->ResourceBarrier(2,transitions);
            test::ComPtr<ID3D12DescriptorHeap> bad_frame_heap;
            if(wrong_picture&&na::j2::GetStats().physical_evaluated>physical_before) {
                const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1};
                CHECK(SUCCEEDED(dev->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&bad_frame_heap))));
                if(bad_frame_heap) {
                    const auto target=bad_frame_heap->GetCPUDescriptorHandleForHeapStart();
                    dev->CreateRenderTargetView(back.Get(),nullptr,target);
                    auto transition=test::Transition(back.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET);
                    copy.list->ResourceBarrier(1,&transition);
                    const float black[4]{0,0,0,1};copy.list->ClearRenderTargetView(target,black,0,nullptr);
                    std::swap(transition.Transition.StateBefore,transition.Transition.StateAfter);
                    copy.list->ResourceBarrier(1,&transition);
                }
            }
            CHECK(SUCCEEDED(copy.list->Close()));
            ID3D12CommandList* copied[]={copy.list.Get()};d.queue->ExecuteCommandLists(1,copied);d.WaitIdle();
        }
        if(real_present)game_present();
        d.WaitIdle();na::scale::PollAutomaticScene();const auto status=na::scale::GetAutomaticSceneStats();
        if(first_witness->before){CHECK(first_witness->before==1&&first_witness->after==1);
            na::observe::SetTextureOperationHook(witness);}
        std::printf("automatic: %u plans %u members %ux%u, redirected %llu misses %llu: %s | J2: %s\n",status.plans,status.members,status.render_w,status.render_h,(unsigned long long)status.redirected,(unsigned long long)status.misses,status.reason,na::j2::GetStats().reason);
        if(repeat&&!reconstruct&&status.active&&!replayed){
            // Execute the SAME closed recording with fresh upload bytes. Its
            // prologue must refresh inputs on each occurrence, not just Reset.
            const float changed=11;std::memcpy(mapped+8,&changed,4);forward(d.queue.Get(),count,lists);d.WaitIdle();
            CHECK(pixels(d,color.Get(),float(status.render_w)+.5f,float(status.render_h),11)==0);
            const float original=9;std::memcpy(mapped+8,&original,4);forward(d.queue.Get(),count,lists);d.WaitIdle();
            CHECK(pixels(d,color.Get(),float(status.render_w)+.5f,float(status.render_h))==0);replayed=true;
        }
    };
    for(int i=0;i<8;++i)frame(false);
    auto status=na::scale::GetAutomaticSceneStats();
    if(unified){
        if(timed_trial){
            // A capped game cannot gain another 16 FPS. Both methods must reach the actual
            // presenter. The retained native frame and DLSS output stay readable throughout.
            using namespace na::scale;
            const auto paced_frame = [&] {
                const auto next = std::chrono::steady_clock::now() + std::chrono::milliseconds(45);
                frame(true);
                if (!shader_load) std::this_thread::sleep_until(next);
            };
            na::settings::Get().j2_fold_mode.store(0);
            const auto warm_end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            do { paced_frame(); } while (std::chrono::steady_clock::now() < warm_end);
            na::settings::Get().j2_fold_mode.store(1);
            bool world = false, fold = false;
            double base = 0, world_fps = 0, fold_fps = 0;
            const auto trial_end = std::chrono::steady_clock::now() + std::chrono::seconds(22);
            while (std::chrono::steady_clock::now() < trial_end && !fold_fps &&
                   !(shader_load && world_fps >= base + 16 && base > 0)) {
                paced_frame();
                auto& session = SessionFor(false);
                std::lock_guard<std::mutex> lock(session.mutex);
                if (session.chain != chain.Get()) continue;
                const auto& shown = session.scope;
                if (shown.width == w && shown.height == h && shown.level == 1) {
                    world |= shown.method == Method::World;
                    fold |= PreferFold(false, 1) && shown.method == Method::Fold;
                }
                base = session.trial.baseline;
                world_fps = session.trial.WorldFps();
                fold_fps = session.trial.FoldFps();
            }
            std::printf("Accepted DX12 frames: baseline %.2f, world %.2f, Fold %.2f, world seen %d, Fold seen %d\n",
                        base, world_fps, fold_fps, world, fold);
            CHECK(base > 0 && world && world_fps > 0);
            if (!shader_load) {
                CHECK(fold && fold_fps > 0);
                CHECK(world_fps < base + 16 && fold_fps < base + 16);
            }
            REQUIRE(pixels(d,color.Get(),55,66,9,true,real_dlss)==0);
        } else if(wrong_picture){
            for(unsigned i=0;i<90&&!status.held;++i){frame(true);status=na::scale::GetAutomaticSceneStats();}
            CHECK(status.held&&std::strstr(status.reason,"failed the Referee picture check"));
            CHECK(status.small_frames>=2&&status.comparison_frames>=4);
            const auto small_frames=status.small_frames;
            const auto fold_frames=na::j2::FoldDeliveredFrames();
            for(unsigned i=0;i<12;++i)frame(true);
            CHECK(na::scale::GetAutomaticSceneStats().small_frames==small_frames);
            D3D12_FEATURE_DATA_D3D12_OPTIONS6 options{};
            if(SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6,&options,sizeof options))&&
               options.VariableShadingRateTier!=D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED)
                CHECK(na::j2::FoldDeliveredFrames()>fold_frames);
        }else for(uint32_t level:{1u,3u,2u,3u,1u}){
            na::settings::Get().j2_fold_mode.store(level);
            const auto before=status.small_frames;
            for(unsigned i=0;i<70&&status.small_frames<before+6;++i){frame(true);status=na::scale::GetAutomaticSceneStats();}
            CHECK(status.delivered_level==level&&status.small_frames>=before+6&&status.comparison_frames>=2);
            const auto j2=na::j2::GetStats();
            CHECK(na::scale::AutomaticWorldLevelNextFrame()==level);
            CHECK(j2.jitter_phases==na::fold::JitterCycle(level));
            std::printf("world level %u: %ux%u to %ux%u; %llu reduced frames, %llu comparison frames total\n",
                level,j2.render_w,j2.render_h,j2.out_w,j2.out_h,
                (unsigned long long)(status.small_frames-before),(unsigned long long)status.comparison_frames);
            CHECK(j2.render_w<w&&j2.render_h<h&&j2.out_w==w&&j2.out_h==h);
            REQUIRE(pixels(d,color.Get(),55,66,9,true,real_dlss)==0);
            if(measured_flow){
                const auto nf=na::j2::flow::GetStats();const auto cf=na::j2::compute_flow::GetStats();
                std::printf("world level %u, NVIDIA flow first: available=%u latched=%u size=%ux%u pairs=%llu taken=%llu engine_failed=%llu watchdog=%llu | measured pairs from NVIDIA=%llu of %llu | \"%s\" | measured: \"%s\"\n",
                    level,nf.available,nf.latched,nf.width,nf.height,(unsigned long long)nf.pairs,(unsigned long long)nf.taken,(unsigned long long)nf.engine_failed,
                    (unsigned long long)nf.watchdog_trips,(unsigned long long)cf.engine_pairs,(unsigned long long)cf.total_pairs,nf.reason,cf.reason);
                if(nf.available){
                    CHECK(!nf.latched&&!nf.engine_failed&&!nf.watchdog_trips);
                    if(level==2)CHECK(nf.taken>=6&&cf.engine_pairs>=6&&nf.width<w&&nf.height<h); // by the last level NVIDIA's vectors measured small pictures
                }
            }
        }
    }else if(post_native){
        CHECK(status.plans>=3&&status.redirected>0);
        frame(true);auto js=na::j2::GetStats();CHECK(js.physical_evaluated>0&&js.render_w<w&&js.out_w==w);
        REQUIRE(pixels(d,color.Get(),55,66,9,true)==0);
        CHECK(na::scale::GetAutomaticSceneStats().reconstructed);
        if(render_ahead){
            const auto evaluated=js.physical_evaluated;
            for(unsigned i=0;i<4;++i){
                frame(true,false);js=na::j2::GetStats();
                CHECK(js.render_w<w&&js.out_w==w&&js.physical_evaluated==evaluated+i+1);
                REQUIRE(pixels(d,color.Get(),55,66,9,true)==0);
            }
        }
        na::settings::Get().j2_scale_mode.store(3);na::scale::PollAutomaticScene();frame(true);frame(true);
        js=na::j2::GetStats();CHECK(js.render_w==w/2&&js.render_h==h/2&&js.out_w==w);
        REQUIRE(pixels(d,color.Get(),55,66,9,true)==0);
        // The Present boundary retains the last completed frame's evidence;
        // a subsequent empty Present clears it instead of reporting stale work.
        if(!proxy_present){na::scale::AutomaticScenePresent();CHECK(na::scale::GetAutomaticSceneStats().reconstructed);}
        if(proxy_present)game_present();else na::scale::AutomaticScenePresent();
        CHECK(!na::scale::GetAutomaticSceneStats().active&&!na::scale::GetAutomaticSceneStats().reconstructed);
        na::settings::Get().j2_scale_mode.store(0);frame(true);CHECK(!na::scale::GetAutomaticSceneStats().active);
        REQUIRE(pixels(d,color.Get(),55,66,9,true)==0);
    }else if(unsupported){
        CHECK(status.failed_plans>0&&status.redirected==0);
        const auto attempts=status.poll_builds,groups=status.group_builds;
        for(int i=0;i<32;++i)na::scale::PollAutomaticScene();
        CHECK(na::scale::GetAutomaticSceneStats().poll_builds==attempts&&na::scale::GetAutomaticSceneStats().group_builds==groups);
        REQUIRE(pixels(d,color.Get(),float(w)-.5f,float(h))==0);
        // Negative caching is evidence-based: the same address becomes usable
        // once its actual named dimensions change. No group reallocation.
        const float correct_width=float(w);std::memcpy(mapped,&correct_width,4);na::settings::Get().j2_scale_mode.store(1);
        for(int i=0;i<8;++i)frame(false);
        const auto recovered=na::scale::GetAutomaticSceneStats();CHECK(recovered.failed_plans==0&&recovered.redirected>0&&recovered.group_builds==groups);
        REQUIRE(pixels(d,color.Get(),float(recovered.render_w)+.5f,float(recovered.render_h))==0);
        const auto operations=recovered.operations;na::settings::Get().j2_scale_mode.store(0);frame(false);
        CHECK(na::scale::GetAutomaticSceneStats().operations==operations);REQUIRE(pixels(d,color.Get(),float(w)+.5f,float(h))==0);
    }else{
    CHECK(status.plans>0&&status.members==(mrt?5u:4u)&&status.redirected>0);
    if(repeat)CHECK(replayed&&status.constant_reuses>status.constant_copies);
    if(materials){const auto attempts=status.poll_builds,snapshots=status.snapshots,misses=status.misses;
        for(int i=0;i<24;++i){frame(false);REQUIRE(pixels(d,color_copy.Get(),float(status.render_w),float(status.render_h),9+material_value)==0);}
        status=na::scale::GetAutomaticSceneStats();std::printf("material churn: builds %llu->%llu snapshots %llu->%llu misses %llu->%llu fast %llu\n",
            attempts,status.poll_builds,snapshots,status.snapshots,misses,status.misses,status.fast_hits);
        CHECK(status.poll_builds==attempts&&status.snapshots==snapshots&&status.misses==misses&&status.fast_hits>=48);}
    // A one-Present menu candidate must not discard the learned scene. A
    // stable alternate selection may switch, then restoring the original pair
    // must reuse its prepared group rather than allocate/relearn everything.
    auto alternate_color=test::CreateTexture(dev,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto alternate_depth=test::CreateTexture(dev,w,h,depth_resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    REQUIRE(alternate_color&&alternate_depth);
    const auto learned_generation=status.generation,learned_builds=status.group_builds;
    na::observe::SetLiveSelection(na::observe::IdOf(alternate_depth.Get()),na::observe::IdOf(alternate_color.Get()));
    na::scale::AutomaticScenePresent();
    na::observe::SetLiveSelection(na::observe::IdOf(depth.Get()),na::observe::IdOf(color.Get()));
    frame(false);CHECK(na::scale::GetAutomaticSceneStats().generation==learned_generation);
    na::observe::SetLiveSelection(na::observe::IdOf(alternate_depth.Get()),na::observe::IdOf(alternate_color.Get()));
    for(int i=0;i<3;++i)na::scale::AutomaticScenePresent();
    na::observe::SetLiveSelection(na::observe::IdOf(depth.Get()),na::observe::IdOf(color.Get()));
    for(int i=0;i<3;++i)na::scale::AutomaticScenePresent();
    frame(false);status=na::scale::GetAutomaticSceneStats();
    CHECK(status.generation==learned_generation&&status.group_builds==learned_builds);
    REQUIRE(pixels(d,color.Get(),float(boundary?w:status.render_w)+.5f,float(boundary?h:status.render_h))==0);
    REQUIRE(pixels(d,color_copy.Get(),float(boundary?w:status.render_w),float(boundary?h:status.render_h),9+material_value)==0);
    if(mrt){
        // Also check the integer bits promoted for a later, fully native reader.
        const na::observe::HostWorkScope host;
        auto read=test::CreateBuffer(dev,256,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        test::List copy;REQUIRE(read&&copy.Create(dev));
        auto barrier=test::Transition(auxiliary.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        copy.list->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION source{},target{};
        source.pResource=auxiliary.Get();source.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        target.pResource=read.Get();target.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        target.PlacedFootprint.Footprint={DXGI_FORMAT_R32_UINT,1,1,1,256};
        const D3D12_BOX pixel{w/2,h/2,0,w/2+1,h/2+1,1};
        copy.list->CopyTextureRegion(&target,0,0,0,&source,&pixel);
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);copy.list->ResourceBarrier(1,&barrier);
        REQUIRE(SUCCEEDED(copy.list->Close()));
        ID3D12CommandList* lists[]{copy.list.Get()};d.queue->ExecuteCommandLists(1,lists);d.WaitIdle();
        void* mapped_tag=nullptr;REQUIRE(SUCCEEDED(read->Map(0,nullptr,&mapped_tag)));
        const auto tag=*static_cast<const uint32_t*>(mapped_tag);read->Unmap(0,nullptr);
        std::printf("native MRT integer tag: 0x%08x\n",tag);
        CHECK(tag==0x12345678u);
    }
    CHECK(status.fast_hits>0);
    if(boundary){const auto redirected=status.redirected,misses=status.misses;frame(false);frame(false);
        CHECK(na::scale::GetAutomaticSceneStats().redirected==redirected&&na::scale::GetAutomaticSceneStats().misses==misses);}
    frame(true);const auto js=na::j2::GetStats();
    CHECK(boundary?(js.physical_evaluated==0&&js.render_w==w):(js.physical_evaluated>0&&js.render_w==status.render_w&&js.out_w==w));
    REQUIRE(pixels(d,color.Get(),55,66)==0);
    na::settings::Get().j2_scale_mode.store(3);na::scale::PollAutomaticScene();frame(true);
    status=na::scale::GetAutomaticSceneStats();CHECK(status.render_w==w/2&&status.render_h==h/2);
    CHECK(na::j2::GetStats().render_w==(boundary?w:w/2));
    REQUIRE(pixels(d,color.Get(),55,66)==0);
    // Exercise live Off->On while the backend is healthy. The separate failure
    // phase below deliberately latches NGX unavailable for this device.
    na::settings::Get().j2_scale_mode.store(0);frame(false);CHECK(!na::scale::GetAutomaticSceneStats().active);
    REQUIRE(pixels(d,color.Get(),float(w)+.5f,float(h))==0);
    na::settings::Get().j2_scale_mode.store(1);na::scale::PollAutomaticScene();frame(true);
    status=na::scale::GetAutomaticSceneStats();CHECK(status.plans>0&&status.failed_plans==0);
    CHECK(na::j2::GetStats().render_w==(boundary?w:status.render_w));
    REQUIRE(pixels(d,color.Get(),55,66)==0);
    na::settings::Get().j2_scale_mode.store(3);na::scale::PollAutomaticScene();frame(true);
    status=na::scale::GetAutomaticSceneStats();REQUIRE(pixels(d,color.Get(),55,66)==0);
    fake::eval_result=NVSDK_NGX_Result_FAIL_InvalidParameter;frame(true);REQUIRE(pixels(d,color.Get(),float(boundary?w:status.render_w)+.5f,float(boundary?h:status.render_h))==0);
    fake::eval_result=NVSDK_NGX_Result_Success;
    na::settings::Get().j2_scale_mode.store(0);frame(false);CHECK(!na::scale::GetAutomaticSceneStats().active);
    REQUIRE(pixels(d,color.Get(),float(w)+.5f,float(h))==0);
    }
    CHECK(first_witness->before==1&&first_witness->after==1);
    CHECK(witness->before>0&&witness->before==witness->after);
    if(real_present){CHECK(na::present::GetStats().upscaled==0);chain.Reset();CHECK(na::overlay::Stop());DestroyWindow(window);}
    cb->Unmap(0,nullptr);na::j2::Shutdown();na::dlss::Shutdown();na::dlss::SetInitOwnOverrideForTests(nullptr);
    na::observe::SetShaderOperationHook(na::observe::ShaderLane::Bindings,{});na::observe::SetTextureOperationHook({});
    na::observe::SetTextureOperationHook(na::observe::TextureLane::Bindings,{});na::j2::SetPhysicalInputProvider({});na_observe_stop();
    if(info)for(UINT64 i=0;i<info->GetNumStoredMessages();++i){SIZE_T size=0;info->GetMessage(i,nullptr,&size);std::vector<unsigned char> bytes(size);
        auto* message=reinterpret_cast<D3D12_MESSAGE*>(bytes.data());if(SUCCEEDED(info->GetMessage(i,message,&size))&&message->Severity<=D3D12_MESSAGE_SEVERITY_ERROR){std::printf("D3D12 error: %s\n",message->pDescription);CHECK(false);}}
    return test::finish("auto_scene_test");
}
