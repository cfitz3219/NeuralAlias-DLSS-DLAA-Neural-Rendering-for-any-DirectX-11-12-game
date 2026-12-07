// Shared by the glass menu's fragment shaders on Vulkan. The same maths as the Direct3D 12
// renderer (src/host_dx12/overlay/glass/glass_renderer.cpp, kOutputSource and
// src/host_dx12/color/hdr10_shader.hpp): keep the two in step.
layout(push_constant) uniform Draw {
    mat4 g_transform;
    vec2 g_translate;
    vec2 g_pad;
    vec4 g_tint; // the game's leading hue in degrees; screen: 0 SDR, 1 HDR10 (PQ), 2 scRGB, 3 sRGB-encoding target; amount 0..1; HDR white in nits
};

const float pq_m1 = 0.1593017578125, pq_m2 = 78.84375, pq_c1 = 0.8359375, pq_c2 = 18.8515625, pq_c3 = 18.6875;
vec3 saturate3(vec3 v) { return clamp(v, 0.0, 1.0); }
float saturate1(float v) { return clamp(v, 0.0, 1.0); }
vec3 NitsToPq(vec3 n)
{
    vec3 y = pow(saturate3(n / 10000.0), vec3(pq_m1));
    return pow((pq_c1 + pq_c2 * y) / (1.0 + pq_c3 * y), vec3(pq_m2));
}
vec3 PqToNits(vec3 e)
{
    vec3 ep = pow(saturate3(e), vec3(1.0 / pq_m2));
    return pow(max(ep - pq_c1, 0.0) / (pq_c2 - pq_c3 * ep), vec3(1.0 / pq_m1)) * 10000.0;
}
vec3 Rec709To2020(vec3 c)
{
    return vec3(dot(c, vec3(0.6274, 0.3293, 0.0433)), dot(c, vec3(0.0691, 0.9195, 0.0114)), dot(c, vec3(0.0164, 0.0880, 0.8956)));
}
vec3 Rec2020To709(vec3 c)
{
    return vec3(dot(c, vec3(1.6605, -0.5876, -0.0728)), dot(c, vec3(-0.1246, 1.1329, -0.0083)), dot(c, vec3(-0.0182, -0.1006, 1.1187)));
}
vec3 SrgbToLinear(vec3 s)
{
    s = max(s, 0.0);
    return mix(pow((s + 0.055) / 1.055, vec3(2.4)), s / 12.92, lessThanEqual(s, vec3(0.04045)));
}
vec3 LinearToSrgb(vec3 v)
{
    v = max(v, 0.0);
    return mix(1.055 * pow(v, vec3(1.0 / 2.4)) - 0.055, 12.92 * v, lessThanEqual(v, vec3(0.0031308)));
}
vec4 ToScreen(vec4 c)
{
    if (g_tint.y < 0.5) return c;
    if (g_tint.y > 2.5) {
        // The target stores sRGB-encoded numbers but takes linear ones from the shader: hand over the
        // colour as linear light at the same coverage (the hardware encodes it again).
        float a = max(c.a, 1e-5);
        return vec4(SrgbToLinear(saturate3(c.rgb / a)) * c.a, c.a);
    }
    float white = max(g_tint.w, 80.0);
    vec3 light = SrgbToLinear(c.rgb);
    float through = SrgbToLinear(vec3(saturate1(1.0 - c.a))).x;
    if (g_tint.y > 1.5) return vec4(light * (white / 80.0), 1.0 - through);
    float cover = max(c.a, max(c.r, max(c.g, c.b)));
    if (cover <= 0.0) return vec4(0.0);
    vec3 plain = c.rgb / cover;
    float top = max(plain.r, max(plain.g, plain.b));
    float pq_white = NitsToPq(vec3(white)).x;
    float bright = NitsToPq(vec3(SrgbToLinear(vec3(top)).x * white)).x;
    float dark_cover = 1.0 - NitsToPq(vec3(SrgbToLinear(vec3(saturate1(1.0 - cover))).x * white)).x / pq_white;
    float light_cover = bright > 1e-4 ? NitsToPq(vec3(SrgbToLinear(vec3(top * cover)).x * white)).x / bright : dark_cover;
    float mixed = saturate1(mix(dark_cover, light_cover, saturate1(bright / pq_white)));
    return vec4(NitsToPq(max(Rec709To2020(SrgbToLinear(plain)), 0.0) * white) * mixed, mixed * (c.a / cover));
}
vec3 FromScreen(vec3 c)
{
    if (g_tint.y < 0.5) return c;
    if (g_tint.y > 2.5) return LinearToSrgb(c);
    float white = max(g_tint.w, 80.0);
    vec3 r = g_tint.y > 1.5 ? max(c, 0.0) * (80.0 / white) : max(Rec2020To709(PqToNits(c)), 0.0) / white;
    float peak = max(r.r, max(r.g, r.b));
    if (peak > 0.8) r *= (0.8 + 0.2 * (1.0 - exp(-(peak - 0.8) / 0.2))) / peak;
    return LinearToSrgb(r);
}
// The menu's greens take the game's leading hue (see the Direct3D 12 renderer's Tint).
vec4 Tint(vec4 c)
{
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b)), d = mx - mn;
    if (g_tint.z <= 0.0 || d < 1e-4) return c;
    float h = mx == c.r ? (c.g - c.b) / d : (mx == c.g ? 2.0 + (c.b - c.r) / d : 4.0 + (c.r - c.g) / d);
    h *= 60.0;
    if (h < 0.0) h += 360.0;
    float w = smoothstep(55.0, 72.0, h) * (1.0 - smoothstep(185.0, 205.0, h)) * g_tint.z;
    if (w <= 0.0) return c;
    float t = fract((g_tint.x + (h - 120.0) * 0.25) / 360.0) * 6.0;
    vec3 pure = saturate3(vec3(abs(t - 3.0) - 1.0, 2.0 - abs(t - 2.0), 2.0 - abs(t - 4.0)));
    vec3 r = mx * mix(vec3(1.0), pure, d / mx);
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    r *= dot(luma, c.rgb) / max(dot(luma, r), 1e-5);
    r = min(r, vec3(max(c.a, mx)));
    return vec4(mix(c.rgb, r, w), c.a);
}
