#include "host_dx12/fg/steady_pass.hpp"

#include "host_dx12/color/color_space.hpp"

#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace na::fg {
namespace {
// Based on fg_static_midpoint.hlsl (construction/research/fg-wire-shimmer, 93d279ca).
// Added: the cbuffer carries mvScale (each motion sample is decoded to render pixels with it before the
// existing render-to-display scale), and a count of the pixels it changed (one atomic per 16x16 group
// into `touched` at `countAt`; the early return became an `inside` test so every lane reaches the
// group's last barrier). Added 2026-11-26 (SDR and PQ pictures): every colour read goes through
// DECODE and the write through ENCODE, chosen by NA_PICTURE (na::color::ShaderMode). For linear FP16
// (NA_PICTURE 2) both are the identity, so that variant is the shader exactly; SDR (sRGB-encoded)
// and PQ pictures are decoded to the same linear scale (1.0 = SDR white = 80 nits) before her
// agreement test and midpoint, as her README requires, and the result is encoded back.
constexpr char kShader[] = R"(
#if NA_PICTURE == 0
float3 decodeSdr(float3 c) {
    c=saturate(c);
    return lerp(pow((c+.055)/1.055,2.4), c/12.92, step(c,.04045));
}
float3 encodeSdr(float3 c) {
    c=saturate(c);
    return lerp(1.055*pow(c,1.0/2.4)-.055, c*12.92, step(c,.0031308));
}
#define DECODE(c) decodeSdr(c)
#define ENCODE(c) encodeSdr(c)
#elif NA_PICTURE == 1
static const float pqM1=.1593017578125, pqM2=78.84375, pqC1=.8359375, pqC2=18.8515625, pqC3=18.6875;
float3 decodePq(float3 e) {
    float3 p=pow(saturate(e),1.0/pqM2);
    return pow(max(p-pqC1,0.0)/(pqC2-pqC3*p),1.0/pqM1)*125.0;
}
float3 encodePq(float3 c) {
    float3 y=pow(max(c,0.0)/125.0,pqM1);
    return pow((pqC1+pqC2*y)/(1.0+pqC3*y),pqM2);
}
#define DECODE(c) decodePq(c)
#define ENCODE(c) encodePq(c)
#else
#define DECODE(c) (c)
#define ENCODE(c) (c)
#endif
Texture2D<float4> older : register(t0);
Texture2D<float4> newer : register(t1);
Texture2D<float2> motion : register(t2);
SamplerState bilinear : register(s0);
RWTexture2D<float4> generated : register(u0);
RWByteAddressBuffer touched : register(u1);
cbuffer Frame : register(b0) { uint width, height; float2 mvScale; uint countAt; float fraction; };
groupshared uint changed;
groupshared float diff[28*28];
groupshared float h5[28*24];
groupshared float v5[24*24];
groupshared float h9[24*16];
float proxyLuma(float3 color) {
    return dot(sign(color)*pow(abs(color),1.0/2.2), float3(.2126,.7152,.0722));
}
float luminance(float3 color) {
#if NA_PICTURE == 1
    return dot(color,float3(.2627,.6780,.0593));
#else
    return dot(color,float3(.2126,.7152,.0722));
#endif
}
float3 sampleLinear(Texture2D<float4> picture, float2 pos, int2 edge) {
#if NA_PICTURE == 2
    return picture.SampleLevel(bilinear,(pos+.5)/float2(edge+1),0).rgb;
#else
    int2 a=int2(floor(pos)), b=min(a+1,edge);
    float2 f=frac(pos);
    return lerp(lerp(DECODE(picture[a].rgb),DECODE(picture[int2(b.x,a.y)].rgb),f.x),
                lerp(DECODE(picture[int2(a.x,b.y)].rgb),DECODE(picture[b].rgb),f.x),f.y);
#endif
}
// Match the visible detail in a tile against the previous finished picture. The
// game may have supplied the motion of a surface behind this feature.
groupshared float oldTile[22*22], newTile[8*8], costs[256];
groupshared uint choices[256];
groupshared float fixedCost, detailTrust;
groupshared float2 displacement;
float visibleY(float3 rgb) {
    float y=max(0,luminance(DECODE(rgb)));
    return y/(.25+y);
}
void matchTile(uint2 tile, uint lane, int2 edge, bool canSearch) {
    if(lane==0) { displacement=0; detailTrust=0; }
    GroupMemoryBarrierWithGroupSync();
    if(!canSearch) return;
    const int2 origin=int2(tile)*16;
    for(uint j=lane;j<22*22;j+=256) {
        int2 at=clamp(origin-14+2*int2(j%22,j/22),int2(0,0),edge);
        oldTile[j]=visibleY(older[at].rgb);
    }
    if(lane<64) {
        int2 at=min(origin+2*int2(lane%8,lane/8),edge);
        newTile[lane]=visibleY(newer[at].rgb);
    }
    GroupMemoryBarrierWithGroupSync();
    float cost=1e6;
    if(lane<225) {
        uint x=lane%15,y=lane/15;
        float sum=0;
        [unroll] for(uint row=0;row<8;row++) {
            [unroll] for(uint col=0;col<8;col++) {
                sum+=min(.32,abs(oldTile[(row+y)*22+col+x]-newTile[row*8+col]));
            }
        }
        cost=sum/64+.0002*length(float2(x,y)-7);
    }
    costs[lane]=cost;
    choices[lane]=lane;
    if(lane==112) fixedCost=cost;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for(uint stride=128;stride;stride>>=1) {
        if(lane<stride && costs[lane+stride]<costs[lane]) {
            costs[lane]=costs[lane+stride]; choices[lane]=choices[lane+stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if(lane==0) {
        uint winner=choices[0];
        displacement=2*(int2(winner%15,winner/15)-7);
        detailTrust=saturate((fixedCost-costs[0]-.001)/.016)*(1-smoothstep(.025,.095,costs[0]));
    }
    GroupMemoryBarrierWithGroupSync();
}
// During fast turns the magnitude alone cannot identify a bad guide. Test its
// displacement against the two real pictures before it can move a generated pixel.
groupshared float turnScale, turnTrust;
void matchTurn(uint2 tile, uint lane, int2 edge, uint2 motionSize, bool enabled) {
    if(lane==0) { turnScale=0; turnTrust=0; }
    GroupMemoryBarrierWithGroupSync();
    if(!enabled) return;
    uint choice=lane/32, tap=lane%32;
    int2 at=min(int2(tile)*16+int2(2*(tap%8)+1,4*(tap/8)+1),edge);
    uint2 size=uint2(edge+1);
    float2 v=motion[min(uint2(at)*motionSize/size,motionSize-1)]*mvScale*float2(size)/float2(motionSize);
    float2 prev=float2(at)+v*(float(choice)*.25);
    float error=.35;
    if(all(isfinite(prev)) && all(prev>=0) && all(prev<=edge))
        error=min(.35,abs(visibleY(older[int2(round(prev))].rgb)-visibleY(newer[at].rgb)));
    costs[lane]=error;
    GroupMemoryBarrierWithGroupSync();
    if(lane==0) {
        float fixedError=0, bestError=1;
        uint best=0;
        [unroll] for(uint i=0;i<8;i++) {
            float sum=0;
            [unroll] for(uint j=0;j<32;j++) sum+=costs[32*i+j];
            float average=sum/32;
            if(i==0) fixedError=average;
            if(average<bestError) { bestError=average; best=i; }
        }
        turnScale=best*.25;
        turnTrust=saturate((fixedError-bestError-.008)/.045)*(1-smoothstep(.025,.095,bestError));
    }
    GroupMemoryBarrierWithGroupSync();
}
[numthreads(16,16,1)]
void main(uint3 tile:SV_GroupID, uint3 tid:SV_GroupThreadID, uint lane:SV_GroupIndex) {
    uint2 p=tile.xy*16+tid.xy;
    uint mw,mh;
    motion.GetDimensions(mw,mh);
    int2 edge=int2(width,height)-1;
    if(lane==0) changed=0;
    for(uint i=lane;i<28*28;i+=256) {
        int2 samplePos=clamp(int2(tile.xy*16)+int2(i%28,i/28)-6,int2(0,0),edge);
        diff[i]=proxyLuma(DECODE(older[samplePos].rgb))-proxyLuma(DECODE(newer[samplePos].rgb));
    }
    GroupMemoryBarrierWithGroupSync();
    for(uint i=lane;i<28*24;i+=256) {
        uint x=i%24,y=i/24;
        float sum=0;
        [unroll] for(uint k=0;k<5;k++) sum+=diff[y*28+x+k];
        h5[i]=sum*.2;
    }
    GroupMemoryBarrierWithGroupSync();
    for(uint i=lane;i<24*24;i+=256) {
        float sum=0;
        [unroll] for(uint k=0;k<5;k++) sum+=h5[i+k*24];
        v5[i]=abs(sum*.2);
    }
    GroupMemoryBarrierWithGroupSync();
    for(uint i=lane;i<24*16;i+=256) {
        uint x=i%16,y=i/16;
        float sum=0;
        [unroll] for(uint k=0;k<9;k++) sum+=v5[y*24+x+k];
        h9[i]=sum/9;
    }
    GroupMemoryBarrierWithGroupSync();
    uint2 tileCenter=min(tile.xy*16+8,uint2(edge));
    uint2 tileAt=min(tileCenter*uint2(mw,mh)/uint2(width,height),uint2(mw-1,mh-1));
    float2 tileMotion=motion[tileAt]*mvScale*float2(width,height)/float2(mw,mh);
    float tileChange=abs(diff[8*28+8])+abs(diff[8*28+18])+abs(diff[18*28+8])+abs(diff[18*28+18]);
    matchTile(tile.xy,lane,edge,tileChange>.04 && all(abs(tileMotion)<32) && width>=32 && height>=32);
    matchTurn(tile.xy,lane,edge,uint2(mw,mh),length(tileMotion)>=min(width,height)*.25 && width>=32 && height>=32);
    if(p.x<width && p.y<height) {
    bool pixelChanged=false;
    float disagreement=0;
    [unroll] for(uint k=0;k<9;k++) disagreement+=h9[(tid.y+k)*16+tid.x];
    disagreement*=255.0/9;
    uint2 mSize=uint2(mw,mh), size=uint2(width,height);
    uint2 at=min(p*mSize/size,mSize-1);
    float2 scale=float2(size)/float2(mSize);
    // Include adjacent motion so a thin moving object can veto the still-background rule.
    float2 center=motion[at]*mvScale*scale;
    float speed=0, spread=0;
    [unroll] for(int yy=-1;yy<=1;yy++) {
        [unroll] for(int xx=-1;xx<=1;xx++) {
            float2 v=motion[clamp(int2(at)+int2(xx,yy),int2(0,0),int2(mSize)-1)]*mvScale*scale;
            speed=max(speed,all(isfinite(v))?length(v):1e6);
            spread=max(spread,length(v-center));
        }
    }
    float weight=saturate((.85-speed)/.55)*saturate((2.3-disagreement)/1.4);
    if(weight>0) {
        float4 g=generated[p];
        float3 atTime=lerp(DECODE(older[p].rgb),DECODE(newer[p].rgb),fraction);
        generated[p]=float4(ENCODE(lerp(DECODE(g.rgb),atTime,weight)),g.a);
        pixelChanged=true;
    } else if(speed>=.85 && speed<min(width,height)*.25 && spread<1.5+.12*speed) {
        // Keep moving detail from flashing outside both real pictures. A branch can
        // legitimately cross this pixel between frames: check its measured path too.
        float4 g=generated[p];
        float3 rgb=DECODE(g.rgb);
        float3 fixedOld=DECODE(older[p].rgb), fixedNew=DECODE(newer[p].rgb);
        float y=luminance(rgb), a=luminance(fixedOld), b=luminance(fixedNew);
        float lo=min(a,b),hi=max(a,b), fixedDelta=hi-lo;
        // In an otherwise steady neighbourhood only intervene for large isolated flashes.
        float localChange=smoothstep(2.3,4.6,disagreement)*smoothstep(.03,.09,fixedDelta/(1+max(0,lo)));
        float lowScale=lerp(.68,.94,localChange), highScale=lerp(1.10,1.06,localChange);
        float slack=lerp(.075,.025,localChange);
        bool movingContrast=fixedDelta>.09+.12*max(0,lo);
        const bool fastMotion=speed>8;
        if(fastMotion || (y>0 && (movingContrast || y<lowScale*lo-slack || y>highScale*hi+slack))) {
            // Vectors live on the newer picture. Look up the vector at the estimated
            // arrival point to account for changing displacement across a zoom or pan.
            float2 next=float2(p)-(1-fraction)*center;
            float2 v=motion.SampleLevel(bilinear,(next+.5)/float2(size),0)*mvScale*scale;
            float2 prev=float2(p)+fraction*v;
            next=float2(p)-(1-fraction)*v;
            bool consistent=length(v-center)<3+.35*speed;
            if(consistent && all(prev>=0) && all(next>=0) && all(prev<=edge) && all(next<=edge)) {
                float3 oldPath=sampleLinear(older,prev,edge), newPath=sampleLinear(newer,next,edge);
                a=luminance(oldPath); b=luminance(newPath);
                float pathLo=min(a,b),pathHi=max(a,b);
                float lower=lowScale*min(lo,pathLo)-slack,upper=highScale*max(hi,pathHi)+slack;
                // The narrower moving interval is evidence only if the two real
                // samples on that path agree better than the samples at a fixed pixel.
                if(movingContrast) {
                    float trust=saturate(1-2*(pathHi-pathLo)/fixedDelta);
                    lower=lerp(lower,.97*pathLo-.035,trust);
                    upper=lerp(upper,1.03*pathHi+.035,trust);
                }
                float target=(movingContrast || y<lowScale*lo-slack || y>highScale*hi+slack)
                    ? clamp(y,lower,max(0,upper)) : y;
                // The two real pictures can recover a moving detail that the interpolator blurred.
                // Require agreement at the two ends of the motion path, in all channels,
                // so a disocclusion or translucent layer can keep the interpolator's result.
                // Large pans can still supply a coherent path when fixed-pixel colors disagree.
                float pathError=length(oldPath-newPath)/(0.20+max(0,pathHi));
                float agreement=1-smoothstep(.045,.16,pathError);
                float coherence=1-smoothstep(.08,.24,spread/max(speed,2));
                float motionDetail=.85*agreement*coherence*smoothstep(8.0,12.0,speed);
                if(fastMotion && coherence>0 && all(prev>=2) && all(next>=2) &&
                   all(prev<=edge-2) && all(next<=edge-2)) {
                    // Check nearby real detail on the same trajectory. Overlapping layers
                    // can have the same central brightness but different neighbourhoods.
                    float along=abs(a-b), fixed=abs(luminance(fixedOld)-luminance(fixedNew));
                    const int2 offsets[4]={int2(-2,0),int2(2,0),int2(0,-2),int2(0,2)};
                    [unroll] for(uint tap=0;tap<4;tap++) {
                        int2 offset=offsets[tap];
                        float oldY=luminance(DECODE(older[int2(round(prev))+offset].rgb));
                        float newY=luminance(DECODE(newer[int2(round(next))+offset].rgb));
                        along+=abs(oldY-newY);
                        fixed+=abs(luminance(DECODE(older[int2(p)+offset].rgb))-
                                   luminance(DECODE(newer[int2(p)+offset].rgb)));
                    }
                    float unit=.1+max(0,pathHi);
                    float pathWins=saturate((fixed-along)/(5*.12*unit));
                    float localMatch=1-smoothstep(.04,.22,along/(5*unit));
                    float colorMatch=1-smoothstep(.08,.35,pathError);
                    motionDetail=max(motionDetail,.92*coherence*pathWins*localMatch*colorMatch);
                }
                if((y>0 && target!=y) || motionDetail>0) {
                    float3 limited=y>0 ? rgb*min(target/y,2.0) : rgb;
                    float3 atTime=lerp(oldPath,newPath,fraction);
                    generated[p]=float4(ENCODE(lerp(limited,atTime,motionDetail)),g.a);
                    pixelChanged=true;
                }
            }
        }
    }
    if(turnTrust>0) {
        float2 v=center*turnScale;
        [unroll] for(uint step=0;step<2;step++) {
            float2 landing=float2(p)-(1-fraction)*v;
            v=motion.SampleLevel(bilinear,(landing+.5)/float2(size),0)*mvScale*scale*turnScale;
        }
        float2 prev=float2(p)+fraction*v, next=float2(p)-(1-fraction)*v;
        if(all(prev>=0)&&all(next>=0)&&all(prev<=edge)&&all(next<=edge)) {
            float3 a=sampleLinear(older,prev,edge), b=sampleLinear(newer,next,edge);
            float3 target=lerp(a,b,fraction);
            float error=length(a-b)/(.12+max(0,luminance(target)));
            // Keep the original edge on fast turns as content enters or leaves the view.
            float2 margin=min(float2(p),float2(edge)-float2(p));
            float border=max(16.,.125*length(v));
            float interior=smoothstep(border,2*border,min(margin.x,margin.y));
            float use=turnTrust*interior*(1-smoothstep(.07,.33,error));
            if(use>0) {
                float4 g=generated[p];
                generated[p]=float4(ENCODE(lerp(DECODE(g.rgb),target,use)),g.a);
                pixelChanged=true;
            }
        }
    }
    if(detailTrust>0) {
        float2 prev=float2(p)+fraction*float2(displacement);
        float2 next=float2(p)-(1-fraction)*float2(displacement);
        if(all(prev>=0)&&all(next>=0)&&all(prev<=edge)&&all(next<=edge)) {
            float3 a=sampleLinear(older,prev,edge), b=sampleLinear(newer,next,edge);
            float3 t=lerp(a,b,fraction);
            float relative=length(a-b)/(.15+max(0,luminance(t)));
            float use=detailTrust*(1-smoothstep(.11,.43,relative));
            if(use>0) {
                float4 g=generated[p];
                generated[p]=float4(ENCODE(lerp(DECODE(g.rgb),t,use)),g.a);
                pixelChanged=true;
            }
        }
    }
    if(pixelChanged) InterlockedAdd(changed,1);
    }
    GroupMemoryBarrierWithGroupSync();
    if(lane==0 && changed) touched.InterlockedAdd(countAt,changed);
}
)";
} // namespace

const char* SteadyPass::Source() { return kShader; }

bool SteadyPass::Init(ID3D12Device* device, DXGI_FORMAT format, char* reason, size_t n)
{
    auto why = [&](const char* t) { if (reason && n) snprintf(reason, n, "%s", t); return false; };
    const DXGI_FORMAT view = na::color::ViewFormat(format);
    if (pso_ && view == format_) return true;
    if (!device) return why("no device");
    // Her agreement test assumes linear light (the README): linear FP16 is read as it is; SDR
    // (8-bit or 10-bit) and PQ (10-bit HDR) pictures are decoded to linear and encoded back.
    bool need[kEncodings] = {};
    switch (view) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: need[kLinear] = true; break;
    case DXGI_FORMAT_R10G10B10A2_UNORM: need[0] = need[1] = true; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: need[0] = true; break;
    default: return why("Still-area steadying does not support this game's picture format yet.");
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
    fs.Format = view;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) ||
        !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
        return why("Still-area steadying needs typed UAV reads and writes of this game's picture format, which this graphics card does not report.");
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 3}};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 6};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxAnisotropy = 1;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_))))
        return why("Still-area steadying could not build its root signature.");
    ComPtr<ID3D12PipelineState> made[kEncodings];
    for (uint32_t e = 0; e < kEncodings; ++e) {
        if (!need[e]) continue;
        char mode[2] = {char('0' + e), 0};
        const D3D_SHADER_MACRO defines[] = {{"NA_PICTURE", mode}, {nullptr, nullptr}};
        code.Reset();
        err.Reset();
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "fg_static_midpoint", defines, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
            return why("Still-area steadying could not compile its shader.");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root_.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&made[e]))))
            return why("Still-area steadying could not create its pipeline.");
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5 * kPages, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_))))
        return why("Still-area steadying could not create its pipeline.");
    {   // the changed-pixel counters: one uint per page, and their readback copy
        D3D12_HEAP_PROPERTIES hp{};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 4 * kPages;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&counter_))))
            return why("Still-area steadying could not create its counter.");
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&counter_readback_))))
            return why("Still-area steadying could not create its counter.");
    }
    inc_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device_ = device;
    format_ = view;
    for (uint32_t e = 0; e < kEncodings; ++e) variants_[e] = made[e];
    pso_ = made[kLinear] ? made[kLinear] : made[0]; // Ready(): the variants this format needs all built
    return true;
}

