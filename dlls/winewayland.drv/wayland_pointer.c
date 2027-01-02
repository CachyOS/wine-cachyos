/*
 * Wayland pointer handling
 *
 * Copyright (c) 2020 Alexandros Frantzis for Collabora Ltd
 * Copyright (c) 2026 Etaash Mathamsetty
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

#include <linux/input.h>
#undef SW_MAX /* Also defined in winuser.rh */
#include <math.h>
#include <stdlib.h>

#define OEMRESOURCE

#include "waylanddrv.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(cursor);

/* The cursor-shape-v1 protocol file references the zwp_tablet_tool_v2
 * interface object. Since we don't currently use the tablet protocol,
 * provide a dummy object here to avoid linking errors. */
void *zwp_tablet_tool_v2_interface = NULL;

struct system_cursors
{
    WORD id;
    enum wp_cursor_shape_device_v1_shape shape;
};

static const struct system_cursors user32_cursors[] =
{
    {OCR_NORMAL,      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT},
    {OCR_IBEAM,       WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT},
    {OCR_WAIT,        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT},
    {OCR_CROSS,       WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR},
    {OCR_SIZE,        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE},
    {OCR_SIZENWSE,    WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE},
    {OCR_SIZENESW,    WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE},
    {OCR_SIZEWE,      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE},
    {OCR_SIZENS,      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE},
    {OCR_SIZEALL,     WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE},
    {OCR_NO,          WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED},
    {OCR_HAND,        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER},
    {OCR_APPSTARTING, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS},
    {OCR_HELP,        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP},
    {OCR_RDR2DIM,     WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL},
    {0}
};

static const struct system_cursors comctl32_cursors[] =
{
    {102, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE},
    {104, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY},
    {105, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT},
    {106, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE},
    {107, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE},
    {108, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER},
    {135, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE},
    {0}
};

static const struct system_cursors ole32_cursors[] =
{
    {1, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP},
    {2, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE},
    {3, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY},
    {4, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS},
    {0}
};

static const struct system_cursors riched20_cursors[] =
{
    {105, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER},
    {109, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY},
    {110, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE},
    {111, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP},
    {0}
};

static const struct
{
    const struct system_cursors *cursors;
    WCHAR name[16];
} module_cursors[] =
{
    {user32_cursors, {'u','s','e','r','3','2','.','d','l','l',0}},
    {comctl32_cursors, {'c','o','m','c','t','l','3','2','.','d','l','l',0}},
    {ole32_cursors, {'o','l','e','3','2','.','d','l','l',0}},
    {riched20_cursors, {'r','i','c','h','e','d','2','0','.','d','l','l',0}}
};

static HWND wayland_pointer_get_focused_hwnd(void)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    HWND hwnd;

    pthread_mutex_lock(&pointer->mutex);
    hwnd = pointer->focused_hwnd;
    pthread_mutex_unlock(&pointer->mutex);

    return hwnd;
}

static void wayland_pointer_reset_frame(void)
{
    struct wayland_pointer_frame *frame = &process_wayland.pointer.frame;

    frame->dx = frame->dy = 0.0;
    frame->dx_raw = frame->dy_raw = 0.0;
    frame->horz_scroll = frame->scroll = 0.0;
    frame->horz_axis = frame->axis = 0.0;
    frame->flags = 0;
}

static void pointer_handle_motion_internal(wl_fixed_t sx, wl_fixed_t sy)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_pointer_frame *frame = &pointer->frame;
    RECT *window_rect;
    HWND hwnd;
    POINT screen = { wl_fixed_to_double(sx), wl_fixed_to_double(sy) };
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;
    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface))
    {
        wayland_win_data_release(data);
        return;
    }

    window_rect = &surface->window.rect;

    screen = map_point_from_surface(surface, screen);
    screen.x += window_rect->left;
    screen.y += window_rect->top;
    /* Sometimes, due to rounding, we may end up with pointer coordinates
     * slightly outside the target window, so bring them within bounds. */
    if (screen.x >= window_rect->right) screen.x = window_rect->right - 1;
    else if (screen.x < window_rect->left) screen.x = window_rect->left;
    if (screen.y >= window_rect->bottom) screen.y = window_rect->bottom - 1;
    else if (screen.y < window_rect->top) screen.y = window_rect->top;

    wayland_win_data_release(data);

    pthread_mutex_lock(&pointer->mutex);

    frame->x = screen.x;
    frame->y = screen.y;
    frame->flags |= WAYLAND_POINTER_FRAME_ABSOLUTE;

    pthread_mutex_unlock(&pointer->mutex);

    TRACE("hwnd=%p wayland_xy=%.2f,%.2f screen_xy=%d,%d\n",
          hwnd, wl_fixed_to_double(sx), wl_fixed_to_double(sy),
          screen.x, screen.y);
}

static void pointer_handle_motion(void *data, struct wl_pointer *wl_pointer,
                                  uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;

    /* If the pointer is locked then it may not respect the win32u position */
    if (pointer->zwp_locked_pointer_v1) return;

    pointer_handle_motion_internal(sx, sy);
}

static void wayland_set_cursor(HWND hwnd, HCURSOR hcursor, BOOL use_hcursor);
static void pointer_handle_frame(void *data, struct wl_pointer *wl_pointer);

static void pointer_handle_enter(void *data, struct wl_pointer *wl_pointer,
                                 uint32_t serial, struct wl_surface *wl_surface,
                                 wl_fixed_t sx, wl_fixed_t sy)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    HWND hwnd;

    InterlockedExchange(&process_wayland.input_serial, serial);

    if (!wl_surface) return;
    /* The wl_surface user data remains valid and immutable for the whole
     * lifetime of the object, so it's safe to access without locking. */
    hwnd = wl_surface_get_user_data(wl_surface);

    TRACE("hwnd=%p\n", hwnd);

    pthread_mutex_lock(&pointer->mutex);
    pointer->focused_hwnd = hwnd;
    pointer->enter_serial = serial;
    pthread_mutex_unlock(&pointer->mutex);

    wayland_pointer_reset_frame();

    /* The cursor is undefined at every enter, so we set it again with
     * the latest information we have. */
    wayland_set_cursor(hwnd, NULL, FALSE);

    /* Handle the enter as a motion, to account for cases where the
     * window first appears beneath the pointer and won't get a separate
     * motion event. */
    pointer_handle_motion_internal(sx, sy);
    pointer_handle_frame(NULL, pointer->wl_pointer);
}

