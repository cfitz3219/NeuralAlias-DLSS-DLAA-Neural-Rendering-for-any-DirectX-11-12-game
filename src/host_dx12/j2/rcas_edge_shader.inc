R"(
// Each 16x16 group reuses log luminance from the surrounding ten pixels.
// The furthest profile tap is six pixels across and seven along a line.
static const int kTileWidth = 36;
static const int kMargin = 10;
groupshared float logTile[kTileWidth * kTileWidth];
// The broad contrast stencil reuses the same coarse values across adjacent output pixels.
static const int kCoarseWidth = 28;
static const int kCoarseInset = 4;
#if !NA_RCAS_LOCAL
groupshared uint queueCount;
#endif
groupshared float coarseTile[kCoarseWidth * kCoarseWidth];
static const float3 kLuma = float3(.2126, .7152, .0722);

void loadTile(int2 origin, uint lane) {
#if !NA_RCAS_LOCAL
    if (lane == 0) queueCount = 0;
#endif
    for (uint i = lane; i < uint(kTileWidth * kTileWidth); i += 256) {
        int2 pos = origin + int2(i % kTileWidth, i / kTileWidth) - kMargin;
        pos = clamp(pos, int2(0, 0), int2(w - 1, h - 1));
        logTile[i] = log2(max(1e-6, dot(max(t_in[pos].rgb, 0), kLuma)));
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint coarse = lane; coarse < uint(kCoarseWidth * kCoarseWidth); coarse += 256) {
        uint j = (coarse / kCoarseWidth + kCoarseInset) * kTileWidth + coarse % kCoarseWidth + kCoarseInset;
        coarseTile[coarse] = (4 * logTile[j] + logTile[j+2] + logTile[j-2]
                          + logTile[j+2*kTileWidth] + logTile[j-2*kTileWidth]) / 8;
    }
    GroupMemoryBarrierWithGroupSync();
}
float localLuma(int2 pos) { return logTile[pos.y * kTileWidth + pos.x]; }
float sampleLog(float2 pos) {
    int2 base = int2(floor(pos));
    float2 f = frac(pos);
    return lerp(lerp(localLuma(base), localLuma(base + int2(1, 0)), f.x),
                lerp(localLuma(base + int2(0, 1)), localLuma(base + 1), f.x), f.y);
}
float alongLine(float2 pos, float2 tangent) {
    return .25 * (sampleLog(pos - tangent) + 2 * sampleLog(pos) + sampleLog(pos + tangent));
}
float ridge(float2 flanks, float centre) {
    float2 d = centre - flanks;
    return sign(d.x) * max(0, min(abs(d.x), sign(d.x) * d.y));
}
float2 lineNormal(int2 p, out float coherence) {
    float xx = 0, xy = 0, yy = 0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            int2 q = p + 2 * int2(x, y);
            float dx = localLuma(q + int2(1,0)) - localLuma(q - int2(1,0));
            float dy = localLuma(q + int2(0,1)) - localLuma(q - int2(0,1));
            xx += dx * dx; xy += dx * dy; yy += dy * dy;
        }
    }
    float spread = length(float2(xx - yy, 2 * xy));
    coherence = saturate(spread / max(xx + yy, 1e-7));
    float2 normal = xx > yy ? float2(spread + xx - yy, 2 * xy) : float2(2 * xy, spread + yy - xx);
    return normal / max(length(normal), 1e-6);
}
#if !NA_RCAS_LOCAL
struct LineTest {
    float2 n;
    float2 baseline;
    float radius;
    float tolerance;
};
// Only pixels whose first profile still supports a line enter this work list.
groupshared uint sourceLane[256];
groupshared LineTest remaining[256];
groupshared float remainingError[256];
#endif

