layout(set = 1, binding = 0, std140) uniform Post {
    vec2 p_texel;  // shrink, blur: one texel of the picture being read. frost: 1 / the render target's size
    vec2 p_step;   // shrink: tap offset in texels. blur: the direction, in texels
    vec4 p_pad;
};
layout(set = 0, binding = 0) uniform sampler2D g_texture; // clamped