static void pointer_handle_leave(void *data, struct wl_pointer *wl_pointer,
                                 uint32_t serial, struct wl_surface *wl_surface)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;

    InterlockedExchange(&process_wayland.input_serial, serial);

    if (!wl_surface) return;

    TRACE("hwnd=%p\n", wl_surface_get_user_data(wl_surface));

    pthread_mutex_lock(&pointer->mutex);
    pointer->focused_hwnd = NULL;
    pointer->enter_serial = 0;
    pthread_mutex_unlock(&pointer->mutex);
}

static void pointer_handle_button(void *data, struct wl_pointer *wl_pointer,
                                  uint32_t serial, uint32_t time, uint32_t button,
                                  uint32_t state)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    INPUT input = {0};
    HWND hwnd;

    InterlockedExchange(&process_wayland.input_serial, serial);

    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;
    if (wayland_is_overlay_active()) return;

    input.type = INPUT_MOUSE;

    switch (button)
    {
    case BTN_LEFT: input.mi.dwFlags = MOUSEEVENTF_LEFTDOWN; break;
    case BTN_RIGHT: input.mi.dwFlags = MOUSEEVENTF_RIGHTDOWN; break;
    case BTN_MIDDLE: input.mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN; break;
    case BTN_SIDE:
    case BTN_BACK:
        input.mi.dwFlags = MOUSEEVENTF_XDOWN;
        input.mi.mouseData = XBUTTON1;
        break;
    case BTN_EXTRA:
    case BTN_FORWARD:
        input.mi.dwFlags = MOUSEEVENTF_XDOWN;
        input.mi.mouseData = XBUTTON2;
        break;
    default: break;
    }

    if (state == WL_POINTER_BUTTON_STATE_RELEASED) input.mi.dwFlags <<= 1;

    pthread_mutex_lock(&pointer->mutex);
    pointer->button_serial = state == WL_POINTER_BUTTON_STATE_PRESSED ?
                             serial : 0;
    pthread_mutex_unlock(&pointer->mutex);

    TRACE("hwnd=%p button=%#x state=%u\n", hwnd, button, state);

    NtUserSendHardwareInput(hwnd, 0, &input, 0);
    wayland_refresh_activation_token(hwnd);
}

static void pointer_handle_axis(void *user_data, struct wl_pointer *wl_pointer,
                                uint32_t time, uint32_t axis, wl_fixed_t value)
{
    HWND hwnd;
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_pointer_frame *frame = &pointer->frame;
    /* on KWin one tick is 15.0 of whatever unit this is */
    double scroll = wl_fixed_to_double(value) / 15.0;

    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;

    switch (axis)
    {
        case WL_POINTER_AXIS_VERTICAL_SCROLL:
            frame->axis += -scroll * WHEEL_DELTA;
            frame->flags |= WAYLAND_POINTER_FRAME_AXIS;
            break;
        case WL_POINTER_AXIS_HORIZONTAL_SCROLL:
            frame->horz_axis += scroll * WHEEL_DELTA;
            frame->flags |= WAYLAND_POINTER_FRAME_AXIS_HORZ;
            break;
        default: break;
    }

    TRACE("hwnd %p scroll %.3f\n", hwnd, scroll);
}

static void pointer_handle_frame(void *data, struct wl_pointer *wl_pointer)
{
    INPUT input = {0};
    HWND hwnd;
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_pointer_frame *frame = &pointer->frame;

    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;

    TRACE("hwnd %p\n", hwnd);

    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE;

    if (frame->flags & WAYLAND_POINTER_FRAME_ABSOLUTE)
    {
        input.mi.dx = frame->x;
        input.mi.dy = frame->y;
        NtUserSendHardwareInput(hwnd, SEND_HWMSG_NO_RAW, &input, 0);
    }

    input.mi.dwFlags &= ~MOUSEEVENTF_ABSOLUTE;

    if (frame->flags & WAYLAND_POINTER_FRAME_RELATIVE)
    {
        input.mi.dx = round(frame->dx);
        input.mi.dy = round(frame->dy);
        frame->dx -= input.mi.dx;
        frame->dy -= input.mi.dy;
        if (input.mi.dx != 0 || input.mi.dy != 0)
            NtUserSendHardwareInput(hwnd, SEND_HWMSG_NO_RAW, &input, 0);

        input.mi.dx = round(frame->dx_raw);
        input.mi.dy = round(frame->dy_raw);
        frame->dx_raw -= input.mi.dx;
        frame->dy_raw -= input.mi.dy;
        if (input.mi.dx != 0 || input.mi.dy != 0)
            NtUserSendHardwareInput(0, SEND_HWMSG_NO_MSG, &input, 0);
    }

    input.mi.dwFlags = MOUSEEVENTF_WHEEL;
    input.mi.dx = input.mi.dy = 0;

    if (frame->flags & WAYLAND_POINTER_FRAME_DISCRETE_WHEEL)
    {
        input.mi.mouseData = frame->scroll;
        if (input.mi.mouseData)
            NtUserSendHardwareInput(hwnd, 0, &input, 0);
    }
    else if (frame->flags & WAYLAND_POINTER_FRAME_AXIS)
    {
        /* many apps cannot handle high resolution scrolling */
        input.mi.mouseData = trunc(frame->axis / WHEEL_DELTA) * WHEEL_DELTA;
        frame->axis -= (int)input.mi.mouseData;
        if (input.mi.mouseData)
            NtUserSendHardwareInput(hwnd, 0, &input, 0);
    }

    input.mi.dwFlags = MOUSEEVENTF_HWHEEL;

    if (frame->flags & WAYLAND_POINTER_FRAME_DISCRETE_WHEEL_HORZ)
    {
        input.mi.mouseData = frame->horz_scroll;
        if (input.mi.mouseData)
            NtUserSendHardwareInput(hwnd, 0, &input, 0);
    }
    else if (frame->flags & WAYLAND_POINTER_FRAME_AXIS_HORZ)
    {
        /* many apps cannot handle high resolution scrolling */
        input.mi.mouseData = trunc(frame->horz_axis / WHEEL_DELTA) * WHEEL_DELTA;
        frame->horz_axis -= (int)input.mi.mouseData;
        if (input.mi.mouseData)
            NtUserSendHardwareInput(hwnd, 0, &input, 0);
    }

    if (frame->flags & WAYLAND_POINTER_FRAME_AXIS_STOP)
        frame->axis = 0.0;

    if (frame->flags & WAYLAND_POINTER_FRAME_AXIS_HORZ_STOP)
        frame->horz_axis = 0.0;

    frame->flags = 0;
    frame->scroll = frame->horz_scroll = 0;
}

static void pointer_handle_axis_source(void *data, struct wl_pointer *wl_pointer,
                                       uint32_t axis_source)
{
}

