/*
 * Fullscreen hack upscalers
 *
 * Based on the fullscreen hack FSR upscaler by Georg Lehmann, GloriousEggroll,
 * Ph42oN and Stelios Tsampas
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "win32u_private.h"
#include "ntuser_private.h"
#include "fshack2_upscaler.h"
#include "fshack2_spv.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

enum
{
    EASU_GATHER_COUNT = 4,
    MAX_PASS_BARRIERS = 3,
    COLOR_SPACE_VARIANT_COUNT = 4,
};

enum color_space_constant_id
{
    CONSTANT_ID_INPUT_IS_SCRGB,
    CONSTANT_ID_OUTPUT_IS_SCRGB,
};

static const uint32_t WORKGROUP_TILE_SIZE = 16;
static const uint32_t NIS_THREAD_GROUP_SIZE = 256;
static const uint32_t NIS_BLOCK_WIDTH = 32;
static const uint32_t NIS_SCALE_BLOCK_HEIGHT = 24;
static const uint32_t NIS_SHARPEN_BLOCK_HEIGHT = 32;
static const uint32_t NIS_SUPPORT_SIZE = 6;
static const uint32_t NIS_EDGE_MAP_BORDER = 2;
static const uint32_t NIS_EDGE_MAP_CHANNELS = 4;
static const uint32_t NIS_PHASE_COUNT = 64;
static const uint32_t NIS_FILTER_SIZE = 6;
static const uint32_t NIS_FILTER_TABLE_COUNT = 2;
static const float SHARPNESS_UNITS_PER_STOP = 10.0f;
static const float SHARPNESS_RANGE = 20.0f;
static const float SGSR_MIN_EDGE_SHARPNESS = 1.0f;
static const float SGSR_MAX_EDGE_SHARPNESS = 2.0f;
static const float TEXEL_CENTER = 0.5f;
static const VkFormat TMP_IMAGE_FORMAT = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
static const int32_t NO_BASE_PIPELINE = -1;
static const uint32_t INPUT_SCRGB_VARIANT_BIT = 2;
static const uint32_t OUTPUT_SCRGB_VARIANT_BIT = 1;
static const float EASU_GATHER_OFFSETS[EASU_GATHER_COUNT][2] =
{
    { 1.0f, -1.0f},
    {-1.0f,  2.0f},
    { 1.0f,  2.0f},
    { 0.0f,  4.0f},
};

enum shader_precision
{
    SHADER_PRECISION_FP32,
    SHADER_PRECISION_FP16,
};

enum upscaler_scale
{
    UPSCALER_SCALE_NATIVE,
    UPSCALER_SCALE_UP,
};

enum upscaler_pass
{
    FSR_PASS_EASU,
    FSR_PASS_RCAS,
    NIS_PASS_SCALE,
    NIS_PASS_SCALE_PQ,
    NIS_PASS_SHARPEN,
    NIS_PASS_SHARPEN_PQ,
    SGSR_PASS_UPSCALE,
    BLIT_PASS_BILINEAR,
    UPSCALER_PASS_COUNT,
};

struct shader_code
{
    const uint32_t *code;
    size_t size;
};

struct easu_constants
{
    float input_to_output_scale[2];
    float input_offset[2];
    float input_texel_size[2];
    float gather_offsets[EASU_GATHER_COUNT][2];
    uint32_t output_size[2];
};

struct rcas_constants
{
    float sharpness;
    uint32_t reserved;
    uint32_t last_texel[2];
    uint32_t viewport[4];
};

struct nis_constants
{
    float input_to_output_scale[2];
    float input_texel_size[2];
    uint32_t output_size[2];
    float sharpness;
};

struct sgsr_constants
{
    float viewport_info[4];
    float output_texel_size[2];
    uint32_t output_size[2];
    float edge_sharpness;
};

struct blit_constants
{
    float output_texel_size[2];
    uint32_t output_size[2];
};

struct color_space_constants
{
    VkBool32 input_is_scrgb;
    VkBool32 output_is_scrgb;
};

static const VkSpecializationMapEntry COLOR_SPACE_CONSTANT_ENTRIES[] =
{
    {
        .constantID = CONSTANT_ID_INPUT_IS_SCRGB,
        .offset = offsetof(struct color_space_constants, input_is_scrgb),
        .size = sizeof(VkBool32),
    },
    {
        .constantID = CONSTANT_ID_OUTPUT_IS_SCRGB,
        .offset = offsetof(struct color_space_constants, output_is_scrgb),
        .size = sizeof(VkBool32),
    },
};

struct upscaler_pipeline
{
    VkPipelineLayout layout;
    VkPipeline pipeline;
};

struct fs_hack_upscaler_cache
{
    pthread_mutex_t mutex;
    enum fs_hack_upscaler_type type;
    enum shader_precision precision;
    VkDescriptorSetLayout descriptor_set_layout;
    VkPipelineLayout layouts[UPSCALER_PASS_COUNT];
    VkPipeline pipelines[UPSCALER_PASS_COUNT][COLOR_SPACE_VARIANT_COUNT];
};

struct upscaler_image
{
    VkImage user_image;
    VkImageView user_view;
    VkImage host_image;
    VkImageView host_view;
    VkImage tmp_image;
    VkImageView tmp_view;
    VkMemoryRequirements tmp_requirements;
    VkDescriptorSet sets[UPSCALER_PASS_COUNT];
};

struct fs_hack_upscaler
{
    struct vulkan_device *device;
    enum fs_hack_upscaler_type type;
    enum shader_precision precision;
    enum upscaler_scale scale;
    VkColorSpaceKHR color_space;
    int sharpness;
    VkExtent2D user_extent;
    VkExtent2D host_extent;
    VkSampler sampler;
    VkDescriptorPool descriptor_pool;
    VkDescriptorSetLayout descriptor_set_layout;
    VkDeviceMemory tmp_memory;
    struct upscaler_pipeline pipelines[UPSCALER_PASS_COUNT];
    uint32_t image_count;
    struct upscaler_image *images;
};

static BOOL is_upscaler( enum fs_hack_upscaler_type type )
{
    switch (type)
    {
    case FS_HACK_UPSCALER_BLIT: return FALSE;
    case FS_HACK_UPSCALER_FSR: return TRUE;
    case FS_HACK_UPSCALER_FSR_LITE: return TRUE;
    case FS_HACK_UPSCALER_NIS: return TRUE;
    case FS_HACK_UPSCALER_SGSR: return TRUE;
    }
    return FALSE;
}

static BOOL is_native_capable( enum fs_hack_upscaler_type type )
{
    switch (type)
    {
    case FS_HACK_UPSCALER_BLIT: return FALSE;
    case FS_HACK_UPSCALER_FSR: return TRUE;
    case FS_HACK_UPSCALER_FSR_LITE: return TRUE;
    case FS_HACK_UPSCALER_NIS: return TRUE;
    case FS_HACK_UPSCALER_SGSR: return FALSE;
    }
    return FALSE;
}

static BOOL has_fp16_shaders( enum fs_hack_upscaler_type type )
{
    switch (type)
    {
    case FS_HACK_UPSCALER_BLIT: return FALSE;
    case FS_HACK_UPSCALER_FSR: return TRUE;
    case FS_HACK_UPSCALER_FSR_LITE: return TRUE;
    case FS_HACK_UPSCALER_NIS: return TRUE;
    case FS_HACK_UPSCALER_SGSR: return TRUE;
    }
    return FALSE;
}

static VkFormat srgb_to_unorm( VkFormat format )
{
    switch (format)
    {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R8G8B8_SRGB: return VK_FORMAT_R8G8B8_UNORM;
    case VK_FORMAT_B8G8R8_SRGB: return VK_FORMAT_B8G8R8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    default: return format;
    }
}

static VkFormat unorm_to_srgb( VkFormat format )
{
    switch (format)
    {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8_SRGB;
    case VK_FORMAT_B8G8R8_UNORM: return VK_FORMAT_B8G8R8_SRGB;
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    default: return format;
    }
}

static BOOL has_srgb_view( VkFormat format )
{
    return unorm_to_srgb( format ) != format || srgb_to_unorm( format ) != format;
}

static const char *precision_name( enum shader_precision precision )
{
    switch (precision)
    {
    case SHADER_PRECISION_FP32: return "fp32";
    case SHADER_PRECISION_FP16: return "fp16";
    }
    return "";
}

static enum upscaler_scale get_scale( VkExtent2D user_extent, VkExtent2D host_extent )
{
    if (user_extent.width == host_extent.width && user_extent.height == host_extent.height)
        return UPSCALER_SCALE_NATIVE;
    return UPSCALER_SCALE_UP;
}

static BOOL is_scrgb( VkColorSpaceKHR color_space )
{
    return color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
}

static BOOL is_hdr( VkColorSpaceKHR color_space )
{
    return color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT || is_scrgb( color_space );
}

static enum upscaler_pass nis_pass( enum upscaler_scale scale, VkColorSpaceKHR color_space )
{
    BOOL hdr = is_hdr( color_space );

    switch (scale)
    {
    case UPSCALER_SCALE_NATIVE: return hdr ? NIS_PASS_SHARPEN_PQ : NIS_PASS_SHARPEN;
    case UPSCALER_SCALE_UP: return hdr ? NIS_PASS_SCALE_PQ : NIS_PASS_SCALE;
    }
    return NIS_PASS_SCALE;
}

static struct color_space_constants make_color_space_constants( VkColorSpaceKHR color_space, enum upscaler_scale scale,
                                                                enum upscaler_pass pass )
{
    BOOL scrgb = is_scrgb( color_space );
    BOOL reads_user_image = pass != FSR_PASS_RCAS || scale == UPSCALER_SCALE_NATIVE;
    BOOL writes_host_image = pass != FSR_PASS_EASU;

    return (struct color_space_constants)
    {
        .input_is_scrgb = scrgb && reads_user_image,
        .output_is_scrgb = scrgb && writes_host_image,
    };
}

static uint32_t color_space_variant( struct color_space_constants constants )
{
    uint32_t variant = 0;

    if (constants.input_is_scrgb) variant |= INPUT_SCRGB_VARIANT_BIT;
    if (constants.output_is_scrgb) variant |= OUTPUT_SCRGB_VARIANT_BIT;
    return variant;
}

static struct shader_code select_easu_shader( enum fs_hack_upscaler_type type, enum shader_precision precision )
{
    static const struct shader_code empty;
    BOOL fp16 = precision == SHADER_PRECISION_FP16;

    switch (type)
    {
    case FS_HACK_UPSCALER_BLIT:
        return empty;
    case FS_HACK_UPSCALER_FSR:
        if (fp16) return (struct shader_code){ fsr_easu_fp16_comp_spv, sizeof(fsr_easu_fp16_comp_spv) };
        return (struct shader_code){ fsr_easu_comp_spv, sizeof(fsr_easu_comp_spv) };
    case FS_HACK_UPSCALER_FSR_LITE:
        if (fp16) return (struct shader_code){ fsr_easu_lite_fp16_comp_spv, sizeof(fsr_easu_lite_fp16_comp_spv) };
        return (struct shader_code){ fsr_easu_lite_comp_spv, sizeof(fsr_easu_lite_comp_spv) };
    case FS_HACK_UPSCALER_NIS:
    case FS_HACK_UPSCALER_SGSR:
        return empty;
    }
    return empty;
}

static struct shader_code select_rcas_shader( enum shader_precision precision )
{
    switch (precision)
    {
    case SHADER_PRECISION_FP32: return (struct shader_code){ fsr_rcas_comp_spv, sizeof(fsr_rcas_comp_spv) };
    case SHADER_PRECISION_FP16: return (struct shader_code){ fsr_rcas_fp16_comp_spv, sizeof(fsr_rcas_fp16_comp_spv) };
    }
    return (struct shader_code){ fsr_rcas_comp_spv, sizeof(fsr_rcas_comp_spv) };
}

static struct shader_code select_nis_shader( enum upscaler_pass pass, enum shader_precision precision )
{
    static const struct shader_code empty;
    BOOL fp16 = precision == SHADER_PRECISION_FP16;

    switch (pass)
    {
    case NIS_PASS_SCALE:
        if (fp16) return (struct shader_code){ nis_scale_fp16_comp_spv, sizeof(nis_scale_fp16_comp_spv) };
        return (struct shader_code){ nis_scale_comp_spv, sizeof(nis_scale_comp_spv) };
    case NIS_PASS_SCALE_PQ:
        if (fp16) return (struct shader_code){ nis_scale_pq_fp16_comp_spv, sizeof(nis_scale_pq_fp16_comp_spv) };
        return (struct shader_code){ nis_scale_pq_comp_spv, sizeof(nis_scale_pq_comp_spv) };
    case NIS_PASS_SHARPEN:
        return (struct shader_code){ nis_sharpen_comp_spv, sizeof(nis_sharpen_comp_spv) };
    case NIS_PASS_SHARPEN_PQ:
        return (struct shader_code){ nis_sharpen_pq_comp_spv, sizeof(nis_sharpen_pq_comp_spv) };
    default:
        return empty;
    }
}

static struct shader_code select_sgsr_shader( enum shader_precision precision )
{
    switch (precision)
    {
    case SHADER_PRECISION_FP32: return (struct shader_code){ sgsr1_comp_spv, sizeof(sgsr1_comp_spv) };
    case SHADER_PRECISION_FP16: return (struct shader_code){ sgsr1_fp16_comp_spv, sizeof(sgsr1_fp16_comp_spv) };
    }
    return (struct shader_code){ sgsr1_comp_spv, sizeof(sgsr1_comp_spv) };
}

static struct shader_code select_blit_shader(void)
{
    return (struct shader_code){ bilinear_comp_spv, sizeof(bilinear_comp_spv) };
}

static VkExtent2D pass_tile_size( enum upscaler_pass pass )
{
    switch (pass)
    {
    case NIS_PASS_SCALE:
    case NIS_PASS_SCALE_PQ:
        return (VkExtent2D){ .width = NIS_BLOCK_WIDTH, .height = NIS_SCALE_BLOCK_HEIGHT };
    case NIS_PASS_SHARPEN:
    case NIS_PASS_SHARPEN_PQ:
        return (VkExtent2D){ .width = NIS_BLOCK_WIDTH, .height = NIS_SHARPEN_BLOCK_HEIGHT };
    default:
        return (VkExtent2D){ .width = WORKGROUP_TILE_SIZE, .height = WORKGROUP_TILE_SIZE };
    }
}

static uint32_t count_workgroups( uint32_t size, uint32_t tile_size )
{
    return ((uint64_t)size + tile_size - 1) / tile_size;
}

static uint32_t nis_shared_memory_size( enum shader_precision precision )
{
    uint32_t half_size = precision == SHADER_PRECISION_FP16 ? sizeof(uint16_t) : sizeof(float);
    uint32_t tile = (NIS_BLOCK_WIDTH + NIS_SUPPORT_SIZE) * (NIS_SCALE_BLOCK_HEIGHT + NIS_SUPPORT_SIZE) * sizeof(float);
    uint32_t filters = NIS_FILTER_TABLE_COUNT * NIS_PHASE_COUNT * NIS_FILTER_SIZE * half_size;
    uint32_t edge_map = (NIS_BLOCK_WIDTH + NIS_EDGE_MAP_BORDER) * (NIS_SCALE_BLOCK_HEIGHT + NIS_EDGE_MAP_BORDER) *
                        NIS_EDGE_MAP_CHANNELS * half_size;

    return tile + filters + edge_map;
}

static BOOL nis_supported( struct vulkan_physical_device *physical_device, enum shader_precision precision )
{
    VkPhysicalDeviceProperties properties;

    physical_device->instance->p_vkGetPhysicalDeviceProperties( physical_device->host.physical_device, &properties );
    return properties.limits.maxComputeSharedMemorySize >= nis_shared_memory_size( precision ) &&
           properties.limits.maxComputeWorkGroupInvocations >= NIS_THREAD_GROUP_SIZE &&
           properties.limits.maxComputeWorkGroupSize[0] >= NIS_THREAD_GROUP_SIZE;
}

static struct easu_constants make_easu_constants( VkExtent2D user_extent, VkExtent2D host_extent )
{
    float scale_x = user_extent.width * (1.0f / host_extent.width);
    float scale_y = user_extent.height * (1.0f / host_extent.height);
    float texel_x = 1.0f / user_extent.width;
    float texel_y = 1.0f / user_extent.height;

    return (struct easu_constants)
    {
        .input_to_output_scale = { scale_x, scale_y },
        .input_offset = { TEXEL_CENTER * scale_x - TEXEL_CENTER, TEXEL_CENTER * scale_y - TEXEL_CENTER },
        .input_texel_size = { texel_x, texel_y },
        .gather_offsets =
        {
            { EASU_GATHER_OFFSETS[0][0] * texel_x, EASU_GATHER_OFFSETS[0][1] * texel_y },
            { EASU_GATHER_OFFSETS[1][0] * texel_x, EASU_GATHER_OFFSETS[1][1] * texel_y },
            { EASU_GATHER_OFFSETS[2][0] * texel_x, EASU_GATHER_OFFSETS[2][1] * texel_y },
            { EASU_GATHER_OFFSETS[3][0] * texel_x, EASU_GATHER_OFFSETS[3][1] * texel_y },
        },
        .output_size = { host_extent.width, host_extent.height },
    };
}

static struct rcas_constants make_rcas_constants( int sharpness, VkExtent2D host_extent )
{
    return (struct rcas_constants)
    {
        .sharpness = exp2f( -sharpness / SHARPNESS_UNITS_PER_STOP ),
        .reserved = 0,
        .last_texel = { host_extent.width - 1, host_extent.height - 1 },
        .viewport = { 0, 0, host_extent.width, host_extent.height },
    };
}

static struct nis_constants make_nis_constants( int sharpness, VkExtent2D user_extent, VkExtent2D host_extent )
{
    return (struct nis_constants)
    {
        .input_to_output_scale = { user_extent.width * (1.0f / host_extent.width),
                                   user_extent.height * (1.0f / host_extent.height) },
        .input_texel_size = { 1.0f / user_extent.width, 1.0f / user_extent.height },
        .output_size = { host_extent.width, host_extent.height },
        .sharpness = (SHARPNESS_RANGE - sharpness) / SHARPNESS_RANGE,
    };
}

static float make_sgsr_edge_sharpness( int sharpness )
{
    float edge_sharpness = SGSR_MAX_EDGE_SHARPNESS -
                           (SGSR_MAX_EDGE_SHARPNESS - SGSR_MIN_EDGE_SHARPNESS) * sharpness / SHARPNESS_RANGE;

    return fminf( fmaxf( edge_sharpness, SGSR_MIN_EDGE_SHARPNESS ), SGSR_MAX_EDGE_SHARPNESS );
}

static struct sgsr_constants make_sgsr_constants( int sharpness, VkExtent2D user_extent, VkExtent2D host_extent )
{
    return (struct sgsr_constants)
    {
        .viewport_info = { 1.0f / user_extent.width, 1.0f / user_extent.height, user_extent.width, user_extent.height },
        .output_texel_size = { 1.0f / host_extent.width, 1.0f / host_extent.height },
        .output_size = { host_extent.width, host_extent.height },
        .edge_sharpness = make_sgsr_edge_sharpness( sharpness ),
    };
}

static struct blit_constants make_blit_constants( VkExtent2D host_extent )
{
    return (struct blit_constants)
    {
        .output_texel_size = { 1.0f / host_extent.width, 1.0f / host_extent.height },
        .output_size = { host_extent.width, host_extent.height },
    };
}

static VkImageMemoryBarrier make_barrier( VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
                                          VkAccessFlags src_access, VkAccessFlags dst_access )
{
    return (VkImageMemoryBarrier)
    {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange =
        {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
}

static uint64_t padding_for_alignment( uint64_t offset, uint64_t alignment )
{
    return (alignment - offset % alignment) % alignment;
}

static BOOL add_tmp_image_size( uint64_t *total, const VkMemoryRequirements *requirements )
{
    uint64_t padding = padding_for_alignment( *total, requirements->alignment );

    if (padding > UINT64_MAX - *total || requirements->size > UINT64_MAX - *total - padding) return FALSE;
    *total += padding + requirements->size;
    return TRUE;
}

static BOOL find_device_local_type( const VkPhysicalDeviceMemoryProperties *properties, uint32_t memory_type_bits,
                                    uint32_t *memory_type )
{
    uint32_t i;

    for (i = 0; i < properties->memoryTypeCount; i++)
    {
        if (!(properties->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        if (!(memory_type_bits & (1u << i))) continue;
        *memory_type = i;
        return TRUE;
    }

    return FALSE;
}

static VkResult create_compute_pipeline( struct vulkan_device *device, VkShaderModule module, VkPipelineLayout layout,
                                         const VkSpecializationInfo *specialization, VkPipeline *pipeline )
{
    VkComputePipelineCreateInfo pipeline_info =
    {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage =
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module,
            .pName = "main",
            .pSpecializationInfo = specialization,
        },
        .layout = layout,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = NO_BASE_PIPELINE,
    };
    VkResult res;

    if ((res = device->p_vkCreateComputePipelines( device->host.device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, pipeline )))
        ERR( "vkCreateComputePipelines: %d\n", res );
    return res;
}

static VkResult create_pipeline_layout( struct vulkan_device *device, VkDescriptorSetLayout set_layout,
                                        uint32_t push_size, VkPipelineLayout *layout )
{
    VkPushConstantRange push_range =
    {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = push_size,
    };
    VkPipelineLayoutCreateInfo layout_info =
    {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    };
    VkResult res;

    if ((res = device->p_vkCreatePipelineLayout( device->host.device, &layout_info, NULL, layout )))
    {
        ERR( "vkCreatePipelineLayout: %d\n", res );
        *layout = VK_NULL_HANDLE;
    }
    return res;
}

static VkResult create_pipeline( struct vulkan_device *device, struct shader_code shader, VkPipelineLayout layout,
                                 struct color_space_constants constants, VkPipeline *pipeline )
{
    VkSpecializationInfo specialization =
    {
        .mapEntryCount = ARRAY_SIZE(COLOR_SPACE_CONSTANT_ENTRIES),
        .pMapEntries = COLOR_SPACE_CONSTANT_ENTRIES,
        .dataSize = sizeof(constants),
        .pData = &constants,
    };
    VkShaderModuleCreateInfo module_info =
    {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = shader.size,
        .pCode = shader.code,
    };
    VkShaderModule module;
    VkResult res;

    if ((res = device->p_vkCreateShaderModule( device->host.device, &module_info, NULL, &module )))
    {
        ERR( "vkCreateShaderModule: %d\n", res );
        return res;
    }

    res = create_compute_pipeline( device, module, layout, &specialization, pipeline );
    if (res) *pipeline = VK_NULL_HANDLE;
    device->p_vkDestroyShaderModule( device->host.device, module, NULL );
    return res;
}

static VkResult get_cached_pipeline( struct vulkan_device *device, enum upscaler_pass pass, struct shader_code shader,
                                     uint32_t push_size, struct color_space_constants constants,
                                     struct upscaler_pipeline *pipeline )
{
    struct fs_hack_upscaler_cache *cache = device->upscaler_cache;
    uint32_t variant = color_space_variant( constants );
    VkResult res = VK_SUCCESS;

    if (!cache) return VK_ERROR_INITIALIZATION_FAILED;

    pthread_mutex_lock( &cache->mutex );
    if (!cache->layouts[pass])
        res = create_pipeline_layout( device, cache->descriptor_set_layout, push_size, &cache->layouts[pass] );
    if (!res && !cache->pipelines[pass][variant])
        res = create_pipeline( device, shader, cache->layouts[pass], constants, &cache->pipelines[pass][variant] );
    if (!res)
    {
        pipeline->layout = cache->layouts[pass];
        pipeline->pipeline = cache->pipelines[pass][variant];
    }
    pthread_mutex_unlock( &cache->mutex );
    return res;
}

static VkResult get_pipeline( struct fs_hack_upscaler *upscaler, struct shader_code shader, uint32_t push_size,
                              enum upscaler_pass pass )
{
    struct color_space_constants constants = make_color_space_constants( upscaler->color_space, upscaler->scale, pass );

    return get_cached_pipeline( upscaler->device, pass, shader, push_size, constants, &upscaler->pipelines[pass] );
}

static void write_descriptor_set( struct vulkan_device *device, VkDescriptorSet set, VkSampler sampler,
                                  VkImageView input, VkImageView output )
{
    VkDescriptorImageInfo input_info =
    {
        .sampler = sampler,
        .imageView = input,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkDescriptorImageInfo output_info =
    {
        .imageView = output,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkWriteDescriptorSet writes[] =
    {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &input_info,
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set,
            .dstBinding = 1,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &output_info,
        },
    };

    device->p_vkUpdateDescriptorSets( device->host.device, ARRAY_SIZE(writes), writes, 0, NULL );
}

static VkResult create_descriptor_set( struct fs_hack_upscaler *upscaler, VkImageView input, VkImageView output,
                                       VkDescriptorSet *set )
{
    struct vulkan_device *device = upscaler->device;
    VkDescriptorSetAllocateInfo alloc_info =
    {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = upscaler->descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &upscaler->descriptor_set_layout,
    };
    VkResult res;

    if ((res = device->p_vkAllocateDescriptorSets( device->host.device, &alloc_info, set )))
    {
        ERR( "vkAllocateDescriptorSets: %d\n", res );
        return res;
    }

    write_descriptor_set( device, *set, upscaler->sampler, input, output );
    return VK_SUCCESS;
}

static VkResult create_tmp_image( struct fs_hack_upscaler *upscaler, struct upscaler_image *image )
{
    struct vulkan_device *device = upscaler->device;
    VkImageCreateInfo image_info =
    {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = TMP_IMAGE_FORMAT,
        .extent = { .width = upscaler->host_extent.width, .height = upscaler->host_extent.height, .depth = 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkResult res;

    if ((res = device->p_vkCreateImage( device->host.device, &image_info, NULL, &image->tmp_image )))
    {
        ERR( "vkCreateImage failed: %d\n", res );
        return res;
    }

    device->p_vkGetImageMemoryRequirements( device->host.device, image->tmp_image, &image->tmp_requirements );
    return VK_SUCCESS;
}

static VkResult bind_tmp_image( struct fs_hack_upscaler *upscaler, struct upscaler_image *image, uint64_t offset )
{
    struct vulkan_device *device = upscaler->device;
    VkImageViewCreateInfo view_info =
    {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image->tmp_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = TMP_IMAGE_FORMAT,
        .subresourceRange =
        {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    VkResult res;

    if ((res = device->p_vkBindImageMemory( device->host.device, image->tmp_image, upscaler->tmp_memory, offset )))
    {
        ERR( "vkBindImageMemory: %d\n", res );
        return res;
    }

    if ((res = device->p_vkCreateImageView( device->host.device, &view_info, NULL, &image->tmp_view )))
        ERR( "vkCreateImageView: %d\n", res );
    return res;
}

static VkResult allocate_tmp_memory( struct fs_hack_upscaler *upscaler, uint64_t size, uint32_t memory_type_bits )
{
    struct vulkan_device *device = upscaler->device;
    struct vulkan_physical_device *physical_device = device->physical_device;
    VkPhysicalDeviceMemoryProperties properties;
    uint32_t memory_type;
    VkResult res;

    physical_device->instance->p_vkGetPhysicalDeviceMemoryProperties( physical_device->host.physical_device, &properties );

    if (!find_device_local_type( &properties, memory_type_bits, &memory_type ))
    {
        ERR( "unable to find suitable memory type\n" );
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    if ((res = device->p_vkAllocateMemory( device->host.device,
                                           &(VkMemoryAllocateInfo)
                                           {
                                               .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                               .allocationSize = size,
                                               .memoryTypeIndex = memory_type,
                                           },
                                           NULL, &upscaler->tmp_memory )))
        ERR( "vkAllocateMemory: %d\n", res );
    return res;
}

static VkResult bind_tmp_images( struct fs_hack_upscaler *upscaler )
{
    uint64_t offset = 0;
    VkResult res;
    uint32_t i;

    for (i = 0; i < upscaler->image_count; ++i)
    {
        struct upscaler_image *image = &upscaler->images[i];

        offset += padding_for_alignment( offset, image->tmp_requirements.alignment );
        if ((res = bind_tmp_image( upscaler, image, offset ))) return res;
        offset += image->tmp_requirements.size;
    }

    return VK_SUCCESS;
}

static VkResult create_tmp_images( struct fs_hack_upscaler *upscaler )
{
    uint32_t i, memory_type_bits = 0;
    uint64_t size = 0;
    VkResult res;

    for (i = 0; i < upscaler->image_count; ++i)
    {
        if ((res = create_tmp_image( upscaler, &upscaler->images[i] ))) return res;
        if (!add_tmp_image_size( &size, &upscaler->images[i].tmp_requirements )) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        memory_type_bits = upscaler->images[i].tmp_requirements.memoryTypeBits;
    }

    if ((res = allocate_tmp_memory( upscaler, size, memory_type_bits ))) return res;
    return bind_tmp_images( upscaler );
}

static VkResult create_user_to_host_sets( struct fs_hack_upscaler *upscaler, enum upscaler_pass pass )
{
    VkResult res;
    uint32_t i;

    for (i = 0; i < upscaler->image_count; ++i)
    {
        struct upscaler_image *image = &upscaler->images[i];

        if ((res = create_descriptor_set( upscaler, image->user_view, image->host_view, &image->sets[pass] )))
            return res;
    }

    return VK_SUCCESS;
}

static VkResult fsr_init_upscale( struct fs_hack_upscaler *upscaler )
{
    VkResult res;
    uint32_t i;

    if ((res = get_pipeline( upscaler, select_easu_shader( upscaler->type, upscaler->precision ),
                             sizeof(struct easu_constants), FSR_PASS_EASU )))
        return res;
    if ((res = create_tmp_images( upscaler ))) return res;

    for (i = 0; i < upscaler->image_count; ++i)
    {
        struct upscaler_image *image = &upscaler->images[i];

        if ((res = create_descriptor_set( upscaler, image->user_view, image->tmp_view, &image->sets[FSR_PASS_EASU] )))
            return res;
        if ((res = create_descriptor_set( upscaler, image->tmp_view, image->host_view, &image->sets[FSR_PASS_RCAS] )))
            return res;
    }

    return VK_SUCCESS;
}

static VkResult fsr_init( struct fs_hack_upscaler *upscaler )
{
    VkResult res;

    WARN( "Using %s FSR shaders\n", precision_name( upscaler->precision ) );

    if ((res = get_pipeline( upscaler, select_rcas_shader( upscaler->precision ), sizeof(struct rcas_constants),
                             FSR_PASS_RCAS )))
        return res;

    switch (upscaler->scale)
    {
    case UPSCALER_SCALE_NATIVE: return create_user_to_host_sets( upscaler, FSR_PASS_RCAS );
    case UPSCALER_SCALE_UP: return fsr_init_upscale( upscaler );
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

static VkResult blit_init( struct fs_hack_upscaler *upscaler )
{
    VkResult res;

    if ((res = get_pipeline( upscaler, select_blit_shader(), sizeof(struct blit_constants), BLIT_PASS_BILINEAR )))
        return res;
    return create_user_to_host_sets( upscaler, BLIT_PASS_BILINEAR );
}

static VkResult nis_init( struct fs_hack_upscaler *upscaler )
{
    enum upscaler_pass pass = nis_pass( upscaler->scale, upscaler->color_space );
    VkResult res;

    WARN( "Using %s NIS shaders\n", precision_name( upscaler->precision ) );

    if ((res = get_pipeline( upscaler, select_nis_shader( pass, upscaler->precision ), sizeof(struct nis_constants),
                             pass )))
        return res;
    return create_user_to_host_sets( upscaler, pass );
}

static VkResult sgsr_init_upscale( struct fs_hack_upscaler *upscaler )
{
    VkResult res;

    WARN( "Using %s SGSR shaders\n", precision_name( upscaler->precision ) );

    if ((res = get_pipeline( upscaler, select_sgsr_shader( upscaler->precision ), sizeof(struct sgsr_constants),
                             SGSR_PASS_UPSCALE )))
        return res;
    return create_user_to_host_sets( upscaler, SGSR_PASS_UPSCALE );
}

static VkResult sgsr_init( struct fs_hack_upscaler *upscaler )
{
    switch (upscaler->scale)
    {
    case UPSCALER_SCALE_NATIVE: return blit_init( upscaler );
    case UPSCALER_SCALE_UP: return sgsr_init_upscale( upscaler );
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

static VkResult init_upscaler( struct fs_hack_upscaler *upscaler )
{
    switch (upscaler->type)
    {
    case FS_HACK_UPSCALER_BLIT: return blit_init( upscaler );
    case FS_HACK_UPSCALER_FSR: return fsr_init( upscaler );
    case FS_HACK_UPSCALER_FSR_LITE: return fsr_init( upscaler );
    case FS_HACK_UPSCALER_NIS: return nis_init( upscaler );
    case FS_HACK_UPSCALER_SGSR: return sgsr_init( upscaler );
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

static VkResult create_shared_objects( struct fs_hack_upscaler *upscaler, VkFilter filter )
{
    struct vulkan_device *device = upscaler->device;
    uint32_t set_count = upscaler->image_count * UPSCALER_PASS_COUNT;
    VkSamplerCreateInfo sampler_info =
    {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = filter,
        .minFilter = filter,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = 0.0f,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1,
        .compareEnable = VK_FALSE,
        .compareOp = VK_COMPARE_OP_ALWAYS,
        .minLod = 0.0f,
        .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
    VkDescriptorPoolSize pool_sizes[] =
    {
        { .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = set_count },
        { .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = set_count },
    };
    VkDescriptorPoolCreateInfo pool_info =
    {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = set_count,
        .poolSizeCount = ARRAY_SIZE(pool_sizes),
        .pPoolSizes = pool_sizes,
    };
    VkResult res;

    if (!device->upscaler_cache) return VK_ERROR_INITIALIZATION_FAILED;
    upscaler->descriptor_set_layout = device->upscaler_cache->descriptor_set_layout;

    if ((res = device->p_vkCreateSampler( device->host.device, &sampler_info, NULL, &upscaler->sampler )))
    {
        WARN( "vkCreateSampler failed, res=%d\n", res );
        return res;
    }

    if ((res = device->p_vkCreateDescriptorPool( device->host.device, &pool_info, NULL, &upscaler->descriptor_pool )))
        ERR( "vkCreateDescriptorPool: %d\n", res );
    return res;
}

static VkResult create_descriptor_set_layout( struct vulkan_device *device, VkDescriptorSetLayout *layout )
{
    VkDescriptorSetLayoutBinding bindings[] =
    {
        {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
        {
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
    };
    VkDescriptorSetLayoutCreateInfo layout_info =
    {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = ARRAY_SIZE(bindings),
        .pBindings = bindings,
    };
    VkResult res;

    if ((res = device->p_vkCreateDescriptorSetLayout( device->host.device, &layout_info, NULL, layout )))
        ERR( "vkCreateDescriptorSetLayout: %d\n", res );
    return res;
}

static VkResult build_default_pipeline( struct vulkan_device *device, enum upscaler_pass pass,
                                        struct shader_code shader, uint32_t push_size )
{
    struct color_space_constants constants = make_color_space_constants( VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                                                         UPSCALER_SCALE_UP, pass );
    struct upscaler_pipeline pipeline;

    return get_cached_pipeline( device, pass, shader, push_size, constants, &pipeline );
}

static void build_default_pipelines( struct vulkan_device *device )
{
    struct fs_hack_upscaler_cache *cache = device->upscaler_cache;
    VkResult res = VK_SUCCESS;

    switch (cache->type)
    {
    case FS_HACK_UPSCALER_BLIT:
        break;
    case FS_HACK_UPSCALER_FSR:
    case FS_HACK_UPSCALER_FSR_LITE:
        if (!(res = build_default_pipeline( device, FSR_PASS_RCAS, select_rcas_shader( cache->precision ),
                                            sizeof(struct rcas_constants) )))
            res = build_default_pipeline( device, FSR_PASS_EASU, select_easu_shader( cache->type, cache->precision ),
                                          sizeof(struct easu_constants) );
        break;
    case FS_HACK_UPSCALER_NIS:
        res = build_default_pipeline( device, NIS_PASS_SCALE, select_nis_shader( NIS_PASS_SCALE, cache->precision ),
                                      sizeof(struct nis_constants) );
        break;
    case FS_HACK_UPSCALER_SGSR:
        res = build_default_pipeline( device, SGSR_PASS_UPSCALE, select_sgsr_shader( cache->precision ),
                                      sizeof(struct sgsr_constants) );
        break;
    }

    if (res) WARN( "Building the default upscaler pipelines failed\n" );
}

static void cmd_barriers_kept_unmerged_for_amd_dcc( struct vulkan_device *device, VkCommandBuffer cmd,
                                                    VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
                                                    uint32_t count, const VkImageMemoryBarrier *barriers )
{
    device->p_vkCmdPipelineBarrier( cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, count, barriers );
}

static void record_pass( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, enum upscaler_pass pass,
                         VkDescriptorSet set, uint32_t push_size, const void *push_data )
{
    struct vulkan_device *device = upscaler->device;
    struct upscaler_pipeline *pipeline = &upscaler->pipelines[pass];
    VkExtent2D tile = pass_tile_size( pass );

    device->p_vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline );
    device->p_vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, 0, 1, &set, 0, NULL );
    device->p_vkCmdPushConstants( cmd, pipeline->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size, push_data );
    device->p_vkCmdDispatch( cmd, count_workgroups( upscaler->host_extent.width, tile.width ),
                             count_workgroups( upscaler->host_extent.height, tile.height ), 1 );
}

static void record_rcas_pass( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    struct rcas_constants constants = make_rcas_constants( upscaler->sharpness, upscaler->host_extent );

    record_pass( upscaler, cmd, FSR_PASS_RCAS, image->sets[FSR_PASS_RCAS], sizeof(constants), &constants );
}

static void record_easu_pass( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    struct easu_constants constants = make_easu_constants( upscaler->user_extent, upscaler->host_extent );

    record_pass( upscaler, cmd, FSR_PASS_EASU, image->sets[FSR_PASS_EASU], sizeof(constants), &constants );
}

static void record_user_to_host( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image,
                                 enum upscaler_pass pass, uint32_t push_size, const void *push_data )
{
    VkImageMemoryBarrier entry_barriers[] =
    {
        make_barrier( image->user_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      0, VK_ACCESS_SHADER_READ_BIT ),
        make_barrier( image->host_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                      0, VK_ACCESS_SHADER_WRITE_BIT ),
    };
    VkImageMemoryBarrier exit_barriers[] =
    {
        make_barrier( image->host_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_ACCESS_SHADER_WRITE_BIT, 0 ),
        make_barrier( image->user_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      0, 0 ),
    };

    cmd_barriers_kept_unmerged_for_amd_dcc( upscaler->device, cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ARRAY_SIZE(entry_barriers), entry_barriers );
    record_pass( upscaler, cmd, pass, image->sets[pass], push_size, push_data );
    cmd_barriers_kept_unmerged_for_amd_dcc( upscaler->device, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ARRAY_SIZE(exit_barriers), exit_barriers );
}

static void fsr_record_native( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    struct rcas_constants constants = make_rcas_constants( upscaler->sharpness, upscaler->host_extent );

    record_user_to_host( upscaler, cmd, image, FSR_PASS_RCAS, sizeof(constants), &constants );
}

static void nis_record( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    struct nis_constants constants = make_nis_constants( upscaler->sharpness, upscaler->user_extent,
                                                         upscaler->host_extent );

    record_user_to_host( upscaler, cmd, image, nis_pass( upscaler->scale, upscaler->color_space ), sizeof(constants),
                         &constants );
}

static void blit_record( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    struct blit_constants constants = make_blit_constants( upscaler->host_extent );

    record_user_to_host( upscaler, cmd, image, BLIT_PASS_BILINEAR, sizeof(constants), &constants );
}

static void sgsr_record_upscale( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    struct sgsr_constants constants = make_sgsr_constants( upscaler->sharpness, upscaler->user_extent,
                                                           upscaler->host_extent );

    record_user_to_host( upscaler, cmd, image, SGSR_PASS_UPSCALE, sizeof(constants), &constants );
}

static void sgsr_record( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    switch (upscaler->scale)
    {
    case UPSCALER_SCALE_NATIVE: blit_record( upscaler, cmd, image ); break;
    case UPSCALER_SCALE_UP: sgsr_record_upscale( upscaler, cmd, image ); break;
    }
}

static void fsr_record_upscale( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    VkImageMemoryBarrier easu_barriers[] =
    {
        make_barrier( image->user_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      0, VK_ACCESS_SHADER_READ_BIT ),
        make_barrier( image->tmp_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                      0, VK_ACCESS_SHADER_WRITE_BIT ),
    };
    VkImageMemoryBarrier rcas_barriers[MAX_PASS_BARRIERS] =
    {
        make_barrier( image->user_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      0, 0 ),
        make_barrier( image->tmp_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT ),
        make_barrier( image->host_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                      0, VK_ACCESS_SHADER_WRITE_BIT ),
    };
    VkImageMemoryBarrier exit_barriers[] =
    {
        make_barrier( image->host_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_ACCESS_SHADER_WRITE_BIT, 0 ),
    };

    cmd_barriers_kept_unmerged_for_amd_dcc( upscaler->device, cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ARRAY_SIZE(easu_barriers), easu_barriers );
    record_easu_pass( upscaler, cmd, image );
    cmd_barriers_kept_unmerged_for_amd_dcc( upscaler->device, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ARRAY_SIZE(rcas_barriers), rcas_barriers );
    record_rcas_pass( upscaler, cmd, image );
    cmd_barriers_kept_unmerged_for_amd_dcc( upscaler->device, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ARRAY_SIZE(exit_barriers), exit_barriers );
}

static void fsr_record( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    switch (upscaler->scale)
    {
    case UPSCALER_SCALE_NATIVE: fsr_record_native( upscaler, cmd, image ); break;
    case UPSCALER_SCALE_UP: fsr_record_upscale( upscaler, cmd, image ); break;
    }
}

static void record_upscaler( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, struct upscaler_image *image )
{
    switch (upscaler->type)
    {
    case FS_HACK_UPSCALER_BLIT: blit_record( upscaler, cmd, image ); break;
    case FS_HACK_UPSCALER_FSR: fsr_record( upscaler, cmd, image ); break;
    case FS_HACK_UPSCALER_FSR_LITE: fsr_record( upscaler, cmd, image ); break;
    case FS_HACK_UPSCALER_NIS: nis_record( upscaler, cmd, image ); break;
    case FS_HACK_UPSCALER_SGSR: sgsr_record( upscaler, cmd, image ); break;
    }
}

BOOL fs_hack_upscaler_enabled(void)
{
    return is_upscaler( fs_hack_get_upscaler_options()->type );
}

BOOL fs_hack_upscaler_native(void)
{
    return is_native_capable( fs_hack_get_upscaler_options()->type );
}

VkFormat fs_hack_upscaler_view_format( VkFormat format )
{
    return srgb_to_unorm( format );
}

VkFormat fs_hack_blit_view_format( VkFormat format )
{
    return unorm_to_srgb( format );
}

BOOL fs_hack_upscaler_needed( VkFormat format )
{
    return fs_hack_upscaler_enabled() || !has_srgb_view( format );
}

BOOL fs_hack_upscaler_supports_color_space( VkColorSpaceKHR color_space )
{
    if (!fs_hack_upscaler_enabled()) return FALSE;

    switch (color_space)
    {
    case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return TRUE;
    case VK_COLOR_SPACE_HDR10_ST2084_EXT: return TRUE;
    case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return TRUE;
    default: return FALSE;
    }
}

BOOL fs_hack_upscaler_fp16_needs_ext( struct vulkan_physical_device *physical_device )
{
    return physical_device->api_version < VK_API_VERSION_1_2 || physical_device->instance->api_version < VK_API_VERSION_1_2;
}

BOOL fs_hack_upscaler_fp16( struct vulkan_physical_device *physical_device )
{
    VkPhysicalDeviceShaderFloat16Int8Features float16_int8 =
    {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
    };
    VkPhysicalDeviceFeatures2 features =
    {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &float16_int8,
    };
    const struct fs_hack_upscaler_options *options = fs_hack_get_upscaler_options();
    struct vulkan_instance *instance = physical_device->instance;

    if (!has_fp16_shaders( options->type ) || !options->fp16) return FALSE;
    if (physical_device->api_version < VK_API_VERSION_1_1 || instance->api_version < VK_API_VERSION_1_1) return FALSE;
    if (fs_hack_upscaler_fp16_needs_ext( physical_device ) && !physical_device->extensions.has_VK_KHR_shader_float16_int8)
        return FALSE;
    if (!instance->p_vkGetPhysicalDeviceFeatures2) return FALSE;

    instance->p_vkGetPhysicalDeviceFeatures2( physical_device->host.physical_device, &features );
    return float16_int8.shaderFloat16 && features.features.shaderInt16;
}

static enum fs_hack_upscaler_type get_upscaler_type( struct vulkan_device *device, VkExtent2D user_extent,
                                                     VkExtent2D host_extent )
{
    enum fs_hack_upscaler_type type = device->upscaler_cache ? device->upscaler_cache->type
                                                             : fs_hack_get_upscaler_options()->type;

    if (type == FS_HACK_UPSCALER_NIS &&
        (user_extent.width > host_extent.width || user_extent.height > host_extent.height))
    {
        WARN( "NIS does not downscale, using bilinear scaling\n" );
        return FS_HACK_UPSCALER_BLIT;
    }
    return type;
}

VkResult fs_hack_upscaler_create( struct vulkan_device *device, const struct fs_hack_upscaler_desc *desc,
                                  struct fs_hack_upscaler **ret )
{
    const struct fs_hack_upscaler_options *options = fs_hack_get_upscaler_options();
    struct fs_hack_upscaler *upscaler;
    struct upscaler_image *images;
    VkResult res;
    uint32_t i;

    if (desc->image_count > UINT32_MAX / UPSCALER_PASS_COUNT) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!(images = calloc( desc->image_count, sizeof(*images) ))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!(upscaler = malloc( sizeof(*upscaler) )))
    {
        free( images );
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    *upscaler = (struct fs_hack_upscaler)
    {
        .device = device,
        .type = get_upscaler_type( device, desc->user_extent, desc->host_extent ),
        .precision = device->upscaler_cache ? device->upscaler_cache->precision : SHADER_PRECISION_FP32,
        .scale = get_scale( desc->user_extent, desc->host_extent ),
        .color_space = desc->color_space,
        .sharpness = options->sharpness,
        .user_extent = desc->user_extent,
        .host_extent = desc->host_extent,
        .image_count = desc->image_count,
        .images = images,
    };

    for (i = 0; i < upscaler->image_count; ++i)
    {
        upscaler->images[i] = (struct upscaler_image)
        {
            .user_image = desc->images[i].user_image,
            .user_view = desc->images[i].user_view,
            .host_image = desc->images[i].host_image,
            .host_view = desc->images[i].host_view,
        };
    }

    if ((res = create_shared_objects( upscaler, desc->filter )) || (res = init_upscaler( upscaler )))
    {
        fs_hack_upscaler_destroy( upscaler );
        return res;
    }

    *ret = upscaler;
    return VK_SUCCESS;
}

VkResult fs_hack_upscaler_record( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, uint32_t index )
{
    struct vulkan_device *device = upscaler->device;
    VkCommandBufferBeginInfo begin_info =
    {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
    };
    VkResult res;

    TRACE( "recording upscaler command\n" );

    if ((res = device->p_vkBeginCommandBuffer( cmd, &begin_info )))
    {
        ERR( "vkBeginCommandBuffer: %d\n", res );
        return res;
    }

    record_upscaler( upscaler, cmd, &upscaler->images[index] );

    if ((res = device->p_vkEndCommandBuffer( cmd )))
    {
        ERR( "vkEndCommandBuffer: %d\n", res );
        return res;
    }

    return VK_SUCCESS;
}

void fs_hack_upscaler_destroy( struct fs_hack_upscaler *upscaler )
{
    struct vulkan_device *device;
    uint32_t i;

    if (!upscaler) return;
    device = upscaler->device;

    for (i = 0; i < upscaler->image_count; ++i)
    {
        device->p_vkDestroyImageView( device->host.device, upscaler->images[i].tmp_view, NULL );
        device->p_vkDestroyImage( device->host.device, upscaler->images[i].tmp_image, NULL );
    }

    device->p_vkDestroyDescriptorPool( device->host.device, upscaler->descriptor_pool, NULL );
    device->p_vkFreeMemory( device->host.device, upscaler->tmp_memory, NULL );
    device->p_vkDestroySampler( device->host.device, upscaler->sampler, NULL );
    free( upscaler->images );
    free( upscaler );
}

static enum fs_hack_upscaler_type get_device_upscaler_type( struct vulkan_physical_device *physical_device,
                                                            enum shader_precision precision )
{
    enum fs_hack_upscaler_type type = fs_hack_get_upscaler_options()->type;

    if (type == FS_HACK_UPSCALER_NIS && !nis_supported( physical_device, precision ))
    {
        WARN( "The device limits are too low for the NIS shaders, using bilinear scaling\n" );
        return FS_HACK_UPSCALER_BLIT;
    }
    return type;
}

void fs_hack_upscaler_init_device( struct vulkan_device *device )
{
    struct fs_hack_upscaler_cache *cache;

    if (!(cache = calloc( 1, sizeof(*cache) )))
    {
        ERR( "Allocating the upscaler cache failed\n" );
        return;
    }

    if (create_descriptor_set_layout( device, &cache->descriptor_set_layout ))
    {
        free( cache );
        return;
    }

    pthread_mutex_init( &cache->mutex, NULL );
    cache->precision = fs_hack_upscaler_fp16( device->physical_device ) ? SHADER_PRECISION_FP16 : SHADER_PRECISION_FP32;
    cache->type = get_device_upscaler_type( device->physical_device, cache->precision );
    device->upscaler_cache = cache;

    if (fs_hack_upscaler_enabled()) build_default_pipelines( device );
}

void fs_hack_upscaler_destroy_device( struct vulkan_device *device )
{
    struct fs_hack_upscaler_cache *cache = device->upscaler_cache;
    uint32_t pass, variant;

    if (!cache) return;

    for (pass = 0; pass < UPSCALER_PASS_COUNT; ++pass)
    {
        for (variant = 0; variant < COLOR_SPACE_VARIANT_COUNT; ++variant)
            device->p_vkDestroyPipeline( device->host.device, cache->pipelines[pass][variant], NULL );
        device->p_vkDestroyPipelineLayout( device->host.device, cache->layouts[pass], NULL );
    }

    device->p_vkDestroyDescriptorSetLayout( device->host.device, cache->descriptor_set_layout, NULL );
    pthread_mutex_destroy( &cache->mutex );
    free( cache );
    device->upscaler_cache = NULL;
}
