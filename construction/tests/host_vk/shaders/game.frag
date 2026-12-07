// Synthetic Vulkan game (tests only): a flat colour from push constants. With alpha 2 the
// colour is laid in 8-pixel squares, full and 60%, so a test of sharpening has edges to see.
#version 450
layout(push_constant) uniform PC { layout(offset = 0) vec4 color; } pc;
layout(location = 0) out vec4 o;
void main()
{
    o = pc.color;
    if (pc.color.a > 1.5) {
        const ivec2 square = ivec2(gl_FragCoord.xy) / 8;
        if (((square.x + square.y) & 1) != 0) o.rgb *= 0.6;
        o.a = 1.0;
    }
}
