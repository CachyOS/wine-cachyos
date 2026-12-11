/*
 * SGSR pass of the fullscreen hack Vulkan upscaler
 *
 * Copyright 2026 pythonlover02
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#version 460
#extension GL_GOOGLE_include_directive : require
#ifdef SGSR_USE_HALF_PRECISION
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#endif

#include "../common/sampling.h"
#include "sgsr1.glsl"

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(binding = 0) uniform sampler2D tex;
layout(binding = 1) uniform writeonly image2D out_image;

layout(push_constant) uniform constants
{
    vec4 viewport_info;
    vec2 output_texel_size;
    uvec2 output_size;
    float edge_sharpness;
};

const uint TILE_SIZE = 16u;
const uint HALF_TILE_SIZE = 8u;

vec3 sgsr_sample(vec2 coord)
{
    return sample_working(tex, coord);
}

float working_luma(ivec2 pos)
{
    return fetch_working(tex, pos).g;
}

vec4 sgsr_gather_luma(vec2 coord)
{
    ivec2 base;

    if (!input_is_scrgb) return textureGather(tex, coord, 1);

    base = ivec2(floor(coord * vec2(textureSize(tex, 0)) - TEXEL_CENTER));
    return vec4(working_luma(base + ivec2(0, 1)), working_luma(base + ivec2(1, 1)),
                working_luma(base + ivec2(1, 0)), working_luma(base));
}

void upscale(uvec2 pos)
{
    vec2 uv = (vec2(pos) + TEXEL_CENTER) * output_texel_size;

    if (any(greaterThanEqual(pos, output_size))) return;
    imageStore(out_image, ivec2(pos), vec4(working_to_output(sgsr1(uv, viewport_info, edge_sharpness)), 1.0));
}

void main()
{
    uvec2 pos = gl_WorkGroupID.xy * TILE_SIZE +
                uvec2(gl_LocalInvocationIndex % HALF_TILE_SIZE, gl_LocalInvocationIndex / HALF_TILE_SIZE);

    upscale(pos);
    upscale(pos + uvec2(HALF_TILE_SIZE, 0u));
    upscale(pos + uvec2(HALF_TILE_SIZE, HALF_TILE_SIZE));
    upscale(pos + uvec2(0u, HALF_TILE_SIZE));
}