static void pointer_handle_axis_stop(void *data, struct wl_pointer *wl_pointer,
                                     uint32_t time, uint32_t axis)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_pointer_frame *frame = &pointer->frame;
    HWND hwnd;

    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;

    switch (axis)
    {
        case WL_POINTER_AXIS_HORIZONTAL_SCROLL:
            frame->flags |= WAYLAND_POINTER_FRAME_AXIS_HORZ_STOP;
            break;
        case WL_POINTER_AXIS_VERTICAL_SCROLL:
            frame->flags |= WAYLAND_POINTER_FRAME_AXIS_STOP;
            break;
        default: break;
    }

    TRACE("hwnd %p axis %u\n", hwnd, axis);
}

static void pointer_handle_axis_value120(void *data, struct wl_pointer *wl_pointer,
                                         uint32_t axis, int32_t value120)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_pointer_frame *frame = &pointer->frame;
    HWND hwnd;

    if (!value120) return;
    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;

    switch (axis)
    {
        case WL_POINTER_AXIS_VERTICAL_SCROLL:
            frame->flags |= WAYLAND_POINTER_FRAME_DISCRETE_WHEEL;
            frame->scroll += -value120;
            break;
        case WL_POINTER_AXIS_HORIZONTAL_SCROLL:
            frame->flags |= WAYLAND_POINTER_FRAME_DISCRETE_WHEEL_HORZ;
            frame->horz_scroll += value120;
            break;
        default: break;
    }

    TRACE("hwnd=%p axis=%u value120=%d\n", hwnd, axis, value120);
}

static void pointer_handle_axis_discrete(void *data, struct wl_pointer *wl_pointer,
                                         uint32_t axis, int32_t discrete)
{
    pointer_handle_axis_value120(data, wl_pointer, axis, WHEEL_DELTA * discrete);
}

static const struct wl_pointer_listener pointer_listener =
{
    pointer_handle_enter,
    pointer_handle_leave,
    pointer_handle_motion,
    pointer_handle_button,
    pointer_handle_axis,
    pointer_handle_frame,
    pointer_handle_axis_source,
    pointer_handle_axis_stop,
    pointer_handle_axis_discrete,
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
    pointer_handle_axis_value120
#endif
};

/**********************************************************************
 *          wayland_motion_delta_to_window
 *
 * Converts the surface-local delta to window (logical) coordinate delta.
 */
static void wayland_motion_delta_to_window(struct wayland_surface *surface,
                                           double surface_x, double surface_y,
                                           double *window_x, double *window_y)
{
    *window_x = surface_x * surface->window.scale;
    *window_y = surface_y * surface->window.scale;
}

/* Some compositors seem to have broken rawinput so allow users to disable/adjust sensitivity */
static double get_rawinput_scale(void)
{
    static double cached = -1.0;
    const char *env;

    if (cached != -1.0) return cached;

    cached = 1.0;
    if ((env = getenv("WAYLANDDRV_RAWINPUT")))
    {
        /* an invalid value would return 0, disabling rawinput */
        cached = strtod(env, NULL);
        if (cached < 0) cached = 0;
    }

    return cached;
}

static void relative_pointer_v1_relative_motion(void *private,
                                                struct zwp_relative_pointer_v1 *zwp_relative_pointer_v1,
                                                uint32_t utime_hi, uint32_t utime_lo,
                                                wl_fixed_t dx, wl_fixed_t dy,
                                                wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel)
{
    HWND hwnd;
    struct wayland_win_data *data;
    double screen_x = 0.0, screen_y = 0.0;
    double raw_x = 0.0, raw_y = 0.0;
    double scale = get_rawinput_scale();
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_pointer_frame *frame = &pointer->frame;

    if (!(hwnd = wayland_pointer_get_focused_hwnd())) return;
    if (!(data = wayland_win_data_get(hwnd))) return;

    wayland_motion_delta_to_window(data->wayland_surface,
                                   wl_fixed_to_double(dx),
                                   wl_fixed_to_double(dy),
                                   &screen_x, &screen_y);
    wayland_win_data_release(data);

    if (scale > 0.0)
    {
        raw_x = wl_fixed_to_double(dx_unaccel) * scale;
        raw_y = wl_fixed_to_double(dy_unaccel) * scale;
    }
    else
    {
        raw_x = screen_x;
        raw_y = screen_y;
    }

    frame->dx_raw += raw_x;
    frame->dy_raw += raw_y;
    frame->dx += screen_x;
    frame->dy += screen_y;
    frame->flags |= WAYLAND_POINTER_FRAME_RELATIVE;

    TRACE("hwnd=%p screen=%.2f,%.2f raw=%.2f,%.2f accum=%.2f,%.2f\n",
          hwnd, screen_x, screen_y, raw_x, raw_y, frame->dx_raw, frame->dy_raw);
}

static const struct zwp_relative_pointer_v1_listener relative_pointer_v1_listener =
{
    relative_pointer_v1_relative_motion
};

void wayland_pointer_init(struct wl_pointer *wl_pointer)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;

    pthread_mutex_lock(&pointer->mutex);
    pointer->wl_pointer = wl_pointer;
    pointer->focused_hwnd = NULL;
    pointer->enter_serial = 0;
    if (process_wayland.zwp_relative_pointer_manager_v1)
    {
        pointer->zwp_relative_pointer_v1 =
            zwp_relative_pointer_manager_v1_get_relative_pointer(
                process_wayland.zwp_relative_pointer_manager_v1,
                pointer->wl_pointer);
    }
    pthread_mutex_unlock(&pointer->mutex);

    wl_pointer_add_listener(pointer->wl_pointer, &pointer_listener, NULL);
    if (pointer->zwp_relative_pointer_v1)
    {
        zwp_relative_pointer_v1_add_listener(pointer->zwp_relative_pointer_v1,
                                             &relative_pointer_v1_listener,
                                             NULL);
    }
}

void wayland_pointer_deinit(void)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;

    pthread_mutex_lock(&pointer->mutex);
    if (pointer->zwp_confined_pointer_v1)
    {
        zwp_confined_pointer_v1_destroy(pointer->zwp_confined_pointer_v1);
        pointer->zwp_confined_pointer_v1 = NULL;
    }
    if (pointer->zwp_locked_pointer_v1)
    {
        zwp_locked_pointer_v1_destroy(pointer->zwp_locked_pointer_v1);
        pointer->zwp_locked_pointer_v1 = NULL;
    }
    if (pointer->zwp_relative_pointer_v1)
    {
        zwp_relative_pointer_v1_destroy(pointer->zwp_relative_pointer_v1);
        pointer->zwp_relative_pointer_v1 = NULL;
    }
    if (pointer->wp_cursor_shape_device_v1)
    {
        wp_cursor_shape_device_v1_destroy(pointer->wp_cursor_shape_device_v1);
        pointer->wp_cursor_shape_device_v1 = NULL;
    }
    wl_pointer_release(pointer->wl_pointer);
    pointer->wl_pointer = NULL;
    pointer->focused_hwnd = NULL;
    pointer->enter_serial = 0;
    pthread_mutex_unlock(&pointer->mutex);
}

