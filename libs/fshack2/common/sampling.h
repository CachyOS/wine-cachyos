/*
 * Working space sampling for the fullscreen hack upscaler shaders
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

#ifndef FSHACK2_SAMPLING_H
#define FSHACK2_SAMPLING_H

#include "color_space.h"

const float TEXEL_CENTER = 0.5;

vec3 fetch_working(sampler2D tex, ivec2 pos)
{
    return input_to_working(texelFetch(tex, clamp(pos, ivec2(0), textureSize(tex, 0) - ivec2(1)), 0).rgb);
}

vec3 sample_working(sampler2D tex, vec2 coord)
{
    vec2 pos, weight;
    ivec2 base;

    if (!input_is_scrgb) return textureLod(tex, coord, 0.0).rgb;

    pos = coord * vec2(textureSize(tex, 0)) - TEXEL_CENTER;
    base = ivec2(floor(pos));
    weight = pos - floor(pos);
    return mix(mix(fetch_working(tex, base), fetch_working(tex, base + ivec2(1, 0)), weight.x),
               mix(fetch_working(tex, base + ivec2(0, 1)), fetch_working(tex, base + ivec2(1, 1)), weight.x), weight.y);
}

#endif
