/*
 * NIS pass of the fullscreen hack Vulkan upscaler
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
#ifdef NIS_USE_HALF_PRECISION
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#endif

#include "../common/sampling.h"
#include "nis.glsl"

layout(binding = 0) uniform sampler2D tex;
layout(binding = 1) uniform writeonly image2D out_image;

layout(push_constant) uniform constants
{
    vec2 input_to_output_scale;
    vec2 input_texel_size;
    uvec2 output_size;
    float sharpness;
};

vec4 nis_sample(vec2 coord)
{
    return vec4(sample_working(tex, coord), 1.0);
}

void nis_store(ivec2 pos, vec4 color)
{
    if (any(greaterThanEqual(uvec2(pos), output_size))) return;
    imageStore(out_image, pos, vec4(working_to_output(color.rgb), 1.0));
}

void main()
{
    nis_set_config(sharpness, input_to_output_scale, input_texel_size);
    nis(gl_WorkGroupID.xy, gl_LocalInvocationIndex);
}
