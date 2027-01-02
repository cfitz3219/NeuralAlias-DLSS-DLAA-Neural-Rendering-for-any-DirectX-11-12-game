// The shaders of our own test game for corner drawing (README.md). They are written the way games write theirs and know
// nothing of corners: every habit that made World Drawn Small go wrong is in here on purpose.
//  - one shader that reads by pixel number AND by 0..1 position in the same draw          PSLight
//  - lights found by screen tile in a buffer                                              CSTiles, PSLight
//  - several targets, then a separate lighting pass                                       PSWorld, PSLight
//  - a normal made from neighbouring depths, by pixel number and by 0..1                  PSAo, PSHaze
//  - half-size helpers, a blur over direct neighbours                                     PSAo, PSBlur
//  - fading by a pixel pattern                                                            PSWorld
//  - a copy of the picture bent by glass, a soft edge against the depth                   PSGlass
//  - a full-screen pass that never asks for its pixel                                     PSHaze
//  - how much of the sun is visible, counted in pixels                                    PSSun, PSHaze

cbuffer Frame : register(b0)
{
    row_major float4x4 view_projection, inverse_view_projection, sun_projection;
    float4 screen;     // width, height, 1/width, 1/height: the game's own numbers, never changed for a corner
    float4 eye;        // xyz, time
    float4 sun;        // direction, visible share of the sun (counted last frame)
    uint4 tiles;       // tiles across, tiles down, lights, work per pixel
    float4 sun_place;  // where the sun's disc is on the screen (-1..1), its size
};

SamplerState point_clamp : register(s0);
SamplerState linear_clamp : register(s1);
SamplerState linear_wrap : register(s2);
SamplerComparisonState shadow_compare : register(s3);

static const float kSeed = 3;
float Hash(float n) // the same scene on every card and for every compiler (the usual sine is not)
{
    uint h = asuint(n + kSeed);
    h = (h ^ (h >> 16)) * 0x45d9f3b; h = (h ^ (h >> 16)) * 0x45d9f3b; h ^= h >> 16;
    return (h >> 8) / 16777216.0;
}

// ------------------------------------------------------------------ the world, made from nothing but numbers
struct Surface { float4 position : SV_Position; float3 world : WORLD; float3 normal : NORMAL; float2 uv : TEXCOORD0; nointerpolation uint kind : KIND; };

static const float3 kCorner[8] = { {-1,-1,-1}, {1,-1,-1}, {1,1,-1}, {-1,1,-1}, {-1,-1,1}, {1,-1,1}, {1,1,1}, {-1,1,1} };
static const uint kBox[36] = { 0,2,1, 0,3,2, 4,5,6, 4,6,7, 0,1,5, 0,5,4, 3,7,6, 3,6,2, 1,2,6, 1,6,5, 0,4,7, 0,7,3 };
static const float3 kFace[6] = { {0,0,-1}, {0,0,1}, {0,-1,0}, {0,1,0}, {1,0,0}, {-1,0,0} };

void Place(uint vertex, uint instance, out float3 world, out float3 normal, out float2 uv, out uint kind)
{
    const float3 c = kCorner[kBox[vertex]];
    normal = kFace[vertex / 6];
    float3 middle, half_size;
    kind = instance == 0 ? 0 : 1 + instance % 4; // 0 ground, 1 stone, 2 fading, 3 thin posts, 4 metal
    if (instance == 0) { middle = float3(0, -1, 0); half_size = float3(90, 1, 90); }
    else {
        const float a = Hash(instance), b = Hash(instance + 71.3), h = Hash(instance + 13.7);
        middle = float3((a - 0.5) * 70, 0, 4 + b * 60);
        half_size = kind == 3 ? float3(0.05, 1.5 + h * 2, 0.05) : float3(0.5 + h, 0.6 + 3 * h * h, 0.5 + Hash(instance + 5.1));
        middle.y = half_size.y;
    }
    world = middle + c * half_size;
    const float3 n = abs(normal);
    const float3 local = c * half_size;
    uv = (n.x > 0.5 ? local.zy : n.y > 0.5 ? (instance == 0 ? world.xz : local.xz) : local.xy) * 0.5;
}