/***********************************************************************
 *           create_mono_cursor_buffer
 *
 * Create a wayland_shm_buffer for a monochrome cursor bitmap.
 *
 * Adapted from wineandroid.drv code.
 */
static struct wayland_shm_buffer *create_mono_cursor_buffer(
                HBITMAP bmp, int width, int height)
{
    struct wayland_shm_buffer *shm_buffer = NULL;
    char *mask = NULL;
    unsigned int i, j, stride, mask_size, *ptr;

    stride = ((width + 15) >> 3) & ~1;
    mask_size = stride * height * 2;
    if (!(mask = malloc(mask_size))) goto done;
    if (!NtGdiGetBitmapBits(bmp, mask_size, mask)) goto done;

    shm_buffer = wayland_shm_buffer_create(width, height,
                                           WL_SHM_FORMAT_ARGB8888);
    if (!shm_buffer) goto done;

    ptr = shm_buffer->map_data;
    for (i = 0; i < height; i++)
    {
        for (j = 0; j < width; j++, ptr++)
        {
            int and = ((mask[i * stride + j / 8] << (j % 8)) & 0x80);
            int xor = ((mask[(i + height) * stride + j / 8] << (j % 8)) & 0x80);
            if (!xor && and)
                *ptr = 0;
            else if (xor && !and)
                *ptr = 0xffffffff;
            else
                /* we can't draw "invert" pixels, so render them as black instead */
                *ptr = 0xff000000;
        }
    }

done:
    free(mask);
    return shm_buffer;
}

/* Adapted from winex11.drv */
static struct wayland_shm_buffer *create_color_cursor_buffer(
                HDC hdc, HCURSOR hcursor, DWORD istep,
                unsigned int *delay_ms, HBITMAP color,
                unsigned char *color_bits, int color_size,
                HBITMAP mask, unsigned char *mask_bits, int mask_size,
                int width, int height)
{
    struct wayland_shm_buffer *shm_buffer;
    DWORD delay_jiffies, num_frames;
    BOOL has_alpha = FALSE;
    unsigned int *ptr;
    int i, j;

    *delay_ms = 100;
    if (NtUserGetCursorFrameInfo(hcursor, istep, &delay_jiffies, &num_frames))
        *delay_ms = max((100 * delay_jiffies) / 6, 1);
    else WARN("Failed to get delay for frame %d\n", istep);

    shm_buffer = wayland_shm_buffer_create(width, height, WL_SHM_FORMAT_ARGB8888);
    if (!shm_buffer) return NULL;

    ptr = shm_buffer->map_data;

    /* draw the cursor frame to a temporary buffer */
    memset(color_bits, 0, color_size);
    NtGdiSelectBitmap(hdc, color);
    if (!NtUserDrawIconEx(hdc, 0, 0, hcursor, width, height, istep, NULL, DI_NORMAL))
    {
        WARN("Could not draw frame %d\n", istep);
        goto fail;
    }
    memcpy(ptr, color_bits, color_size);

    /* check if the cursor frame was drawn with an alpha channel */
    for (i = 0; i < width * height; i++)
        if ((has_alpha = (ptr[i] & 0xff000000) != 0)) break;

    /* if no alpha channel was drawn then generate it from the mask */
    if (!has_alpha)
    {
        unsigned int width_bytes = (width + 31) / 32 * 4;

        /* draw the cursor mask to a temporary buffer */
        memset(mask_bits, 0xff, mask_size);
        NtGdiSelectBitmap(hdc, mask);
        if (!NtUserDrawIconEx(hdc, 0, 0, hcursor, width, height, istep, NULL, DI_MASK))
        {
            WARN("Failed to draw frame mask %d.\n", istep);
            goto fail;
        }
        for (i = 0; i < height; i++)
        {
            for (j = 0; j < width; j++)
            {
                if (!((mask_bits[i * width_bytes + j / 8] << (j % 8)) & 0x80))
                    ptr[i * width + j] |= 0xff000000;
            }
        }
    }

    /* Wayland requires pre-multiplied alpha values */
    for (i = 0; i < width * height; i++)
    {
        unsigned char alpha = ptr[i] >> 24;
        if (alpha == 0) ptr[i] = 0;
        else if (alpha != 255)
        {
            ptr[i] = (alpha << 24) |
                     (((BYTE)(ptr[i] >> 16) * alpha / 255) << 16) |
                     (((BYTE)(ptr[i] >> 8) * alpha / 255) << 8) |
                     (((BYTE)ptr[i] * alpha / 255));
        }
    }

    return shm_buffer;

fail:
    wayland_shm_buffer_unref(shm_buffer);
    return NULL;
}

/***********************************************************************
 *           get_icon_info
 *
 * Local GetIconInfoExW helper implementation.
 */
static BOOL get_icon_info(HICON handle, ICONINFOEXW *ret)
{
    UNICODE_STRING module, res_name;
    ICONINFO info;

    module.Buffer = ret->szModName;
    module.MaximumLength = sizeof(ret->szModName) - sizeof(WCHAR);
    res_name.Buffer = ret->szResName;
    res_name.MaximumLength = sizeof(ret->szResName) - sizeof(WCHAR);
    if (!NtUserGetIconInfo(handle, &info, &module, &res_name, NULL, 0)) return FALSE;
    ret->fIcon = info.fIcon;
    ret->xHotspot = info.xHotspot;
    ret->yHotspot = info.yHotspot;
    ret->hbmColor = info.hbmColor;
    ret->hbmMask = info.hbmMask;
    ret->wResID = res_name.Length ? 0 : LOWORD(res_name.Buffer);
    ret->szModName[module.Length] = 0;
    ret->szResName[res_name.Length] = 0;
    return TRUE;
}

static BOOL cursor_buffer_is_transparent(struct wayland_shm_buffer *shm_buffer)
{
    uint32_t *pixel = shm_buffer->map_data;
    uint32_t *end = pixel + shm_buffer->map_size / WINEWAYLAND_BYTES_PER_PIXEL;

    for (; pixel < end; ++pixel)
        if ((*pixel & 0xff000000) != 0) return FALSE;

    return TRUE;
}

