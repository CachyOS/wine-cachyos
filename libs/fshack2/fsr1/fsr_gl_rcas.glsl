/*
 * RCAS pass of the fullscreen hack OpenGL upscaler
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

const float RAMP_LAST_INDEX = 255.0;

uniform sampler2D tex;
uniform float sharpness;

layout(std140) uniform ramp
{
    vec3 values[256];
};

layout(location = 0) out vec4 out_color;

vec3 FsrRcasLoadF(ivec2 p)
{
    return texelFetch(tex, clamp(p, ivec2(0), textureSize(tex, 0) - ivec2(1)), 0).rgb;
}

vec3 color_from_index(vec3 index)
{
    ivec3 i = ivec3(index);
    return vec3(values[i.r].r, values[i.g].g, values[i.b].b);
}

vec3 apply_gamma_ramp(vec3 color)
{
    vec3 lookup = clamp(color, 0.0, 1.0) * RAMP_LAST_INDEX;
    vec3 low = floor(lookup);
    return mix(color_from_index(low), color_from_index(ceil(lookup)), lookup - low);
}

void main()
{
    vec3 color;
    FsrRcasF(color.r, color.g, color.b, uvec2(gl_FragCoord.xy), sharpness);
    out_color = vec4(apply_gamma_ramp(color), 1.0);
}
