/*
 * Color space conversions for the fullscreen hack upscaler shaders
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

#ifndef FSHACK2_COLOR_SPACE_H
#define FSHACK2_COLOR_SPACE_H

layout(constant_id = 0) const bool input_is_scrgb = false;
layout(constant_id = 1) const bool output_is_scrgb = false;

const float SCRGB_UNIT_NITS = 80.0;
const float PQ_PEAK_NITS = 10000.0;
const float PQ_M1 = 0.1593017578125;
const float PQ_M2 = 78.84375;
const float PQ_C1 = 0.8359375;
const float PQ_C2 = 18.8515625;
const float PQ_C3 = 18.6875;

const mat3 BT709_TO_BT2020 = mat3(
    vec3(0.627403896, 0.069097289, 0.016391439),
    vec3(0.329283038, 0.919540395, 0.088013308),
    vec3(0.043313066, 0.011362316, 0.895595253));

const mat3 BT2020_TO_BT709 = mat3(
    vec3(1.660491002, -0.124550475, -0.018150763),
    vec3(-0.587641139, 1.132899897, -0.100578898),
    vec3(-0.072849863, -0.008349423, 1.118729661));

vec3 nits_to_pq(vec3 nits)
{
    vec3 y = pow(clamp(nits / PQ_PEAK_NITS, 0.0, 1.0), vec3(PQ_M1));
    return pow((PQ_C1 + PQ_C2 * y) / (1.0 + PQ_C3 * y), vec3(PQ_M2));
}

vec3 pq_to_nits(vec3 pq)
{
    vec3 e = pow(clamp(pq, 0.0, 1.0), vec3(1.0 / PQ_M2));
    return PQ_PEAK_NITS * pow(max(e - PQ_C1, 0.0) / (PQ_C2 - PQ_C3 * e), vec3(1.0 / PQ_M1));
}

vec3 scrgb_to_pq(vec3 color)
{
    return nits_to_pq(BT709_TO_BT2020 * color * SCRGB_UNIT_NITS);
}

vec3 pq_to_scrgb(vec3 pq)
{
    return BT2020_TO_BT709 * pq_to_nits(pq) / SCRGB_UNIT_NITS;
}

vec3 input_to_working(vec3 color)
{
    return input_is_scrgb ? scrgb_to_pq(color) : color;
}

vec3 working_to_output(vec3 color)
{
    return output_is_scrgb ? pq_to_scrgb(color) : color;
}

#endif
