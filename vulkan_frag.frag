#version 450

layout(binding = 0) uniform sampler2D atlas;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_color;

layout(location = 0) out vec4 out_color;

/* Same formula as shader.c's GL backend, see that file for why: the atlas
 * holds plain antialiased coverage rasterized at the size it is drawn at, so
 * the texel is the alpha already and gamma is the only correction needed.
 * Unlike the GL backend this is baked into the SPIR-V at pfonts build time
 * (this file is precompiled, not compiled by the consuming app), so it is
 * not overridable by a consumer's own build the way PFONTS_TEXT_GAMMA is -
 * edit this constant and regenerate vulkan_frag_spv.h (see Makefile) instead. */
const float gamma = 1.8;

void main() {
    float coverage = texture(atlas, in_uv).r;
    coverage = pow(coverage, 1.0 / gamma);
    out_color = vec4(in_color.rgb, in_color.a * coverage);
}