Surface VSWorld(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    Surface o;
    Place(vertex, instance, o.world, o.normal, o.uv, o.kind);
    o.position = mul(float4(o.world, 1), view_projection);
    return o;
}
float4 VSSunDepth(uint vertex : SV_VertexID, uint instance : SV_InstanceID) : SV_Position
{
    float3 world, normal; float2 uv; uint kind;
    Place(vertex, instance, world, normal, uv, kind);
    return mul(float4(world, 1), sun_projection);
}

Texture2D<float4> stone : register(t0);

struct Targets { float4 colour : SV_Target0; float4 normal : SV_Target1; float4 glow : SV_Target2; };
static const float kPattern[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

Targets PSWorld(Surface i)
{
    const uint2 pixel = uint2(i.position.xy);
    if (i.kind == 2 && kPattern[(pixel.y & 3) * 4 + (pixel.x & 3)] >= 9.0) discard; // a little over half of it is drawn
    float3 c = 0;
    float2 uv = i.uv;
    const uint work = 1 + tiles.w;
    [loop] for (uint k = 0; k < work; ++k) { // a material of many layers, as heavy as asked for
        c += stone.Sample(linear_wrap, uv).rgb;
        uv = uv * 1.03 + 0.17;
    }
    c /= work;
    Targets o;
    const float noise = frac(52.9829189 * frac(dot(i.position.xy, float2(0.06711056, 0.00583715))));
    const float3 tint = i.kind == 0 ? float3(0.5, 0.55, 0.45) : i.kind == 1 ? float3(0.8, 0.7, 0.6) : i.kind == 2 ? float3(0.3, 0.6, 0.9) : i.kind == 3 ? float3(0.9, 0.8, 0.3) : float3(0.7, 0.7, 0.75);
    o.colour = float4(c * tint, i.kind == 4 ? 0.9 : 0.2);
    o.normal = float4(normalize(i.normal + (c - 0.5) * 0.4) * 0.5 + 0.5, 1);
    o.glow = float4((noise - 0.5) * 0.01 + 0.005 + (i.kind == 3 ? 0.3 : 0), 0, 0, 1);
    return o;
}

// ------------------------------------------------------------------ lights by screen tile
struct Light { float3 at; float reach; float3 colour; float pad; };
Light LightOf(uint n)
{
    Light l;
    l.at = float3((Hash(n + 0.5) - 0.5) * 60, 0.4 + 2.5 * Hash(n + 7.5), 4 + 50 * Hash(n + 3.5));
    l.reach = 5;
    l.colour = float3(Hash(n + 1.1), Hash(n + 2.2), Hash(n + 3.3)) * 3;
    l.pad = 0;
    return l;
}
static const uint kTile = 16, kPerTile = 96;

Texture2D<float> depth_in : register(t1);
RWStructuredBuffer<uint> tile_out : register(u0);

[numthreads(1, 1, 1)] void CSTiles(uint3 id : SV_DispatchThreadID)
{
    float near_depth = 1, far_depth = 0;
    [loop] for (uint y = 0; y < kTile; y += 2) [loop] for (uint x = 0; x < kTile; x += 2) {
        const float d = depth_in.Load(int3(min(id.xy * kTile + uint2(x, y), uint2(screen.xy) - 1), 0));
        near_depth = min(near_depth, d);
        far_depth = max(far_depth, d);
    }
    const float2 centre = (float2(id.xy) + 0.5) * kTile * screen.zw;
    float3 lo = 1e9, hi = -1e9;
    [loop] for (uint k = 0; k < 8; ++k) { // the tile's block of the world
        const float2 uv = (float2(id.xy) + float2(k & 1, (k >> 1) & 1)) * kTile * screen.zw;
        float4 w = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, k & 4 ? far_depth : near_depth, 1), inverse_view_projection);
        w.xyz /= w.w;
        lo = min(lo, w.xyz); hi = max(hi, w.xyz);
    }
    lo -= 0.5; hi += 0.5; // the depths between the ones looked at
    const uint base = (id.y * tiles.x + id.x) * (kPerTile + 1);
    uint count = 0;
    [loop] for (uint n = 0; n < tiles.z && count < kPerTile; ++n) {
        const Light l = LightOf(n);
        const float3 away = l.at - clamp(l.at, lo, hi);
        if (dot(away, away) < l.reach * l.reach) { tile_out[base + 1 + count] = n; ++count; }
    }
    tile_out[base] = count;
}

