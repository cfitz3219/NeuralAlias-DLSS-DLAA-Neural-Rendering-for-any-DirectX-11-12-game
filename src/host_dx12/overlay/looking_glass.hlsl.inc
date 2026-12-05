R"hlsl(
Texture2D<float4> offImage : register(t0);
Texture2D<float4> onImage : register(t1);
cbuffer Lens : register(b0) { float2 size; float2 focus; float zoom; float white; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(float2((id << 1) & 2, id & 2) * float2(2,-2) + float2(-1,1), 0, 1);
}
float segment(float2 p, float2 a, float2 b) {
    float2 d = b-a;
    return length(p-a-d*saturate(dot(p-a,d)/dot(d,d)));
}
// Three short letterforms keep the captions legible over dark and bright game artwork.
float glyph(float2 p, int letter) {
    if (letter == 0) return abs(length(float2(p.x, p.y * .76)) - .32);
    float v = segment(p, float2(-.26,-.4), float2(-.26,.4));
    if (letter == 1) return min(v, min(segment(p,float2(-.26,-.4),float2(.28,-.4)),
                                      segment(p,float2(-.26,-.03),float2(.18,-.03))));
    return min(v,min(segment(p,float2(-.26,-.4),float2(.26,.4)),segment(p,float2(.26,-.4),float2(.26,.4))));
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    int2 pixel = int2(pos.xy);
    float3 background = onImage.Load(int3(pixel,0)).rgb;
    float radius = min(size.y * .155, size.x * .113);
    float2 onCenter = float2(size.x * .965 - radius, size.y * .066 + radius);
    float spacing = 2 * radius + max(4., radius * .055);
    bool before = pos.x < onCenter.x - spacing * .5;
    // Integer centres keep the sample grid identical, including at fractional display scales.
    float2 center = floor(onCenter) - float2(before ? round(spacing) : 0., 0.);
    float2 d = pos.xy - center;
    float dist = length(d);
    float rim = max(1.25, radius * .024);
    if (dist > radius + 1) return float4(background, 1);
    float2 halfCrop = radius / zoom;
    float2 origin = clamp(focus * size, halfCrop, size - halfCrop);
    int2 q = clamp(int2(floor(origin + d / zoom)), int2(0,0), int2(size)-1);
    float3 c = before ? offImage.Load(int3(q,0)).rgb : onImage.Load(int3(q,0)).rgb;
    float textSize = max(8.,radius*.105);
    float2 label = (d - float2(0., .72*radius)) / textSize;
    float ink = before ? min(glyph(label+float2(.78,0),0), min(glyph(label,1),glyph(label-float2(.78,0),1)))
                       : min(glyph(label+float2(.39,0),0),glyph(label-float2(.39,0),2));
    c = lerp(c, 0, saturate((.16-ink)*textSize)*.72);
    float caption = saturate((.070-ink)*textSize+.5);
    float divider = saturate(dist-radius+rim+.5);
    c = lerp(c, white.xxx, max(divider,caption));
    return float4(lerp(background,c,saturate(radius+.5-dist)),1);
}
)hlsl"
