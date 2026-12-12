#version 460
#extension GL_GOOGLE_include_directive: require

layout(local_size_x=64, local_size_y=1, local_size_z=1) in;

layout(binding = 0) uniform sampler2D texSampler;
layout(binding = 1) uniform writeonly image2D outImage;

#include "../common/color_space.h"

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
#define FSR_EASU_F 1
vec4 FsrEasuRF(vec2 p){return vec4(textureGather(texSampler, p, 0));}
vec4 FsrEasuGF(vec2 p){return vec4(textureGather(texSampler, p, 1));}
vec4 FsrEasuBF(vec2 p){return vec4(textureGather(texSampler, p, 2));}
vec3 FsrEasuSampleF(vec2 p){return vec3(textureLod(texSampler, p, 0).xyz);}
#include "ffx_fsr1_lite.h"

layout(push_constant) uniform pushConstants {
    uvec4 c1, c2, c3, c4;
};


void easu(uvec2 pos)
{
    vec3 color;

    if (any(greaterThanEqual(pos, c4.zw)))
        return;

    FsrEasuLiteF(color, pos, c1, c2, c3, c4);

    imageStore(outImage, ivec2(pos), vec4(input_to_working(color), 1.0));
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