static void wayland_pointer_clear_cursor_frames(void)
{
    struct wayland_cursor *cursor = &process_wayland.pointer.cursor;

    if (!cursor->frames) return;

    for (unsigned int i = 0; i < cursor->frame_cnt; i++)
    {
        if (!cursor->frames[i].shm_buffer) continue;
        wayland_shm_buffer_unref(cursor->frames[i].shm_buffer);
        cursor->frames[i].shm_buffer = NULL;
    }

    free(cursor->frames);
    cursor->frames = NULL;
    cursor->frame_idx = cursor->frame_cnt = 0;
}

static void wayland_pointer_update_cursor_buffer(HCURSOR hcursor, double scale)
{
    struct wayland_cursor *cursor = &process_wayland.pointer.cursor;
    struct wayland_shm_buffer *shm_buffer = NULL;
    DWORD delay_jiffies, num_frames, clear = 1;
    ICONINFOEXW info = {0};
    BITMAP bm;

    wayland_pointer_clear_cursor_frames();

    if (!hcursor) return;
    if (!get_icon_info(hcursor, &info))
    {
        ERR("Failed to get icon info for cursor=%p\n", hcursor);
        return;
    }

    if (!info.hbmColor) num_frames = 1;
    else if (!NtUserGetCursorFrameInfo(hcursor, 0, &delay_jiffies, &num_frames))
    {
        ERR("Failed to get frame info for cursor=%p\n", hcursor);
        goto clear_cursor;
    }
    /* we get ~0 if num_step = 1 with num_frames > 1 */
    if (num_frames == ~0) num_frames = 1;

    if (!NtGdiExtGetObjectW(info.hbmMask, sizeof(bm), &bm)) goto clear_cursor;
    if (!info.hbmColor) bm.bmHeight = max(1, bm.bmHeight / 2);

    if (!(cursor->frames = calloc(num_frames, sizeof(*cursor->frames)))) goto clear_cursor;
    cursor->frame_cnt = num_frames;

    if (info.hbmColor)
    {
        HDC hdc = NtGdiCreateCompatibleDC(0);
        unsigned char *color_bits, *mask_bits;
        int color_size, mask_size;
        DWORD transparent = 0;
        char buffer[FIELD_OFFSET(BITMAPINFO, bmiColors[256])];
        BITMAPINFO *bm_info = (BITMAPINFO *)buffer;
        HBITMAP color, mask;

        bm_info->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bm_info->bmiHeader.biWidth = bm.bmWidth;
        bm_info->bmiHeader.biHeight = -bm.bmHeight;
        bm_info->bmiHeader.biPlanes = 1;
        bm_info->bmiHeader.biCompression = BI_RGB;
        bm_info->bmiHeader.biXPelsPerMeter = 0;
        bm_info->bmiHeader.biYPelsPerMeter = 0;
        bm_info->bmiHeader.biClrUsed = 0;
        bm_info->bmiHeader.biClrImportant = 0;
        bm_info->bmiHeader.biBitCount = 32;
        color_size = bm.bmWidth * bm.bmHeight * 4;
        bm_info->bmiHeader.biSizeImage = color_size;

        color = NtGdiCreateDIBSection(hdc, NULL, 0, bm_info, DIB_RGB_COLORS,
                                      0, 0, 0, (void **)&color_bits);
        if (!color)
        {
            ERR("Failed to create DIB section for cursor color data!\n");
            NtGdiDeleteObjectApp(hdc);
            goto clear_cursor;
        }

        bm_info->bmiHeader.biBitCount = 1;
        bm_info->bmiColors[0].rgbRed      = 0;
        bm_info->bmiColors[0].rgbGreen    = 0;
        bm_info->bmiColors[0].rgbBlue     = 0;
        bm_info->bmiColors[0].rgbReserved = 0;
        bm_info->bmiColors[1].rgbRed      = 0xff;
        bm_info->bmiColors[1].rgbGreen    = 0xff;
        bm_info->bmiColors[1].rgbBlue     = 0xff;
        bm_info->bmiColors[1].rgbReserved = 0;

        /* width_bytes * height */
        mask_size = ((bm.bmWidth + 31) / 32 * 4) * bm.bmHeight;
        bm_info->bmiHeader.biSizeImage = mask_size;

        mask = NtGdiCreateDIBSection(hdc, NULL, 0, bm_info, DIB_RGB_COLORS,
                                     0, 0, 0, (void **)&mask_bits);
        if (!mask)
        {
            ERR("Failed to create DIB section for cursor mask data!\n");
            NtGdiDeleteObjectApp(color);
            NtGdiDeleteObjectApp(hdc);
            goto clear_cursor;
        }

        for (DWORD istep = 0; istep < num_frames; istep++)
        {
            unsigned int delay_ms;
            shm_buffer = create_color_cursor_buffer(hdc, hcursor, istep, &delay_ms,
                                                    color, color_bits, color_size,
                                                    mask, mask_bits, mask_size,
                                                    bm.bmWidth, bm.bmHeight);
            if (!shm_buffer)
            {
                ERR("Failed to create shm_buffer for cursor=%p\n", hcursor);
                break;
            }
            if (cursor_buffer_is_transparent(shm_buffer)) transparent++;
            cursor->frames[istep].shm_buffer = shm_buffer;
            cursor->frames[istep].delay_ms = delay_ms;
        }
        NtGdiDeleteObjectApp(color);
        NtGdiDeleteObjectApp(mask);
        NtGdiDeleteObjectApp(hdc);

        if (!shm_buffer || num_frames == transparent) goto clear_cursor;
    }
    else
    {
        if (!(shm_buffer = create_mono_cursor_buffer(info.hbmMask, bm.bmWidth, bm.bmHeight)))
            goto clear_cursor;
        cursor->frames[0].shm_buffer = shm_buffer;
        cursor->frames[0].delay_ms = -1;
        if (cursor_buffer_is_transparent(shm_buffer)) goto clear_cursor;
    }

    cursor->hotspot_x = info.xHotspot;
    cursor->hotspot_y = info.yHotspot;

    /* Make sure the hotspot is valid. */
    if (cursor->hotspot_x >= bm.bmWidth || cursor->hotspot_y >= bm.bmHeight)
    {
        cursor->hotspot_x = bm.bmWidth / 2;
        cursor->hotspot_y = bm.bmHeight / 2;
    }

    cursor->hotspot_x = round(cursor->hotspot_x / scale);
    cursor->hotspot_y = round(cursor->hotspot_y / scale);
    clear = 0;
clear_cursor:
    if (info.hbmColor) NtGdiDeleteObjectApp(info.hbmColor);
    if (info.hbmMask) NtGdiDeleteObjectApp(info.hbmMask);
    if (clear) wayland_pointer_clear_cursor_frames();
}

