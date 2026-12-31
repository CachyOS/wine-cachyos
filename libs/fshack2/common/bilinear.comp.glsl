#version 460

layout(local_size_x=16, local_size_y=16, local_size_z=1) in;

layout(binding = 0) uniform sampler2D texSampler;
layout(binding = 1) uniform writeonly image2D outImage;

layout(push_constant) uniform pushConstants {
    vec2 output_texel_size;
    uvec2 output_size;
};

void main()
{
    uvec2 pos = gl_GlobalInvocationID.xy;
    if (any(greaterThanEqual(pos, output_size))) return;

    vec2 texcoord = (vec2(pos) + 0.5) * output_texel_size;
    imageStore(outImage, ivec2(pos), vec4(textureLod(texSampler, texcoord, 0.0).rgb, 1.0));
}
