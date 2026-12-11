#version 460
#extension GL_GOOGLE_include_directive: require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require

layout(local_size_x=64, local_size_y=1, local_size_z=1) in;

layout(binding = 0) uniform sampler2D texSampler;
layout(binding = 1) uniform writeonly image2D outImage;

#include "../common/color_space.h"

layout(push_constant) uniform pushConstants {
    uvec2 c1;
    ivec2 extent;
    ivec4 viewport;
};

#define A_GPU 1
#define A_GLSL 1
#define A_HALF 1
#include "ffx_a.h"
#define FSR_RCAS_H 1
f16vec4 FsrRcasLoadH(i16vec2 p)
{
    vec4 color = texelFetch(texSampler, clamp(ivec2(p), ivec2(0), extent), 0);
    return f16vec4(vec4(input_to_working(color.rgb), color.a));
}
void FsrRcasInputH(inout float16_t r, inout float16_t g, inout float16_t b) {}
#include "ffx_fsr1.h"


void rcas(uvec2 pos)
{
    f16vec3 color;

    if (any(lessThan(pos, uvec2(viewport.xy))) ||
        any(greaterThan(pos, uvec2(viewport.zw))))
    {
        color = f16vec3(0.0, 0.0, 0.0);
    }
    else
    {
        // the half precision path reads its sharpness packed as two halfs in con.y,
        // build it from the fp32 value so both paths share the same push constants
        uvec4 con = uvec4(c1.x, packHalf2x16(vec2(uintBitsToFloat(c1.x))), 0u, 0u);
        FsrRcasH(color.r, color.g, color.b, uvec2(pos - viewport.xy), con);
    }

    imageStore(outImage, ivec2(pos), vec4(working_to_output(vec3(color)), 1.0));
}

void main()
{
    // each invocation does 4 pixels of a 16x16 tile, spread 8 pixels apart
    uvec2 pos = ARmp8x8(gl_LocalInvocationID.x) + uvec2(gl_WorkGroupID.x << 4u, gl_WorkGroupID.y << 4u);

    rcas(pos);
    pos.x += 8u;
    rcas(pos);
    pos.y += 8u;
    rcas(pos);
    pos.x -= 8u;
    rcas(pos);
}