static void wayland_pointer_clear_cursor_surface(void)
{
    struct wayland_cursor *cursor = &process_wayland.pointer.cursor;

    if (cursor->wp_viewport)
    {
        wp_viewport_destroy(cursor->wp_viewport);
        cursor->wp_viewport = NULL;
    }
    if (cursor->wl_surface)
    {
        wl_surface_destroy(cursor->wl_surface);
        cursor->wl_surface = NULL;
    }
    wayland_pointer_clear_cursor_frames();
}

static void wayland_cursor_handle_frame(void *data, struct wl_callback *callback, uint32_t time_ms);

static struct wl_callback_listener pointer_callback_listener =
{
    wayland_cursor_handle_frame
};

static void wayland_cursor_handle_frame(void *data, struct wl_callback *callback, uint32_t time_ms)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_cursor *cursor = &pointer->cursor;
    struct wayland_cursor_frame *frame, *prev;
    uint32_t deadline;

    wl_callback_destroy(callback);

    pthread_mutex_lock(&pointer->mutex);
    frame = &cursor->frames[cursor->frame_idx];
    if (cursor->frame_idx) prev = &cursor->frames[cursor->frame_idx - 1];
    else prev = &cursor->frames[cursor->frame_cnt - 1];
    /* the cursor texture was updated or is invalid */
    if (cursor->frame_id != (ULONG_PTR)data || !frame || !prev) goto skip;
    if (cursor->last_timestamp == -1) deadline = 0;
    else deadline = cursor->last_timestamp + prev->delay_ms;

    TRACE("time=%u deadline=%u\n", time_ms, deadline);

    if (time_ms >= deadline)
    {
        uint32_t new_deadline = deadline;
        wl_surface_attach(cursor->wl_surface, frame->shm_buffer->wl_buffer, 0, 0);
        wl_surface_damage_buffer(cursor->wl_surface, 0, 0,
                                 frame->shm_buffer->width,
                                 frame->shm_buffer->height);
        /* Advance to the next frame, skipping over any frames
         * we missed the deadline for. */
        do
        {
            cursor->frame_idx = (cursor->frame_idx + 1) % cursor->frame_cnt;
            if (!(frame = &cursor->frames[cursor->frame_idx])) goto skip;
            new_deadline += frame->delay_ms;
        }
        while (deadline && time_ms >= new_deadline);
        cursor->last_timestamp = time_ms;
    }
    /* trigger callback for the next frame */
    callback = wl_surface_frame(cursor->wl_surface);
    wl_callback_add_listener(callback, &pointer_callback_listener, data);
    wl_surface_commit(cursor->wl_surface);
skip:
    pthread_mutex_unlock(&pointer->mutex);
}

static void wayland_pointer_init_cursor_surface(double scale)
{
    struct wayland_cursor *cursor = &process_wayland.pointer.cursor;
    struct wayland_cursor_frame *frame = &cursor->frames[0];

    if (!frame || !frame->shm_buffer || !cursor->frame_cnt)
        goto clear_cursor;

    if (!cursor->wl_surface)
    {
        cursor->wl_surface =
            wl_compositor_create_surface(process_wayland.wl_compositor);
        if (!cursor->wl_surface)
        {
            ERR("Failed to create wl_surface for cursor\n");
            goto clear_cursor;
        }
    }

    if (!cursor->wp_viewport)
    {
        cursor->wp_viewport =
            wp_viewporter_get_viewport(process_wayland.wp_viewporter,
                                       cursor->wl_surface);
        if (!cursor->wp_viewport)
        {
            ERR("Failed to create wp_viewport for cursor\n");
            goto clear_cursor;
        }
    }

    /* set the last timestamp to something invalid so we don't delay the first frame */
    cursor->last_timestamp = -1;
    cursor->frame_id++;

    /* Commit the cursor buffer to the cursor surface. */
    wl_surface_attach(cursor->wl_surface,
                      frame->shm_buffer->wl_buffer, 0, 0);
    wl_surface_damage_buffer(cursor->wl_surface, 0, 0,
                             frame->shm_buffer->width,
                             frame->shm_buffer->height);
    /* Setting only the viewport is enough, but some compositors don't
     * support wp_viewport for cursor surfaces, so also set the buffer
     * scale. Note that setting the viewport destination overrides
     * the buffer scale, so it's fine to set both. */
    wl_surface_set_buffer_scale(cursor->wl_surface, round(scale));
    wp_viewport_set_destination(cursor->wp_viewport,
                                round(frame->shm_buffer->width / scale),
                                round(frame->shm_buffer->height / scale));

    /* this will recommit the first frame when the callback fires */
    if (cursor->frame_cnt > 1)
    {
        struct wl_callback *callback = wl_surface_frame(cursor->wl_surface);
        wl_callback_add_listener(callback, &pointer_callback_listener,
                                 (void *)cursor->frame_id);
    }

    wl_surface_commit(cursor->wl_surface);

    return;

clear_cursor:
    wayland_pointer_clear_cursor_surface();
}

static void reapply_cursor_clipping(void)
{
    RECT rect;
    UINT context = NtUserSetThreadDpiAwarenessContext(NTUSER_DPI_PER_MONITOR_AWARE);
    if (NtUserGetClipCursor(&rect)) NtUserClipCursor(&rect);
    NtUserSetThreadDpiAwarenessContext(context);
}

static enum wp_cursor_shape_device_v1_shape cursor_shape_from_info(ICONINFOEXW *info,
                                                                   uint32_t proto_version)
{
    const struct system_cursors *cursors;
    const WCHAR *module;
    unsigned int i;
    enum wp_cursor_shape_device_v1_shape shape = 0;

    if (!info->szModName[0]) return 0;
    if ((module = wcsrchr(info->szModName, '\\'))) module++;
    else module = info->szModName;
    for (i = 0; i < ARRAY_SIZE(module_cursors); i++)
        if (!wcsicmp(module, module_cursors[i].name)) break;
    if (i == ARRAY_SIZE(module_cursors)) return 0;

    cursors = module_cursors[i].cursors;
    for (i = 0; cursors[i].id; i++)
    {
        if (cursors[i].id == info->wResID)
        {
            shape = cursors[i].shape;
            break;
        }
    }

    if (shape >= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK && proto_version < 2)
        shape = 0;

    return shape;
}

