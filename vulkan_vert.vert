#version 450

/* Pixel-space extent of the render target, set by the host via
 * pfonts_vulkan_set_extent() whenever it changes. Vulkan's clip space is
 * already top-left origin, Y down - the same convention pfonts_set_ortho_
 * projection() has to fake with a flipped glOrtho() on the GL backend - so a
 * pixel position maps to NDC with no flip. */
layout(push_constant) uniform PFontsPushConstants {
    vec2 screen_size;
} pc;

layout(location = 0) in vec2 in_position;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_color;

layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_color;

void main() {
    vec2 ndc = (in_position / pc.screen_size) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    out_uv = in_uv;
    out_color = in_color;
}