bool SteadyPass::Record(ID3D12GraphicsCommandList* list, ID3D12Resource* generated, ID3D12Resource* older, ID3D12Resource* newer,
                        ID3D12Resource* motion, uint32_t w, uint32_t h, float mv_scale_x, float mv_scale_y, uint32_t page,
                        uint32_t encoding, float fraction)
{
    if (!pso_ || !list || !generated || !older || !newer || !motion || !w || !h || encoding >= kEncodings) return false;
    ID3D12PipelineState* pso = variants_[encoding].Get();
    if (!pso) return false; // this format has no such encoding (e.g. PQ on an 8-bit picture)
    auto cpu = heap_->GetCPUDescriptorHandleForHeapStart();
    page %= kPages;
    cpu.ptr += SIZE_T(page) * 5 * inc_;
    auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(page) * 5 * inc_;
    ID3D12Resource* srvs[3] = {older, newer, motion};
    for (ID3D12Resource* r : srvs) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = na::color::ViewFormat(r->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += inc_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = format_;
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(generated, nullptr, &u, cpu);
    cpu.ptr += inc_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC cu{};
    cu.Format = DXGI_FORMAT_R32_TYPELESS;
    cu.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    cu.Buffer.NumElements = kPages;
    cu.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(counter_.Get(), nullptr, &cu, cpu);
    // This page's counter starts at zero (written by the list itself).
    ComPtr<ID3D12GraphicsCommandList2> l2;
    const bool counted = SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l2)));
    auto move = [&](D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition = {counter_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        list->ResourceBarrier(1, &t);
    };
    if (counted) {
        move(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp{counter_->GetGPUVirtualAddress() + 4ull * page, 0u};
        D3D12_WRITEBUFFERIMMEDIATE_MODE wm = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
        l2->WriteBufferImmediate(1, &wp, &wm);
        move(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    counted_[page] = counted;
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(pso);
    list->SetComputeRootDescriptorTable(0, gpu);
    struct { uint32_t w, h; float sx, sy; uint32_t at; float fraction; } k{w, h, mv_scale_x, mv_scale_y, 4u * page, fraction};
    list->SetComputeRoot32BitConstants(1, 6, &k, 0);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = generated;
    list->ResourceBarrier(1, &b);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    list->ResourceBarrier(1, &b);
    if (counted) {
        move(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(counter_readback_.Get(), 4ull * page, counter_.Get(), 4ull * page, 4);
        move(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    return true;
}

bool SteadyPass::ReadChanged(uint32_t page, uint32_t* changed)
{
    page %= kPages;
    if (!counter_readback_ || !counted_[page] || !changed) return false;
    void* m = nullptr;
    D3D12_RANGE rr{4ull * page, 4ull * page + 4};
    if (FAILED(counter_readback_->Map(0, &rr, &m))) return false;
    std::memcpy(changed, static_cast<const uint8_t*>(m) + 4ull * page, 4);
    D3D12_RANGE none{0, 0};
    counter_readback_->Unmap(0, &none);
    return true;
}

} // namespace na::fg
