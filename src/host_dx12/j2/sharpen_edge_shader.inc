R"(
Texture2D<float4> colorFrame : register(t0);
RWTexture2D<float4> outputFrame : register(u0);
cbuffer Settings : register(b0) {
    float maxOutput; uint width; uint height; float detailGain;
    float colorStrength; uint outputFlags;
};
static const float3 lumaWeights = float3(.2126, .7152, .0722);
float highChannel(float3 v) { return max(v.r, max(v.g, v.b)); }
float lowChannel(float3 v) { return min(v.r, min(v.g, v.b)); }

bool boundedOutput() { return (outputFlags & 1u) != 0; }

float3 finishColor(float3 rgb, float y) {
#if !SHARP_FULL_COLOR
    if ((outputFlags & 2u) != 0) return rgb;
    const float gradeWeight = saturate(SHARP_STRENGTH / (74.0 / 150.0));
#endif
    if (y <= 0) return rgb;

    // Scale color around luma, with headroom for the least-positive channel.
    const float low = lowChannel(rgb);
    float amount = min(.25, low / max(y - low, 1e-6));
#if !SHARP_FULL_COLOR
    const float high = highChannel(rgb);
    if (boundedOutput()) amount = min(amount, .79 * max(0, 1 - high) / max(high - y, 1e-6));
    amount *= gradeWeight;
#endif
    const float3 colored = rgb + (rgb - y) * amount;

    // Lift midtones gently; the deepest shadows and brightest highlights keep their brightness.
    const float linearLuma = 2.7113187313079834 * y;
    const float tone = linearLuma / (1.0 + linearLuma);
    const float midtone = smoothstep(.075, .44, tone) * (1.0 - smoothstep(.60, .98, tone));
    float gain = 1.0 + .12 * midtone;
#if !SHARP_FULL_COLOR
    if (boundedOutput() && gain > 1.) {
        const float peak = highChannel(colored), headroom = max(0, 1 - peak);
        gain = 1. + (gain - 1.) * headroom / max(headroom + peak * (gain - 1.), 1e-9);
    }
    gain = lerp(1., gain, gradeWeight);
#endif
    return max(0, colored * gain);
}

[numthreads(16,16,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    int2 p = int2(id.xy), last = int2(width-1,height-1);
    float4 sampleColor = colorFrame[p];
    float3 rgb = max(0,sampleColor.rgb);
    float3 left = max(0,colorFrame[max(p-int2(1,0),0)].rgb);
    float3 right = max(0,colorFrame[min(p+int2(1,0),last)].rgb);
    float3 up = max(0,colorFrame[max(p-int2(0,1),0)].rgb);
    float3 down = max(0,colorFrame[min(p+int2(0,1),last)].rgb);
    float c=dot(rgb,lumaWeights), l=dot(left,lumaWeights), r=dot(right,lumaWeights);
    float u=dot(up,lumaWeights), d=dot(down,lumaWeights);
    float invC = rcp(max(c, 1e-20));
    float low = min(c,min(min(l,r),min(u,d)));
    float high = max(c,max(max(l,r),max(u,d)));
    float span = high-low;
    float structure = saturate(max(abs(l-r),abs(d-u))/max(span,1e-6));
    float lap = c-.25*(l+r+u+d);
    float delta = lap*(.52+.68*structure)*SHARP_DETAIL;
    float nearTrench = max(0,max(min(l,r)-c,min(u,d)-c));
    float shoulder = smoothstep(.23,.76,(high-c-2*nearTrench)*min(invC, 1e6));
    float localCeiling = .026*c+.29*max(0,c-min(max(l,r),max(u,d)));
    float wanted = min(c+localCeiling,max(.60*low,c+delta));
    wanted=lerp(wanted,max(wanted,.97*c-2.2*nearTrench),shoulder);
    float scale = wanted*invC;

#if SHARP_FULL_COLOR
    outputFrame[p] = float4(min(finishColor(rgb*scale, wanted), SHARP_LIMIT), sampleColor.a);
#else
    if (boundedOutput()) scale = min(scale, rcp(max(highChannel(rgb),1e-6)));
    outputFrame[p] = float4(min(finishColor(rgb*scale, c * scale), maxOutput), sampleColor.a);
#endif
}
)"
