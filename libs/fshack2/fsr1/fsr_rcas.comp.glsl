#version 460
#extension GL_GOOGLE_include_directive: require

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
#include "ffx_a.h"
#define FSR_RCAS_F 1
vec4 FsrRcasLoadF(ivec2 p)
{
    vec4 color = texelFetch(texSampler, clamp(p, ivec2(0), extent), 0);
    return vec4(input_to_working(color.rgb), color.a);
}
void FsrRcasInputF(inout float r, inout float g, inout float b) {}
#include "ffx_fsr1.h"


void rcas(uvec2 pos)
{
    vec3 color;

    if (any(lessThan(pos, uvec2(viewport.xy))) ||
        any(greaterThan(pos, uvec2(viewport.zw))))
    {
        color = vec3(0.0, 0.0, 0.0);
    }
    else
    {
        FsrRcasF(color.r, color.g, color.b, uvec2(pos - viewport.xy), c1.xyxx);
    }

    imageStore(outImage, ivec2(pos), vec4(working_to_output(color), 1.0));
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
