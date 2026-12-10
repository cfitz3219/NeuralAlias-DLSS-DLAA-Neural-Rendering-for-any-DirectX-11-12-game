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

float colorVote(int2 at, float3 projection) {
    const float3 texel = max(0, colorFrame[at].rgb);
    return dot(projection, texel) / max(texel.r + texel.g + texel.b, 1e-6);
}

float3 finishColor(float3 rgb, float3 original, float3 neighbors, int2 p, float y) {
#if !SHARP_FULL_COLOR
    if ((outputFlags & 2u) != 0) return rgb;
    const float gradeWeight = saturate(SHARP_STRENGTH / (74.0 / 150.0));
#endif
    if (y <= 0) return rgb;

    const float high = highChannel(rgb), low = lowChannel(rgb);
    const float saturation = (high - low) / max(high, 1e-6);
    const float luminance = 2.7113187313079834 * y;
    const float tone = luminance / (1 + luminance);
    const float muted = saturate(min((saturation - .040) * 9.0, (.91 - saturation) * 3.6));
    const float light = saturate(min((tone - .017) * 16.0, (.91 - tone) * 4.0));
    float desired = 0;
    [branch] if (muted * light > 0) {
        const float centerSum = original.r + original.g + original.b;
        const float3 difference = original - centerSum * (1.0 / 3.0);
        const float energy = max(dot(difference, difference), 1e-9);
        const float3 projection = difference * (centerSum / energy);
        // The four sharpening neighbors must support this color before any wider reads.
        const float nearProjection = dot(projection, neighbors) /
                                     max(neighbors.r + neighbors.g + neighbors.b, 1e-6);
        const float agreement = saturate((nearProjection - .49) * 2.55);
        [branch] if (agreement > 0) {
            const int radius = max(3, int(height / 80));
            const int2 last = int2(width - 1, height - 1);
            const int right = min(p.x + radius, last.x), left = max(p.x - radius, 0);
            const int down = min(p.y + radius, last.y), up = max(p.y - radius, 0);
            const float east = colorVote(int2(right, p.y), projection);
            const float west = colorVote(int2(left, p.y), projection);
            const float south = colorVote(int2(p.x, down), projection);
            const float bestHorizontal = max(east, west);
            float second = max(min(east, west), min(bestHorizontal, south));
            const float north = colorVote(int2(p.x, up), projection);
            second = max(second, min(max(bestHorizontal, south), north));
            // Two matching directions identify a broad tint or a long material edge.
            const float standsOut = saturate((.98 - second) * 1.55);
            desired = (.14 + 2.65 * standsOut) * agreement * muted * light;
        }
    }
    const float room = low / max(y - low, 1e-6);
    float amount = min(desired, .79 * room);
#if !SHARP_FULL_COLOR
    if (boundedOutput()) amount = min(amount, .79 * max(0, 1 - high) / max(high - y, 1e-6));
    amount *= gradeWeight;
#endif
    const float3 colored = rgb + (rgb - y) * amount;

    // Lift the shadow floor while keeping the midtone peak and highlight rolloff.
    float gain = lerp(.90, 1.7, smoothstep(.075, .44, tone));
    gain = lerp(gain, 1., smoothstep(.60, .98, tone));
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
    outputFrame[p] = float4(min(finishColor(rgb*scale, rgb, (left+right+up+down)*.25, p, wanted), SHARP_LIMIT), sampleColor.a);
#else
    if (boundedOutput()) scale = min(scale, rcp(max(highChannel(rgb),1e-6)));
    outputFrame[p] = float4(min(finishColor(rgb*scale, rgb, (left+right+up+down)*.25, p, c * scale), maxOutput), sampleColor.a);
#endif
}
)"
