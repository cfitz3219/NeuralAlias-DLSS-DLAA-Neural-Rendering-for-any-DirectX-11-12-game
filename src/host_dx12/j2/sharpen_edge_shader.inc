R"(
Texture2D<float4> colorFrame : register(t0);
Texture2D<float> depthFrame : register(t1);
RWTexture2D<float4> outputFrame : register(u0);
SamplerState pointClamp : register(s0);

cbuffer Settings : register(b0) {
    float maxOutput; uint width; uint height; float haloOpening;
    uint hasDepth; uint reversedDepth; uint depthWidth; uint depthHeight;
    float colorStrength; uint isUnorm;
    float detailGain; float wideStrength;
};

static const float3 lumaWeights = float3(.2126, .7152, .0722);
float luminance(float3 rgb) { return dot(max(rgb, 0), lumaWeights); }
float highChannel(float3 v) { return max(v.r, max(v.g, v.b)); }
float lowChannel(float3 v) { return min(v.r, min(v.g, v.b)); }

float depthEdge(int2 p) {
    if (!hasDepth) return 0;
    float2 depthSize = float2(depthWidth, depthHeight);
    int2 q = int2((float2(p) + .5) * depthSize / float2(width, height));
    // Bias into the gather cell so a rounded texture coordinate cannot change
    // the four-texel footprint. The two cells overlap at the center.
    float4 nw = depthFrame.GatherRed(pointClamp, (float2(q) + .125) / depthSize);
    float4 se = depthFrame.GatherRed(pointClamp, (float2(q) + 1.125) / depthSize);
    if (!reversedDepth) { nw = 1 - nw; se = 1 - se; }
    float z = nw.y;
    float lo = min(z, min(min(nw.x, nw.z), min(se.x, se.z)));
    float hi = max(z, max(max(nw.x, nw.z), max(se.x, se.z)));
    float jump = max((z-lo)/max(z,1e-7), (hi-z)/max(hi,1e-7));
    return smoothstep(.01, .04, jump);
}

// Pull an asymmetric RGB transition toward its nearer endpoint only where
// successive color differences point in the same direction (five-point trial).
float3 edgeVote(float3 left, float3 center, float3 right, out float energy) {
    float3 incoming = center-left, outgoing = right-center;
    float a = dot(incoming,incoming), b = dot(outgoing,outgoing);
    energy = a+b;
    float weight = min(abs(a-b), max(0, 2*dot(incoming,outgoing)));
    return weight * (a < b ? -incoming : outgoing);
}

float prominence(float a, float b) {
    return max(0, min(a,b)) + min(0, max(a,b));
}

float3 addVibrance(float3 rgb) {
    float y = dot(rgb,lumaWeights), high = highChannel(rgb), low = lowChannel(rgb);
    float saturation = (high-low)/max(high,1e-6);
    float strength = .05 * colorStrength * (1 - smoothstep(.40,.85,saturation));
    strength = min(strength,low/max(y-low,1e-6));
    if (isUnorm) strength = min(strength,max(0,1-high)/max(high-y,1e-6));
    return rgb + (rgb-y)*strength;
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
    float edge=depthEdge(p);
    float saturation=(highChannel(rgb)-lowChannel(rgb))/max(highChannel(rgb),1e-6);
    float colored=smoothstep(.32,.55,saturation), feature=max(edge,colored);

    // Directional prominence cancels for symmetric impulses. The residual
    // Laplacian also responds to edges that run diagonally through this cross.
    float rx=prominence(c-l,c-r), ry=prominence(c-u,c-d);
    float excess=abs(rx)-abs(ry);
    float ridge=excess>0 ? sign(rx)*excess : -sign(ry)*excess;
    float localMin=min(c,min(min(l,r),min(u,d)));
    float span=max(c,max(max(l,r),max(u,d)))-localMin;
    float structure=saturate((max(abs(l-r),abs(d-u))+abs(ridge))/(span+1e-6));
    float invCenter = rcp(max(c,1e-6));
    float localScale = saturate((span*invCenter-.018)*10);
    float detail=c-.25*(l+r+u+d);
    float ex,ey;
    float3 vote=edgeVote(left,rgb,right,ex)+edgeVote(up,rgb,down,ey);
    float3 shift=vote*(saturate(colorStrength)/(ex+ey+1e-8));
    float shiftLuma = dot(shift,lumaWeights);
    // Raise gain on structured detail and directional ridges.
    float detailWeight = .40 + 1.25 * localScale * structure;
    float target = c + .90 * shiftLuma + .63 * detailGain * (detailWeight * detail + .43 * ridge);

    // The radius-six cross recognizes cables wider than the near filter.
    float px=luminance(colorFrame[min(p+int2(6,0),last)].rgb);
    float nx=luminance(colorFrame[max(p-int2(6,0),0)].rgb);
    float py=luminance(colorFrame[min(p+int2(0,6),last)].rgb);
    float ny=luminance(colorFrame[max(p-int2(0,6),0)].rgb);
    float2 flanks=float2(max(px,nx),max(py,ny));
    float axial=min(flanks.x,flanks.y);
    float hi=max(flanks.x,flanks.y), lo=min(min(px,nx),min(py,ny));
    float wideRange=(hi-lo)/max(hi,1e-6);
    float2 tangent=abs(c-.5*float2(py+ny,px+nx));
    float2 support=max(0,c-flanks)-.7*tangent;
    float lineStrength=max(0,max(support.x,support.y))*invCenter;
    float broad = saturate((c-axial)*invCenter*5);
    // A distant dark sample cannot lift a flat shoulder unless the wider
    // samples see darker flanks on the same axis.
    float transition = saturate(span*invCenter*9);
    float lift = max(0,c-.25*(px+nx+py+ny))*invCenter*max(transition,broad);
    float gate=saturate((wideRange-.16)*3);
    float change=min(.30,gate*(min(.20,.78*lift)+min(.22,1.80*lineStrength)))
                 *wideStrength*(1-.2*edge);

    float nearTrench = max(0,max(min(l,r)-c,min(u,d)-c));
    // Near the top of the dial, darken a line further only when both flanks
    // support it. The one-sided shoulder limit below still protects the wall.
    float darkLine = saturate(6.0 * nearTrench * invCenter);
    float darkAllowance = .60 + haloOpening * (.36 - .40 * darkLine);
    float floorY = localMin * lerp(darkAllowance,.49,feature);
    target=max(floorY,lerp(target,max(target,c),broad));
    // A bright feature on one side can darken the wall outside its outline.
    // Allow the larger darkening only when a dark ridge has support on both flanks.
    float toBright = max(max(l,r),max(u,d))-c;
    float shoulder = smoothstep(0.23,0.76,(toBright-2*nearTrench)*invCenter);
    float supportedFloor = (.97*c)-2.2*nearTrench;
    target = lerp(target,max(target,supportedFloor),shoulder);
    float ridgeGain=.70*max(0,c-axial-.125*c);
    float ceiling=c*(1.010+.044*haloOpening+.22*colored)
                +lerp(min(.007*c,ridgeGain),ridgeGain,feature)+.22*c*edge*broad;
    float wanted=min(ceiling,target*(1+change*(1+.35*broad)));

    float3 coloredEdge=max(0,rgb+(shift-shiftLuma));
    // Renormalize after clipping chroma to keep the luma ceiling in force.
    float scale = wanted / max(dot(coloredEdge,lumaWeights),1e-20);
    if (isUnorm) scale=min(scale,rcp(max(highChannel(coloredEdge),1e-6)));
    outputFrame[p] = float4(min(addVibrance(coloredEdge * scale), maxOutput), sampleColor.a);
}
)"
