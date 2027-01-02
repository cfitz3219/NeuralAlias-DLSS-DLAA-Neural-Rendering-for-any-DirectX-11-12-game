R"(
Texture2D<float4> colorFrame : register(t0);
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
    float colorStrength; uint outputFlags; float haloOpen; float unused;
};
static const float3 lumaWeights = float3(.2126, .7152, .0722);
float highChannel(float3 v) { return max(v.r, max(v.g, v.b)); }
float lowChannel(float3 v) { return min(v.r, min(v.g, v.b)); }

bool boundedOutput() { return (outputFlags & 1u) != 0; }
// The Debug menu's comparison: AMD's RCAS as published. Ours in it: only the folding of light into 0..1, which RCAS needs.
bool stockRcas() { return (outputFlags & 16u) != 0; }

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
#endif
    // It rises with the slider in a straight line, from nothing at 0 to all of it at the top.
    const float weight = saturate(SHARP_STRENGTH);
    if (y <= 0) return rgb;
    const float high = highChannel(rgb), low = lowChannel(rgb);
    const float muted = 1.0 - saturate((high - low) / max(high, 1e-6));
    float amount = .15 * muted * sqrt(muted) * weight;
    // Headroom: no channel falls below zero, and a 0..1 picture stays inside it.
    amount = min(amount, low / max(y - low, 1e-6));
#if !SHARP_FULL_COLOR
    if (boundedOutput()) amount = min(amount, max(0, 1 - high) / max(high - y, 1e-6));
#endif
    return max(0, rgb + (rgb - y) * amount);
}

// RCAS works on values between 0 and 1: light of any brightness is folded into that range and unfolded afterwards.
float3 toRange(float3 v) { return min(v / (1.0 + v), .99999); }
float3 fromRange(float3 t) { t = clamp(t, 0, .99999); return t / (1.0 - t); }
float max3(float3 v) { return max(v.r, max(v.g, v.b)); }
float lumaTwice(float3 v) { return v.b * .5 + (v.r * .5 + v.g); } // FSR 1's own measure, for the noise term

[numthreads(16,16,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    int2 p = int2(id.xy), last = int2(width-1,height-1);
    //    b
    //  d e f
    //    h
    float4 sampleColor = colorFrame[p];
    float3 e = LIGHT(sampleColor.rgb);
    float3 d = LIGHT(colorFrame[max(p-int2(1,0),0)].rgb);
    float3 f = LIGHT(colorFrame[min(p+int2(1,0),last)].rgb);
    float3 b = LIGHT(colorFrame[max(p-int2(0,1),0)].rgb);
    float3 h = LIGHT(colorFrame[min(p+int2(0,1),last)].rgb);
    // How much contrast the neighbourhood has, in light: little means grain, a flat wall or sky.
    const float eY = dot(e, lumaWeights), dY = dot(d, lumaWeights), fY = dot(f, lumaWeights);
    const float bY = dot(b, lumaWeights), hY = dot(h, lumaWeights);
    const float highY = max(max(max(bY, dY), max(fY, hY)), eY);
    const float contrast = smoothstep(.08, .30, (highY - min(min(min(bY, dY), min(fY, hY)), eY)) / max(highY, 1e-4));
    e = toRange(e); d = toRange(d); f = toRange(f); b = toRange(b); h = toRange(h);
    float bL = lumaTwice(b), dL = lumaTwice(d), eL = lumaTwice(e), fL = lumaTwice(f), hL = lumaTwice(h);
    float range = max(max(max(bL, dL), max(fL, hL)), eL) - min(min(min(bL, dL), min(fL, hL)), eL);
    // RCAS's noise term, used by ours: a pixel that stands apart from all four neighbours is noise more often than
    // detail, and gets half.
    float apart = saturate(abs(.25 * (bL + dL + fL + hL) - eL) / max(range, 1e-6));

    // AMD's RCAS (FidelityFX FSR 1, MIT): the most that can be added without any channel leaving 0..1 or passing its
    // neighbours. That limit is taken before anything is added, so an edge's in-between values, which are its place
    // between two pixels, keep their order: no stair-steps are drawn back.
    float3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    float3 hitMin = min(mn4, e) / max(4.0 * mx4, 1e-6);
    float3 hitMax = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0);
    float lobe = max(-3.0 / 16.0, min(max3(max(-hitMin, hitMax)), 0.0));
    float3 o;
    if (stockRcas()) {
        // As AMD ships it: the noise term is an option of theirs that is off unless asked for, so it is off here.
        lobe *= detailGain;
        o = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    } else {
        lobe *= 1.0 - .5 * apart;
        // Ours. The slider multiplies what RCAS adds (1 = RCAS as it is), so the top of the slider goes well past it.
        // Where the neighbourhood has little contrast the gain stays at half however far the slider goes: that holds
        // grain back near the top and leaves edges as they were.
        const float a = -lobe;
        const float gain = lerp(min(SHARP_DETAIL, .5), SHARP_DETAIL, contrast);
        o = e + gain * a / (1.0 - 4.0 * a) * (4.0 * e - (b + d + f + h));
        // Halo control (separate soft limits for bright and dark overshoot: the idea is from bacondither's
        // Adaptive-sharpen, BSD-2; the formulation is ours). Where the centre lies between its neighbours, which is an
        // edge, what passes them is bent towards a small share of their range: 4 % bright, 6 % dark. A centre that is
        // itself the peak or the trough is fine detail and keeps half the range. The limits
        // open with the square of the slider (SHARP_OPEN 0..0.5).
        const float3 lo = min(mn4, e), hi = max(mx4, e), span = hi - lo;
        const float3 peak = saturate(step(mx4, e) + step(e, mn4));
        const float top = max(.5, 8.0 * SHARP_OPEN);
        const float3 bright = span * lerp(.04 + 7.96 * SHARP_OPEN, top, peak) + 1e-6;
        const float3 dark = span * lerp(.06 + 7.94 * SHARP_OPEN, top, peak) + 1e-6;
        const float3 over = max(o - hi, 0), under = max(lo - o, 0);
        o = o - over + over * bright / (bright + over);
        o = o + under - under * dark / (dark + under);
    }
    float3 result = fromRange(o);

#if SHARP_FULL_COLOR
    outputFrame[p] = float4(min(finishColor(result, dot(result, lumaWeights)), SHARP_LIMIT), RESULT_ALPHA);
#else
    if (boundedOutput()) result = min(result, 1);
    outputFrame[p] = float4(STORED(min(finishColor(result, dot(result, lumaWeights)), maxOutput)), RESULT_ALPHA);
#endif
}
)"