static BOOL wayland_pointer_set_cursor_shape(HCURSOR hcursor)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    ICONINFOEXW info = {0};
    enum wp_cursor_shape_device_v1_shape shape = 0;
    uint32_t proto_version;

    if (!hcursor) return FALSE;
    if (!process_wayland.wp_cursor_shape_manager_v1) return FALSE;
    if (!get_icon_info(hcursor, &info)) return FALSE;
    proto_version = wp_cursor_shape_manager_v1_get_version(
        process_wayland.wp_cursor_shape_manager_v1);
    shape = cursor_shape_from_info(&info, proto_version);

    if (info.hbmColor) NtGdiDeleteObjectApp(info.hbmColor);
    if (info.hbmMask) NtGdiDeleteObjectApp(info.hbmMask);

    if (!shape) return FALSE;

    if (!pointer->wp_cursor_shape_device_v1)
    {
        pointer->wp_cursor_shape_device_v1 =
            wp_cursor_shape_manager_v1_get_pointer(
                process_wayland.wp_cursor_shape_manager_v1, pointer->wl_pointer);
        if (!pointer->wp_cursor_shape_device_v1) return FALSE;
    }

    wp_cursor_shape_device_v1_set_shape(pointer->wp_cursor_shape_device_v1,
                                        pointer->enter_serial, shape);

    return TRUE;
}

static void wayland_pointer_clear_cursor_shape(void)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;

    if (pointer->wp_cursor_shape_device_v1)
    {
        wp_cursor_shape_device_v1_destroy(pointer->wp_cursor_shape_device_v1);
        pointer->wp_cursor_shape_device_v1 = NULL;
    }
}

static void wayland_set_cursor(HWND hwnd, HCURSOR hcursor, BOOL use_hcursor)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_surface *surface;
    struct wayland_win_data *data;
    ICONINFOEXW info = {0};
    double scale;
    BOOL reapply_clip = FALSE;

    if (use_hcursor && hcursor && !get_icon_info(hcursor, &info))
    {
        ERR("Failed to get icon info for cursor=%p\n", hcursor);
        use_hcursor = FALSE;
    }

    if ((data = wayland_win_data_get(hwnd)))
    {
        if (!(surface = data->wayland_surface))
        {
            wayland_win_data_release(data);
            return;
        }
        scale = (double)NtUserGetWinMonitorDpi(hwnd, MDT_EFFECTIVE_DPI) / NtUserGetDpiForWindow(hwnd);
        scale *= surface->window.scale;
        if (use_hcursor) surface->hcursor = hcursor;
        /* this hcursor must always be valid due to above */
        else hcursor = surface->hcursor;
        use_hcursor = TRUE;
        wayland_win_data_release(data);
    }
    else
    {
        scale = 1.0;
    }

    pthread_mutex_lock(&pointer->mutex);
    if (pointer->focused_hwnd == hwnd)
    {
        if ((!use_hcursor && pointer->wp_cursor_shape_device_v1) ||
            (use_hcursor && wayland_pointer_set_cursor_shape(hcursor)))
        {
            wayland_pointer_clear_cursor_surface();
        }
        else
        {
            if (use_hcursor) wayland_pointer_update_cursor_buffer(hcursor, scale);
            wayland_pointer_init_cursor_surface(scale);
            wl_pointer_set_cursor(pointer->wl_pointer,
                                  pointer->enter_serial,
                                  pointer->cursor.wl_surface,
                                  pointer->cursor.hotspot_x,
                                  pointer->cursor.hotspot_y);
            wayland_pointer_clear_cursor_shape();
        }
        wl_display_flush(process_wayland.wl_display);
        reapply_clip = TRUE;
    }
    pthread_mutex_unlock(&pointer->mutex);

    /* Reapply cursor clip since cursor visibility affects pointer constraint
     * behavior. */
    if (reapply_clip) reapply_cursor_clipping();
}

/**********************************************************************
 *          wayland_surface_calc_confine
 *
 * Calculates the pointer confine rect (in surface-local coords)
 * for the specified clip rectangle (in screen coords using thread dpi).
 */
static void wayland_surface_calc_confine(struct wayland_surface *surface,
                                         const RECT *clip, RECT *confine)
{
    RECT window_clip;

    TRACE("hwnd=%p clip=%s window=%s\n",
          surface->hwnd, wine_dbgstr_rect(clip),
          wine_dbgstr_rect(&surface->window.rect));

    /* FIXME: surface->window.(client_)rect is in window dpi, whereas
     * clip is in thread dpi. */

    if (!intersect_rect(&window_clip, clip, &surface->window.rect))
    {
        SetRectEmpty(confine);
        return;
    }

    OffsetRect(&window_clip, -surface->window.rect.left, -surface->window.rect.top);
    *confine = map_rect_to_surface(surface, window_clip);
}

/***********************************************************************
 *           wayland_pointer_update_constraint
 *
 *  Enables/disables pointer confinement. Returns true if a wl_surface commit is needed.
 */