// ------------------------------------------------------------------ full-screen passes
struct Screen { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Screen VSScreen(uint v : SV_VertexID)
{
    Screen o;
    o.uv = float2((v << 1) & 2, v & 2);
    o.position = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 WorldAt(float2 uv, float d)
{
    const float4 w = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), inverse_view_projection);
    return w.xyz / w.w;
}

// Half size: what darkens corners. Reads depth at twice its own pixel, and its neighbours.
float PSAo(float4 position : SV_Position) : SV_Target
{
    const int2 p = int2(position.xy) * 2;
    const float d = depth_in.Load(int3(p, 0));
    if (d >= 1) return 1;
    const float2 uv = (float2(p) + 0.5) * screen.zw;
    const float3 here = WorldAt(uv, d);
    const float3 right = WorldAt(uv + float2(screen.z, 0), depth_in.Load(int3(p + int2(1, 0), 0)));
    const float3 down = WorldAt(uv + float2(0, screen.w), depth_in.Load(int3(p + int2(0, 1), 0)));
    const float3 n = normalize(cross(down - here, right - here));
    const float3 facing = dot(n, eye.xyz - here) < 0 ? -n : n;
    const float size = 0.6 / max(length(here - eye.xyz), 0.5);
    float dark = 0;
    [loop] for (uint k = 0; k < 12; ++k) {
        const float a = k * 2.399963, r = size * sqrt((k + 0.5) / 12.0);
        const float2 at = uv + float2(cos(a) * screen.y * screen.z, sin(a)) * r;
        const float3 v = WorldAt(at, depth_in.SampleLevel(point_clamp, at, 0)) - here;
        const float l = length(v);
        dark += saturate(dot(v, facing) / max(l, 1e-4) - 0.1) * saturate(1.5 - l);
    }
    return saturate(1 - dark / 6);
}

Texture2D<float4> ao_in : register(t2);

float4 Blur(int2 p, int2 step)
{
    const float d = depth_in.Load(int3(p * 2, 0));
    float sum = 0, weight = 0;
    [unroll] for (int k = -2; k <= 2; ++k) {
        const float at = depth_in.Load(int3((p + step * k) * 2, 0));
        const float w = (3 - abs(k)) * saturate(1 - abs(at - d) * 400);
        sum += ao_in.Load(int3(p + step * k, 0)).r * w;
        weight += w;
    }
    return sum / max(weight, 1e-4);
}
float4 PSBlurAcross(float4 position : SV_Position) : SV_Target { return Blur(int2(position.xy), int2(1, 0)); }
float4 PSBlurDown(float4 position : SV_Position) : SV_Target { return Blur(int2(position.xy), int2(0, 1)); }

Texture2D<float4> colour_in : register(t3);
Texture2D<float4> normal_in : register(t4);
Texture2D<float4> glow_in : register(t5);
Texture2D<float> sun_depth : register(t6);
StructuredBuffer<uint> tile_in : register(t7);

float4 PSLight(float4 position : SV_Position) : SV_Target
{
    const int3 p = int3(position.xy, 0);
    const float2 uv = position.xy * screen.zw;
    const float d = depth_in.Load(p);
    if (d >= 1) return float4(lerp(float3(0.5, 0.65, 0.9), float3(0.2, 0.35, 0.8), saturate(1 - uv.y * 1.6)), 1);
    const float4 colour = colour_in.Load(p);
    const float3 n = normalize(normal_in.Load(p).xyz * 2 - 1);
    const float ao = ao_in.SampleLevel(linear_clamp, uv, 0).r;
    const float3 world = WorldAt(uv, d);
    const float3 eye_way = normalize(eye.xyz - world);
    const float4 s = mul(float4(world + n * 0.05, 1), sun_projection);
    float lit = 0;
    const uint taps = 4 + tiles.w / 2;
    [loop] for (uint k = 0; k < taps; ++k) {
        const float a = k * 2.399963, r = 0.0012 * sqrt((k + 0.5) / taps);
        lit += sun_depth.SampleCmpLevelZero(shadow_compare, s.xy * float2(0.5, -0.5) + 0.5 + float2(cos(a), sin(a)) * r, s.z - 0.002);
    }
    lit /= taps;
    float3 light = float3(0.25, 0.3, 0.4) * ao + saturate(dot(n, sun.xyz)) * lit * float3(1.6, 1.5, 1.3);
    const uint2 tile = uint2(position.xy) / kTile;
    const uint base = (tile.y * tiles.x + tile.x) * (kPerTile + 1), count = tile_in[base];
    float3 shine = 0;
    [loop] for (uint j = 0; j < count; ++j) {
        const Light l = LightOf(tile_in[base + 1 + j]);
        const float3 v = l.at - world;
        const float far = length(v), fall = saturate(1 - far / l.reach);
        light += l.colour * saturate(dot(n, v / far)) * fall * fall;
        shine += l.colour * pow(saturate(dot(n, normalize(v / far + eye_way))), 40) * fall * colour.a;
    }
    return float4(colour.rgb * light + shine * ao + glow_in.Load(p).r, 1);
}

