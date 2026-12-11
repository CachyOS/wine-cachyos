#version 460
#extension GL_GOOGLE_include_directive: require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require

layout(local_size_x=64, local_size_y=1, local_size_z=1) in;

layout(binding = 0) uniform sampler2D texSampler;
layout(binding = 1) uniform writeonly image2D outImage;

#include "../common/color_space.h"

#define A_GPU 1
#define A_GLSL 1
#define A_HALF 1
#include "ffx_a.h"
#define FSR_EASU_H 1
f16vec4 FsrEasuRH(vec2 p){return f16vec4(textureGather(texSampler, p, 0));}
f16vec4 FsrEasuGH(vec2 p){return f16vec4(textureGather(texSampler, p, 1));}
f16vec4 FsrEasuBH(vec2 p){return f16vec4(textureGather(texSampler, p, 2));}
f16vec3 FsrEasuSampleH(vec2 p){return f16vec3(textureLod(texSampler, p, 0).xyz);}
#include "ffx_fsr1_lite.h"

layout(push_constant) uniform pushConstants {
    uvec4 c1, c2, c3, c4;
};


void easu(uvec2 pos)
{
    f16vec3 color;

    if (any(greaterThanEqual(pos, c4.zw)))
        return;

    FsrEasuLiteH(color, pos, c1, c2, c3, c4);

    imageStore(outImage, ivec2(pos), vec4(input_to_working(vec3(color)), 1.0));
}

void main()
{
    // each invocation does 4 pixels of a 16x16 tile, spread 8 pixels apart
    uvec2 pos = ARmp8x8(gl_LocalInvocationID.x) + uvec2(gl_WorkGroupID.x << 4u, gl_WorkGroupID.y << 4u);

    easu(pos);
    pos.x += 8u;
    easu(pos);
    pos.y += 8u;
    easu(pos);
    pos.x -= 8u;
    easu(pos);
}
