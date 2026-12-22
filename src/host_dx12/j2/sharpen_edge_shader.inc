R"(
Texture2D<float4> colorFrame : register(t0);
RWTexture2D<float4> outputFrame : register(u0);
cbuffer Settings : register(b0) {
    float maxOutput; uint width; uint height; float detailGain;
    float colorStrength; uint outputFlags; float grainGain; float edgeStep;
};
static const float3 lumaWeights = float3(.2126, .7152, .0722);
float highChannel(float3 v) { return max(v.r, max(v.g, v.b)); }
float lowChannel(float3 v) { return min(v.r, min(v.g, v.b)); }

float lumaAt(int2 p) { return dot(max(0,colorFrame[p].rgb),lumaWeights); }

bool boundedOutput() { return (outputFlags & 1u) != 0; }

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

[numthreads(16,16,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    int2 p = int2(id.xy), last = int2(width-1,height-1);
    float4 sampleColor = colorFrame[p];
    float3 rgb = max(0,sampleColor.rgb);
    float c = dot(rgb,lumaWeights);
    float l = lumaAt(max(p-int2(1,0),0));
    float r = lumaAt(min(p+int2(1,0),last));
    float u = lumaAt(max(p-int2(0,1),0));
    float d = lumaAt(min(p+int2(0,1),last));
    float low = min(c,min(min(l,r),min(u,d)));
    float high = max(c,max(max(l,r),max(u,d)));
    float span = high-low;
    float structure = saturate(max(abs(l-r),abs(d-u))/max(span,1e-6));
    float lap = c-.25*(l+r+u+d);

    // Count how much of the five-sample cross supports each end of the
    // range. One outlier among four equal samples has just one vote, even
    // when it is beside the centre. Protect its neighbours from halos too.
    // 5*(c-low) - 4*lap is the sum of all five samples above low.
    float votes = (5*(c-low)-4*lap)/max(span,1e-6);
    float support = smoothstep(1.0,1.5,min(votes,5-votes));

    // Check both shoulders of the transition. A partially covered silhouette
    // pixel can have deceptively little contrast in the immediate cross.
    float l2 = lumaAt(max(p-int2(2,0),0));
    float r2 = lumaAt(min(p+int2(2,0),last));
    float u2 = lumaAt(max(p-int2(0,2),0));
    float d2 = lumaAt(min(p+int2(0,2),last));
    float floorY = min(low,min(min(l2,r2),min(u2,d2)));
    float peakY = max(high,max(max(l2,r2),max(u2,d2)));
    float contrast = (peakY-floorY)/max(peakY,1e-4);
    support *= 1-smoothstep(.56,.92,contrast);

    // Use the two-pixel curvature on stronger transitions. Doubling
    // the sample spacing multiplies a smooth second difference by four.
    float broad = c-.25*(l2+r2+u2+d2);

    // The outer samples may only reduce the original correction. They
    // cannot reverse it, increase it or add an edge to a flat inner cross.
    float detail = clamp(lerp(lap,.25*broad,smoothstep(.16,.40,contrast)),
                         min(0,lap),max(0,lap));
    float edge = smoothstep(.04,.18,span/max(high,1e-4));
    float delta = detail*(.52+.68*structure)*lerp(SHARP_GRAIN,SHARP_DETAIL,edge);

    // Limit against the original immediate neighbours, then fade the entire
    // correction, including the part that stayed within their range.
    float reach = SHARP_STEP*span;
    float target = max(0,clamp(c+delta,low-reach,high+reach));
    float wanted = lerp(c,target,support);
    // An unchanged luma must survive a packed or half-float store exactly.
    float scale = wanted == c ? 1.0 : wanted*rcp(max(c,1e-20));

#if SHARP_FULL_COLOR
    outputFrame[p] = float4(min(finishColor(rgb*scale, wanted), SHARP_LIMIT), sampleColor.a);
#else
    if (boundedOutput()) scale = min(scale, rcp(max(highChannel(rgb),1e-6)));
    outputFrame[p] = float4(min(finishColor(rgb*scale, c * scale), maxOutput), sampleColor.a);
#endif
}
)"
