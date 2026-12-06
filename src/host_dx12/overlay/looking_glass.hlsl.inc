R"hlsl(
Texture2D<float4> offImage : register(t0);
Texture2D<float4> onImage : register(t1);
Texture2D<float> captions : register(t2);
SamplerState smooth : register(s0);
cbuffer Lens : register(b0) {
    float2 size; float2 focus;
    float zoom; float white; float mode; float pad0;
    float3 accent; float pad1;
    float3 grey; float pad2;
    float4 origins;   // top-left of the game's rectangle, then of NeuralAlias's
    float4 panel;     // rectangle width, height; border of the game's, border of NeuralAlias's
    float2 aspect;    // each caption's width over its height
    float2 captionU;  // each caption's share of the caption picture's width
};
float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(float2((id << 1) & 2, id & 2) * float2(2,-2) + float2(-1,1), 0, 1);
}
// Distance outside a box, in whole pixels along the nearer axis; zero or less inside.
float box(float2 p, float2 lo, float2 hi) {
    float2 d = max(lo - p, p - hi);
    return max(d.x, d.y);
}
// A caption on a darkened plate: "GAME ONLY" (row 0) or "NEURALALIAS" (row 1), with an optional outline.
float3 tag(float3 c, float2 p, float2 at, float h, int row, float3 outline, float edge) {
    float w = h * (row ? aspect.y : aspect.x);
    float margin = round(h * .15); // the caption picture carries its own padding
    float b = box(p, at - margin, at + float2(w, h) + margin);
    if (b > edge) return c;
    if (b > 0) return outline;
    c = lerp(c, 0, .72);
    float2 t = (p - at) / float2(w, h);
    float ink = all(t >= 0) && all(t <= 1)
        ? captions.SampleLevel(smooth, float2(t.x * (row ? captionU.y : captionU.x), (row + t.y) * .5), 0) : 0;
    return lerp(c, white.xxx, ink);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    int2 pixel = int2(pos.xy);
    float2 p = pos.xy;
    if (mode > .5) {
        // Split: the game's own picture left of the middle, NeuralAlias's right of it.
        float mid = floor(size.x * .5);
        float3 c = p.x < mid ? offImage.Load(int3(pixel,0)).rgb : onImage.Load(int3(pixel,0)).rgb;
        float halfLine = max(1., round(size.x * .0006));
        float away = abs(p.x - mid);
        if (away < halfLine) c = accent; else if (away < halfLine + 1) c = 0;
        float h = max(16., round(size.y * .042));
        float margin = round(h * .15), reach = round(h * .6), y = round(size.y * .14);
        float edge = max(2., round(h * .06));
        c = tag(c, p, float2(mid - reach - margin - h * aspect.x, y), h, 0, grey, edge);
        c = tag(c, p, float2(mid + reach + margin, y), h, 1, accent, edge);
        return float4(c, 1);
    }
    float3 c = onImage.Load(int3(pixel,0)).rgb;
    // Integer centres keep the sample grid identical in both rectangles, including at fractional display scales.
    float2 halfPanel = floor(panel.xy * .5);
    float2 halfCrop = panel.xy * .5 / zoom;
    float2 origin = clamp(focus * size, halfCrop, size - halfCrop);
    // The magnified spot, marked on the scene.
    float mark = box(p, origin - halfCrop, origin + halfCrop);
    float markWidth = max(2., round(size.y * .0018));
    if (mark > 0 && mark <= markWidth) c = accent;
    else if (mark > markWidth && mark <= markWidth + 1) c = 0;
    float h = max(12., round(panel.y * .105));
    float margin = round(h * .15);
    for (int k = 0; k < 2; ++k) {
        float2 lo = k ? origins.zw : origins.xy, hi = lo + panel.xy;
        float rim = k ? panel.w : panel.z;
        float b = box(p, lo, hi);
        if (b <= 0) {
            float2 d = p - (lo + halfPanel);
            int2 q = clamp(int2(floor(origin + d / zoom)), int2(0,0), int2(size)-1);
            c = k ? onImage.Load(int3(q,0)).rgb : offImage.Load(int3(q,0)).rgb;
            c = tag(c, p, float2(lo.x + 2 * margin, hi.y - 2 * margin - h), h, k, c, 0);
        } else if (b <= rim) c = k ? accent : grey;
        else if (b <= rim + 2) c = lerp(c, 0, .75);
    }
    return float4(c, 1);
}
)hlsl"
