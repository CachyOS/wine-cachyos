/*
 * SGSR pass of the fullscreen hack OpenGL upscaler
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

const float TEXEL_CENTER = 0.5;

uniform sampler2D tex;
uniform vec4 con[2];

layout(location = 0) out vec4 out_color;

#ifdef SGSR_GL_GATHER
vec4 sgsr_gather_luma(vec2 coord)
{
    return textureGather(tex, coord, 1);
}
#else
float fetch_luma(ivec2 pos)
{
    return texelFetch(tex, clamp(pos, ivec2(0), textureSize(tex, 0) - ivec2(1)), 0).g;
}

vec4 sgsr_gather_luma(vec2 coord)
{
    ivec2 base = ivec2(floor(coord * vec2(textureSize(tex, 0)) - TEXEL_CENTER));

    return vec4(fetch_luma(base + ivec2(0, 1)), fetch_luma(base + ivec2(1, 1)),
                fetch_luma(base + ivec2(1, 0)), fetch_luma(base));
}
#endif

vec3 sgsr_sample(vec2 coord)
{
    return textureLod(tex, coord, 0.0).rgb;
}

void main()
{
    out_color = vec4(sgsr1(gl_FragCoord.xy * con[1].xy, con[0], con[1].z), 1.0);
}
