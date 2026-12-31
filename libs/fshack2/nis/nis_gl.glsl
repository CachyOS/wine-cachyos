/*
 * NIS pass of the fullscreen hack OpenGL upscaler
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

layout(binding = 0) uniform sampler2D tex;
layout(binding = 0, rgb10_a2) uniform writeonly image2D out_image;

uniform vec4 con[2];

vec4 nis_sample(vec2 coord)
{
    return textureLod(tex, coord, 0.0);
}

void nis_store(ivec2 pos, vec4 color)
{
    if (any(greaterThanEqual(pos, ivec2(con[1].yz)))) return;
    imageStore(out_image, pos, vec4(color.rgb, 1.0));
}

void main()
{
    nis_set_config(con[1].x, con[0].xy, con[0].zw);
    nis(gl_WorkGroupID.xy, gl_LocalInvocationIndex);
}
