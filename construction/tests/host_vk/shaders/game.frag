// Synthetic Vulkan game (tests only): a flat colour from push constants. With alpha 2 the
// colour is laid in 8-pixel squares, full and 60%, so a test of sharpening has edges to see.
#version 450
layout(push_constant) uniform PC { layout(offset = 0) vec4 color; } pc;
layout(location = 0) in vec4 v_clip;
layout(location = 0) out vec4 o;
// A texture whose mip level N is the flat value N/8 (red): what a draw reads from it tells the LOD it was sampled at.
layout(set = 1, binding = 0) uniform sampler2D u_tex;
void main()
{
    o = pc.color;
    if (pc.color.a > 4.5) {
        // LOD Bias test only: the texture laid over the screen at 8 texels a pixel of the full picture
        // (color.r x color.g pixels), so the mip level is 3 plus what the picture's size and the bias add.
        const vec2 uv = (v_clip.xy / v_clip.w * 0.5 + 0.5) * pc.color.rg / 8.0;
        o = vec4(vec3(texture(u_tex, uv).r), 1.0);
    } else if (pc.color.a > 3.5) {
        // Jitter test only: how far this pixel's content sits from where the game's own viewport
        // (color.r x color.g pixels) would have put it, in pixels. Written to red and blue alike.
        const vec2 d = (v_clip.xy / v_clip.w * 0.5 + 0.5) * pc.color.rg - gl_FragCoord.xy;
        o = vec4(d.x + 2.0, d.y + 2.0, d.x + 2.0, 1.0); // plus 2: what follows the scene keeps only positive values
    } else if (pc.color.a > 2.5) {
        // Menu test only: the evening sky the DX menu's reference pictures are drawn over, so the
        // two menus can be laid side by side. color.r is the picture's height in pixels.
        const float stops[10] = float[10](0.0, 0.139, 0.278, 0.417, 0.537, 0.611, 0.704, 0.796, 0.833, 1.0);
        const vec3 sky[10] = vec3[10](vec3(28, 44, 71), vec3(48, 70, 99), vec3(75, 105, 137), vec3(128, 127, 133), vec3(201, 154, 124),
                                      vec3(236, 196, 143), vec3(150, 149, 137), vec3(87, 105, 107), vec3(39, 51, 48), vec3(14, 23, 19));
        const float y = clamp(gl_FragCoord.y / pc.color.r, 0.0, 1.0);
        vec3 c = sky[9];
        for (int i = 0; i < 9; ++i)
            if (y >= stops[i] && y <= stops[i + 1]) c = mix(sky[i], sky[i + 1], (y - stops[i]) / (stops[i + 1] - stops[i]));
        o = vec4(c / 255.0, 1.0);
    } else if (pc.color.a > 1.5) {
        const ivec2 square = ivec2(gl_FragCoord.xy) / 8;
        if (((square.x + square.y) & 1) != 0) o.rgb *= 0.6;
        o.a = 1.0;
    }
}
