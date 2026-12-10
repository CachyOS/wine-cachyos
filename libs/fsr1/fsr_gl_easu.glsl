/*
 * EASU pass of the fullscreen hack OpenGL upscaler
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

uniform sampler2D tex;
uniform vec4 con[4];

layout(location = 0) out vec4 out_color;

#ifdef FSR_GL_GATHER
void FsrEasuGatherF(vec2 p, out vec4 r, out vec4 g, out vec4 b)
{
    r = textureGather(tex, p, 0);
    g = textureGather(tex, p, 1);
    b = textureGather(tex, p, 2);
}
#else
vec3 fetch_clamped(ivec2 p)
{
    return texelFetch(tex, clamp(p, ivec2(0), textureSize(tex, 0) - ivec2(1)), 0).rgb;
}

void FsrEasuGatherF(vec2 p, out vec4 r, out vec4 g, out vec4 b)
{
    ivec2 base = ivec2(floor(p * vec2(textureSize(tex, 0)) - vec2(0.5)));
    vec3 c00 = fetch_clamped(base);
    vec3 c10 = fetch_clamped(base + ivec2(1, 0));
    vec3 c01 = fetch_clamped(base + ivec2(0, 1));
    vec3 c11 = fetch_clamped(base + ivec2(1, 1));
    r = vec4(c01.r, c11.r, c10.r, c00.r);
    g = vec4(c01.g, c11.g, c10.g, c00.g);
    b = vec4(c01.b, c11.b, c10.b, c00.b);
}
#endif

vec3 FsrEasuSampleF(vec2 p)
{
    return textureLod(tex, p, 0.0).rgb;
}

void main()
{
    vec3 color;
#ifdef FSR_GL_LITE
    FsrEasuLiteF(color, uvec2(gl_FragCoord.xy), con[0], con[1], con[2], con[3]);
#else
    FsrEasuF(color, uvec2(gl_FragCoord.xy), con[0], con[1], con[2], con[3]);
#endif
    out_color = vec4(color, 1.0);
}
