/*
 * Snapdragon Game Super Resolution 1 for the fullscreen hack upscalers
 *
 * Copyright (c) 2025, Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright 2026 pythonlover02
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifdef SGSR_USE_HALF_PRECISION
#define SGSR_H float16_t
#define SGSR_H2 f16vec2
#define SGSR_H4 f16vec4
#else
#define SGSR_H float
#define SGSR_H2 vec2
#define SGSR_H4 vec4
#endif

const float SGSR_EDGE_THRESHOLD = 8.0 / 255.0;
const float SGSR_DELTA_LIMIT = 23.0 / 255.0;
const float SGSR_STD_SCALE = 2.181818;
const float SGSR_DISTANCE_SCALE = 0.55;
const float SGSR_LANCZOS_ZERO = 4.0;
const vec2 SGSR_GATHER_OFFSET = vec2(-0.5, 0.5);

vec3 sgsr_sample(vec2 coord);
vec4 sgsr_gather_luma(vec2 coord);

SGSR_H fastLanczos2(SGSR_H x)
{
    SGSR_H wA = x - SGSR_H(SGSR_LANCZOS_ZERO);
    SGSR_H wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

SGSR_H2 weightY(SGSR_H dx, SGSR_H dy, SGSR_H c, SGSR_H std)
{
    SGSR_H x = ((dx * dx) + (dy * dy)) * SGSR_H(SGSR_DISTANCE_SCALE) + clamp(abs(c) * std, SGSR_H(0.0), SGSR_H(1.0));
    SGSR_H w = fastLanczos2(x);
    return SGSR_H2(w, w * c);
}

vec3 sgsr1(vec2 uv, vec4 viewportInfo, float edgeSharpness)
{
    vec3 color = sgsr_sample(uv);
    vec2 imgCoord = uv * viewportInfo.zw + SGSR_GATHER_OFFSET;
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = imgCoordPixel * viewportInfo.xy;
    SGSR_H2 pl = SGSR_H2(imgCoord - imgCoordPixel);
    SGSR_H4 left = SGSR_H4(sgsr_gather_luma(coord));
    SGSR_H centerY = SGSR_H(color.g);
    SGSR_H edgeVote = abs(left.z - left.y) + abs(centerY - left.y) + abs(centerY - left.z);
    SGSR_H4 right, upDown;
    SGSR_H mean, sum, std, finalY, maxY, minY, deltaY;
    SGSR_H2 aWY;

    if (edgeVote <= SGSR_H(SGSR_EDGE_THRESHOLD)) return color;

    coord.x += viewportInfo.x;

    right = SGSR_H4(sgsr_gather_luma(coord + vec2(viewportInfo.x, 0.0)));
    upDown.xy = SGSR_H2(sgsr_gather_luma(coord + vec2(0.0, -viewportInfo.y)).wz);
    upDown.zw = SGSR_H2(sgsr_gather_luma(coord + vec2(0.0, viewportInfo.y)).yx);

    mean = (left.y + left.z + right.x + right.w) * SGSR_H(0.25);
    left = left - mean;
    right = right - mean;
    upDown = upDown - mean;
    centerY = centerY - mean;

    sum = (((((abs(left.x) + abs(left.y)) + abs(left.z)) + abs(left.w)) +
            (((abs(right.x) + abs(right.y)) + abs(right.z)) + abs(right.w))) +
           (((abs(upDown.x) + abs(upDown.y)) + abs(upDown.z)) + abs(upDown.w)));
    std = SGSR_H(SGSR_STD_SCALE) / sum;

    aWY = weightY(pl.x, pl.y + SGSR_H(1.0), upDown.x, std);
    aWY += weightY(pl.x - SGSR_H(1.0), pl.y + SGSR_H(1.0), upDown.y, std);
    aWY += weightY(pl.x - SGSR_H(1.0), pl.y - SGSR_H(2.0), upDown.z, std);
    aWY += weightY(pl.x, pl.y - SGSR_H(2.0), upDown.w, std);
    aWY += weightY(pl.x + SGSR_H(1.0), pl.y - SGSR_H(1.0), left.x, std);
    aWY += weightY(pl.x, pl.y - SGSR_H(1.0), left.y, std);
    aWY += weightY(pl.x, pl.y, left.z, std);
    aWY += weightY(pl.x + SGSR_H(1.0), pl.y, left.w, std);
    aWY += weightY(pl.x - SGSR_H(1.0), pl.y - SGSR_H(1.0), right.x, std);
    aWY += weightY(pl.x - SGSR_H(2.0), pl.y - SGSR_H(1.0), right.y, std);
    aWY += weightY(pl.x - SGSR_H(2.0), pl.y, right.z, std);
    aWY += weightY(pl.x - SGSR_H(1.0), pl.y, right.w, std);

    finalY = aWY.y / aWY.x;

    maxY = max(max(left.y, left.z), max(right.x, right.w));
    minY = min(min(left.y, left.z), min(right.x, right.w));
    finalY = clamp(SGSR_H(edgeSharpness) * finalY, minY, maxY);

    deltaY = clamp(finalY - centerY, SGSR_H(-SGSR_DELTA_LIMIT), SGSR_H(SGSR_DELTA_LIMIT));

    return clamp(color + vec3(deltaY), 0.0, 1.0);
}
