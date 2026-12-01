R"(
static const float3 kLuma = float3(.2126,.7152,.0722);
float3 addVibrance(float3 result) {
    float Y = dot(result, kLuma);
    float high = max3(result.r,result.g,result.b), low = min3(result.r,result.g,result.b);
    float saturation = (high-low) / max(high,1e-6);
    float vibrance = .045 * amount * (1-smoothstep(.40,.85,saturation));
    vibrance = min(vibrance, low / max(Y-low,1e-6));
    if (unormOutput != 0)
        vibrance = min(vibrance, max(0,1-high) / max(high-Y,1e-6));
    return result + (result - Y) * vibrance;
}

float tone(float3 v) { return dot(max(v,0),kLuma); }
float sampleTone(int2 p) {
    return tone(t_in[clamp(p,int2(0,0),int2(w-1,h-1))].rgb);
}
float contrastChange(int2 p, float center, float depthEdge) {
    float px = sampleTone(p+int2(6,0)), nx = sampleTone(p-int2(6,0));
    float py = sampleTone(p+int2(0,6)), ny = sampleTone(p-int2(0,6));
    float lo = min(min(px,nx),min(py,ny)), hi = max(max(px,nx),max(py,ny));
    float scale = rcp(max(hi, 1e-6));
    float range = (hi - lo) * scale;
    float grad = max(abs(px - nx), abs(py - ny)) * scale;
    float farMean = .25 * (px + nx + py + ny);
    float base = 2 * (center - farMean) * rcp(max(center + farMean, 1e-6));
    float edgeEvidence = smoothstep(.20, .58, range) * smoothstep(.14, .34, grad);
    float majorEdge = smoothstep(.55,.83,range);
    float2 positiveRidge = max(0,center - float2(max(px,nx),max(py,ny)));
    float2 tangentDiff = abs(center - .5*float2(py+ny,px+nx));
    float support = max(0, max(positiveRidge.x - .7*tangentDiff.x, positiveRidge.y - .7*tangentDiff.y));
    float narrowLine = min(.18, 1.25 * support * rcp(max(center,1e-6))) * smoothstep(.23,.50,range);
    // Two darker flanks back the added contrast. A flat highlight next to a
    // one-sided edge has no such support and keeps its RCAS value.
    float crossSupport = 1.0 * max(0,min(center - min(px,nx),center - min(py,ny)));
    float supported = max(crossSupport,max(positiveRidge.x,positiveRidge.y));
    float twoSided = supported * rcp(max(center,1e-6));
    float change = min(.20, max(0, base * .75)) * max(edgeEvidence, majorEdge) * smoothstep(.002,.07,twoSided);
    float close = 1 - .20 * depthEdge;
    return min(.30, change + 1.45 * narrowLine) * amount * close;
}
)"
