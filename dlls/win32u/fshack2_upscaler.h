/*
 * Fullscreen hack upscalers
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

#ifndef __WINE_FSHACK2_UPSCALER_H
#define __WINE_FSHACK2_UPSCALER_H

#include "wine/vulkan_driver.h"

struct fs_hack_upscaler;

struct fs_hack_upscaler_image
{
    VkImage user_image;
    VkImageView user_view;
    VkImage host_image;
    VkImageView host_view;
};

struct fs_hack_upscaler_desc
{
    VkExtent2D user_extent;
    VkExtent2D host_extent;
    VkColorSpaceKHR color_space;
    VkFilter filter;
    uint32_t image_count;
    const struct fs_hack_upscaler_image *images;
};

extern BOOL fs_hack_upscaler_enabled(void);
extern BOOL fs_hack_upscaler_native(void);
extern VkFormat fs_hack_upscaler_view_format( VkFormat format );
extern VkFormat fs_hack_blit_view_format( VkFormat format );
extern BOOL fs_hack_upscaler_needed( VkFormat format );
extern BOOL fs_hack_upscaler_supports_color_space( VkColorSpaceKHR color_space );
extern BOOL fs_hack_upscaler_fp16_needs_ext( struct vulkan_physical_device *physical_device );
extern BOOL fs_hack_upscaler_fp16( struct vulkan_physical_device *physical_device );
extern VkResult fs_hack_upscaler_create( struct vulkan_device *device, const struct fs_hack_upscaler_desc *desc,
                                         struct fs_hack_upscaler **upscaler );
extern VkResult fs_hack_upscaler_record( struct fs_hack_upscaler *upscaler, VkCommandBuffer cmd, uint32_t index );
extern void fs_hack_upscaler_destroy( struct fs_hack_upscaler *upscaler );
extern void fs_hack_upscaler_init_device( struct vulkan_device *device );
extern void fs_hack_upscaler_destroy_device( struct vulkan_device *device );

#endif