static BOOL wayland_pointer_update_constraint(struct wl_surface *wl_surface,
                                              RECT *confine_rect,
                                              POINT *position_hint,
                                              BOOL force_lock)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    BOOL needs_lock, needs_confine, is_visible, ret = FALSE;
    static unsigned int once;

    if (!process_wayland.zwp_pointer_constraints_v1)
    {
        if (!once++) ERR("This function requires zwp_pointer_constraints_v1\n");
        return FALSE;
    }

    is_visible = pointer->cursor.wl_surface || pointer->wp_cursor_shape_device_v1;
    needs_lock = wl_surface &&
                 ((confine_rect && !is_visible) || force_lock) &&
                 pointer->wl_pointer;
    needs_confine = wl_surface && confine_rect && is_visible && !force_lock &&
                    pointer->wl_pointer;

    if (!needs_confine && pointer->zwp_confined_pointer_v1)
    {
        TRACE("Unconfining from hwnd=%p\n", pointer->constraint_hwnd);
        zwp_confined_pointer_v1_destroy(pointer->zwp_confined_pointer_v1);
        pointer->zwp_confined_pointer_v1 = NULL;
        pointer->constraint_hwnd = NULL;
        ret = TRUE;
    }

    if (!needs_lock && pointer->zwp_locked_pointer_v1)
    {
        TRACE("Unlocking from hwnd=%p\n", pointer->constraint_hwnd);
        zwp_locked_pointer_v1_destroy(pointer->zwp_locked_pointer_v1);
        pointer->zwp_locked_pointer_v1 = NULL;
        pointer->constraint_hwnd = NULL;
        ret = TRUE;
    }

    if (needs_confine)
    {
        HWND hwnd = wl_surface_get_user_data(wl_surface);
        struct wl_region *region;

        region = wl_compositor_create_region(process_wayland.wl_compositor);
        wl_region_add(region, confine_rect->left, confine_rect->top,
                      confine_rect->right - confine_rect->left,
                      confine_rect->bottom - confine_rect->top);

        TRACE("Confining to hwnd=%p rect=%s\n",
              pointer->constraint_hwnd, wine_dbgstr_rect(confine_rect));

        if (!pointer->zwp_confined_pointer_v1 || pointer->constraint_hwnd != hwnd)
        {
            if (pointer->zwp_confined_pointer_v1)
                zwp_confined_pointer_v1_destroy(pointer->zwp_confined_pointer_v1);
            pointer->zwp_confined_pointer_v1 =
                zwp_pointer_constraints_v1_confine_pointer(
                    process_wayland.zwp_pointer_constraints_v1,
                    wl_surface,
                    pointer->wl_pointer,
                    region,
                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
            pointer->constraint_hwnd = hwnd;
        }
        else
        {
            zwp_confined_pointer_v1_set_region(pointer->zwp_confined_pointer_v1,
                                               region);
        }

        wl_region_destroy(region);
        ret = TRUE;
    }
    else if (needs_lock)
    {
        HWND hwnd = wl_surface_get_user_data(wl_surface);

        TRACE("Locking to hwnd=%p, position_hint=%s\n", pointer->constraint_hwnd,
              wine_dbgstr_point(position_hint));

        if (!pointer->zwp_locked_pointer_v1 || pointer->constraint_hwnd != hwnd)
        {
            if (pointer->zwp_locked_pointer_v1)
                zwp_locked_pointer_v1_destroy(pointer->zwp_locked_pointer_v1);
            pointer->zwp_locked_pointer_v1 =
                zwp_pointer_constraints_v1_lock_pointer(
                    process_wayland.zwp_pointer_constraints_v1,
                    wl_surface,
                    pointer->wl_pointer,
                    NULL,
                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
            pointer->constraint_hwnd = hwnd;
            ret = TRUE;
        }

        if (position_hint)
        {
            zwp_locked_pointer_v1_set_cursor_position_hint(
                pointer->zwp_locked_pointer_v1,
                wl_fixed_from_int(position_hint->x),
                wl_fixed_from_int(position_hint->y));
            ret = TRUE;
        }
    }

    TRACE("lock=%u confine=%u\n", needs_lock, needs_confine);
    return ret;
}

void wayland_pointer_clear_constraint(void)
{
    wayland_pointer_update_constraint(NULL, NULL, NULL, FALSE);
}

/***********************************************************************
 *           WAYLAND_SetCursor
 */
void WAYLAND_SetCursor(HWND hwnd, HCURSOR hcursor)
{
    TRACE("hwnd=%p hcursor=%p\n", hwnd, hcursor);

    wayland_set_cursor(hwnd, hcursor, TRUE);
}

/***********************************************************************
 *           WAYLAND_SetCursorPos
 */
BOOL WAYLAND_SetCursorPos(INT x, INT y)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    POINT pt = {.x = x, .y = y}, surface_pt;

    /* It doesn't make sense to warp a locked pointer, and
     * reapply_cursor_clippping may not lead to a pClipCursor under all conditions.
     * Therefore, we need pointer warp handling here but only when the pointer is not locked. */
    if (process_wayland.wp_pointer_warp_v1 && !pointer->zwp_locked_pointer_v1)
    {
        struct wl_surface *wl_surface = NULL;
        struct wayland_win_data *data;

        if ((data = wayland_win_data_get(NtUserGetForegroundWindow())))
        {
            if (data->wayland_surface)
            {
                wl_surface = data->wayland_surface->wl_surface;
                surface_pt = map_point_to_surface(data->wayland_surface, pt);
            }

            wayland_win_data_release(data);
        }

        if (wl_surface)
        {
            pthread_mutex_lock(&pointer->mutex);
            wp_pointer_warp_v1_warp_pointer(process_wayland.wp_pointer_warp_v1,
                                            wl_surface, pointer->wl_pointer,
                                            wl_fixed_from_int(surface_pt.x),
                                            wl_fixed_from_int(surface_pt.y),
                                            pointer->enter_serial);
            pthread_mutex_unlock(&pointer->mutex);

            TRACE("warping to %d,%d\n", x, y);
            wl_display_flush(process_wayland.wl_display);

            return TRUE;
        }
    }

    pthread_mutex_lock(&pointer->mutex);
    pointer->pending_warp = TRUE;
    pointer->warp = pt;
    pthread_mutex_unlock(&pointer->mutex);

    TRACE("pending warp to %d,%d\n", x, y);
    reapply_cursor_clipping();
    return TRUE;
}

/***********************************************************************
 *	     WAYLAND_ClipCursor
 */
BOOL WAYLAND_ClipCursor(const RECT *clip, BOOL reset)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    HWND hwnd;
    struct wl_surface *wl_surface = NULL;
    struct wayland_surface *surface = NULL;
    struct wayland_win_data *data;
    RECT confine_rect;
    POINT cursor_pos, warp;
    BOOL commit = FALSE;

    TRACE("clip=%s reset=%d\n", wine_dbgstr_rect(clip), reset);

    NtUserGetCursorPos(&cursor_pos);
    hwnd = NtUserGetForegroundWindow();

    /* the cursor pos may have changed between SetCursorPos and ClipCursor calls */
    pthread_mutex_lock(&pointer->mutex);
    if (pointer->pending_warp) cursor_pos = pointer->warp;
    pthread_mutex_unlock(&pointer->mutex);

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    if ((surface = data->wayland_surface))
    {
        wl_surface = surface->wl_surface;
        if (clip) wayland_surface_calc_confine(surface, clip, &confine_rect);
        warp.x = cursor_pos.x - surface->window.rect.left;
        warp.y = cursor_pos.y - surface->window.rect.top;
        warp = map_point_to_surface(surface, warp);
    }
    wayland_win_data_release(data);

    pthread_mutex_lock(&pointer->mutex);
    if (wl_surface && pointer->pending_warp)
    {
        commit = wayland_pointer_update_constraint(wl_surface, NULL, &warp, TRUE);
        pointer->pending_warp = FALSE;
    }

    if (wl_surface && commit)
    {
        pthread_mutex_unlock(&pointer->mutex);
        data = wayland_win_data_get(hwnd);
        wl_surface_commit(wl_surface);
        wayland_win_data_release(data);
        pthread_mutex_lock(&pointer->mutex);
    }

   /* Since we are running in the context of the foreground thread we know
    * that the wl_surface of the foreground HWND will not be invalidated,
    * so we can access it without having the win data lock. */
    commit = wayland_pointer_update_constraint(wl_surface,
                                               (clip && wl_surface) ? &confine_rect : NULL,
                                               &warp, FALSE);
    pthread_mutex_unlock(&pointer->mutex);

    /* Starting from version 2, pointer constraint lock/unlock is double buffered */
    if (wl_surface && commit)
    {
        data = wayland_win_data_get(hwnd);
        wl_surface_commit(wl_surface);
        wayland_win_data_release(data);
    }

    wl_display_flush(process_wayland.wl_display);

    return TRUE;
}
