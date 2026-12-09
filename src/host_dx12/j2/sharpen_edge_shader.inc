R"(
Texture2D<float4> colorFrame : register(t0);
RWTexture2D<float4> outputFrame : register(u0);
Texture3D<float2> gradeCube : register(t2);
SamplerState linearClamp : register(s1);
cbuffer Settings : register(b0) {
    float maxOutput; uint width; uint height; float detailGain;
    float colorStrength; uint outputFlags;
};
static const float3 lumaWeights = float3(.2126, .7152, .0722);
float highChannel(float3 v) { return max(v.r, max(v.g, v.b)); }
float lowChannel(float3 v) { return min(v.r, min(v.g, v.b)); }

float3 lookupGrade(float3 rgb) {
    const float size = 65.0;
    float y = dot(rgb,lumaWeights);
    float hi=highChannel(rgb), lo=lowChannel(rgb);
    float spread=hi-lo, inv=rcp(max(spread,1e-9));
    float hu=(rgb.r==hi) ? (rgb.g-rgb.b)*inv : ((rgb.g==hi)?2+(rgb.b-rgb.r)*inv:4+(rgb.r-rgb.g)*inv);
    float lum=2.7113187313079834*y;
    float3 key=float3(lum/(1+lum),spread/max(hi,1e-9),frac(hu/6));
    float2 gain = gradeCube.SampleLevel(linearClamp, (key * (size - 1) + .5)/size, 0);
    return max(0,(y+(rgb-y)*gain.x)*gain.y);
}

#if SHARP_FULL_COLOR == 0
bool boundedOutput() { return (outputFlags & 1u) != 0; }

float3 addVibrance(float3 rgb) {
    float y = dot(rgb,lumaWeights), high = highChannel(rgb), low = lowChannel(rgb);
    float saturation = (high-low)/max(high,1e-6);
    float strength = .05 * (74.0 / 150.0) * (1 - smoothstep(.40,.85,saturation));
    strength = min(strength,low/max(y-low,1e-6));
    if (boundedOutput()) strength = min(strength,max(0,1-high)/max(high-y,1e-6));
    return rgb + (rgb-y)*strength;
}

// Fixed look in the numeric RGB domain of the reconstructed scene. The pivot shapes
// the mask only. The game keeps its own exposure and tone mapper.
float3 analyticGrade(float3 original) {
    if ((outputFlags & 2u) != 0) return original;
    float3 c = addVibrance(original);
    float y = dot(c, lumaWeights);
    if (y <= 0) return original;
    const float curveScale = 2.7113187313079834;
    float t = (curveScale*y)/(1+curveScale*y);
    float high = highChannel(c), low = lowChannel(c), spread = high-low;
    float sat = spread/max(high,1e-10);
    float mask = smoothstep(.013,.13,sat)*(1-smoothstep(.60,.94,sat));
    float shadow = smoothstep(.002,.050,t);
    float top = 1-smoothstep(.64,.97,t);
    float warmAxis = (c.r-c.g)/max(spread,1e-8);
    float warm = smoothstep(-.12,.44,warmAxis)*smoothstep(-.07,.12,(c.g-c.b)/max(spread,1e-8));
    mask *= lerp(1.,.16,warm);
    mask *= lerp(.40,1.,smoothstep(.035,.25,sat));
    float amount = min(1.48*mask*shadow*top,.94*low/max(y-low,1e-9));
    if (boundedOutput()) amount = min(amount,max(0,1-high)/max(high-y,1e-9));
    float gain = lerp(.6,1.7,smoothstep(.075,.44,t));
    gain = lerp(gain,1.,smoothstep(.60,.98,t));
    float3 colored = c+(c-y)*amount;
    // A normalized surface has no above-white storage. Roll the positive gain
    // into the remaining headroom instead of clipping bright surfaces to white.
    if (boundedOutput() && gain > 1.) {
        float peak = highChannel(colored), room = max(0,1-peak);
        gain = 1. + (gain-1.)*room/max(room+peak*(gain-1.),1e-9);
    }
    float3 graded = max(0,colored*gain);
    // Full at displayed 49; fade toward identity below it, including recovery.
    const float pivotStrength = 74.0/150.0;
    return colorStrength >= pivotStrength ? graded : lerp(original,graded,colorStrength/pivotStrength);
}


float3 finishColor(float3 rgb) {
    if ((outputFlags & 2u) != 0) return rgb;
    if ((outputFlags & 5u) != 0) return analyticGrade(rgb);
    float3 result = lookupGrade(rgb);
    return lerp(rgb,result,saturate(colorStrength/(74.0/150.0)));
}
#endif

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
    float low = min(c,min(min(l,r),min(u,d)));
    float high = max(c,max(max(l,r),max(u,d)));
    float span = high-low;
    float structure = saturate(max(abs(l-r),abs(d-u))/max(span,1e-6));
    float lap = c-.25*(l+r+u+d);
    float delta = lap*(.52+.68*structure)*SHARP_DETAIL;
    float nearTrench = max(0,max(min(l,r)-c,min(u,d)-c));
    float shoulder = smoothstep(.23,.76,(high-c-2*nearTrench)/max(c,1e-6));
    float localCeiling = .026*c+.29*max(0,c-min(max(l,r),max(u,d)));
    float wanted = min(c+localCeiling,max(.60*low,c+delta));
    wanted=lerp(wanted,max(wanted,.97*c-2.2*nearTrench),shoulder);
    float scale = wanted/max(c,1e-20);

#if SHARP_FULL_COLOR
    outputFrame[p] = float4(min(lookupGrade(rgb*scale), SHARP_LIMIT), sampleColor.a);
#else
    if (boundedOutput()) scale = min(scale, rcp(max(highChannel(rgb),1e-6)));
    outputFrame[p] = float4(min(finishColor(rgb*scale), maxOutput), sampleColor.a);
#endif
}
)"
