R"(
Texture2D<float4> colorFrame : register(t0);
SamplerState linearClamp : register(s0);
RWTexture2D<float4> outputFrame : register(u0);
// The result carries the input's alpha, or keeps the one already in the output: the game's picture, which the result is
// written over (sharpen_pipeline.hpp, CanKeepAlpha).
#if SHARP_KEEP_ALPHA
#define RESULT_ALPHA outputFrame[p].a
#else
#define RESULT_ALPHA sampleColor.a
#endif
cbuffer Settings : register(b0) {
    float maxOutput; uint width; uint height; float detailGain;
    float colorStrength; uint outputFlags; float texelWidth; float texelHeight;
};
static const float3 lumaWeights = float3(.2126, .7152, .0722);
float highChannel(float3 v) { return max(v.r, max(v.g, v.b)); }
float lowChannel(float3 v) { return min(v.r, min(v.g, v.b)); }

bool boundedOutput() { return (outputFlags & 1u) != 0; }

// The finished picture holds display values; DLAA sharpens the game's scene, which is linear light in most games. The same
// slider gives the same look on both only in the same light, so the finished picture is taken to light and back.
#if SHARP_DISPLAY
float3 toLight(float3 v) {
    v = saturate(v);
    if ((outputFlags & 8u) != 0) { // PQ
        const float3 e = pow(v, 1.0 / 78.84375);
        return pow(max(e - .8359375, 0) / (18.8515625 - 18.6875 * e), 1.0 / .1593017578125);
    }
    return v <= .04045 ? v / 12.92 : pow((v + .055) / 1.055, 2.4);
}
float3 toStored(float3 v) {
    v = saturate(v);
    if ((outputFlags & 8u) != 0) {
        const float3 m = pow(v, .1593017578125);
        return pow((.8359375 + 18.8515625 * m) / (1.0 + 18.6875 * m), 78.84375);
    }
    return v <= .0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - .055;
}
#define LIGHT(v) toLight(v)
#define STORED(v) toStored(v)
#else
#define LIGHT(v) max(0,v)
#define STORED(v) (v)
#endif

// Vibrance: a muted colour is lifted the most and a vivid one is left nearly alone.
// Brightness is not changed: the colour moves around its own luma.
float3 finishColor(float3 rgb, float y) {
#if !SHARP_FULL_COLOR
    if ((outputFlags & 2u) != 0) return rgb;
    const float weight = saturate(SHARP_STRENGTH / (74.0 / 150.0));
#else
    const float weight = 1.0;
#endif
    if (y <= 0) return rgb;
    const float high = highChannel(rgb), low = lowChannel(rgb);
    const float muted = 1.0 - saturate((high - low) / max(high, 1e-6));
    float amount = .30 * muted * sqrt(muted) * weight;
    // Headroom: no channel falls below zero, and a 0..1 picture stays inside it.
    amount = min(amount, low / max(y - low, 1e-6));
#if !SHARP_FULL_COLOR
    if (boundedOutput()) amount = min(amount, max(0, 1 - high) / max(high - y, 1e-6));
#endif
    return max(0, rgb + (rgb - y) * amount);
}

// The luma of four reads placed diagonally around a pixel, each the average of the four pixels it lies between.
float ringLuma(float2 uv, float2 reach) {
    const float3 sum = LIGHT(colorFrame.SampleLevel(linearClamp, uv + reach, 0).rgb) +
                       LIGHT(colorFrame.SampleLevel(linearClamp, uv - reach, 0).rgb) +
                       LIGHT(colorFrame.SampleLevel(linearClamp, uv + float2(reach.x, -reach.y), 0).rgb) +
                       LIGHT(colorFrame.SampleLevel(linearClamp, uv + float2(-reach.x, reach.y), 0).rgb);
    return .25 * dot(sum, lumaWeights);
}

[numthreads(16,16,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    int2 p = int2(id.xy);
    float4 sampleColor = colorFrame[p];
    float3 rgb = LIGHT(sampleColor.rgb);
    float c = dot(rgb, lumaWeights);

    // DLAA leaves an edge as a ramp of in-between values, and those values are the edge's place between two pixels.
    // Pixel-to-pixel differences are therefore left as they are: raising them is what draws stair-steps again. What is
    // raised is the layer below them: a near average (3x3) against a wide one (the 4x4 pixels around it, without the
    // pixel's own row and column). That draws the dark rim beside an edge and leaves the ramp its shape.
    const float2 texel = float2(texelWidth, texelHeight);
    const float2 uv = (float2(p) + .5) * texel;
    const float delta = SHARP_DETAIL * (ringLuma(uv, .5 * texel) - ringLuma(uv, 1.5 * texel));

    // No hard limit, which would flatten the ramp. Darker bends towards black and never reaches it; lighter bends early,
    // so no light halo stands beside a dark line.
    const float wanted = delta < 0 ? c * c * rcp(max(c - delta, 1e-20)) : c + delta * rcp(1 + delta * rcp(max(.12 * c, 1e-20)));
    float scale = wanted*rcp(max(c,1e-20));

#if SHARP_FULL_COLOR
    outputFrame[p] = float4(min(finishColor(rgb*scale, wanted), SHARP_LIMIT), RESULT_ALPHA);
#else
    if (boundedOutput()) scale = min(scale, rcp(max(highChannel(rgb),1e-6)));
    outputFrame[p] = float4(STORED(min(finishColor(rgb*scale, c * scale), maxOutput)), RESULT_ALPHA);
#endif
}
)"