// Glass: the picture behind it, bent, and a soft edge where it meets the world.
struct Glass { float4 position : SV_Position; float2 local : TEXCOORD0; };
Glass VSGlass(uint v : SV_VertexID, uint instance : SV_InstanceID)
{
    Glass o;
    o.local = float2(v == 1 || v == 2 || v == 4, v == 2 || v == 4 || v == 5);
    const float3 w = float3(-14 + instance * 7 + o.local.x * 4, o.local.y * 3, 9 + instance * 2);
    o.position = mul(float4(w, 1), view_projection);
    return o;
}
float4 PSGlass(Glass i) : SV_Target
{
    const float2 uv = i.position.xy * screen.zw;
    const float2 bend = float2(sin(i.local.y * 25), cos(i.local.x * 25)) * 0.006;
    const float behind = depth_in.SampleLevel(point_clamp, uv, 0);
    const float soft = saturate((length(WorldAt(uv, behind) - eye.xyz) - length(WorldAt(uv, i.position.z) - eye.xyz)) * 2);
    const float3 through = colour_in.SampleLevel(linear_clamp, uv + bend * soft, 0).rgb;
    return float4(through * float3(0.75, 0.95, 0.85) + 0.05, soft);
}

float4 VSSun(uint v : SV_VertexID) : SV_Position
{
    const float2 c = float2(v == 1 || v == 2 || v == 4, v == 2 || v == 4 || v == 5) * 2 - 1;
    return float4(sun_place.xy + c * sun_place.zw, 1, 1);
}
float4 PSSun() : SV_Target { return 0; }

// The last pass before the hand-over. It never asks for its pixel: everything by 0..1 and the game's own texel size.
float4 PSHaze(Screen i) : SV_Target
{
    const float d = depth_in.SampleLevel(point_clamp, i.uv, 0);
    const float3 here = WorldAt(i.uv, d);
    const float2 rx = i.uv + float2(screen.z, 0), dy = i.uv + float2(0, screen.w);
    const float3 n = normalize(cross(WorldAt(dy, depth_in.SampleLevel(point_clamp, dy, 0)) - here, WorldAt(rx, depth_in.SampleLevel(point_clamp, rx, 0)) - here));
    float3 c = colour_in.SampleLevel(point_clamp, i.uv, 0).rgb;
    const float far = length(here - eye.xyz);
    const float rim = d < 1 ? pow(1 - abs(dot(n, normalize(eye.xyz - here))), 4) : 0;
    c = lerp(c, float3(0.6, 0.7, 0.85), d < 1 ? 1 - exp(-far * 0.012) : 0) + rim * 0.15;
    const float2 from_sun = (i.uv * float2(2, -2) + float2(-1, 1) - sun_place.xy) * float2(screen.x * screen.w, 1);
    return float4(c + float3(1, 0.85, 0.6) * sun.w * exp(-dot(from_sun, from_sun) * 6) * 0.8, 1);
}

// ------------------------------------------------------------------ after the hand-over
// Stands where DLSS does: it is told the corner, as DLSS is, and fills the whole screen from it.
Texture2D<float4> world_in : register(t0);
cbuffer Told : register(b1) { float4 corner; }; // the filled share of the picture, the largest place to read
float4 PSEnlarge(Screen i) : SV_Target { return world_in.SampleLevel(linear_clamp, min(i.uv * corner.xy, corner.zw), 0); }
float4 PSFinish(Screen i) : SV_Target
{
    const float3 c = world_in.SampleLevel(point_clamp, i.uv, 0).rgb;
    return float4(pow(saturate(c / (1 + c * 0.4)), 1 / 2.2), 1);
}
