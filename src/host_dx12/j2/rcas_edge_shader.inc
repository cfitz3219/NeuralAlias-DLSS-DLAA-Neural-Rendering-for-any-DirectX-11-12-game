R"(
// Each 16x16 group reuses log luminance from the surrounding ten pixels.
// The furthest profile tap is six pixels across and seven along a line.
static const int kTileWidth = 36;
static const int kMargin = 10;
groupshared float logTile[kTileWidth * kTileWidth];
// Nine coarse samples per output pixel share this prefiltered 16+2*6 region.
static const int kCoarseWidth = 28;
static const int kCoarseInset = kMargin - 6;
groupshared float coarseTile[kCoarseWidth * kCoarseWidth];
static const float3 kLuma = float3(.2126, .7152, .0722);

void loadTile(int2 origin, uint lane) {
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
float lineContrast(int2 p, float logY, float noise, float depthEdge, float peakRGB, out float transitionWeight) {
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
    float2 sides = narrow ? nearSides : farSides;
    float radius = narrow ? 3 : 6;
    float range = max(centre, max(sides.x, sides.y)) - min(centre, min(sides.x, sides.y));
    float span = abs(nearSides.y - nearSides.x);
    float u = saturate((logY - min(nearSides.x, nearSides.y)) / max(span, 1e-5));
    float transition = 1.15 * span * u * (1-u) * (2*u-1) * smoothstep(.10, .38, span);
    float response = 1.012 * ridgeValue * smoothstep(.04, .16, abs(ridgeValue)) + transition;
    if (response == 0) return 0;
    float lineStrength = smoothstep(.30, .84, coherence) * noise * (1 - .30*depthEdge);
    float maxStops = 2.2 * amount * transitionWeight * min(.30, abs(response) * lineStrength);
    // Estimate how far this line alone could move the brightest output channel.
    // Use normalized channel units for bounded formats and relative brightness in stops for float.
    bool refine = unormOutput != 0
        ? peakRGB * (exp2(maxStops) - 1) > (1.0 / 16.0)
        : maxStops > .5;
    float worstError = 0;
    // Start at the two far points. One failed profile makes the line's final weight zero.
    // The worst deviation determines the same minimum agreement across all four points.
    float tolerance = max(range, .07);
    [unroll] for (int j = 0; j < 4; ++j) {
        float distance = j < 2 ? 6.0 : 3.0;
        if ((j & 1) == 0) distance = -distance;
        float2 pos = p + distance * t;
        float2 profile;
        [branch] if (refine) {
            profile = float2(alongLine(pos - radius*n, t), alongLine(pos + radius*n, t)) - alongLine(pos, t);
        } else {
            // Use one bilinear reading per position for a lower-impact line.
            profile = float2(sampleLog(pos - radius*n), sampleLog(pos + radius*n)) - sampleLog(pos);
        }
        float2 error = abs(profile - (sides - centre));
        worstError = max(worstError, max(error.x, error.y));
        if (worstError >= .67 * tolerance) return 0;
    }
    float agreement = 1 - smoothstep(.12, .67, worstError / tolerance);
    float change = lineStrength * agreement * response;
    return clamp(change, -.30, .30);
}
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
    // Suppress extra broad contrast in weak, uneven texture such as grass.
    float boundary = smoothstep(.38, .90, broadRange) * smoothstep(.16, .40, length(coarseSlope));
    float evidence = max(boundary, smoothstep(.8, 1.2, broadRange));
    delta *= evidence * smoothstep(.06,.22,span) * (1 - .80*smoothstep(1.4,3.,span));
    return clamp(delta, min(0,low-current), max(0,high-current));
}
// A nearby foreground silhouette can bias the wide contrast filter on the background.
float foregroundJump(int2 q, int2 reach, float z, float2 localSlope) {
    float nearX = max(dlin(q + int2(reach.x, 0)), dlin(q - int2(reach.x, 0)));
    float nearY = max(dlin(q + int2(0, reach.y)), dlin(q - int2(0, reach.y)));
    float2 nearby = float2(nearX, nearY);
    float2 jump = (nearby - z - float2(reach) * localSlope) / max(nearby, 1e-7);
    return max(jump.x, jump.y);
}

float foregroundWeight(int2 q, float z, float2 localSlope) {
    // Two distances catch both fine wires and the wider halo around solid silhouettes.
    float2 depthScale = float2(dw, dh) / float2(w, h);
    float inner = foregroundJump(q, int2(round(4 * depthScale)), z, localSlope);
    float outer = foregroundJump(q, int2(round(8 * depthScale)), z, localSlope);
    return 1 - smoothstep(.04, .15, max(inner, outer));
}

float3 enhanceEdges(float3 rgb, int2 p, float noise, float depthEdge, float keep) {
    float logY = log2(max(1e-6, dot(rgb,kLuma)));
    float transitionWeight;
    float peakRGB = max3(rgb.r, rgb.g, rgb.b);
    float lineDelta = 2.2 * amount * lineContrast(p, logY, noise, depthEdge, peakRGB, transitionWeight);
    float surface = surfaceContrast(p, logY + lineDelta, 1.75 * amount);
    float3 result = rgb * exp2(keep * transitionWeight * (lineDelta + surface));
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