#if NA_RCAS_LOCAL
float localLine(int2 p, float logY, float noise, float depthEdge, out float transitionWeight) {
#else
float prepareLine(int2 p, float logY, float noise, float depthEdge,
                  out float transitionWeight, out LineTest query, out float emphasis) {
    emphasis = 0;
    query = (LineTest)0;
#endif
    transitionWeight = 1;
    float coherence;
    float2 n = lineNormal(p, coherence);
    if (coherence <= .30) return 0;
    float2 t = float2(-n.y, n.x);
    float centre = alongLine(p, t);
    float2 nearSides = float2(alongLine(p - 3*n, t), alongLine(p + 3*n, t));
    float2 farSides = float2(alongLine(p - 6*n, t), alongLine(p + 6*n, t));
    float nearLine = ridge(nearSides, centre), farLine = ridge(farSides, centre);
    bool narrow = abs(nearLine) > .8 * abs(farLine);
    float support = saturate(1 - max(0, -sign(farLine) * nearLine) / .12);
    float ridgeValue = narrow ? nearLine : .8 * farLine * support;
    // A coherent, monotone transition already receives the original RCAS lobe.
    // Leave room to strengthen ridges with matching polarity on both flanks.
    transitionWeight = 1 - smoothstep(.985, .9998, coherence) *
                           (1 - smoothstep(.005, .04, abs(ridgeValue)));
    if (transitionWeight == 0) return 0;
    float2 sides = narrow ? nearSides : farSides;
    float radius = narrow ? 3 : 6;
    float range = max(centre, max(sides.x, sides.y)) - min(centre, min(sides.x, sides.y));
    float span = abs(nearSides.y - nearSides.x);
    float u = saturate((logY - min(nearSides.x, nearSides.y)) / max(span, 1e-5));
    float transition = 1.15 * span * u * (1-u) * (2*u-1) * smoothstep(.10, .38, span);
    float response = 1.012 * ridgeValue * smoothstep(.04, .16, abs(ridgeValue)) + transition;
    if (response == 0) return 0;

#if NA_RCAS_LOCAL
    float worstError = 0;
    // All four profiles use the same bound. A failed profile already makes the final weight zero.
    float tolerance = max(range, .07);
    [unroll] for (int j = 0; j < 4; ++j) {
        float distance = (j == 0 ? -6 : j == 1 ? 6 : j == 2 ? -3 : 3);
        float2 pos = p + distance * t;
        float2 profile = float2(alongLine(pos-radius*n, t), alongLine(pos+radius*n, t)) - alongLine(pos, t);
        float2 error = abs(profile - (sides - centre));
        worstError = max(worstError, max(error.x, error.y));
        if (worstError >= .67 * tolerance) return 0;
    }
    float agreement = 1 - smoothstep(.12, .67, worstError / tolerance);
    float change = smoothstep(.30, .84, coherence) * noise * (1-.30*depthEdge) * agreement * response;
    return clamp(change, -.30, .30);
#else
    query.n = n;
    query.baseline = sides - centre;
    query.radius = radius;
    query.tolerance = max(range, .07);
    emphasis = smoothstep(.30, .84, coherence) * noise * (1-.30*depthEdge);
    return response;
#endif
}
#if !NA_RCAS_LOCAL
float profileError(int2 p, LineTest query, float distance) {
    float2 n = query.n, t = float2(-n.y, n.x);
    float2 pos = p + distance * t;
    float2 profile = float2(alongLine(pos - query.radius*n, t), alongLine(pos + query.radius*n, t)) - alongLine(pos, t);
    float2 error = abs(profile - query.baseline);
    return max(error.x, error.y);
}
float queuedLine(int2 p, uint lane, float logY, float noise, float depthEdge, out float transitionWeight) {
    LineTest query;
    float emphasis;
    float response = prepareLine(p, logY, noise, depthEdge, transitionWeight, query, emphasis);
    float worst = 0;
    if (response != 0) worst = profileError(p, query, -6);
    bool active = response != 0 && worst < .67 * query.tolerance;
    if (active) {
        uint slot;
        InterlockedAdd(queueCount, 1, slot);
        sourceLane[slot] = lane;
        remaining[slot] = query;
    }
    GroupMemoryBarrierWithGroupSync();
    // Process surviving pixels on consecutive lanes, then return each result to its owner.
    if (lane < queueCount) {
        uint owner = sourceLane[lane];
        int2 where = int2(owner % 16, owner / 16) + kMargin;
        LineTest entry = remaining[lane];
        float maximum = 0;
        [unroll] for (int i = 0; i < 3; ++i) {
            float distance = i == 0 ? 6 : (i == 1 ? -3 : 3);
            maximum = max(maximum, profileError(where, entry, distance));
            if (maximum >= .67 * entry.tolerance) break;
        }
        remainingError[owner] = maximum;
    }
    GroupMemoryBarrierWithGroupSync();
    if (!active) return 0;
    float agreement = 1 - smoothstep(.12, .67, max(worst, remainingError[lane]) / query.tolerance);
    return clamp(emphasis * agreement * response, -.30, .30);
}
#endif
float surfaceContrast(int2 p, float current, float strength) {
    float coarseMin = 1e10, coarseMax = -1e10;
    float2 coarseSlope = 0;
    float nearMean = 0, farMean = 0, low = 1e10, high = -1e10;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            int2 k = int2(x,y), q = p + 6*k;
            float weight = (x == 0 ? 2 : 1) * (y == 0 ? 2 : 1) / 16.;
            float fine = localLuma(p + 2*k);
            float coarse = coarseTile[(q.y - kCoarseInset) * kCoarseWidth + q.x - kCoarseInset];
            coarseMin = min(coarseMin, coarse);
            coarseMax = max(coarseMax, coarse);
            coarseSlope += 4.0 * weight * float2(k) * coarse;
            nearMean += weight * fine; farMean += weight * coarse;
            low = min(low, min(fine,coarse)); high = max(high, max(fine,coarse));
        }
    }
    float span = high-low;
    float delta = clamp(1.25*(nearMean-farMean), -.20, .20) * strength;
    float broadRange = coarseMax - coarseMin;
    // Weak, uneven variation (for example, grass) needs little extra broad contrast.
    float boundary = smoothstep(.38, .90, broadRange) * smoothstep(.16, .40, length(coarseSlope));
    float evidence = max(boundary, smoothstep(.8, 1.2, broadRange));
    delta *= evidence * smoothstep(.06,.22,span) * (1 - .80*smoothstep(1.4,3.,span));
    return clamp(delta, min(0,low-current), max(0,high-current));
}
float3 enhanceEdges(float3 rgb, int2 p, uint lane, float noise, float depthEdge) {
    float logY = log2(max(1e-6, dot(rgb,kLuma)));
    float transitionWeight;
#if NA_RCAS_LOCAL
    float lineResponse = localLine(p, logY, noise, depthEdge, transitionWeight);
#else
    float lineResponse = queuedLine(p, lane, logY, noise, depthEdge, transitionWeight);
#endif
    float lineDelta = 2.2 * amount * lineResponse;
    float surface = surfaceContrast(p, logY + lineDelta, 1.75 * amount);
    float3 result = rgb * exp2(transitionWeight * (lineDelta + surface));
    float Y = dot(result, kLuma);
    float high = max3(result.r,result.g,result.b), low = min3(result.r,result.g,result.b);
    float saturation = (high-low) / max(high,1e-6);
    float vibrance = .045 * amount * (1-smoothstep(.40,.85,saturation));
    vibrance = min(vibrance, low / max(Y-low,1e-6));
    if (unormOutput != 0)
        vibrance = min(vibrance, max(0,1-high) / max(high-Y,1e-6));
    return result + (result - Y) * vibrance;
}
)"
