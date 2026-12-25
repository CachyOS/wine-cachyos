/*
 * PipeWire audio driver for Wine
 *
 * Copyright 2026 M0n7y5
 *
 * The WASAPI ring-buffer, timer, clock, volume and packet mechanics in this
 * file are transplanted from Wine's winepulse.drv (pulse.c) and remain under
 * its notice:
 *   Copyright 2011-2012 Maarten Lankhorst
 *   Copyright 2010-2011 Maarten Lankhorst for CodeWeavers
 *   Copyright 2011 Andrew Eikum for CodeWeavers
 *   Copyright 2022 Huw Davies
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

/* Requires libpipewire-0.3 >= 1.2.0 (pw_stream_get_data_loop, pw_loop::name).
 * configure.ac disables the driver on older versions.  Newer entry points must
 * exist in the runtime, not only in the headers: most are static inlines
 * dispatching through a SPA interface, and a missing method silently returns
 * spa_api_method_r's default.  The i386 unixlib may build against a different
 * PipeWire than the one it runs with. */

#if 0
#pragma makedep unix
#endif

#include "config.h"
#undef _TIME_BITS /* libpipewire uses the default time bitness convention. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE  /* dladdr() */
#endif

#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <dlfcn.h>
#include <elf.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/random.h>
#include <sys/resource.h>

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/json.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"

#include "mmdeviceapi.h"
#include "initguid.h"
#include "audioclient.h"
#include "audiopolicy.h"
#include "devpkey.h"
DEFINE_GUID(GUID_NULL,0,0,0,0,0,0,0,0,0,0,0);

#include "wine/debug.h"
#include "wine/list.h"
#include "wine/unixlib.h"

#include "../mmdevapi/unixlib.h"

#ifdef HAVE_LIBUDEV_H
#include <libudev.h>
#endif

#include "mult.h"

WINE_DEFAULT_DEBUG_CHANNEL(pipewire);

#define PW_CHANNELS_MAX 64

/* The rate ceiling matches winepulse (pa_sample_spec_valid rejects anything
 * above PA_RATE_MAX).  The rate scales every buffer allocation in Initialize
 * and would wrap nAvgBytesPerSec.  The quantum only feeds the advertised
 * IAudioClient3 minimum period. */
#define PW_MIN_CLOCK_RATE 8000
#define PW_MAX_RATE       384000
#define PW_MAX_QUANTUM    65536

/* Constrains driver allocations to the 32-bit address space for WoW64
 * callers.  Left 0 for native 64-bit processes. */
static ULONG_PTR zero_bits = 0;

/* Capture slot ownership, see the capture ring in struct pipewire_stream.
 * State and publication sequence share one atomic word, so a slot evicted and
 * republished between a scan and its claim fails the claim's exchange instead
 * of being delivered out of order.  An ABA needs the 30-bit sequence to wrap
 * (about 128 days at a 10 ms period) inside one scan-to-claim window. */
enum cap_slot_state
{
    CAP_FREE = 0,   /* nobody owns the bytes */
    CAP_FILLING,    /* producer owns them */
    CAP_FULL,       /* published, unclaimed */
    CAP_INUSE,      /* consumer owns them */
};

#define CAP_STATE_BITS 2
#define CAP_STATE_MASK 3u
#define CAP_STATE(w)   ((w) & CAP_STATE_MASK)
#define CAP_SEQ(w)     ((w) >> CAP_STATE_BITS)
#define CAP_SEQ_MAX    (~0u >> CAP_STATE_BITS)
#define CAP_WORD(s, st) ((((s) & CAP_SEQ_MAX) << CAP_STATE_BITS) | (st))

struct cap_slot
{
    UINT32 word;    /* CAP_WORD(sequence, state), only changed by exchange */
    BOOL disc;      /* audio was lost immediately before this slot.  Written
                     * by whoever owns the slot, so it needs no atomicity */
};

/* Elements of an aligned array must all stay aligned. */
C_ASSERT(sizeof(struct cap_slot) % _Alignof(struct cap_slot) == 0);

/* Publication order of two slot words, wraparound safe.  Masking off the
 * state leaves the sequence already shifted, so a signed difference gives the
 * right answer across a 30-bit wrap. */
static BOOL cap_seq_before(UINT32 a, UINT32 b)
{
    return (INT32)((a & ~CAP_STATE_MASK) - (b & ~CAP_STATE_MASK)) < 0;
}

/* Stream state transitions, recorded on the TEB-less PipeWire thread and
 * logged later by Wine threads.  Lock-free and drop-oldest. */
#define STATE_JOURNAL_LEN 8

struct stream_journal_entry
{
    UINT32 seq;         /* atomic: 0 = empty, else write index + 1 */
    int old_state;
    int new_state;
    char error[96];
};

struct pipewire_stream
{
    EDataFlow dataflow;

    struct pw_stream *pw;
    struct spa_hook stream_listener;
    struct spa_audio_info_raw info;
    UINT32 frame_size;
    UINT32 rate_connected; /* negotiated stream rate.  SPA_PROP_rate is absolute vs this */
    char last_error[128]; /* set on ERROR callback, emitted once from Wine path */
    BOOL pending_error;
    UINT32 disconnect;    /* atomic, set once: 1 + AudioSessionDisconnectReason */

    DWORD flags;
    AUDIO_STREAM_CATEGORY category;
    AUDCLNT_SHAREMODE share;
    HANDLE event;
    float vol[PW_CHANNELS_MAX];

    REFERENCE_TIME def_period;

    INT32 locked;
    BOOL started; /* atomic: control release-stores, process callback load-acquires */
    SIZE_T bufsize_frames, real_bufsize_bytes, period_bytes;
    /* lcl_* is the application side and pa_* the process-callback reader
     * (pulse.c names).  pa_held_bytes is shared through atomics.  Control
     * paths reach the callback's pa_offs_bytes only through the data loop. */
    SIZE_T lcl_offs_bytes, pa_offs_bytes;
    SIZE_T tmp_buffer_bytes, held_bytes, pa_held_bytes;
    BYTE *local_buffer, *tmp_buffer;
    void *locked_ptr;
    UINT64 period_num; /* the period is period_num / period_denom seconds */
    UINT32 period_denom;
    UINT64 stalled_usec; /* timer thread */
    UINT32 stalled_mark; /* timer thread */
    BOOL buffer_due;     /* timer thread */
    SIZE_T cycle_bytes;  /* atomic: 0 before the first graph cycle */
    SIZE_T primed_cycle; /* callback-private, reset by Start: the cycle_bytes in reserve */

    /* Capture staging ring: the process callback appends raw bytes and the
     * timer thread slices period-sized packets out of it.  A slot's bytes
     * belong to whoever holds its state word, which only changes by
     * compare-exchange.  With no FREE slot the producer evicts the oldest FULL
     * one, so a stall drops stale audio rather than the newest.  Slots are
     * published in fill order via seq. */
    BYTE *capture_ring;
    SIZE_T capture_ring_size;
    struct cap_slot *cap_slots;
    UINT32 cap_n_slots;
    UINT32 cap_w_slot;    /* producer-private: slot being filled */
    SIZE_T cap_w_fill;    /* producer-private: bytes already in it */
    UINT32 cap_w_seq;     /* producer-private: next publication sequence */
    BOOL cap_filling;     /* producer-private: cap_w_slot is held FILLING */
    BOOL cap_lost;        /* producer-private: loss with no sequence gap,
                           * charged to the next slot published */
    UINT32 cap_next_seq;  /* consumer-private: sequence expected next */

    INT64 clock_lastpos, clock_written;
    INT64 clock_qpc; /* QPC of the timer's last step, or the time since it while stopped */
    /* atomic: process callback relaxed-increments, timer/control relaxed-load */
    UINT32 underrun_count, overrun_count, bad_buffer_count;
    UINT32 ring_warned;   /* RING_OP_* bits already reported for this stream */
    UINT32 cb_seq;        /* callback-private: callbacks entered */
    UINT32 cb_mark;       /* atomic, see CB_MARK */
    BOOL underrun_logged, overrun_logged, bad_buffer_logged;

    /* journal_w: producer counter, atomic, bumped from the PW callback.
     * journal_r: consumer cursor, Wine threads only, under the loop lock. */
    struct stream_journal_entry journal[STATE_JOURNAL_LEN];
    UINT32 journal_w;
    UINT32 journal_r;

    struct list packet_free_head;
    struct list packet_filled_head;

    char *device;
    struct list entry;          /* g_streams */
    struct list period_entry;
    struct pipewire_period *period;
};

typedef struct _ACPacket
{
    struct list entry;
    UINT64 qpcpos;
    UINT64 devpos; /* bytes */
    BYTE *data;
    UINT32 discont;
} ACPacket;

C_ASSERT(sizeof(ACPacket) % _Alignof(ACPacket) == 0);

/* The app and the device exchange one whole buffer per event. */
static BOOL is_double_buffered(const struct pipewire_stream *stream)
{
    return stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE &&
           (stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK);
}

enum pw_device_bus
{
    PW_BUS_OTHER = 0,
    PW_BUS_PCI,
    PW_BUS_USB,
};

struct node_formats
{
    uint32_t channels;
    UINT mask;              /* 0: a channel has no WASAPI speaker position */
    UINT pcm_bits;          /* widest integer samples that pass without loss */
    BOOL ieee_float;
    uint32_t min_rate, max_rate;
    uint32_t rates[16];     /* replaces the range unless n_rates is 0 */
    uint32_t n_rates;
};

static const struct node_formats any_formats =
{
    .channels = 2,
    .mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT,
    .pcm_bits = 32,
    .ieee_float = TRUE,
    .max_rate = UINT32_MAX,
};

struct pw_phys_device
{
    struct list entry;
    WCHAR *display;
    EndpointFormFactor form;
    UINT channel_mask;
    REFERENCE_TIME min_period, def_period;
    WAVEFORMATEXTENSIBLE fmt;
    struct node_formats formats;
    /* Indices must be unique across both directions and the defaults:
     * bus-less endpoints are identified only by their index. */
    enum pw_device_bus bus;
    UINT16 vendor_id, product_id;
    UINT index;
    GUID container_id;
    UINT16 usb_vid, usb_pid;
    char pw_name[];
};

struct pipewire_period
{
    struct list entry;
    char *device;
    UINT64 num;
    UINT32 denom;
    struct list streams;
    HANDLE timer_thread;
    LONG please_quit; /* atomic: release_stream store-release, timer load-acquire */
    struct pipewire_stream *timer_stream;
    UINT64 last_time;
    UINT32 last_time_rem; /* the part of last_time below 1 us, in 1/denom us */
    BOOL grid_valid;
};

static struct pw_thread_loop *pw_loop_global;
static struct pw_context *pw_ctx;
static struct pw_core *pw_core_global;
static struct spa_hook core_listener;
static BOOL core_listener_added;
static BOOL core_dead;
static BOOL core_error;
static int core_last_res;
static char core_last_message[128];
static BOOL core_error_logged;
static int core_sync_seq;
static BOOL core_synced;

static struct list g_streams = LIST_INIT(g_streams); /* loop-lock protected */

static pthread_mutex_t pw_init_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Covers both lists, both default names and every pw_phys_device field:
 * test_connect frees and rebuilds them while unix calls may be reading.  It
 * never nests with the loop lock: pipewire_create_stream resolves
 * device_is_sink before taking that lock and hands capture_sink to
 * pipewire_stream_connect. */
static pthread_mutex_t device_lists_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct list g_render_devices = LIST_INIT(g_render_devices);
static struct list g_capture_devices = LIST_INIT(g_capture_devices);
static char g_default_sink[256];
static char g_default_source[256];

static struct list active_periods = LIST_INIT(active_periods); /* loop-lock protected */

/* Safe for TEB-less PW callback threads (no ntdll). */
static void copy_cstr(char *dst, size_t dst_size, const char *src)
{
    size_t i;

    if (!dst_size)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    for (i = 0; i + 1 < dst_size && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* frames = round(period * rate / denom); bytes = frames * frame_size.
 * period/rate/denom are unsigned so callers can pass REFERENCE_TIME (hns)
 * or usec without intermediate int narrowing. */
static BOOL calc_period_bytes(UINT64 period, UINT32 rate, UINT32 denom,
                              UINT32 frame_size, SIZE_T *out_bytes)
{
    UINT64 frames;

    if (!period || !rate || !denom || !frame_size)
        return FALSE;
    if (period > (UINT64_MAX - denom / 2) / rate)
        return FALSE;

    frames = (period * (UINT64)rate + denom / 2) / denom;
    if (!frames || frames > (UINT64)SIZE_MAX / frame_size)
        return FALSE;

    *out_bytes = (SIZE_T)(frames * frame_size);
    return TRUE;
}

static char *wstr_to_str(const WCHAR *wstr)
{
    const int len = wcslen(wstr);
    char *str = malloc(len * 3 + 1);
    if (!str) return NULL;
    ntdll_wcstoumbs(wstr, len + 1, str, len * 3 + 1, FALSE);
    return str;
}

/* Blank names count as absent.  Checked on the WCHAR string, where non-ASCII
 * is never <= ' '. */
static char *app_name_from_wstr(const WCHAR *appname)
{
    const WCHAR *w;

    if (!appname)
        return NULL;
    for (w = appname; *w; w++)
        if (*w > ' ')
            return wstr_to_str(appname);
    return NULL;
}

/* Alerts would be Notification, which WirePlumber restores from one volume and
 * mute shared by every Notification stream of every application. */
static const char *media_role_from_category(AUDIO_STREAM_CATEGORY category)
{
    switch (category)
    {
    case AudioCategory_Communications:
    case AudioCategory_GameChat:
        return "Communication";
    case AudioCategory_GameEffects:
    case AudioCategory_GameMedia:
        return "Game";
    case AudioCategory_Movie:
        return "Movie";
    case AudioCategory_Media:
        return "Music";
    default:
        return NULL;
    }
}

static WCHAR *utf8_to_wstr(const char *s)
{
    size_t len = strlen(s);
    WCHAR *w = malloc((len + 1) * sizeof(WCHAR));
    DWORD n;

    if (!w) return NULL;
    n = ntdll_umbstowcs(s, len, w, len);
    w[n] = '\0';
    return w;
}

#define MAX_DEVICE_NAME_LEN 62

/* Like winepulse get_device_name: some apps (Split/Second with fmodex) crash
 * on endpoint names longer than 62 chars, even on native.  The cap counts
 * UTF-16 units, so it runs on the unix-call thread.  If no candidate fits,
 * keep the long name rather than truncate. */
static WCHAR *utf8_to_wstr_capped(const char *desc, const char *nick, const char *node_name)
{
    const char *chosen = desc ? desc : (nick ? nick : node_name);
    WCHAR *w = utf8_to_wstr(chosen);

    if (w && lstrlenW(w) > MAX_DEVICE_NAME_LEN)
    {
        WCHAR *alt = NULL;

        if (nick && nick[0])
            alt = utf8_to_wstr(nick);
        if (!alt || lstrlenW(alt) > MAX_DEVICE_NAME_LEN)
        {
            const char *tail = node_name ? strrchr(node_name, '.') : NULL;

            free(alt);
            alt = NULL;
            tail = tail ? tail + 1 : node_name;
            if (tail && tail[0])
                alt = utf8_to_wstr(tail);
        }
        if (alt && lstrlenW(alt) <= MAX_DEVICE_NAME_LEN)
        {
            free(w);
            w = alt;
        }
        else
            free(alt);
    }
    return w;
}

/* Unlocalized, like winepulse.  May exceed MAX_DEVICE_NAME_LEN. */
static WCHAR *monitor_name_from(const WCHAR *sink_display)
{
    static const WCHAR monitor_of[] = {'M','o','n','i','t','o','r',' ','o','f',' '};
    size_t pre = ARRAY_SIZE(monitor_of), len = lstrlenW(sink_display);
    WCHAR *out = malloc((pre + len + 1) * sizeof(WCHAR));

    if (!out)
        return NULL;
    memcpy(out, monitor_of, sizeof(monitor_of));
    memcpy(out + pre, sink_display, (len + 1) * sizeof(WCHAR));
    return out;
}

/* Breadcrumb for core dumps and the timer: zero if the callback never ran, else
 * (callback count << 2) | phase, the count moving once per callback.  Stores are
 * relaxed, so it is approximate. */
#define CB_ENTER 1  /* in the callback, buffer not yet validated */
#define CB_BODY  2  /* buffer validated, moving audio */
#define CB_DONE  3  /* buffer queued back, callback returning */
#define CB_MARK(s, ph) \
    __atomic_store_n(&(s)->cb_mark, ((s)->cb_seq << 2) | (ph), __ATOMIC_RELAXED)

/* RT_PROCESS callbacks run without the thread-loop lock. */
static BOOL rt_render;

/* Refuse tight RLIMIT_RTTIME budgets to avoid SIGKILL before the callback yields. */
#define RT_TIME_FLOOR_USEC 20000

/* Either pointer may be NULL.  A failed read reports unlimited rather than
 * refusing RT_PROCESS. */
static void rt_time_limit(UINT64 *soft, UINT64 *hard)
{
    struct rlimit rl;

    if (getrlimit(RLIMIT_RTTIME, &rl) < 0)
        rl.rlim_cur = rl.rlim_max = RLIM_INFINITY;
    if (soft)
        *soft = (UINT64)rl.rlim_cur;
    if (hard)
        *hard = (UINT64)rl.rlim_max;
}

static const char *rt_time_str(char *buf, size_t len, UINT64 usec)
{
    if (usec == (UINT64)RLIM_INFINITY)
        snprintf(buf, len, "unlimited");
    else
        snprintf(buf, len, "%llu us", (unsigned long long)usec);
    return buf;
}

/* Per-run identifier on every dispatch line, also readable from a core by
 * name, so a log and a core can be matched.  Zero means uninitialized. */
static UINT64 dispatch_token;

static struct pipewire_stream *handle_get_stream(stream_handle h)
{
    return (struct pipewire_stream *)(UINT_PTR)h;
}

static UINT spa_format_bytes(enum spa_audio_format f)
{
    switch (f)
    {
    case SPA_AUDIO_FORMAT_U8:
    case SPA_AUDIO_FORMAT_S8:
    case SPA_AUDIO_FORMAT_ULAW:
    case SPA_AUDIO_FORMAT_ALAW:
        return 1;
    case SPA_AUDIO_FORMAT_S16_LE:
        return 2;
    case SPA_AUDIO_FORMAT_S24_LE:
        return 3;
    case SPA_AUDIO_FORMAT_S32_LE:
    case SPA_AUDIO_FORMAT_F32_LE:
        return 4;
    default:
        return 0;
    }
}

static void silence_buffer(enum spa_audio_format format, BYTE *buffer, UINT32 bytes)
{
    int fill = 0;

    /* 0x00 decodes near full-scale negative in mu-law and A-law.  These are
     * each law's smallest magnitude and fixpoints of mult_*_sample(), so volume
     * cannot move them off silence. */
    switch (format)
    {
    case SPA_AUDIO_FORMAT_U8:
        fill = 0x80;
        break;
    case SPA_AUDIO_FORMAT_ULAW:
        fill = 0xff;
        break;
    case SPA_AUDIO_FORMAT_ALAW:
        fill = 0xd5;
        break;
    default:
        break;
    }

    memset(buffer, fill, bytes);
}

/* Take the next slot for the producer: a FREE slot, else evict the oldest
 * FULL one.  A slot the consumer has claimed is never taken.  Runs on the
 * process callback: no allocation, logging or Wine calls. */
static BOOL cap_acquire_slot(struct pipewire_stream *stream)
{
    UINT32 tries;

    for (tries = 0; tries < stream->cap_n_slots; tries++)
    {
        struct cap_slot *slot = &stream->cap_slots[stream->cap_w_slot];
        UINT32 w = __atomic_load_n(&slot->word, __ATOMIC_ACQUIRE);
        UINT32 st = CAP_STATE(w);

        /* Compare the whole word so a slot recycled since the load fails. */
        if ((st == CAP_FREE || st == CAP_FULL) &&
            __atomic_compare_exchange_n(&slot->word, &w, CAP_WORD(CAP_SEQ(w), CAP_FILLING),
                                        FALSE, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
        {
            if (st == CAP_FULL)
            {
                /* Not flagged: the consumer marks the discontinuity on the
                 * packet after the missing sequence. */
                __atomic_add_fetch(&stream->overrun_count, 1, __ATOMIC_RELAXED);
            }
            stream->cap_filling = TRUE;
            stream->cap_w_fill = 0;
            return TRUE;
        }
        /* CAP_FILLING, CAP_INUSE, or the consumer won the race: move on. */
        stream->cap_w_slot = (stream->cap_w_slot + 1) % stream->cap_n_slots;
    }
    return FALSE;
}

static void copy_from_ring(BYTE *dst, const BYTE *ring, SIZE_T ring_size, SIZE_T offs, SIZE_T n)
{
    SIZE_T first = min(n, ring_size - offs);
    memcpy(dst, ring + offs, first);
    if (n > first)
        memcpy(dst + first, ring, n - first);
}

/* spa_json_str_object_find requires newer headers than the supported PipeWire 1.2 API. */
static int parse_json_str_field(const char *json, const char *field, char *dst, size_t maxlen)
{
    struct spa_json it[2];
    char key[64];
    const char *val;
    int len, res;

    spa_json_init(&it[0], json, strlen(json));
    if (spa_json_enter_object(&it[0], &it[1]) <= 0)
        return -1;
    /* Skip oversized keys on SPA versions that distinguish them from malformed JSON. */
    while ((res = spa_json_get_string(&it[1], key, sizeof(key))) != 0)
    {
        if (res < 0 && res != -ENOSPC)
            return -1;
        if (res > 0 && !strcmp(key, field))
            return spa_json_get_string(&it[1], dst, maxlen) > 0 ? 0 : -1;
        if ((len = spa_json_next(&it[1], &val)) <= 0)
            return -1;
        if (spa_json_is_container(val, len) && spa_json_container_len(&it[1], val, len) <= 0)
            return -1;
    }
    return -1;
}

/* SPA channel position -> WASAPI speaker bit */
static UINT spa_position_to_mask_bit(uint32_t pos)
{
    switch (pos)
    {
    case SPA_AUDIO_CHANNEL_MONO:
    case SPA_AUDIO_CHANNEL_FC:   return SPEAKER_FRONT_CENTER;
    case SPA_AUDIO_CHANNEL_FL:   return SPEAKER_FRONT_LEFT;
    case SPA_AUDIO_CHANNEL_FR:   return SPEAKER_FRONT_RIGHT;
    case SPA_AUDIO_CHANNEL_LFE:  return SPEAKER_LOW_FREQUENCY;
    case SPA_AUDIO_CHANNEL_RL:   return SPEAKER_BACK_LEFT;
    case SPA_AUDIO_CHANNEL_RR:   return SPEAKER_BACK_RIGHT;
    case SPA_AUDIO_CHANNEL_FLC:  return SPEAKER_FRONT_LEFT_OF_CENTER;
    case SPA_AUDIO_CHANNEL_FRC:  return SPEAKER_FRONT_RIGHT_OF_CENTER;
    case SPA_AUDIO_CHANNEL_RC:   return SPEAKER_BACK_CENTER;
    case SPA_AUDIO_CHANNEL_SL:   return SPEAKER_SIDE_LEFT;
    case SPA_AUDIO_CHANNEL_SR:   return SPEAKER_SIDE_RIGHT;
    case SPA_AUDIO_CHANNEL_TC:   return SPEAKER_TOP_CENTER;
    case SPA_AUDIO_CHANNEL_TFL:  return SPEAKER_TOP_FRONT_LEFT;
    case SPA_AUDIO_CHANNEL_TFC:  return SPEAKER_TOP_FRONT_CENTER;
    case SPA_AUDIO_CHANNEL_TFR:  return SPEAKER_TOP_FRONT_RIGHT;
    case SPA_AUDIO_CHANNEL_TRL:  return SPEAKER_TOP_BACK_LEFT;
    case SPA_AUDIO_CHANNEL_TRC:  return SPEAKER_TOP_BACK_CENTER;
    case SPA_AUDIO_CHANNEL_TRR:  return SPEAKER_TOP_BACK_RIGHT;
    default:                     return 0;
    }
}

static UINT positions_to_mask(const uint32_t *pos, uint32_t channels)
{
    UINT mask = 0, i;
    for (i = 0; i < channels; i++)
        mask |= spa_position_to_mask_bit(pos[i]);
    return mask;
}

/* WASAPI speaker bit index -> SPA channel position (inverse table) */
static const uint32_t spa_pos_from_wfx[] = {
    SPA_AUDIO_CHANNEL_FL,   /* SPEAKER_FRONT_LEFT */
    SPA_AUDIO_CHANNEL_FR,   /* SPEAKER_FRONT_RIGHT */
    SPA_AUDIO_CHANNEL_FC,   /* SPEAKER_FRONT_CENTER */
    SPA_AUDIO_CHANNEL_LFE,  /* SPEAKER_LOW_FREQUENCY */
    SPA_AUDIO_CHANNEL_RL,   /* SPEAKER_BACK_LEFT */
    SPA_AUDIO_CHANNEL_RR,   /* SPEAKER_BACK_RIGHT */
    SPA_AUDIO_CHANNEL_FLC,  /* SPEAKER_FRONT_LEFT_OF_CENTER */
    SPA_AUDIO_CHANNEL_FRC,  /* SPEAKER_FRONT_RIGHT_OF_CENTER */
    SPA_AUDIO_CHANNEL_RC,   /* SPEAKER_BACK_CENTER */
    SPA_AUDIO_CHANNEL_SL,   /* SPEAKER_SIDE_LEFT */
    SPA_AUDIO_CHANNEL_SR,   /* SPEAKER_SIDE_RIGHT */
    SPA_AUDIO_CHANNEL_TC,   /* SPEAKER_TOP_CENTER */
    SPA_AUDIO_CHANNEL_TFL,  /* SPEAKER_TOP_FRONT_LEFT */
    SPA_AUDIO_CHANNEL_TFC,  /* SPEAKER_TOP_FRONT_CENTER */
    SPA_AUDIO_CHANNEL_TFR,  /* SPEAKER_TOP_FRONT_RIGHT */
    SPA_AUDIO_CHANNEL_TRL,  /* SPEAKER_TOP_BACK_LEFT */
    SPA_AUDIO_CHANNEL_TRC,  /* SPEAKER_TOP_BACK_CENTER */
    SPA_AUDIO_CHANNEL_TRR,  /* SPEAKER_TOP_BACK_RIGHT */
};

static UINT get_channel_mask(unsigned int channels)
{
    switch (channels)
    {
    case 0:  return 0;
    case 1:  return KSAUDIO_SPEAKER_MONO;
    case 2:  return KSAUDIO_SPEAKER_STEREO;
    case 3:  return KSAUDIO_SPEAKER_STEREO | SPEAKER_LOW_FREQUENCY;
    case 4:  return KSAUDIO_SPEAKER_QUAD;
    case 5:  return KSAUDIO_SPEAKER_QUAD | SPEAKER_LOW_FREQUENCY;
    case 6:  return KSAUDIO_SPEAKER_5POINT1;
    case 7:  return KSAUDIO_SPEAKER_5POINT1 | SPEAKER_BACK_CENTER;
    case 8:  return KSAUDIO_SPEAKER_7POINT1_SURROUND;
    }
    FIXME("Unknown speaker configuration: %u\n", channels);
    return 0;
}

static UINT popcount(UINT val)
{
#ifdef HAVE___BUILTIN_POPCOUNT
    return __builtin_popcount(val);
#else
    val -= val >> 1 & 0x55555555;
    val = (val & 0x33333333) + (val >> 2 & 0x33333333);
    return ((val + (val >> 4)) & 0x0f0f0f0f) * 0x01010101 >> 24;
#endif
}

/* find the nearest Windows-reportable channel configuration that is a
 * superset of the given speakers (transplant of pulse convert_channel_map) */
static void convert_channel_map(uint32_t channels, UINT mask, WAVEFORMATEXTENSIBLE *fmt)
{
    if (channels == 1)
    {
        fmt->Format.nChannels = 1;
        fmt->dwChannelMask = mask;
        return;
    }
    if (channels <= 2 && (mask & ~KSAUDIO_SPEAKER_STEREO) == 0)
    {
        fmt->Format.nChannels = 2;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
        return;
    }
    if (channels <= 4 && (mask & ~KSAUDIO_SPEAKER_QUAD) == 0)
    {
        fmt->Format.nChannels = 4;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_QUAD;
        return;
    }
    if (channels <= 4 && (mask & ~KSAUDIO_SPEAKER_SURROUND) == 0)
    {
        fmt->Format.nChannels = 4;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_SURROUND;
        return;
    }
    if (channels <= 6 && (mask & ~KSAUDIO_SPEAKER_5POINT1) == 0)
    {
        fmt->Format.nChannels = 6;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
        return;
    }
    if (channels <= 6 && (mask & ~KSAUDIO_SPEAKER_5POINT1_SURROUND) == 0)
    {
        fmt->Format.nChannels = 6;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1_SURROUND;
        return;
    }
    if (channels <= 8 && (mask & ~KSAUDIO_SPEAKER_7POINT1) == 0)
    {
        fmt->Format.nChannels = 8;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1;
        return;
    }
    if (channels <= 8 && (mask & ~KSAUDIO_SPEAKER_7POINT1_SURROUND) == 0)
    {
        fmt->Format.nChannels = 8;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1_SURROUND;
        return;
    }
    /* A channel with no WASAPI speaker position (AUX on pro-audio profiles) cannot be
     * described, so such a format is refused at Initialize.  The session manager links
     * FL and FR to the sink's first two channels. */
    if (popcount(mask) != channels)
    {
        fmt->Format.nChannels = 2;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
        return;
    }
    fmt->Format.nChannels = channels;
    fmt->dwChannelMask = mask;
}

static void build_format(WAVEFORMATEXTENSIBLE *fmt, uint32_t rate, uint32_t channels, UINT mask)
{
    WAVEFORMATEX *wfx = &fmt->Format;

    wfx->wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx->cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    convert_channel_map(channels, mask, fmt);
    wfx->wBitsPerSample = 32;
    wfx->nSamplesPerSec = rate ? rate : 48000;
    wfx->nBlockAlign = wfx->nChannels * wfx->wBitsPerSample / 8;
    wfx->nAvgBytesPerSec = wfx->nSamplesPerSec * wfx->nBlockAlign;
    fmt->Samples.wValidBitsPerSample = 32;
    fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
}

/* Takes ownership of display, already converted on the unix-call thread, and
 * frees it on failure. */
static struct pw_phys_device *add_device(struct list *list, const char *pw_name, WCHAR *display,
                                         EndpointFormFactor form, uint32_t rate,
                                         uint32_t channels, UINT mask,
                                         const struct node_formats *formats,
                                         REFERENCE_TIME def_period, REFERENCE_TIME min_period)
{
    size_t len = strlen(pw_name);
    struct pw_phys_device *dev;

    if (!display)
        return NULL;
    if (!(dev = malloc(offsetof(struct pw_phys_device, pw_name) + len + 1)))
    {
        free(display);
        return NULL;
    }
    dev->display = display;
    dev->form = form;
    build_format(&dev->fmt, rate, channels, mask);
    dev->channel_mask = dev->fmt.dwChannelMask;
    dev->formats = *formats;
    dev->formats.channels = channels;
    dev->formats.mask = popcount(mask) == channels ? mask : 0;
    dev->def_period = def_period;
    dev->min_period = min_period;
    memcpy(dev->pw_name, pw_name, len + 1);
    list_add_tail(list, &dev->entry);
    TRACE("%s (%s) channels=%u mask=%#x\n", debugstr_w(dev->display), pw_name,
          dev->fmt.Format.nChannels, dev->channel_mask);
    TRACE("node channels=%u mask=%#x pcm_bits=%u float=%d rates=%u-%u (%u listed)\n",
          dev->formats.channels, dev->formats.mask, dev->formats.pcm_bits, dev->formats.ieee_float,
          dev->formats.min_rate, dev->formats.max_rate, dev->formats.n_rates);
    return dev;
}

/* Callers hold device_lists_mutex, except process detach at exit, where a
 * killed thread may still hold it. */
static void free_device_lists(void)
{
    static struct list *const lists[] = { &g_render_devices, &g_capture_devices, NULL };
    struct list *const *list = lists;
    struct pw_phys_device *dev, *next;

    do {
        LIST_FOR_EACH_ENTRY_SAFE(dev, next, *list, struct pw_phys_device, entry)
        {
            list_remove(&dev->entry);
            free(dev->display);
            free(dev);
        }
    } while (*(++list));
}

/* True when dir holds a SPA support plugin of this process's architecture. */
static BOOL spa_plugin_dir_usable(const char *dir)
{
    char path[PATH_MAX + 64];
    unsigned char ident[EI_CLASS + 1];
    int fd, n;

    snprintf(path, sizeof(path), "%s/support/libspa-support.so", dir);
    /* O_CLOEXEC: application threads may already be fork+exec'ing.
     * O_NONBLOCK: the path comes from the environment, and a FIFO would block
     * the first mmdevapi unix call forever. */
    if ((fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
        return FALSE;
    n = read(fd, ident, sizeof(ident));
    close(fd);
    if (n != (int)sizeof(ident) || memcmp(ident, ELFMAG, SELFMAG))
        return FALSE;
    return ident[EI_CLASS] == (sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32);
}

/* In containers (Steam pressure-vessel) libpipewire comes from the host and
 * its compiled-in SPA plugin path does not exist, so pw_loop_new() fails with
 * "can't make support.system handle".  Derive the path from the loaded
 * library, whose libdir holds plugins of its architecture.  An inherited
 * SPA_PLUGIN_DIR may come from a parent of another architecture.
 *
 * setenv/unsetenv race a concurrent getenv on an application thread, formally
 * UB but memory-safe on glibc.  libpipewire only reads these through getenv. */
static void pipewire_set_plugin_dirs(void)
{
    Dl_info info;
    char libdir[PATH_MAX], path[PATH_MAX + 64], *sep;
    const char *existing = getenv("SPA_PLUGIN_DIR");

    if (existing)
    {
        if (spa_plugin_dir_usable(existing))
        {
            TRACE("keeping SPA_PLUGIN_DIR %s\n", existing);
            return;
        }
        WARN("inherited SPA_PLUGIN_DIR %s is not loadable by this process; re-deriving\n",
             existing);
        unsetenv("SPA_PLUGIN_DIR");
        unsetenv("PIPEWIRE_MODULE_DIR");
    }

    if (!dladdr((void *)pw_init, &info) || !info.dli_fname)
    {
        WARN("cannot locate the loaded libpipewire; leaving SPA_PLUGIN_DIR unset\n");
        return;
    }
    if (!realpath(info.dli_fname, libdir))
    {
        WARN("cannot resolve libpipewire path %s; leaving SPA_PLUGIN_DIR unset\n", info.dli_fname);
        return;
    }
    if (!(sep = strrchr(libdir, '/')))
        return;
    *sep = 0;

    snprintf(path, sizeof(path), "%s/spa-0.2/support/libspa-support.so", libdir);
    if (access(path, F_OK))
    {
        WARN("no SPA support plugin at %s; leaving SPA_PLUGIN_DIR unset\n", path);
        return;
    }

    snprintf(path, sizeof(path), "%s/spa-0.2", libdir);
    setenv("SPA_PLUGIN_DIR", path, 1);
    snprintf(path, sizeof(path), "%s/pipewire-0.3", libdir);
    /* Overwrite: without a usable inherited SPA_PLUGIN_DIR, an inherited
     * module dir is unverified, and both must come from the same libdir. */
    if (!access(path, F_OK))
        setenv("PIPEWIRE_MODULE_DIR", path, 1);
    TRACE("derived SPA plugin dir from %s\n", libdir);
}

static NTSTATUS pipewire_process_attach(void *args)
{
    const char *rt = getenv("WINEPIPEWIRE_RT");
    struct timespec ts;
    UINT64 rnd = 0;

    pipewire_set_plugin_dirs();
    pw_init(NULL, NULL);
    TRACE("PipeWire %s, header %s\n", pw_get_library_version(), pw_get_headers_version());

    /* process_attach is the first unix call, so the token exists before any
     * stream connects. */
    if (getrandom(&rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd))
        rnd = 0;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    dispatch_token = rnd ^ ((UINT64)(getpid() & 0xffff) << 48) ^
                     ((((UINT64)ts.tv_sec * 1000000000 + ts.tv_nsec)) & 0xffffffffffffull);
    if (!dispatch_token)
        dispatch_token = 1;

    rt_render = !(rt && !strcmp(rt, "0"));
    TRACE("realtime render dispatch %s (WINEPIPEWIRE_RT=%s), session=%016llx\n",
          rt_render ? "on" : "off", rt ? rt : "unset", (unsigned long long)dispatch_token);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_process_detach(void *args)
{
    /* May run at process exit with the pw_thread_loop still running, since
     * termination does not stop that raw pthread and main_loop_stop is
     * skipped.  Take no loop lock (a killed thread may hold it) and skip
     * pw_deinit(), which would unload modules under the live loop thread. */
    free_device_lists();
    return STATUS_SUCCESS;
}

static void disconnect_bump(void);

/* PipeWire loop thread or loop lock held: atomics and a broadcast only. */
static void stream_mark_disconnected(struct pipewire_stream *stream,
                                     AudioSessionDisconnectReason reason)
{
    UINT32 none = 0;

    if (__atomic_compare_exchange_n(&stream->disconnect, &none, reason + 1, FALSE,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        disconnect_bump();
}

/* PipeWire loop thread or loop lock held. */
static void streams_mark_disconnected(AudioSessionDisconnectReason reason)
{
    struct pipewire_stream *stream;

    LIST_FOR_EACH_ENTRY(stream, &g_streams, struct pipewire_stream, entry)
        stream_mark_disconnected(stream, reason);
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    /* Runs on the PipeWire loop thread: pw API only, no ntdll/Wine calls. */
    if (id == PW_ID_CORE)
    {
        if (res == -EPIPE)
        {
            core_dead = TRUE;
            streams_mark_disconnected(DisconnectReasonServerShutdown);
        }
        else
            core_error = TRUE;
        core_last_res = res;
        copy_cstr(core_last_message, sizeof(core_last_message), message);
        core_error_logged = FALSE;
        if (pw_loop_global)
            pw_thread_loop_signal(pw_loop_global, false);
    }
}

static void on_core_done(void *data, uint32_t id, int seq)
{
    if (id == PW_ID_CORE && seq == core_sync_seq)
    {
        core_synced = TRUE;
        pw_thread_loop_signal(pw_loop_global, false);
    }
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_core_done,
    .error = on_core_error,
};

/* Called with the loop lock held.  The server also reports errors on the core
 * for single messages over a live connection, such as "unknown resource" when
 * a stream is released after the session manager destroyed its node.  Only a
 * connection that stops answering is dead. */
static BOOL core_answers(void)
{
    int seq = pw_core_sync(pw_core_global, PW_ID_CORE, core_sync_seq);

    if (seq < 0)
        return FALSE;
    core_sync_seq = seq;
    core_synced = FALSE;
    while (!core_synced && !core_dead)
    {
        if (pw_thread_loop_timed_wait(pw_loop_global, 2))
            return FALSE;
    }
    return core_synced;
}

/* Called with the loop lock held. */
static HRESULT pipewire_connect(const WCHAR *appname)
{
    struct pw_properties *props = NULL;
    char *app;

    if (pw_core_global && core_error && !core_dead)
    {
        if (core_answers())
        {
            WARN("core error (res %d: %s), connection still up.\n",
                 core_last_res, debugstr_a(core_last_message[0] ? core_last_message : NULL));
            core_error = FALSE;
            core_last_res = 0;
            core_last_message[0] = '\0';
        }
        else
            core_dead = TRUE;
    }
    if (pw_core_global && !core_dead)
        return S_OK;

    if (pw_core_global)
    {
        /* Invalidate streams on the dead core so a fresh one can serve new
         * clients.  Apps recover by creating a replacement IAudioClient and
         * releasing the old one (standard device-lost order). */
        if (!list_empty(&g_streams))
        {
            struct pipewire_stream *stream;
            unsigned int n = 0;

            LIST_FOR_EACH_ENTRY(stream, &g_streams, struct pipewire_stream, entry)
                n++;
            if (!core_error_logged)
            {
                WARN("core dead (res %d: %s): invalidating %u live stream(s) and reconnecting.\n",
                     core_last_res, debugstr_a(core_last_message[0] ? core_last_message : NULL),
                     n);
                core_error_logged = TRUE;
            }
            LIST_FOR_EACH_ENTRY(stream, &g_streams, struct pipewire_stream, entry)
            {
                stream_mark_disconnected(stream, DisconnectReasonServerShutdown);
                if (!stream->pw)
                    continue;
                spa_hook_remove(&stream->stream_listener);
                pw_stream_destroy(stream->pw);
                stream->pw = NULL;
                copy_cstr(stream->last_error, sizeof(stream->last_error), "core connection lost");
                stream->pending_error = TRUE;
            }
        }
        else if (!core_error_logged && core_dead)
        {
            WARN("reconnecting after core error (res %d: %s).\n",
                 core_last_res, debugstr_a(core_last_message[0] ? core_last_message : NULL));
            core_error_logged = TRUE;
        }

        if (core_listener_added)
        {
            spa_hook_remove(&core_listener);
            core_listener_added = FALSE;
        }
        pw_core_disconnect(pw_core_global);
        pw_core_global = NULL;
    }
    core_dead = FALSE;
    core_error = FALSE;
    core_last_res = 0;
    core_last_message[0] = '\0';
    core_error_logged = FALSE;

    if ((app = app_name_from_wstr(appname)))
    {
        props = pw_properties_new(PW_KEY_APP_NAME, app, NULL);
        free(app);
    }
    if (!(pw_core_global = pw_context_connect(pw_ctx, props, 0)))
    {
        WARN("pw_context_connect failed\n");
        return AUDCLNT_E_SERVICE_NOT_RUNNING;
    }
    pw_core_add_listener(pw_core_global, &core_listener, &core_events, NULL);
    core_listener_added = TRUE;
    return S_OK;
}

static NTSTATUS pipewire_main_loop_start(void *args)
{
    sigset_t sigset, old;

    /* A thread terminated inside dlopen() keeps the loader lock and exit() never returns. */
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGQUIT);
    pthread_sigmask(SIG_BLOCK, &sigset, &old);

    pthread_mutex_lock(&pw_init_mutex);
    if (pw_loop_global)
        goto out;

    if (!(pw_loop_global = pw_thread_loop_new("winepipewire", NULL)))
    {
        ERR("pw_thread_loop_new failed; SPA plugins may be missing "
            "(set SPA_PLUGIN_DIR to the directory containing spa-0.2).\n");
        goto out;
    }
    if (!(pw_ctx = pw_context_new(pw_thread_loop_get_loop(pw_loop_global), NULL, 0)))
    {
        ERR("pw_context_new failed\n");
        pw_thread_loop_destroy(pw_loop_global);
        pw_loop_global = NULL;
        goto out;
    }
    if (pw_thread_loop_start(pw_loop_global) < 0)
    {
        ERR("pw_thread_loop_start failed\n");
        pw_context_destroy(pw_ctx);
        pw_ctx = NULL;
        pw_thread_loop_destroy(pw_loop_global);
        pw_loop_global = NULL;
    }

out:
    pthread_mutex_unlock(&pw_init_mutex);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return STATUS_SUCCESS;
}

/* Endpoint watcher.  The callbacks run on the pw_loop_global thread with the
 * loop lock held: libc, spa and pw only, never ntdll/Wine (no TRACE), and no
 * mutex, so a suspended waiter can never stall the loop that streams share.
 * They publish through atomics and a broadcast.  A wakeup lost between the
 * waiter's check and its wait costs one WATCH_SLICE_NS slice. */
#define WATCH_MAX_NODES 256
#define WATCH_QUIET_NS  (100 * 1000000ull)
#define WATCH_CAP_NS    (2000 * 1000000ull)
#define WATCH_SLICE_NS  (1000 * 1000000ull)

static pthread_mutex_t watch_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t watch_cond;
static pthread_once_t watch_cond_once = PTHREAD_ONCE_INIT;
static UINT64 watch_generation;     /* atomic */
static UINT64 watch_last_event_ns;  /* atomic */
static int watch_quit;              /* atomic */
static int watch_dead;              /* atomic */
static int watch_cond_ready;        /* atomic */
static UINT64 disconnect_generation; /* atomic */

/* Loop lock protected. */
static struct pw_core *watch_core;
static struct pw_registry *watch_registry;
static struct spa_hook watch_core_listener, watch_registry_listener;
static uint32_t watch_node_ids[WATCH_MAX_NODES];
static unsigned int watch_node_count;
static BOOL watch_overflow, watch_ready;
static int watch_sync_seq;
static struct pw_metadata *watch_meta;
static struct spa_hook watch_meta_listener;
static uint32_t watch_meta_id = SPA_ID_INVALID;

static UINT64 monotonic_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (UINT64)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void watch_bump(void)
{
    __atomic_store_n(&watch_last_event_ns, monotonic_ns(), __ATOMIC_RELEASE);
    __atomic_add_fetch(&watch_generation, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&watch_cond);
}

/* The loop thread may get here before watch_start has initialized the cond.
 * Nobody can be waiting on it then. */
static void disconnect_bump(void)
{
    __atomic_add_fetch(&disconnect_generation, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&watch_cond_ready, __ATOMIC_ACQUIRE))
        pthread_cond_broadcast(&watch_cond);
}

static int on_watch_meta_property(void *data, uint32_t subject, const char *key,
                                  const char *type, const char *value)
{
    if (subject != PW_ID_CORE || !watch_ready)
        return 0;
    if (!key || !strcmp(key, "default.audio.sink") || !strcmp(key, "default.audio.source"))
        watch_bump();
    return 0;
}

static const struct pw_metadata_events watch_meta_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_watch_meta_property,
};

static void watch_meta_release(void)
{
    if (!watch_meta)
        return;
    spa_hook_remove(&watch_meta_listener);
    pw_proxy_destroy((struct pw_proxy *)watch_meta);
    watch_meta = NULL;
    watch_meta_id = SPA_ID_INVALID;
}

static void watch_meta_bind(uint32_t id)
{
    if (!(watch_meta = pw_registry_bind(watch_registry, id, PW_TYPE_INTERFACE_Metadata,
                                        PW_VERSION_METADATA, 0)))
        return;
    watch_meta_id = id;
    pw_metadata_add_listener(watch_meta, &watch_meta_listener, &watch_meta_events, NULL);
}

static BOOL node_data_flow(const char *media_class, EDataFlow *flow)
{
    if (!media_class)
        return FALSE;
    if (!strcmp(media_class, "Audio/Sink"))
        *flow = eRender;
    else if (!strcmp(media_class, "Audio/Source") ||
             !strcmp(media_class, "Audio/Source/Virtual"))
        *flow = eCapture;
    else
        return FALSE;
    return TRUE;
}

static void on_watch_global(void *data, uint32_t id, uint32_t permissions, const char *type,
                            uint32_t version, const struct spa_dict *props)
{
    EDataFlow flow;

    if (!type || !props)
        return;
    if (!strcmp(type, PW_TYPE_INTERFACE_Metadata))
    {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);

        if (!watch_meta && name && !strcmp(name, "default"))
            watch_meta_bind(id);
        return;
    }
    if (strcmp(type, PW_TYPE_INTERFACE_Node))
        return;
    if (!node_data_flow(spa_dict_lookup(props, PW_KEY_MEDIA_CLASS), &flow))
        return;
    if (watch_node_count < WATCH_MAX_NODES)
        watch_node_ids[watch_node_count++] = id;
    else
        watch_overflow = TRUE;
    if (watch_ready)
        watch_bump();
}

static void on_watch_global_remove(void *data, uint32_t id)
{
    unsigned int i;

    if (id == watch_meta_id)
    {
        watch_meta_release();
        return;
    }

    for (i = 0; i < watch_node_count; i++)
        if (watch_node_ids[i] == id)
            break;
    if (i < watch_node_count)
        watch_node_ids[i] = watch_node_ids[--watch_node_count];
    else if (!watch_overflow)
        return;
    if (watch_ready)
        watch_bump();
}

static const struct pw_registry_events watch_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_watch_global,
    .global_remove = on_watch_global_remove,
};

/* The first done ends the initial burst.  It also counts as a change, so the
 * first wait after a (re)start refreshes a cache that may predate it. */
static void on_watch_core_done(void *data, uint32_t id, int seq)
{
    if (id != PW_ID_CORE || seq != watch_sync_seq || watch_ready)
        return;
    watch_ready = TRUE;
    watch_bump();
}

static void on_watch_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    if (id != PW_ID_CORE)
        return;
    /* The daemon is gone: the stream core may report it later in this loop pass. */
    if (res == -EPIPE)
        streams_mark_disconnected(DisconnectReasonServerShutdown);
    __atomic_store_n(&watch_dead, TRUE, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&watch_cond);
}

static const struct pw_core_events watch_core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_watch_core_done,
    .error = on_watch_core_error,
};

/* Called with the loop lock held. */
static void watch_teardown(void)
{
    watch_meta_release();
    if (watch_registry)
    {
        spa_hook_remove(&watch_registry_listener);
        pw_proxy_destroy((struct pw_proxy *)watch_registry);
        watch_registry = NULL;
    }
    if (watch_core)
    {
        spa_hook_remove(&watch_core_listener);
        pw_core_disconnect(watch_core);
        watch_core = NULL;
    }
    watch_node_count = 0;
    watch_overflow = watch_ready = FALSE;
    __atomic_store_n(&watch_dead, FALSE, __ATOMIC_RELEASE);
}

static void watch_cond_init(void)
{
    pthread_condattr_t attr;

    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&watch_cond, &attr);
    pthread_condattr_destroy(&attr);
    __atomic_store_n(&watch_cond_ready, TRUE, __ATOMIC_RELEASE);
}

static NTSTATUS pipewire_main_loop_stop(void *args)
{
    pthread_mutex_lock(&pw_init_mutex);
    if (pw_loop_global)
    {
        pw_thread_loop_lock(pw_loop_global);
        watch_teardown();
        __atomic_store_n(&watch_quit, TRUE, __ATOMIC_RELEASE);
        pthread_once(&watch_cond_once, watch_cond_init);
        pthread_cond_broadcast(&watch_cond);
        if (pw_core_global)
        {
            if (core_listener_added)
            {
                spa_hook_remove(&core_listener);
                core_listener_added = FALSE;
            }
            pw_core_disconnect(pw_core_global);
            pw_core_global = NULL;
        }
        pw_thread_loop_unlock(pw_loop_global);
        pw_thread_loop_stop(pw_loop_global);
        if (pw_ctx)
        {
            pw_context_destroy(pw_ctx);
            pw_ctx = NULL;
        }
        pw_thread_loop_destroy(pw_loop_global);
        pw_loop_global = NULL;
    }
    /* Inside the mutex: a concurrent main_loop_start would otherwise be in
     * pw_thread_loop_new/pw_context_new while this unloads the SPA plugins. */
    pw_deinit();
    pthread_mutex_unlock(&pw_init_mutex);
    return STATUS_SUCCESS;
}

/* The probe callbacks below run on the probe loop's own thread: libc, spa and
 * pw only, never ntdll/Wine (no TRACE).  Strings stay UTF-8 until the
 * unix-call thread converts them. */

enum probe_form
{
    PROBE_FORM_NONE = 0,
    PROBE_FORM_HEADPHONE,
    PROBE_FORM_HEADSET,
    PROBE_FORM_HANDSET,
};

enum probe_profile
{
    PROBE_PROFILE_OTHER = 0,
    PROBE_PROFILE_BT_HEADSET,  /* HSP/HFP */
    PROBE_PROFILE_BT_OTHER,
    PROBE_PROFILE_HDMI,
    PROBE_PROFILE_IEC958,
};

struct probe_node
{
    struct list entry;
    uint32_t id;
    EDataFlow flow;
    char *node_name;
    char *display;         /* raw UTF-8 description candidate (probe thread) */
    char *nick;
    struct pw_node *proxy;
    struct spa_hook listener;
    uint32_t channels;
    uint32_t position[SPA_AUDIO_MAX_CHANNELS];
    int have_format;
    struct node_formats formats;
    uint32_t device_id;    /* parent device.id, or SPA_ID_INVALID */
    enum pw_device_bus bus;
    enum probe_form form;
    enum probe_profile profile;
};

/* Vendor/product ids live on the Device object, not the node.  Registry
 * globals omit them, so the probe binds each device and reads them from its
 * info event. */
struct probe_device
{
    struct list entry;
    uint32_t id;
    enum pw_device_bus bus;
    enum probe_form form;
    UINT16 vendor_id, product_id;
    char *sysfs_path;
    struct pw_device *proxy;
    struct spa_hook listener;
    BOOL listener_added;
};

/* Any local client can register globals, and each costs allocations of
 * daemon-supplied strings, so bound the list. */
#define PROBE_MAX_GLOBALS 512

struct probe
{
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_listener;
    struct spa_hook registry_listener;
    int sync_seq;
    struct list nodes;
    struct list devices;
    unsigned int n_nodes, n_devices;
    struct pw_metadata *meta_default;
    struct pw_metadata *meta_settings;
    struct spa_hook meta_default_listener;
    struct spa_hook meta_settings_listener;
    char default_sink[256];
    char default_source[256];
    uint32_t clock_rate;
    uint32_t min_quantum;
    uint32_t force_quantum; /* clock.force-quantum pins the graph: floor and ceiling */
    BOOL core_error;
    BOOL done;             /* the core acknowledged sync_seq */
    BOOL timed_out;
    BOOL truncated;        /* a global was dropped by PROBE_MAX_GLOBALS */
};

static const uint32_t *get_prop_values(const struct spa_pod *param, uint32_t key, uint32_t type,
                                       uint32_t *count, uint32_t *choice)
{
    const struct spa_pod_prop *prop;
    const struct spa_pod *pod;

    if (!(prop = spa_pod_find_prop(param, NULL, key)))
        return NULL;
    pod = spa_pod_get_values(&prop->value, count, choice);
    if (pod->type != type || pod->size != sizeof(uint32_t))
        return NULL;
    return SPA_POD_BODY_CONST(pod);
}

static void parse_node_formats(const struct spa_pod *param, struct node_formats *formats)
{
    const uint32_t *values;
    uint32_t i, count, choice;

    *formats = any_formats;
    if ((values = get_prop_values(param, SPA_FORMAT_AUDIO_format, SPA_TYPE_Id, &count, &choice)))
    {
        UINT pcm_bits = 0, float_bits = 0;
        BOOL dsp = FALSE;

        for (i = 0; i < count; i++)
        {
            switch (values[i])
            {
            case SPA_AUDIO_FORMAT_S8: case SPA_AUDIO_FORMAT_S8P:
            case SPA_AUDIO_FORMAT_U8: case SPA_AUDIO_FORMAT_U8P:
                pcm_bits = max(pcm_bits, 8);
                break;
            case SPA_AUDIO_FORMAT_S16_LE: case SPA_AUDIO_FORMAT_S16_BE: case SPA_AUDIO_FORMAT_S16P:
                pcm_bits = max(pcm_bits, 16);
                break;
            case SPA_AUDIO_FORMAT_S24_LE: case SPA_AUDIO_FORMAT_S24_BE: case SPA_AUDIO_FORMAT_S24P:
            case SPA_AUDIO_FORMAT_S24_32_LE: case SPA_AUDIO_FORMAT_S24_32_BE:
            case SPA_AUDIO_FORMAT_S24_32P:
                pcm_bits = max(pcm_bits, 24);
                break;
            case SPA_AUDIO_FORMAT_S32_LE: case SPA_AUDIO_FORMAT_S32_BE: case SPA_AUDIO_FORMAT_S32P:
                pcm_bits = 32;
                break;
            case SPA_AUDIO_FORMAT_F32P:
                dsp = TRUE;
                /* fall through */
            case SPA_AUDIO_FORMAT_F32_LE: case SPA_AUDIO_FORMAT_F32_BE:
                float_bits = max(float_bits, 24);
                break;
            case SPA_AUDIO_FORMAT_F64_LE: case SPA_AUDIO_FORMAT_F64_BE: case SPA_AUDIO_FORMAT_F64P:
                float_bits = 32;
                break;
            }
        }
        /* Only the graph's own format means a virtual node.  Its configured rate limits nothing. */
        if (dsp && !pcm_bits)
            return;
        formats->pcm_bits = max(pcm_bits, float_bits);
        formats->ieee_float = float_bits != 0;
    }
    if ((values = get_prop_values(param, SPA_FORMAT_AUDIO_rate, SPA_TYPE_Int, &count, &choice)))
    {
        if ((choice == SPA_CHOICE_Range || choice == SPA_CHOICE_Step) && count >= 3)
        {
            formats->min_rate = values[1];
            formats->max_rate = values[2];
        }
        else
        {
            formats->n_rates = min(count, ARRAY_SIZE(formats->rates));
            memcpy(formats->rates, values, formats->n_rates * sizeof(*values));
        }
    }
}

static void on_probe_node_param(void *data, int seq, uint32_t id, uint32_t index,
                                uint32_t next, const struct spa_pod *param)
{
    struct probe_node *pn = data;
    struct spa_audio_info_raw info;
    uint32_t type, subtype;

    if (!param || id != SPA_PARAM_EnumFormat)
        return;
    if (spa_format_parse(param, &type, &subtype) < 0 || subtype != SPA_MEDIA_SUBTYPE_raw)
        return;
    spa_zero(info);
    if (spa_format_audio_raw_parse(param, &info) < 0)
        return;
    if (info.channels < 1 || info.channels > SPA_AUDIO_MAX_CHANNELS)
        return;
    /* Keep the configuration with the most channels: best surround coverage. */
    if (!pn->have_format || info.channels > pn->channels)
    {
        pn->channels = info.channels;
        memcpy(pn->position, info.position, sizeof(info.position));
        parse_node_formats(param, &pn->formats);
        pn->have_format = 1;
    }
}

static enum probe_form parse_form_factor(const char *form)
{
    if (!form)
        return PROBE_FORM_NONE;
    if (!strcmp(form, "headphone"))
        return PROBE_FORM_HEADPHONE;
    if (!strcmp(form, "headset") || !strcmp(form, "hands-free"))
        return PROBE_FORM_HEADSET;
    if (!strcmp(form, "handset"))
        return PROBE_FORM_HANDSET;
    return PROBE_FORM_NONE;
}

static enum probe_profile parse_profile(const struct spa_dict *props)
{
    const char *bt = spa_dict_lookup(props, "api.bluez5.profile");
    const char *profile = spa_dict_lookup(props, "device.profile.name");

    if (bt && !strcmp(bt, "headset-head-unit"))
        return PROBE_PROFILE_BT_HEADSET;
    if (bt)
        return PROBE_PROFILE_BT_OTHER;
    if (profile && !strncmp(profile, "hdmi-", 5))
        return PROBE_PROFILE_HDMI;
    if (profile && !strncmp(profile, "iec958-", 7))
        return PROBE_PROFILE_IEC958;
    return PROBE_PROFILE_OTHER;
}

/* Registry globals carry neither the profile nor the form factor. */
static void on_probe_node_info(void *data, const struct pw_node_info *info)
{
    struct probe_node *pn = data;

    if (!info || !info->props)
        return;
    pn->form = parse_form_factor(spa_dict_lookup(info->props, PW_KEY_DEVICE_FORM_FACTOR));
    pn->profile = parse_profile(info->props);
}

static const struct pw_node_events probe_node_events = {
    PW_VERSION_NODE_EVENTS,
    .info = on_probe_node_info,
    .param = on_probe_node_param,
};

static int on_probe_metadata_property(void *data, uint32_t subject, const char *key,
                                      const char *type, const char *value)
{
    struct probe *p = data;
    char *dst;
    size_t dst_size;

    if (!key)
        return 0;
    if (!strcmp(key, "default.audio.sink"))
    {
        dst = p->default_sink;
        dst_size = sizeof(p->default_sink);
    }
    else if (!strcmp(key, "default.audio.source"))
    {
        dst = p->default_source;
        dst_size = sizeof(p->default_source);
    }
    else
        return 0;
    /* A cleared default arrives as a NULL value, and a malformed one must
     * not leave the previous name standing either. */
    if (!value || parse_json_str_field(value, "name", dst, dst_size) < 0)
        dst[0] = '\0';
    return 0;
}

static const struct pw_metadata_events probe_metadata_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_probe_metadata_property,
};

/* Accept only a fully consumed number in range.  Bare strtoul takes "abc" as
 * 0 and handles overflow differently in the 32-bit and 64-bit builds. */
static BOOL parse_u32(const char *value, int base, uint32_t lo, uint32_t hi, uint32_t *out)
{
    unsigned long v;
    char *end;

    if (!value)
        return FALSE;
    errno = 0;
    v = strtoul(value, &end, base);
    if (errno || end == value || *end || v < lo || v > hi)
        return FALSE;
    *out = (uint32_t)v;
    return TRUE;
}

static int on_probe_settings_property(void *data, uint32_t subject, const char *key,
                                      const char *type, const char *value)
{
    struct probe *p = data;
    uint32_t v;

    if (!key || !value)
        return 0;
    if (!strcmp(key, "clock.force-rate"))
    {
        if (parse_u32(value, 10, PW_MIN_CLOCK_RATE, PW_MAX_RATE, &v))
            p->clock_rate = v;
    }
    else if (!strcmp(key, "clock.rate") && !p->clock_rate)
    {
        if (parse_u32(value, 10, PW_MIN_CLOCK_RATE, PW_MAX_RATE, &v))
            p->clock_rate = v;
    }
    else if (!strcmp(key, "clock.force-quantum"))
    {
        if (parse_u32(value, 10, 1, PW_MAX_QUANTUM, &v))
            p->force_quantum = v;
    }
    else if (!strcmp(key, "clock.min-quantum"))
    {
        if (parse_u32(value, 10, 1, PW_MAX_QUANTUM, &v))
            p->min_quantum = v;
    }
    return 0;
}

static const struct pw_metadata_events probe_settings_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_probe_settings_property,
};

static enum pw_device_bus parse_device_bus(const char *bus)
{
    if (!bus)
        return PW_BUS_OTHER;
    if (!strcmp(bus, "pci"))
        return PW_BUS_PCI;
    if (!strcmp(bus, "usb"))
        return PW_BUS_USB;
    return PW_BUS_OTHER;
}

/* Vendor/product ids arrive as 0x-prefixed hex strings. */
static void on_probe_device_info(void *data, const struct pw_device_info *info)
{
    struct probe_device *pd = data;
    const char *sysfs_path;
    uint32_t v;

    if (!info || !info->props)
        return;
    pd->bus = parse_device_bus(spa_dict_lookup(info->props, PW_KEY_DEVICE_BUS));
    pd->vendor_id = parse_u32(spa_dict_lookup(info->props, PW_KEY_DEVICE_VENDOR_ID),
                              16, 0, 0xffff, &v) ? (UINT16)v : 0;
    pd->product_id = parse_u32(spa_dict_lookup(info->props, PW_KEY_DEVICE_PRODUCT_ID),
                               16, 0, 0xffff, &v) ? (UINT16)v : 0;
    /* strdup is libc and legal here.  info repeats, so keep the first path. */
    if (!pd->sysfs_path && (sysfs_path = spa_dict_lookup(info->props, PW_KEY_DEVICE_SYSFS_PATH)))
        pd->sysfs_path = strdup(sysfs_path);
    pd->form = parse_form_factor(spa_dict_lookup(info->props, PW_KEY_DEVICE_FORM_FACTOR));
}

static const struct pw_device_events probe_device_events = {
    PW_VERSION_DEVICE_EVENTS,
    .info = on_probe_device_info,
};

static void on_probe_registry_global(void *data, uint32_t id, uint32_t permissions,
                                      const char *type, uint32_t version,
                                      const struct spa_dict *props)
{
    struct probe *p = data;

    if (!type || !props)
        return;

    if (!strcmp(type, PW_TYPE_INTERFACE_Node))
    {
        const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);
        const char *dev_id = spa_dict_lookup(props, PW_KEY_DEVICE_ID);
        struct probe_node *pn, *dup;
        EDataFlow flow;

        /* An empty node.name would alias the synthetic default endpoint.
         * winepulse rejects it too. */
        if (!node_data_flow(media_class, &flow) || !node_name || !node_name[0])
            return;

        /* Per direction: find_device searches the matching list first, so a
         * sink and a source may share a name, but a second node of the same
         * direction would never be reached.  A source named like a sink's
         * synthesized monitor is not caught here. */
        LIST_FOR_EACH_ENTRY(dup, &p->nodes, struct probe_node, entry)
            if (dup->flow == flow && !strcmp(dup->node_name, node_name))
                return;

        if (p->n_nodes >= PROBE_MAX_GLOBALS)
        {
            p->truncated = TRUE;
            return;
        }
        if (!(pn = calloc(1, sizeof(*pn))))
            return;
        pn->id = id;
        pn->flow = flow;
        /* SPA_ID_INVALID is the "no parent device" sentinel, so it must not
         * also be what an unparsable id decays to. */
        if (!parse_u32(dev_id, 10, 0, SPA_ID_INVALID - 1, &pn->device_id))
            pn->device_id = SPA_ID_INVALID;
        pn->bus = parse_device_bus(spa_dict_lookup(props, PW_KEY_DEVICE_BUS));
        /* The name cap needs UTF-16, so utf8_to_wstr_capped applies it later. */
        pn->node_name = strdup(node_name);
        pn->display = strdup(desc ? desc : (nick ? nick : node_name));
        pn->nick = nick ? strdup(nick) : NULL;
        if (!pn->node_name || !pn->display)
        {
            free(pn->node_name);
            free(pn->display);
            free(pn->nick);
            free(pn);
            return;
        }
        list_add_tail(&p->nodes, &pn->entry);
        p->n_nodes++;

        /* EnumFormat carries the real channel layout.  The params arrive
         * during the sync round-trips. */
        pn->proxy = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
        if (pn->proxy)
        {
            pw_node_add_listener(pn->proxy, &pn->listener, &probe_node_events, pn);
            pw_node_enum_params(pn->proxy, 0, SPA_PARAM_EnumFormat, 0, UINT32_MAX, NULL);
        }
    }
    else if (!strcmp(type, PW_TYPE_INTERFACE_Device))
    {
        struct probe_device *pd;

        /* Failed bind keeps PW_BUS_OTHER and zero ids.  The path falls back
         * to ROOT\MEDIA. */
        if (p->n_devices >= PROBE_MAX_GLOBALS)
        {
            p->truncated = TRUE;
            return;
        }
        if (!(pd = calloc(1, sizeof(*pd))))
            return;
        pd->id = id;
        pd->bus = PW_BUS_OTHER;
        list_add_tail(&p->devices, &pd->entry);
        p->n_devices++;

        pd->proxy = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Device,
                                     PW_VERSION_DEVICE, 0);
        if (pd->proxy)
        {
            pw_device_add_listener(pd->proxy, &pd->listener, &probe_device_events, pd);
            pd->listener_added = TRUE;
        }
    }
    else if (!strcmp(type, PW_TYPE_INTERFACE_Metadata))
    {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (!name)
            return;
        if (!strcmp(name, "default") && !p->meta_default)
        {
            p->meta_default = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Metadata,
                                               PW_VERSION_METADATA, 0);
            if (p->meta_default)
                pw_metadata_add_listener(p->meta_default, &p->meta_default_listener,
                                         &probe_metadata_events, p);
        }
        else if (!strcmp(name, "settings") && !p->meta_settings)
        {
            p->meta_settings = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Metadata,
                                                PW_VERSION_METADATA, 0);
            if (p->meta_settings)
                pw_metadata_add_listener(p->meta_settings, &p->meta_settings_listener,
                                         &probe_settings_events, p);
        }
    }
}

static void on_probe_registry_global_remove(void *data, uint32_t id)
{
    struct probe *p = data;
    struct probe_device *pd, *pdnext;
    struct probe_node *pn, *pnnext;

    /* Drop globals removed mid-probe so the cache never sees them. */
    LIST_FOR_EACH_ENTRY_SAFE(pn, pnnext, &p->nodes, struct probe_node, entry)
    {
        if (pn->id != id)
            continue;
        if (pn->proxy)
        {
            spa_hook_remove(&pn->listener);
            pw_proxy_destroy((struct pw_proxy *)pn->proxy);
            pn->proxy = NULL;
        }
        list_remove(&pn->entry);
        p->n_nodes--;
        free(pn->node_name);
        free(pn->display);
        free(pn->nick);
        free(pn);
        return;
    }
    LIST_FOR_EACH_ENTRY_SAFE(pd, pdnext, &p->devices, struct probe_device, entry)
    {
        if (pd->id != id)
            continue;
        if (pd->listener_added)
        {
            spa_hook_remove(&pd->listener);
            pd->listener_added = FALSE;
        }
        if (pd->proxy)
        {
            pw_proxy_destroy((struct pw_proxy *)pd->proxy);
            pd->proxy = NULL;
        }
        list_remove(&pd->entry);
        p->n_devices--;
        free(pd->sysfs_path);
        free(pd);
        return;
    }
}

static const struct pw_registry_events probe_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_probe_registry_global,
    .global_remove = on_probe_registry_global_remove,
};

static void on_probe_core_done(void *data, uint32_t id, int seq)
{
    struct probe *p = data;
    if (id == PW_ID_CORE && seq == p->sync_seq)
    {
        p->done = TRUE;
        pw_thread_loop_signal(p->loop, false);
    }
}

static void on_probe_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    struct probe *p = data;
    if (id == PW_ID_CORE)
    {
        p->core_error = TRUE;
        pw_thread_loop_signal(p->loop, false);
    }
}

static const struct pw_core_events probe_core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_probe_core_done,
    .error = on_probe_core_error,
};

/* Called with the loop lock held. */
static void probe_roundtrip(struct probe *p)
{
    if (p->core_error)
        return;
    p->done = FALSE;
    p->sync_seq = pw_core_sync(p->core, PW_ID_CORE, p->sync_seq);
    while (!p->done && !p->core_error)
    {
        if (pw_thread_loop_timed_wait(p->loop, 2))
        {
            p->timed_out = TRUE;
            return;
        }
    }
}

/* Synthetic default endpoint (empty pw_name -> session manager default
 * routing).  When the default node is known, mirror its format so the
 * default endpoint advertises the real speaker layout. */
static void add_default_device(struct list *list, EndpointFormFactor form, const char *match,
                               uint32_t rate, REFERENCE_TIME def_period,
                               REFERENCE_TIME min_period, UINT index)
{
    struct pw_phys_device *dev, *def_src = NULL, *def;

    if (match[0])
    {
        LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
            if (!strcmp(dev->pw_name, match)) { def_src = dev; break; }
    }
    /* calloc: the placeholder has no bus or vendor ids.  +1 for the empty
     * pw_name.  The full struct size keeps -Warray-bounds quiet. */
    if (!(def = calloc(1, sizeof(*def) + 1)))
        return;
    /* Burnout Paradise Remastered crashes on a device name with no space,
     * so mirror winepulse's "PulseAudio Output" placeholder (pulse.c). */
    if (!(def->display = utf8_to_wstr(form == Speakers ? "PipeWire Output" : "PipeWire Input")))
    {
        free(def);
        return;
    }
    def->pw_name[0] = '\0';
    def->form = form;
    def->index = index;
    def->def_period = def_period;
    def->min_period = min_period;
    if (def_src)
    {
        def->fmt = def_src->fmt;
        def->channel_mask = def_src->channel_mask;
        def->formats = def_src->formats;
        def->form = def_src->form;
    }
    else
    {
        build_format(&def->fmt, rate, 2, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
        def->channel_mask = def->fmt.dwChannelMask;
        def->formats = any_formats;
    }
    list_add_head(list, &def->entry);
}

static struct probe_device *probe_find_device(struct probe *p, uint32_t device_id)
{
    struct probe_device *pd;

    if (device_id == SPA_ID_INVALID)
        return NULL;
    LIST_FOR_EACH_ENTRY(pd, &p->devices, struct probe_device, entry)
        if (pd->id == device_id)
            return pd;
    return NULL;
}

#ifdef HAVE_UDEV
static void create_usb_dev_container_id(uint64_t usec_init, uint16_t vid, uint16_t pid,
                                        uint8_t bus_num, uint8_t dev_num, GUID *out)
{
    out->Data1 = MAKELONG(vid, pid);
    out->Data2 = bus_num;
    out->Data3 = dev_num;
    memcpy(out->Data4, &usec_init, sizeof(out->Data4));
}

/* Must match get_container_id_for_usb_udev_device in winebus.sys bus_udev.c. */
static GUID get_container_id(const char *sysfs_path, UINT16 *usb_vid, UINT16 *usb_pid)
{
    struct udev_device *audio_dev, *usb_dev;
    struct udev *udev = udev_new();
    char buffer[4096];
    uint32_t vid, pid, version;
    uint8_t bus_num, dev_num;
    uint64_t init_time;
    const char *tmp;
    GUID tmp_guid;

    tmp_guid = GUID_NULL;
    snprintf(buffer, sizeof(buffer), "/sys%s", sysfs_path);
    audio_dev = usb_dev = NULL;
    if (!udev)
    {
        ERR("Failed to get udev!\n");
        goto exit;
    }

    audio_dev = udev_device_new_from_syspath(udev, buffer);
    if (!audio_dev)
        goto exit;

    usb_dev = udev_device_get_parent_with_subsystem_devtype(audio_dev, "usb", "usb_device");
    TRACE("usb dev %p, udev %p.\n", usb_dev, udev);
    if (!usb_dev)
        goto exit;

    init_time = 0;
    bus_num = dev_num = 0;
    vid = pid = version = 0;
    if ((tmp = udev_device_get_property_value(usb_dev, "PRODUCT")))
        sscanf(tmp, "%x/%x/%x", &vid, &pid, &version);
    if ((tmp = udev_device_get_property_value(usb_dev, "USEC_INITIALIZED")))
        init_time = strtoull(tmp, NULL, 10);
    if ((tmp = udev_device_get_property_value(usb_dev, "BUSNUM")))
        bus_num = strtol(tmp, NULL, 10);
    if ((tmp = udev_device_get_property_value(usb_dev, "DEVNUM")))
        dev_num = strtol(tmp, NULL, 10);

    *usb_vid = vid;
    *usb_pid = pid;
    create_usb_dev_container_id(init_time, vid, pid, bus_num, dev_num, &tmp_guid);

exit:
    if (udev)
        udev_unref(udev);
    if (audio_dev)
        udev_device_unref(audio_dev);

    TRACE("Returning %s.\n", debugstr_guid(&tmp_guid));
    return tmp_guid;
}
#else
static GUID get_container_id(const char *sysfs_path, UINT16 *usb_vid, UINT16 *usb_pid)
{
    FIXME("No udev, can't get device data.\n");
    return GUID_NULL;
}
#endif

#define FNV1A_64_BASIS 14695981039346656037ull
#define FNV1A_64_PRIME 1099511628211ull

/* Fallback ContainerId from inputs stable across reboots.  As with pulse, a
 * device on no recognised bus gets a zero GUID. */
static GUID make_container_id(enum pw_device_bus bus, UINT16 vendor_id, UINT16 product_id,
                              const char *node_name)
{
    GUID id = {0};
    UINT64 h = FNV1A_64_BASIS;
    const char *c;

    if (bus == PW_BUS_OTHER)
        return id;
    for (c = node_name; c && *c; c++)
        h = (h ^ (unsigned char)*c) * FNV1A_64_PRIME;
    id.Data1 = MAKELONG(vendor_id, product_id);
    id.Data2 = (UINT16)(h >> 48);
    id.Data3 = (UINT16)(h >> 32);
    id.Data4[0] = (BYTE)(h >> 24);
    id.Data4[1] = (BYTE)(h >> 16);
    id.Data4[2] = (BYTE)(h >> 8);
    id.Data4[3] = (BYTE)h;
    id.Data4[4] = (BYTE)(vendor_id >> 8);
    id.Data4[5] = (BYTE)vendor_id;
    id.Data4[6] = (BYTE)(product_id >> 8);
    id.Data4[7] = (BYTE)product_id;
    return id;
}

static void fill_device_path_info(struct pw_phys_device *dev, struct probe *p,
                                  struct probe_node *pn, UINT index)
{
    struct probe_device *pd = probe_find_device(p, pn->device_id);

    if (!dev)
        return;
    dev->bus = pd ? pd->bus : pn->bus;
    dev->vendor_id = pd ? pd->vendor_id : 0;
    dev->product_id = pd ? pd->product_id : 0;
    dev->index = index;
    dev->container_id = make_container_id(dev->bus, dev->vendor_id, dev->product_id, pn->node_name);
    dev->usb_vid = dev->usb_pid = 0;
    /* winebus.sys derives the same udev id, which correlates the endpoint with
     * its HID sibling.  GUID_NULL means no usb_device parent: keep the hash. */
    if (dev->bus == PW_BUS_USB && pd && pd->sysfs_path)
    {
        GUID id = get_container_id(pd->sysfs_path, &dev->usb_vid, &dev->usb_pid);

        if (!IsEqualGUID(&id, &GUID_NULL))
            dev->container_id = id;
    }
}

static EndpointFormFactor endpoint_form(struct probe *p, const struct probe_node *pn)
{
    struct probe_device *pd = probe_find_device(p, pn->device_id);
    enum probe_form form = pn->form ? pn->form : (pd ? pd->form : PROBE_FORM_NONE);
    BOOL render = pn->flow == eRender;

    if (pn->profile == PROBE_PROFILE_BT_HEADSET)
        return Headset;
    if (pn->profile == PROBE_PROFILE_HDMI && render)
        return DigitalAudioDisplayDevice;
    if (pn->profile == PROBE_PROFILE_IEC958)
        return SPDIF;
    switch (form)
    {
    case PROBE_FORM_HEADSET:
        /* Outside HSP/HFP a Bluetooth headset's sink is its stereo endpoint, which
         * Windows reports as headphones. */
        return render && pn->profile == PROBE_PROFILE_BT_OTHER ? Headphones : Headset;
    case PROBE_FORM_HEADPHONE:
        if (render)
            return Headphones;
        break;
    case PROBE_FORM_HANDSET:
        return Handset;
    case PROBE_FORM_NONE:
        break;
    }
    return render ? Speakers : Microphone;
}

static void build_device_cache(struct probe *p)
{
    struct probe_node *pn;
    uint32_t rate = p->clock_rate ? p->clock_rate : 48000;
    REFERENCE_TIME min_period = 30000, def_period = 100000;
    UINT index = 0;

    /* clock.force-quantum pins the graph cycle, so it is both floor and
     * ceiling: advertising less makes clients size buffers the graph cannot
     * fill in one cycle.  clock.min-quantum is only a hint, clamped between
     * 128 frames (the typical Windows engine floor) and winepulse's 3 ms.
     * Both conversions floor because mmdevapi converts back with a ceiling. */
    if (p->force_quantum)
    {
        min_period = (REFERENCE_TIME)p->force_quantum * 10000000 / rate;
        TRACE("force_quantum=%u rate=%u -> min_period=%d hns\n",
              p->force_quantum, rate, (int)min_period);
        /* A 10 ms default on a longer pinned cycle wakes clients twice per
         * cycle.  mmdevapi raises defaults below 10 ms back to 10 ms. */
        def_period = min_period;
    }
    else if (p->min_quantum)
    {
        REFERENCE_TIME q = (REFERENCE_TIME)p->min_quantum * 10000000 / rate;
        REFERENCE_TIME floor_rt = (REFERENCE_TIME)128 * 10000000 / rate;
        min_period = q > floor_rt ? q : floor_rt;
        if (min_period > 30000)
            min_period = 30000;
        TRACE("min_quantum=%u rate=%u -> min_period=%d hns\n",
              p->min_quantum, rate, (int)min_period);
    }

    lstrcpynA(g_default_sink, p->default_sink, sizeof(g_default_sink));
    lstrcpynA(g_default_source, p->default_source, sizeof(g_default_source));

    LIST_FOR_EACH_ENTRY(pn, &p->nodes, struct probe_node, entry)
    {
        struct list *list = (pn->flow == eRender) ? &g_render_devices : &g_capture_devices;
        EndpointFormFactor form = endpoint_form(p, pn);
        uint32_t channels = pn->have_format ? pn->channels : 2;
        UINT mask = pn->have_format ? positions_to_mask(pn->position, pn->channels)
                                    : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
        const struct node_formats *formats = pn->have_format ? &pn->formats : &any_formats;
        struct pw_phys_device *dev;
        WCHAR *name = utf8_to_wstr_capped(pn->display, pn->nick, pn->node_name);

        dev = add_device(list, pn->node_name, name, form, rate, channels, mask,
                         formats, def_period, min_period);
        fill_device_path_info(dev, p, pn, index++);

        /* PipeWire has no monitor nodes: add a LineLevel capture endpoint per
         * sink under the sink's name, like winepulse's monitor sources.
         * pipewire_stream_connect captures it via PW_KEY_STREAM_CAPTURE_SINK. */
        if (pn->flow == eRender && dev)
        {
            WCHAR *mon = monitor_name_from(dev->display);
            if (mon)
            {
                struct pw_phys_device *md = add_device(&g_capture_devices, pn->node_name, mon,
                                                       LineLevel, rate, channels, mask,
                                                       formats, def_period, min_period);
                fill_device_path_info(md, p, pn, index++);
            }
        }
    }

    add_default_device(&g_render_devices, Speakers, g_default_sink, rate, def_period,
                       min_period, index++);
    add_default_device(&g_capture_devices, Microphone, g_default_source, rate, def_period,
                       min_period, index++);
}

static void probe_teardown(struct probe *p)
{
    struct probe_node *pn;
    struct probe_device *pd;

    LIST_FOR_EACH_ENTRY(pn, &p->nodes, struct probe_node, entry)
    {
        if (pn->proxy)
        {
            spa_hook_remove(&pn->listener);
            pw_proxy_destroy((struct pw_proxy *)pn->proxy);
            pn->proxy = NULL;
        }
    }
    LIST_FOR_EACH_ENTRY(pd, &p->devices, struct probe_device, entry)
    {
        if (pd->listener_added)
        {
            spa_hook_remove(&pd->listener);
            pd->listener_added = FALSE;
        }
        if (pd->proxy)
        {
            pw_proxy_destroy((struct pw_proxy *)pd->proxy);
            pd->proxy = NULL;
        }
    }
    if (p->meta_default)
    {
        spa_hook_remove(&p->meta_default_listener);
        pw_proxy_destroy((struct pw_proxy *)p->meta_default);
        p->meta_default = NULL;
    }
    if (p->meta_settings)
    {
        spa_hook_remove(&p->meta_settings_listener);
        pw_proxy_destroy((struct pw_proxy *)p->meta_settings);
        p->meta_settings = NULL;
    }
    if (p->registry)
    {
        spa_hook_remove(&p->registry_listener);
        pw_proxy_destroy((struct pw_proxy *)p->registry);
        p->registry = NULL;
    }
    if (p->core)
    {
        spa_hook_remove(&p->core_listener);
        pw_core_disconnect(p->core);
        p->core = NULL;
    }
}

/* FALSE when no probe connection could be made, with nothing in p to free. */
static BOOL run_probe(struct probe *p)
{
    memset(p, 0, sizeof(*p));
    list_init(&p->nodes);
    list_init(&p->devices);

    if (!(p->loop = pw_thread_loop_new("winepipewire-probe", NULL)))
    {
        ERR("Failed to create PipeWire probe loop; SPA plugins may be missing "
            "(set SPA_PLUGIN_DIR to the directory containing spa-0.2).\n");
        return FALSE;
    }
    if (!(p->context = pw_context_new(pw_thread_loop_get_loop(p->loop), NULL, 0)))
    {
        ERR("Failed to create PipeWire probe context\n");
        pw_thread_loop_destroy(p->loop);
        return FALSE;
    }

    if (pw_thread_loop_start(p->loop) < 0)
    {
        ERR("Failed to start PipeWire probe loop\n");
        pw_context_destroy(p->context);
        pw_thread_loop_destroy(p->loop);
        return FALSE;
    }
    pw_thread_loop_lock(p->loop);

    if (!(p->core = pw_context_connect(p->context, NULL, 0)))
    {
        WARN("pw_context_connect failed during probe.\n");
        pw_thread_loop_unlock(p->loop);
        pw_thread_loop_stop(p->loop);
        pw_context_destroy(p->context);
        pw_thread_loop_destroy(p->loop);
        return FALSE;
    }

    pw_core_add_listener(p->core, &p->core_listener, &probe_core_events, p);
    p->registry = pw_core_get_registry(p->core, PW_VERSION_REGISTRY, 0);
    if (p->registry)
        pw_registry_add_listener(p->registry, &p->registry_listener, &probe_registry_events, p);

    /* First round-trip: globals emitted, nodes/metadata bound, enum_params
     * issued.  Second: the param events and metadata properties land. */
    probe_roundtrip(p);
    probe_roundtrip(p);

    probe_teardown(p);
    pw_thread_loop_unlock(p->loop);
    pw_thread_loop_stop(p->loop);
    pw_context_destroy(p->context);
    pw_thread_loop_destroy(p->loop);

    /* The cap is enforced on the probe thread, which cannot log. */
    if (p->truncated)
        WARN("More than %u audio globals in the graph; the rest were ignored.\n",
             PROBE_MAX_GLOBALS);
    if (p->timed_out)
        WARN("PipeWire probe timed out; the device list may be incomplete.\n");
    return TRUE;
}

static void free_probe(struct probe *p)
{
    struct probe_node *pn, *next;
    struct probe_device *pd, *pdnext;

    LIST_FOR_EACH_ENTRY_SAFE(pn, next, &p->nodes, struct probe_node, entry)
    {
        list_remove(&pn->entry);
        free(pn->node_name);
        free(pn->display);
        free(pn->nick);
        free(pn);
    }
    LIST_FOR_EACH_ENTRY_SAFE(pd, pdnext, &p->devices, struct probe_device, entry)
    {
        list_remove(&pd->entry);
        free(pd->sysfs_path);
        free(pd);
    }
}

static NTSTATUS pipewire_test_connect(void *args)
{
    struct test_connect_params *params = args;
    struct probe p;
    BOOL failed;

    pthread_mutex_lock(&device_lists_mutex);
    free_device_lists();
    list_init(&g_render_devices);
    list_init(&g_capture_devices);
    g_default_sink[0] = g_default_source[0] = '\0';
    pthread_mutex_unlock(&device_lists_mutex);

    params->priority = Priority_Unavailable;

    if (!run_probe(&p))
        return STATUS_SUCCESS;

    failed = p.core_error && list_empty(&p.nodes);
    if (failed)
        WARN("PipeWire core reported an error during the probe\n");
    else
    {
        /* The pw loop is fully stopped: safe to do Wine string conversion. */
        pthread_mutex_lock(&device_lists_mutex);
        build_device_cache(&p);
        TRACE("probe for %s: %u sinks default=%s, %u sources default=%s, rate=%u\n",
              debugstr_w(params->name), list_count(&g_render_devices), debugstr_a(g_default_sink),
              list_count(&g_capture_devices), debugstr_a(g_default_source), p.clock_rate);
        pthread_mutex_unlock(&device_lists_mutex);
    }

    free_probe(&p);

    if (failed)
        return STATUS_SUCCESS;

    params->priority = Priority_Preferred;
    return STATUS_SUCCESS;
}

static BOOL watch_start(void)
{
    BOOL ret = FALSE;

    pthread_once(&watch_cond_once, watch_cond_init);
    pipewire_main_loop_start(NULL);
    pthread_mutex_lock(&pw_init_mutex);
    if (!pw_loop_global)
        goto out;
    __atomic_store_n(&watch_quit, FALSE, __ATOMIC_RELEASE);
    pw_thread_loop_lock(pw_loop_global);
    if (__atomic_load_n(&watch_dead, __ATOMIC_ACQUIRE))
    {
        WARN("endpoint watcher lost its connection, restarting.\n");
        watch_teardown();
    }
    if (!watch_core)
    {
        if (!(watch_core = pw_context_connect(pw_ctx, NULL, 0)))
            WARN("pw_context_connect failed for the endpoint watcher.\n");
        else
        {
            pw_core_add_listener(watch_core, &watch_core_listener, &watch_core_events, NULL);
            watch_registry = pw_core_get_registry(watch_core, PW_VERSION_REGISTRY, 0);
            if (watch_registry)
                pw_registry_add_listener(watch_registry, &watch_registry_listener,
                                         &watch_registry_events, NULL);
            watch_sync_seq = pw_core_sync(watch_core, PW_ID_CORE, 0);
        }
    }
    ret = watch_registry != NULL;
    pw_thread_loop_unlock(pw_loop_global);
out:
    pthread_mutex_unlock(&pw_init_mutex);
    return ret;
}

/* Called with watch_mutex held. */
static void watch_wait_until(UINT64 ns)
{
    struct timespec ts;

    ts.tv_sec = ns / 1000000000;
    ts.tv_nsec = ns % 1000000000;
    pthread_cond_timedwait(&watch_cond, &watch_mutex, &ts);
}

/* A default cleared and set back to the same node is not a change, as on Windows. */
static void update_reported_default(EDataFlow flow, const char *name, UINT32 *changed)
{
    static char reported[2][256];

    if (!name[0])
        return;
    if (reported[flow][0] && strcmp(reported[flow], name))
        *changed |= 1u << flow;
    lstrcpynA(reported[flow], name, sizeof(reported[flow]));
}

/* Probe first, swap after: readers never see an empty list. */
static BOOL refresh_device_cache(UINT32 *default_changed)
{
    struct probe p;

    if (!run_probe(&p))
        return FALSE;
    if (p.core_error && list_empty(&p.nodes))
    {
        WARN("PipeWire core reported an error during the probe\n");
        free_probe(&p);
        return FALSE;
    }
    pthread_mutex_lock(&device_lists_mutex);
    free_device_lists();
    list_init(&g_render_devices);
    list_init(&g_capture_devices);
    g_default_sink[0] = g_default_source[0] = '\0';
    build_device_cache(&p);
    update_reported_default(eRender, g_default_sink, default_changed);
    update_reported_default(eCapture, g_default_source, default_changed);
    TRACE("refreshed: %u sinks default=%s, %u sources default=%s, default changed %#x\n",
          list_count(&g_render_devices), debugstr_a(g_default_sink),
          list_count(&g_capture_devices), debugstr_a(g_default_source), *default_changed);
    pthread_mutex_unlock(&device_lists_mutex);
    free_probe(&p);
    return TRUE;
}

static NTSTATUS endpoint_change_wait(void *args)
{
    struct wait_endpoint_change_params *params = args;
    UINT64 gen, now, first, last, deadline;

    params->quit = FALSE;
    params->default_changed = 0;
    if (!params->timeout_ms)
    {
        params->generation = __atomic_load_n(&watch_generation, __ATOMIC_ACQUIRE);
        params->result = S_OK;
        return STATUS_SUCCESS;
    }
    if (!watch_start())
    {
        params->result = AUDCLNT_E_SERVICE_NOT_RUNNING;
        return STATUS_SUCCESS;
    }

    deadline = monotonic_ns() + (UINT64)params->timeout_ms * 1000000;
    pthread_mutex_lock(&watch_mutex);
    for (;;)
    {
        if (__atomic_load_n(&watch_quit, __ATOMIC_ACQUIRE))
            goto quit;
        if (__atomic_load_n(&watch_dead, __ATOMIC_ACQUIRE))
            goto dead;
        gen = __atomic_load_n(&watch_generation, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&disconnect_generation, __ATOMIC_ACQUIRE) !=
            params->disconnect_generation)
            goto disconnect;
        if (gen != params->generation)
            break;
        if ((now = monotonic_ns()) >= deadline)
        {
            pthread_mutex_unlock(&watch_mutex);
            params->result = S_FALSE;
            return STATUS_SUCCESS;
        }
        watch_wait_until(min(now + WATCH_SLICE_NS, deadline));
    }

    /* A device arrives as a burst of globals, so refresh once it settles. */
    first = monotonic_ns();
    for (;;)
    {
        if (__atomic_load_n(&watch_quit, __ATOMIC_ACQUIRE))
            goto quit;
        if (__atomic_load_n(&disconnect_generation, __ATOMIC_ACQUIRE) !=
            params->disconnect_generation)
            goto disconnect;
        last = __atomic_load_n(&watch_last_event_ns, __ATOMIC_ACQUIRE);
        now = monotonic_ns();
        if (now - last >= WATCH_QUIET_NS || now - first >= WATCH_CAP_NS)
            break;
        watch_wait_until(min(last + WATCH_QUIET_NS, first + WATCH_CAP_NS));
    }
    gen = __atomic_load_n(&watch_generation, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&watch_mutex);

    TRACE("endpoint change, generation %s -> %s\n",
          wine_dbgstr_longlong(params->generation), wine_dbgstr_longlong(gen));
    if (!refresh_device_cache(&params->default_changed))
    {
        params->result = AUDCLNT_E_SERVICE_NOT_RUNNING;
        return STATUS_SUCCESS;
    }
    params->generation = gen;
    params->result = S_OK;
    return STATUS_SUCCESS;

quit:
    pthread_mutex_unlock(&watch_mutex);
    params->quit = TRUE;
    params->result = S_OK;
    return STATUS_SUCCESS;
dead:
    pthread_mutex_unlock(&watch_mutex);
    params->result = AUDCLNT_E_SERVICE_NOT_RUNNING;
    return STATUS_SUCCESS;
disconnect:
    pthread_mutex_unlock(&watch_mutex);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* A disconnect ends the wait before any refresh, so sessions hear of it first. */
static NTSTATUS pipewire_wait_endpoint_change(void *args)
{
    struct wait_endpoint_change_params *params = args;
    NTSTATUS status = endpoint_change_wait(params);

    params->disconnect_generation = __atomic_load_n(&disconnect_generation, __ATOMIC_ACQUIRE);
    return status;
}

static NTSTATUS pipewire_get_disconnect_reason(void *args)
{
    struct get_disconnect_reason_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    UINT32 disconnect = __atomic_load_n(&stream->disconnect, __ATOMIC_ACQUIRE);

    params->result = disconnect ? S_OK : S_FALSE;
    params->reason = disconnect ? disconnect - 1 : 0;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_endpoint_ids(void *args)
{
    struct get_endpoint_ids_params *params = args;
    struct list *list = (params->flow == eRender) ? &g_render_devices : &g_capture_devices;
    struct endpoint *endpoint = params->endpoints;
    size_t len, name_len, needed;
    unsigned int offset;
    struct pw_phys_device *dev;

    pthread_mutex_lock(&device_lists_mutex);
    params->num = list_count(list);
    offset = needed = params->num * sizeof(*params->endpoints);

    LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
    {
        name_len = lstrlenW(dev->display) + 1;
        len = strlen(dev->pw_name) + 1;
        needed += name_len * sizeof(WCHAR) + ((len + 1) & ~1);

        if (needed <= params->size)
        {
            endpoint->name = offset;
            memcpy((char *)params->endpoints + offset, dev->display, name_len * sizeof(WCHAR));
            offset += name_len * sizeof(WCHAR);
            endpoint->device = offset;
            memcpy((char *)params->endpoints + offset, dev->pw_name, len);
            offset += (len + 1) & ~1;
            endpoint++;
        }
    }
    pthread_mutex_unlock(&device_lists_mutex);
    params->default_idx = 0;

    if (needed > params->size)
    {
        params->size = needed;
        params->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    else
        params->result = S_OK;
    return STATUS_SUCCESS;
}

/* A loopback capture targets a sink, so an eCapture lookup that misses falls
 * back to the render list, whose format and period describe the loopback.
 * Called with device_lists_mutex held.  The entry is valid only while it
 * stays held. */
static struct pw_phys_device *find_device(EDataFlow flow, const char *name)
{
    struct list *list = (flow == eRender) ? &g_render_devices : &g_capture_devices;
    struct pw_phys_device *dev;

    LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
        if (!strcmp(name, dev->pw_name))
            return dev;
    if (flow == eCapture)
    {
        LIST_FOR_EACH_ENTRY(dev, &g_render_devices, struct pw_phys_device, entry)
            if (!strcmp(name, dev->pw_name))
                return dev;
    }
    return NULL;
}

static NTSTATUS pipewire_get_mix_format(void *args)
{
    struct get_mix_format_params *params = args;
    struct pw_phys_device *dev;

    pthread_mutex_lock(&device_lists_mutex);
    if ((dev = find_device(params->flow, params->device)))
    {
        *params->fmt = dev->fmt;
        params->result = S_OK;
    }
    else
        params->result = E_FAIL;
    pthread_mutex_unlock(&device_lists_mutex);

    if (!dev)
        WARN("device not found: flow %d %s.\n", params->flow, debugstr_a(params->device));
    return STATUS_SUCCESS;
}

static HRESULT get_device_period_helper(EDataFlow flow, const char *pw_name,
                                        REFERENCE_TIME *def, REFERENCE_TIME *min)
{
    struct pw_phys_device *dev;

    if (!def && !min)
        return E_POINTER;

    pthread_mutex_lock(&device_lists_mutex);
    if (!(dev = find_device(flow, pw_name)))
    {
        pthread_mutex_unlock(&device_lists_mutex);
        return E_FAIL;
    }
    if (def)
        *def = dev->def_period;
    if (min)
        *min = dev->min_period;
    pthread_mutex_unlock(&device_lists_mutex);
    return S_OK;
}

static NTSTATUS pipewire_get_device_period(void *args)
{
    struct get_device_period_params *params = args;

    params->result = get_device_period_helper(params->flow, params->device,
                                               params->def_period, params->min_period);
    return STATUS_SUCCESS;
}

/* Synthesize a Windows device path, mirroring winepulse get_device_path.
 * Most audio devices have no serial number, so substitute the low 8 hex
 * digits of the endpoint GUID, which mmdevapi derives from the device name
 * and is stable per device. */
static void get_device_path(struct pw_phys_device *dev, struct get_prop_value_params *params)
{
    const GUID *guid = params->guid;
    PROPVARIANT *out = params->value;
    UINT serial_number;
    char path[128];
    int len;

    serial_number = (guid->Data4[4] << 24) | (guid->Data4[5] << 16) |
                    (guid->Data4[6] << 8) | guid->Data4[7];

    switch (dev->bus)
    {
    case PW_BUS_PCI:
        len = sprintf(path, "{1}.HDAUDIO\\FUNC_01&VEN_%04X&DEV_%04X\\%u&%08X",
                      dev->vendor_id, dev->product_id, dev->index, serial_number);
        break;
    case PW_BUS_USB:
        len = sprintf(path, "{1}.USB\\VID_%04X&PID_%04X\\%u&%08X",
                      dev->vendor_id, dev->product_id, dev->index, serial_number);
        break;
    default:
        len = sprintf(path, "{1}.ROOT\\MEDIA\\%04u", dev->index);
        break;
    }

    if (*params->buffer_size < ++len * sizeof(WCHAR))
    {
        params->result = E_NOT_SUFFICIENT_BUFFER;
        *params->buffer_size = len * sizeof(WCHAR);
        return;
    }
    out->vt = VT_LPWSTR;
    out->pwszVal = params->buffer;
    ntdll_umbstowcs(path, len, out->pwszVal, len);
    params->result = S_OK;
}

static NTSTATUS pipewire_get_prop_value(void *args)
{
    static const GUID PKEY_AudioEndpoint_GUID = {
        0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}
    };
    static const PROPERTYKEY devicepath_key = {
        {0xb3f8fa53, 0x0004, 0x438e, {0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc}}, 2
    };
    struct get_prop_value_params *params = args;
    struct pw_phys_device *dev;

    pthread_mutex_lock(&device_lists_mutex);
    if (!(dev = find_device(params->flow, params->device)))
    {
        params->result = E_FAIL;
        goto done;
    }
    if (IsEqualPropertyKey(*params->prop, devicepath_key))
    {
        get_device_path(dev, params);
        goto done;
    }
    if (IsEqualGUID(&params->prop->fmtid, &DEVPKEY_Device_ContainerId))
    {
        if (!params->buffer || *params->buffer_size < sizeof(*params->value->puuid))
        {
            *params->buffer_size = sizeof(*params->value->puuid);
            params->result = E_NOT_SUFFICIENT_BUFFER;
        }
        else
        {
            params->value->vt = VT_CLSID;
            params->value->puuid = params->buffer;
            *params->value->puuid = dev->container_id;
            params->result = S_OK;
        }
        goto done;
    }
    if (IsEqualPropertyKey(*params->prop, DEVPKEY_Device_InstanceId) && dev->usb_vid)
    {
        char id[32];
        int len = sprintf(id, "{1}.USB\\VID_%04X&PID_%04X", dev->usb_vid, dev->usb_pid) + 1;

        if (*params->buffer_size < len * sizeof(WCHAR))
        {
            params->result = E_NOT_SUFFICIENT_BUFFER;
            *params->buffer_size = len * sizeof(WCHAR);
        }
        else
        {
            params->value->vt = VT_LPWSTR;
            params->value->pwszVal = params->buffer;
            ntdll_umbstowcs(id, len, params->value->pwszVal, len);
            params->result = S_OK;
        }
        goto done;
    }
    if (IsEqualGUID(&params->prop->fmtid, &PKEY_AudioEndpoint_GUID))
    {
        switch (params->prop->pid)
        {
        case 0:   /* FormFactor */
            params->value->vt = VT_UI4;
            params->value->ulVal = dev->form;
            params->result = S_OK;
            goto done;
        case 3:   /* PhysicalSpeakers */
            if (dev->channel_mask)
            {
                params->value->vt = VT_UI4;
                params->value->ulVal = dev->channel_mask;
                params->result = S_OK;
            }
            else
                params->result = E_FAIL;
            goto done;
        }
    }
    params->result = E_NOTIMPL;

done:
    pthread_mutex_unlock(&device_lists_mutex);
    return STATUS_SUCCESS;
}

static HRESULT pipewire_info_from_waveformat(struct spa_audio_info_raw *info,
                                             const WAVEFORMATEX *fmt)
{
    enum spa_audio_format spafmt = SPA_AUDIO_FORMAT_UNKNOWN;
    UINT mask = 0, i = 0, j;

    memset(info, 0, sizeof(*info));
    if (!fmt->nSamplesPerSec || fmt->nSamplesPerSec > PW_MAX_RATE)
    {
        WARN("Unsupported sample rate %u.\n", fmt->nSamplesPerSec);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    info->rate = fmt->nSamplesPerSec;

    switch (fmt->wFormatTag)
    {
    case WAVE_FORMAT_IEEE_FLOAT:
        if (!fmt->nChannels || fmt->nChannels > 2 || fmt->wBitsPerSample != 32)
            break;
        spafmt = SPA_AUDIO_FORMAT_F32_LE;
        info->channels = fmt->nChannels;
        mask = get_channel_mask(fmt->nChannels);
        break;
    case WAVE_FORMAT_PCM:
        if (!fmt->nChannels || fmt->nChannels > 2)
            break;
        if (fmt->wBitsPerSample == 8)
            spafmt = SPA_AUDIO_FORMAT_U8;
        else if (fmt->wBitsPerSample == 16)
            spafmt = SPA_AUDIO_FORMAT_S16_LE;
        else if (fmt->wBitsPerSample == 24)
            spafmt = SPA_AUDIO_FORMAT_S24_LE;
        else if (fmt->wBitsPerSample == 32)
            spafmt = SPA_AUDIO_FORMAT_S32_LE;
        else
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        info->channels = fmt->nChannels;
        mask = get_channel_mask(fmt->nChannels);
        break;
    case WAVE_FORMAT_EXTENSIBLE:
    {
        WAVEFORMATEXTENSIBLE *wfe = (WAVEFORMATEXTENSIBLE *)fmt;
        if (fmt->cbSize < sizeof(*wfe) - sizeof(*fmt))
            break;
        mask = wfe->dwChannelMask;
        if (IsEqualGUID(&wfe->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) &&
            (!wfe->Samples.wValidBitsPerSample || wfe->Samples.wValidBitsPerSample == 32) &&
            fmt->wBitsPerSample == 32)
            spafmt = SPA_AUDIO_FORMAT_F32_LE;
        else if (IsEqualGUID(&wfe->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM))
        {
            DWORD valid = wfe->Samples.wValidBitsPerSample;
            if (!valid)
                valid = fmt->wBitsPerSample;
            if (!valid || valid > fmt->wBitsPerSample)
                break;
            switch (fmt->wBitsPerSample)
            {
            case 8:  if (valid == 8) spafmt = SPA_AUDIO_FORMAT_U8; break;
            case 16: if (valid == 16) spafmt = SPA_AUDIO_FORMAT_S16_LE; break;
            case 24: if (valid == 24) spafmt = SPA_AUDIO_FORMAT_S24_LE; break;
            case 32:
                /* Valid bits are left-aligned in a 32-bit container
                 * (WAVEFORMATEXTENSIBLE), so S32 is bit-exact for 24 of them
                 * too, while SPA's S24_32 is right-aligned.  Upstream drops
                 * 24-in-32 (e320cfd50bd), but mmdevapi's validate_wfx accepts
                 * it. */
                if (valid == 32 || valid == 24) spafmt = SPA_AUDIO_FORMAT_S32_LE;
                break;
            default:
                WARN("Unsupported PCM container %u valid %lu.\n",
                     fmt->wBitsPerSample, (unsigned long)valid);
                return AUDCLNT_E_UNSUPPORTED_FORMAT;
            }
        }
        info->channels = fmt->nChannels;
        if (!mask || (mask & (SPEAKER_ALL | SPEAKER_RESERVED)))
            mask = get_channel_mask(fmt->nChannels);
        for (j = 0; j < ARRAY_SIZE(spa_pos_from_wfx) && i < fmt->nChannels; ++j)
            if (mask & (1u << j))
                info->position[i++] = spa_pos_from_wfx[j];
        if (mask == SPEAKER_FRONT_CENTER)
            info->position[0] = SPA_AUDIO_CHANNEL_MONO;
        if (i < fmt->nChannels || (mask & SPEAKER_RESERVED))
        {
            ERR("Invalid channel mask: %u/%u and %#x\n", i, fmt->nChannels, mask);
            spafmt = SPA_AUDIO_FORMAT_UNKNOWN;
        }
        if (spafmt == SPA_AUDIO_FORMAT_UNKNOWN)
        {
            WARN("Unsupported extensible format: tag=%u ch=%u rate=%u bits=%u mask=%#x.\n",
                 fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec,
                 fmt->wBitsPerSample, mask);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        info->format = spafmt;
        return S_OK;
    }
    case WAVE_FORMAT_ALAW:
    case WAVE_FORMAT_MULAW:
        if (fmt->wBitsPerSample != 8)
        {
            FIXME("Unsupported bpp %u for LAW\n", fmt->wBitsPerSample);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        if (fmt->nChannels != 1 && fmt->nChannels != 2)
        {
            FIXME("Unsupported channels %u for LAW\n", fmt->nChannels);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        spafmt = fmt->wFormatTag == WAVE_FORMAT_MULAW ? SPA_AUDIO_FORMAT_ULAW
                                                       : SPA_AUDIO_FORMAT_ALAW;
        info->channels = fmt->nChannels;
        mask = get_channel_mask(fmt->nChannels);
        break;
    default:
        WARN("Unhandled tag %#x ch=%u rate=%u bits=%u.\n",
             fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec, fmt->wBitsPerSample);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    if (spafmt == SPA_AUDIO_FORMAT_UNKNOWN || !info->channels)
    {
        WARN("Rejected format: tag=%#x ch=%u rate=%u bits=%u mask=%#x.\n",
             fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec, fmt->wBitsPerSample, mask);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    info->format = spafmt;
    for (j = 0; j < ARRAY_SIZE(spa_pos_from_wfx) && i < info->channels; ++j)
        if (mask & (1u << j))
            info->position[i++] = spa_pos_from_wfx[j];
    if (mask == SPEAKER_FRONT_CENTER)
        info->position[0] = SPA_AUDIO_CHANNEL_MONO;
    return S_OK;
}

/* Apps rely on Windows refusing what the device does not take itself. */
static HRESULT check_exclusive_format(EDataFlow flow, const char *device, const WAVEFORMATEX *fmt)
{
    const WAVEFORMATEXTENSIBLE *fmtex = (const WAVEFORMATEXTENSIBLE *)fmt;
    const struct node_formats *formats;
    UINT bits = fmt->wBitsPerSample, mask = 0;
    struct spa_audio_info_raw info;
    struct pw_phys_device *dev;
    BOOL supported;
    HRESULT hr;
    UINT32 i;

    if (FAILED(hr = pipewire_info_from_waveformat(&info, fmt)))
        return hr;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        mask = fmtex->dwChannelMask;
        if (fmtex->Samples.wValidBitsPerSample)
            bits = fmtex->Samples.wValidBitsPerSample;
    }

    pthread_mutex_lock(&device_lists_mutex);
    if (!(dev = find_device(flow, device)))
    {
        pthread_mutex_unlock(&device_lists_mutex);
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }
    formats = &dev->formats;
    if (info.format == SPA_AUDIO_FORMAT_F32_LE)
        supported = formats->ieee_float;
    else
        supported = info.format != SPA_AUDIO_FORMAT_ALAW && info.format != SPA_AUDIO_FORMAT_ULAW &&
                    bits <= formats->pcm_bits;
    if (info.channels != formats->channels || (mask && formats->mask && mask != formats->mask))
        supported = FALSE;
    /* A range hides which rates the device really has, so take the usual ones only. */
    if (info.rate % 8000 && info.rate % 11025)
        supported = FALSE;
    for (i = 0; i < formats->n_rates; i++)
        if (formats->rates[i] == info.rate) break;
    if (formats->n_rates ? i == formats->n_rates
                         : info.rate < formats->min_rate || info.rate > formats->max_rate)
        supported = FALSE;
    pthread_mutex_unlock(&device_lists_mutex);

    return supported ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
}

static NTSTATUS pipewire_is_format_supported(void *args)
{
    struct is_format_supported_params *params = args;
    struct spa_audio_info_raw info;

    /* Conversion and resampling are the adapter's job, so refuse only formats
     * SPA cannot describe.  Sharing create_stream's check keeps a probed S_OK
     * from failing at Initialize. */
    if (params->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
        params->result = check_exclusive_format(params->flow, params->device, params->fmt_in);
    else if (FAILED(pipewire_info_from_waveformat(&info, params->fmt_in)))
        params->result = S_FALSE;
    else
        params->result = S_OK;

    return STATUS_SUCCESS;
}

/* vol is a caller-owned snapshot: the process callback must not re-read
 * stream->vol, which SetVolumes mutates concurrently. */
static void apply_volume(const struct pipewire_stream *stream, const float *vol,
                         BYTE *buffer, UINT32 bytes)
{
    UINT32 i, channels = stream->info.channels, mute = 0;
    BOOL adjust = FALSE;
    BYTE *end;

    if (!bytes)
        return;

    for (i = 0; i < channels; i++)
    {
        adjust |= vol[i] != 1.0f;
        if (vol[i] == 0.0f)
            mute++;
    }
    if (mute == channels)
    {
        silence_buffer(stream->info.format, buffer, bytes);
        return;
    }
    if (!adjust)
        return;

    end = buffer + bytes;
    switch (stream->info.format)
    {
#ifndef WORDS_BIGENDIAN
#define PROCESS_BUFFER(type) do         \
{                                       \
    type *p = (type *)buffer;           \
    do                                  \
    {                                   \
        for (i = 0; i < channels; i++)  \
            p[i] = p[i] * vol[i];       \
        p += i;                         \
    } while ((BYTE *)p != end);         \
} while (0)
    case SPA_AUDIO_FORMAT_S16_LE:
        PROCESS_BUFFER(INT16);
        break;
    case SPA_AUDIO_FORMAT_S32_LE:
        PROCESS_BUFFER(INT32);
        break;
    case SPA_AUDIO_FORMAT_F32_LE:
        PROCESS_BUFFER(float);
        break;
#undef PROCESS_BUFFER
    case SPA_AUDIO_FORMAT_S24_LE:
    {
        UINT32 *q = (UINT32 *)buffer;
        BYTE *p;

        i = 0;
        while (end - (BYTE *)q >= 12)
        {
            UINT32 v[4], k;
            v[0] = q[0] << 8;
            v[1] = q[1] << 16 | (q[0] >> 16 & ~0xff);
            v[2] = q[2] << 24 | (q[1] >> 8  & ~0xff);
            v[3] = q[2] & ~0xff;
            for (k = 0; k < 4; k++)
            {
                v[k] = (INT32)((INT32)v[k] * vol[i]);
                if (++i == channels) i = 0;
            }
            *q++ = v[0] >> 8  | (v[1] & ~0xff) << 16;
            *q++ = v[1] >> 16 | (v[2] & ~0xff) << 8;
            *q++ = v[2] >> 24 | (v[3] & ~0xff);
        }
        p = (BYTE *)q;
        while (p != end)
        {
            UINT32 v = (INT32)((INT32)(p[0] << 8 | p[1] << 16 | p[2] << 24) * vol[i]);
            *p++ = v >> 8  & 0xff;
            *p++ = v >> 16 & 0xff;
            *p++ = v >> 24;
            if (++i == channels) i = 0;
        }
        break;
    }
#endif
    case SPA_AUDIO_FORMAT_U8:
    {
        UINT8 *p = (UINT8 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
                p[i] = (int)((p[i] - 128) * vol[i]) + 128;
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    case SPA_AUDIO_FORMAT_ALAW:
    {
        UINT8 *p = (UINT8 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
                p[i] = mult_alaw_sample(p[i], vol[i]);
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    case SPA_AUDIO_FORMAT_ULAW:
    {
        UINT8 *p = (UINT8 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
                p[i] = mult_ulaw_sample(p[i], vol[i]);
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    default:
        break;
    }
}

/* Process callback.  The app has the period less one graph cycle to refill a buffer, so a
 * cycle near or above the period needs one more cycle in the ring. */
static SIZE_T update_cycle_bytes(struct pipewire_stream *stream, SIZE_T bytes)
{
    SIZE_T cycle = bytes;

    if (is_double_buffered(stream))
        cycle = bytes / 2 * 3 < stream->period_bytes ? 0 :
                min(bytes, stream->real_bufsize_bytes - 3 * stream->period_bytes);
    __atomic_store_n(&stream->cycle_bytes, cycle, __ATOMIC_RELAXED);
    return cycle;
}

/* Foreign PipeWire thread: no Wine calls.  The release store to seq publishes
 * the slot, so the consumer never sees a half-filled entry. */
static void stream_journal_record(struct pipewire_stream *stream, enum pw_stream_state old,
                                  enum pw_stream_state state, const char *error)
{
    UINT32 w = __atomic_fetch_add(&stream->journal_w, 1, __ATOMIC_RELAXED);
    struct stream_journal_entry *e = &stream->journal[w % STATE_JOURNAL_LEN];

    e->old_state = old;
    e->new_state = state;
    copy_cstr(e->error, sizeof(e->error), error);
    __atomic_store_n(&e->seq, w + 1, __ATOMIC_RELEASE);
}

/* Wine threads only, loop lock held, so logging is safe here. */
static void stream_journal_flush(struct pipewire_stream *stream)
{
    UINT32 w = __atomic_load_n(&stream->journal_w, __ATOMIC_ACQUIRE);
    UINT32 r = stream->journal_r;

    if (w - r > STATE_JOURNAL_LEN)
        r = w - STATE_JOURNAL_LEN;  /* drop-oldest: producer outran us */

    for (; r != w; r++)
    {
        struct stream_journal_entry *e = &stream->journal[r % STATE_JOURNAL_LEN];
        UINT32 seq = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
        const char *msg;

        if (seq != r + 1)
            continue;  /* producer lapped this slot mid-read */
        msg = e->error[0] ? e->error : NULL;
        if (e->new_state == PW_STREAM_STATE_ERROR)
            WARN("stream %p state %s -> %s: %s.\n", stream,
                 pw_stream_state_as_string(e->old_state),
                 pw_stream_state_as_string(e->new_state), debugstr_a(msg));
        else
            TRACE("stream %p state %s -> %s%s%s.\n", stream,
                  pw_stream_state_as_string(e->old_state),
                  pw_stream_state_as_string(e->new_state),
                  msg ? ": " : "", msg ? msg : "");
    }
    stream->journal_r = w;
}

static void on_stream_state_changed(void *data, enum pw_stream_state old,
                                    enum pw_stream_state state, const char *error)
{
    struct pipewire_stream *stream = data;

    /* PW loop thread, lock held: record only, no Wine logging. */
    stream_journal_record(stream, old, state, error);
    if (state == PW_STREAM_STATE_ERROR)
    {
        copy_cstr(stream->last_error, sizeof(stream->last_error), error);
        stream->pending_error = TRUE;
    }
    /* A failed connect is create_stream's error, not a disconnect. */
    if ((state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) &&
        (old == PW_STREAM_STATE_PAUSED || old == PW_STREAM_STATE_STREAMING))
        stream_mark_disconnected(stream, core_dead ? DisconnectReasonServerShutdown
                                                   : DisconnectReasonDeviceRemoval);
    if (pw_loop_global)
        pw_thread_loop_signal(pw_loop_global, false);
}

static void on_stream_process(void *data)
{
    struct pipewire_stream *stream = data;
    struct pw_buffer *b;
    struct spa_buffer *buf;
    struct spa_data *d;

    stream->cb_seq++;
    CB_MARK(stream, CB_ENTER);

    if (!(b = pw_stream_dequeue_buffer(stream->pw)))
        return;
    buf = b->buffer;
    if (!buf || !buf->n_datas || !buf->datas ||
        !(d = &buf->datas[0])->data || !d->chunk)
    {
        __atomic_add_fetch(&stream->bad_buffer_count, 1, __ATOMIC_RELAXED);
        if (stream->dataflow == eCapture)
        {
            stream->cap_lost = TRUE;
        }
        pw_stream_queue_buffer(stream->pw, b);
        return;
    }
    CB_MARK(stream, CB_BODY);

    if (stream->dataflow == eRender)
    {
        UINT32 maxsize = d->maxsize;
        UINT32 req_frames, need_bytes, n, c;
        SIZE_T cycle;
        BOOL priming;
        float vol[PW_CHANNELS_MAX];

        if (!b->requested || b->requested > maxsize / stream->frame_size)
            req_frames = maxsize / stream->frame_size;
        else
            req_frames = (UINT32)b->requested;
        need_bytes = req_frames * stream->frame_size;

        if (__atomic_load_n(&stream->started, __ATOMIC_ACQUIRE))
        {
            /* copy_from_ring wraps once, so a count above the ring size
             * would read past the allocation. */
            n = min(need_bytes, __atomic_load_n(&stream->pa_held_bytes, __ATOMIC_ACQUIRE));
            n = min(n, stream->real_bufsize_bytes);
            cycle = update_cycle_bytes(stream, need_bytes);
            /* One silent cycle builds the reserve.  The resampler varies the size a little. */
            priming = is_double_buffered(stream) &&
                      cycle > stream->primed_cycle + stream->primed_cycle / 4;
            if (priming)
            {
                if (n >= cycle)
                    stream->primed_cycle = cycle;
                n = 0;
            }
            copy_from_ring(d->data, stream->local_buffer, stream->real_bufsize_bytes,
                           stream->pa_offs_bytes, n);
            for (c = 0; c < stream->info.channels; c++)
                __atomic_load(&stream->vol[c], &vol[c], __ATOMIC_ACQUIRE);
            apply_volume(stream, vol, d->data, n);
            if (n < need_bytes)
            {
                silence_buffer(stream->info.format, (BYTE *)d->data + n, need_bytes - n);
                if (!priming)
                    __atomic_add_fetch(&stream->underrun_count, 1, __ATOMIC_RELAXED);
            }
            stream->pa_offs_bytes = (stream->pa_offs_bytes + n) % stream->real_bufsize_bytes;
            __atomic_sub_fetch(&stream->pa_held_bytes, n, __ATOMIC_RELEASE);
        }
        else
            silence_buffer(stream->info.format, d->data, need_bytes);

        d->chunk->offset = 0;
        d->chunk->stride = stream->frame_size;
        d->chunk->size = need_bytes;
        b->size = req_frames;
    }
    else /* eCapture */
    {
        if (__atomic_load_n(&stream->started, __ATOMIC_ACQUIRE) && stream->capture_ring)
        {
            UINT32 offs = min(d->chunk->offset, d->maxsize);
            UINT32 avail = min(d->chunk->size, d->maxsize - offs);
            const BYTE *src = (const BYTE *)d->data + offs;
            SIZE_T n = avail;

            update_cycle_bytes(stream, n);

            /* cap_w_fill carries across callbacks, so a partial frame would
             * rotate channels for the rest of the stream: drop it and flag the
             * loss.  Must precede the ring clamp, which derives src from n. */
            if (n % stream->frame_size)
            {
                n -= n % stream->frame_size;
                __atomic_add_fetch(&stream->bad_buffer_count, 1, __ATOMIC_RELAXED);
                stream->cap_lost = TRUE;
            }

            /* A chunk larger than the whole ring can only be represented by
             * its tail, which is the newest audio in it. */
            if (n > stream->capture_ring_size)
            {
                src += n - stream->capture_ring_size;
                n = stream->capture_ring_size;
                __atomic_add_fetch(&stream->overrun_count, 1, __ATOMIC_RELAXED);
                stream->cap_lost = TRUE;
            }

            while (n)
            {
                struct cap_slot *slot;
                SIZE_T take;

                if (!stream->cap_filling && !cap_acquire_slot(stream))
                {
                    /* Every slot is held by the consumer: drop the rest of
                     * the chunk and flag the gap. */
                    __atomic_add_fetch(&stream->overrun_count, 1, __ATOMIC_RELAXED);
                    stream->cap_lost = TRUE;
                    break;
                }
                slot = &stream->cap_slots[stream->cap_w_slot];
                take = min(n, stream->period_bytes - stream->cap_w_fill);
                memcpy(stream->capture_ring + stream->cap_w_slot * stream->period_bytes +
                       stream->cap_w_fill, src, take);
                stream->cap_w_fill += take;
                src += take;
                n -= take;
                if (stream->cap_w_fill == stream->period_bytes)
                {
                    /* Only the producer can transition a FILLING slot. */
                    slot->disc = stream->cap_lost;
                    stream->cap_lost = FALSE;
                    __atomic_store_n(&slot->word,
                                     CAP_WORD(stream->cap_w_seq, CAP_FULL), __ATOMIC_RELEASE);
                    stream->cap_w_seq = (stream->cap_w_seq + 1) & CAP_SEQ_MAX;
                    stream->cap_filling = FALSE;
                    stream->cap_w_slot = (stream->cap_w_slot + 1) % stream->cap_n_slots;
                    stream->cap_w_fill = 0;
                }
            }
        }
    }

    pw_stream_queue_buffer(stream->pw, b);
    CB_MARK(stream, CB_DONE);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .process = on_stream_process,
};

/* Called with the loop lock held. Emits one WARN per pending ERROR episode. */
static BOOL stream_valid(struct pipewire_stream *stream)
{
    enum pw_stream_state st;

    if (!stream)
        return FALSE;
    stream_journal_flush(stream);
    if (stream->pending_error)
    {
        if (stream->pw)
            st = pw_stream_get_state(stream->pw, NULL);
        else
            st = PW_STREAM_STATE_ERROR;
        WARN("stream %p saw error (now %s): %s.\n", stream,
             pw_stream_state_as_string(st),
             debugstr_a(stream->last_error[0] ? stream->last_error : NULL));
        stream->pending_error = FALSE;
    }
    if (!stream->pw || __atomic_load_n(&stream->disconnect, __ATOMIC_ACQUIRE))
        return FALSE;
    st = pw_stream_get_state(stream->pw, NULL);
    return st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING;
}

/* Called with device_lists_mutex held. */
static BOOL device_is_sink(const char *device)
{
    struct pw_phys_device *dev;
    LIST_FOR_EACH_ENTRY(dev, &g_render_devices, struct pw_phys_device, entry)
        if (!strcmp(device, dev->pw_name))
            return TRUE;
    return FALSE;
}

/* Called with the loop lock held.  Waits out CONNECTING so the caller sees a
 * stream that has either negotiated or failed, never one still in flight. */
static HRESULT stream_await_ready(struct pipewire_stream *stream)
{
    enum pw_stream_state st;
    const char *error = NULL;
    int tries;

    for (tries = 0; tries < 10; tries++)
    {
        st = pw_stream_get_state(stream->pw, NULL);
        if (st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING)
            return S_OK;
        if (st == PW_STREAM_STATE_ERROR || st == PW_STREAM_STATE_UNCONNECTED)
        {
            pw_stream_get_state(stream->pw, &error);
            WARN("stream %p connect failed: %s.\n", stream, debugstr_a(error));
            return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        }
        if (pw_thread_loop_timed_wait(pw_loop_global, 1) != 0)
            break;
    }
    st = pw_stream_get_state(stream->pw, &error);
    if (st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING)
        return S_OK;
    WARN("stream %p connect timed out in state %d: %s.\n", stream, st, debugstr_a(error));
    return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
}

/* ERR: the alternative is a SIGKILL with no diagnostic, and the reporter will
 * not have set WINEDEBUG. */
static void rt_gate_report(UINT64 soft, UINT64 hard, BOOL late)
{
    char buf[32];

    ERR("audio dispatch: realtime CPU budget %s is under the %u us floor, %s "
        "without RT_PROCESS.  session=%016llx\n",
        rt_time_str(buf, sizeof(buf), soft), RT_TIME_FLOOR_USEC,
        late ? "reconnecting" : "connecting", (unsigned long long)dispatch_token);

    if (hard < RT_TIME_FLOOR_USEC)
        ERR("audio dispatch: the hard limit is %s and cannot be raised unprivileged "
            "(rtkit, or WINEPIPEWIRE_RT=0).  session=%016llx\n",
            rt_time_str(buf, sizeof(buf), hard), (unsigned long long)dispatch_token);
}

/* PIPEWIRE_PROPS or stream.rules can override RT_PROCESS through
 * node.loop.class and re-enable node.async, so report where the callback
 * really runs, once per (dataflow, requested, effective, async) combination.
 * Called with the loop lock held. */
static void report_dispatch_mode(struct pipewire_stream *stream, BOOL rt_render)
{
    struct pw_loop *dl = pw_stream_get_data_loop(stream->pw);
    const struct pw_properties *sprops = pw_stream_get_properties(stream->pw);
    const char *async = sprops ? pw_properties_get(sprops, PW_KEY_NODE_ASYNC) : NULL;
    const BOOL want_data = rt_render && stream->dataflow == eRender;
    const BOOL got_data = dl != pw_thread_loop_get_loop(pw_loop_global);
    const BOOL async_on = async && pw_properties_parse_bool(async);
    const UINT32 bit = 1u << ((stream->dataflow == eRender ? 8 : 0) |
                              (want_data ? 4 : 0) | (got_data ? 2 : 0) |
                              (async_on ? 1 : 0));
    static UINT32 reported;
    const char *flow, *req, *eff, *name;
    UINT64 rt_soft;
    char rt_buf[32];

    if (reported & bit)
        return;
    reported |= bit;

    rt_time_limit(&rt_soft, NULL);
    flow = stream->dataflow == eRender ? "render" : "capture";
    req = want_data ? "data-thread" : "driver-loop";
    eff = got_data ? "data-thread" : "driver-loop";
    name = dl && dl->name ? dl->name : "?";

    if (want_data != got_data)
    {
        ERR("audio dispatch: %s requested %s, effective %s, node.async=%s, "
            "loop \"%s\", rttime=%s, MISMATCH: %s.  session=%016llx\n", flow, req, eff,
            async ? async : "unset", name, rt_time_str(rt_buf, sizeof(rt_buf), rt_soft),
            want_data ? "RT_PROCESS is not in force"
                      : "node.loop.class moved processing off the driver loop, unvalidated",
            (unsigned long long)dispatch_token);
        return;
    }

    WARN("audio dispatch: %s requested %s, effective %s, node.async=%s, "
         "loop \"%s\", rttime=%s, session=%016llx\n", flow, req, eff,
         async ? async : "unset", name,
         rt_time_str(rt_buf, sizeof(rt_buf), rt_soft),
         (unsigned long long)dispatch_token);

    if (want_data == async_on)
        WARN("audio dispatch: node.async=%s contradicts %s, a stream.rules or "
             "PIPEWIRE_PROPS override is in effect.  session=%016llx\n",
             async ? async : "absent", req, (unsigned long long)dispatch_token);
}

/* Called with the loop lock held.  The caller resolves capture_sink before
 * taking it, as device_is_sink must not run under the loop lock. */
static HRESULT pipewire_stream_connect(struct pipewire_stream *stream, const char *device,
                                       const WCHAR *appname, BOOL capture_sink)
{
    struct pw_properties *props;
    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    SIZE_T period_frames;
    char *app;
    const char *role;
    static LONG stream_number;
    char media_name[32];

    props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio",
                              PW_KEY_MEDIA_CATEGORY,
                              stream->dataflow == eRender ? "Playback" : "Capture",
                              NULL);
    if (!props)
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;

    app = app_name_from_wstr(appname);
    if (app)
    {
        pw_properties_set(props, PW_KEY_APP_NAME, app);
        pw_properties_set(props, PW_KEY_NODE_NAME, app);
        pw_properties_set(props, PW_KEY_NODE_DESCRIPTION, app);
    }
    else
        pw_properties_set(props, PW_KEY_NODE_NAME, "winepipewire");
    /* PW_KEY_NODE_LATENCY takes a UINT32 frame count, which a 64-bit SIZE_T
     * period can exceed: refuse rather than narrow. */
    period_frames = stream->period_bytes / stream->frame_size;
    if (period_frames > UINT32_MAX)
    {
        free(app);
        pw_properties_free(props);
        return E_INVALIDARG;
    }
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%u/%u",
                       (UINT32)period_frames, stream->info.rate);
    /* Only an idle graph follows, and only to a rate the user allows. */
    if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
        pw_properties_setf(props, PW_KEY_NODE_RATE, "1/%u", stream->info.rate);
    /* The synthetic default endpoint has an empty name.  Leaving target.object
     * unset there lets PIPEWIRE_NODE route it, as libpipewire does itself.
     * A named endpoint's stream must fail when that node is missing, as it does
     * on Windows, instead of being linked to another sink by the session
     * manager: dont-reconnect covers removal while linked, dont-fallback a
     * target absent at connect. The resulting stream error invalidates it. */
    if (device && device[0])
    {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, device);
        pw_properties_set(props, PW_KEY_NODE_DONT_RECONNECT, "true");
        pw_properties_set(props, "node.dont-fallback", "true");
    }
    if (stream->dataflow == eCapture &&
        ((stream->flags & AUDCLNT_STREAMFLAGS_LOOPBACK) || capture_sink))
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
    /* The session manager moves a capture stream carrying the Communication
     * role onto a Bluetooth headset's hands-free source, where the profile
     * autoswitch no longer counts it. */
    if (stream->dataflow == eRender && (role = media_role_from_category(stream->category)))
        pw_properties_set(props, PW_KEY_MEDIA_ROLE, role);

    /* libpipewire copies this into media.name, which applets print next to
     * application.name, so the app name here would show up twice. */
    snprintf(media_name, sizeof(media_name), "audio stream #%d",
             (int)InterlockedIncrement(&stream_number));
    stream->pw = pw_stream_new(pw_core_global, media_name, props);
    free(app);
    if (!stream->pw)
    {
        WARN("pw_stream_new failed.\n");
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    }

    pw_stream_add_listener(stream->pw, &stream->stream_listener, &stream_events, stream);

    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &stream->info);
    if (!params[0])
    {
        WARN("spa_format_audio_raw_build overflowed for stream %p.\n", stream);
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    }

    {
        enum pw_stream_flags flags = PW_STREAM_FLAG_AUTOCONNECT |
                                     PW_STREAM_FLAG_MAP_BUFFERS |
                                     PW_STREAM_FLAG_INACTIVE;
        enum pw_direction dir = stream->dataflow == eRender ?
                                PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT;
        UINT64 rt_soft, rt_hard;
        HRESULT hr;
        int rc;

        /* With RT_PROCESS, module-rt promotes the data thread to a realtime
         * policy, judged against the process-wide RLIMIT_RTTIME.  With a zero
         * budget the kernel SIGKILLs it on its first quantum, never sending the
         * catchable SIGXCPU.  Zero is inherited: module-rt on the RTKit path
         * clamps both limits to what the portal advertises, zero without
         * rtkit, and the clamp survives exec.  Check before arming, since the
         * loop already runs during negotiation. */
        rt_time_limit(&rt_soft, &rt_hard);
        if (rt_render && stream->dataflow == eRender)
        {
            if (rt_soft < RT_TIME_FLOOR_USEC)
            {
                rt_gate_report(rt_soft, rt_hard, FALSE);
                rt_render = FALSE;
            }
            else
                flags |= PW_STREAM_FLAG_RT_PROCESS;
        }

        rc = pw_stream_connect(stream->pw, dir, PW_ID_ANY, flags, params, 1);
        if (rc < 0)
        {
            WARN("pw_stream_connect failed for stream %p: %d.\n", stream, rc);
            return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        }

        if (FAILED(hr = stream_await_ready(stream)))
            return hr;

        /* The budget may have been clamped while connecting.  The thread is
         * already promoted, but reconnecting bounds the damage to this stream
         * and clearing rt_render (under the loop lock) covers later ones. */
        rt_time_limit(&rt_soft, &rt_hard);
        if ((flags & PW_STREAM_FLAG_RT_PROCESS) && rt_soft < RT_TIME_FLOOR_USEC)
        {
            rt_gate_report(rt_soft, rt_hard, TRUE);
            rt_render = FALSE;
            rc = pw_stream_disconnect(stream->pw);
            if (rc < 0)
            {
                WARN("pw_stream_disconnect failed for stream %p: %d.\n", stream, rc);
                return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
            }
            rc = pw_stream_connect(stream->pw, dir, PW_ID_ANY,
                                   flags & ~PW_STREAM_FLAG_RT_PROCESS, params, 1);
            if (rc < 0)
            {
                WARN("pw_stream_connect failed for stream %p: %d.\n", stream, rc);
                return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
            }
            if (FAILED(hr = stream_await_ready(stream)))
                return hr;
        }
    }

    report_dispatch_mode(stream, rt_render);

    return S_OK;
}

/* mmdevapi's adjust_timing never clamps the duration down, so the byte sizes
 * below can overflow SIZE_T, which is 32-bit under WoW64.  Callers fail with
 * E_OUTOFMEMORY, like winealsa and winepulse. */
static BOOL size_mul(SIZE_T a, SIZE_T b, SIZE_T *out)
{
    if (b && a > SIZE_MAX / b)
        return FALSE;
    *out = a * b;
    return TRUE;
}

static BOOL size_add(SIZE_T a, SIZE_T b, SIZE_T *out)
{
    if (a > SIZE_MAX - b)
        return FALSE;
    *out = a + b;
    return TRUE;
}

/* Size an allocation with a tail array after head_bytes of audio.  Frames can
 * be 1, 3 or 6 bytes, so head_bytes need not be aligned, but ACPacket list
 * pointers and cap_slot atomics must be.  Returns FALSE on overflow. */
static BOOL aligned_tail(SIZE_T head_bytes, SIZE_T align, SIZE_T count, SIZE_T elem_size,
                         SIZE_T *tail_offs, SIZE_T *total)
{
    SIZE_T tail_bytes;

    if (!size_add(head_bytes, align - 1, tail_offs))
        return FALSE;
    *tail_offs &= ~(align - 1);
    if (!size_mul(count, elem_size, &tail_bytes))
        return FALSE;
    return size_add(*tail_offs, tail_bytes, total);
}

/* Shared by the create error path and release.  tmp_buffer is allocated
 * lazily, so it is always NULL on the create path. */
static void free_stream(struct pipewire_stream *stream)
{
    SIZE_T size;

    if (stream->tmp_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
    }
    if (stream->local_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size,
                            MEM_RELEASE);
    }
    if (stream->capture_ring)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->capture_ring, &size,
                            MEM_RELEASE);
    }
    free(stream->device);
    free(stream);
}

static NTSTATUS pipewire_create_stream(void *args)
{
    struct create_stream_params *params = args;
    struct pipewire_stream *stream;
    SIZE_T bufsize_bytes, size;
    UINT32 ring_buffers;
    BOOL capture_sink;
    UINT32 i;
    HRESULT hr;

    TRACE("flow %d share %#x flags %#x period %lld dur %lld fmt %uch/%uHz/%ubit dev %s name %s.\n",
          params->flow, params->share, params->flags, (long long)params->period,
          (long long)params->duration, params->fmt->nChannels, params->fmt->nSamplesPerSec,
          params->fmt->wBitsPerSample, debugstr_a(params->device), debugstr_w(params->name));
    if (!pw_loop_global)
    {
        WARN("PipeWire main loop not running.\n");
        params->result = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        return STATUS_SUCCESS;
    }

    /* Outside the loop lock, so the two locks never nest. */
    if (params->share == AUDCLNT_SHAREMODE_EXCLUSIVE &&
        FAILED(params->result = check_exclusive_format(params->flow, params->device, params->fmt)))
        return STATUS_SUCCESS;
    pthread_mutex_lock(&device_lists_mutex);
    capture_sink = params->flow == eCapture && params->device && params->device[0] &&
                   device_is_sink(params->device);
    pthread_mutex_unlock(&device_lists_mutex);

    pw_thread_loop_lock(pw_loop_global);

    if (FAILED(hr = pipewire_connect(params->name)))
    {
        params->result = hr;
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    if (!(stream = calloc(1, sizeof(*stream))))
    {
        WARN("Out of memory allocating stream.\n");
        params->result = E_OUTOFMEMORY;
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    stream->dataflow = params->flow;
    for (i = 0; i < ARRAY_SIZE(stream->vol); ++i)
        stream->vol[i] = 1.f;

    hr = pipewire_info_from_waveformat(&stream->info, params->fmt);
    TRACE("Obtaining format returns %08x\n", (unsigned)hr);
    if (FAILED(hr))
        goto exit;

    stream->frame_size = spa_format_bytes(stream->info.format) * stream->info.channels;
    if (!stream->frame_size)
    {
        hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
        goto exit;
    }

    stream->def_period = params->period;
    stream->flags = params->flags;
    stream->category = params->category;
    stream->share = params->share;

    if (!(stream->device = strdup(params->device ? params->device : "")))
    {
        WARN("Out of memory duplicating device name.\n");
        hr = E_OUTOFMEMORY;
        goto exit;
    }

    if (!calc_period_bytes(params->period, stream->info.rate, 10000000,
                           stream->frame_size, &stream->period_bytes))
    {
        WARN("Invalid period: %lld hns at %u Hz.\n", (long long)params->period, stream->info.rate);
        hr = E_INVALIDARG;
        goto exit;
    }
    if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
    {
        /* A timer that is not exact to the frame drifts against the graph. */
        stream->period_num = stream->period_bytes / stream->frame_size;
        stream->period_denom = stream->info.rate;
    }
    else
    {
        stream->period_num = params->period / 10;
        stream->period_denom = 1000000;
    }

    {
        UINT64 frames;
        BOOL ok = params->duration >= 0 && stream->info.rate &&
                  (UINT64)params->duration <= (UINT64_MAX - 9999999) / stream->info.rate;

        /* The check above rules out a wrapped product. */
        if (ok)
        {
            frames = ((UINT64)params->duration * stream->info.rate + 9999999) / 10000000;
            if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
            {
                UINT64 period_frames = stream->period_bytes / stream->frame_size;
                frames = (frames + period_frames / 2) / period_frames * period_frames;
            }
            /* Frame counts are UINT32 in get_buffer_size and the ring
             * cursors, and zero frames would make real_bufsize_bytes a zero
             * divisor. */
            ok = frames && frames <= UINT32_MAX;
        }
        if (ok)
            ok = size_mul((SIZE_T)frames, stream->frame_size, &bufsize_bytes);
        if (!ok)
        {
            WARN("Buffer duration %lld hns at %u Hz is out of range.\n",
                 (long long)params->duration, stream->info.rate);
            hr = E_OUTOFMEMORY;
            goto exit;
        }
        stream->bufsize_frames = (SIZE_T)frames;
    }

    hr = pipewire_stream_connect(stream, params->device, params->name, capture_sink);
    if (FAILED(hr))
        goto exit;

    stream->rate_connected = stream->info.rate;

    /* The app queues two buffers at most.  One more covers the phase between timer and
     * graph, 200 ms a long graph cycle. */
    if (is_double_buffered(stream) ||
        (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE && stream->dataflow == eRender))
        ring_buffers = 3 + stream->info.rate / 5 / stream->bufsize_frames;
    else
        ring_buffers = stream->dataflow == eRender ? 2 : 1;

    list_init(&stream->packet_free_head);
    list_init(&stream->packet_filled_head);
    if (stream->dataflow == eRender)
    {
        if (!size_mul(bufsize_bytes, ring_buffers, &stream->real_bufsize_bytes) ||
            stream->real_bufsize_bytes > UINT32_MAX)
        {
            WARN("Render buffer size too large (%lu frames).\n",
                 (unsigned long)stream->bufsize_frames);
            hr = E_OUTOFMEMORY;
            goto exit;
        }
        size = stream->real_bufsize_bytes;
        if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer,
                                    zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
        {
            WARN("Out of memory allocating render buffer (%lu bytes).\n", (unsigned long)size);
            hr = E_OUTOFMEMORY;
        }
    }
    else
    {
        UINT32 capture_packets;
        SIZE_T slots_offs, packets_offs, unalign;

        if ((unalign = bufsize_bytes % stream->period_bytes))
        {
            if (!size_add(bufsize_bytes, stream->period_bytes - unalign, &bufsize_bytes))
            {
                WARN("Capture buffer size overflows aligning to the period.\n");
                hr = E_OUTOFMEMORY;
                goto exit;
            }
        }
        stream->bufsize_frames = bufsize_bytes / stream->frame_size;
        if (!size_mul(bufsize_bytes, ring_buffers, &stream->real_bufsize_bytes) ||
            stream->real_bufsize_bytes > UINT32_MAX)
        {
            WARN("Capture buffer size too large (%lu frames).\n",
                 (unsigned long)stream->bufsize_frames);
            hr = E_OUTOFMEMORY;
            goto exit;
        }
        capture_packets = stream->real_bufsize_bytes / stream->period_bytes;

        if (!aligned_tail(stream->real_bufsize_bytes, _Alignof(ACPacket),
                          capture_packets, sizeof(ACPacket), &packets_offs, &size))
        {
            WARN("Capture buffer size overflows (%u packets).\n", capture_packets);
            hr = E_OUTOFMEMORY;
            goto exit;
        }
        if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer,
                                    zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
        {
            WARN("Out of memory allocating capture buffer (%lu bytes).\n", (unsigned long)size);
            hr = E_OUTOFMEMORY;
        }
        else if ((UINT_PTR)((char *)stream->local_buffer + packets_offs) & (_Alignof(ACPacket) - 1))
        {
            WARN("Capture packet array misaligned at %p.\n",
                 (char *)stream->local_buffer + packets_offs);
            hr = E_FAIL;
        }
        else
        {
            ACPacket *cur_packet = (ACPacket *)((char *)stream->local_buffer + packets_offs);
            BYTE *data = stream->local_buffer;
            silence_buffer(stream->info.format, stream->local_buffer, stream->real_bufsize_bytes);
            for (i = 0; i < capture_packets; ++i, ++cur_packet)
            {
                list_add_tail(&stream->packet_free_head, &cur_packet->entry);
                cur_packet->data = data;
                data += stream->period_bytes;
            }

            stream->cap_n_slots = stream->real_bufsize_bytes / stream->period_bytes;
            stream->capture_ring_size = stream->real_bufsize_bytes;
            if (!aligned_tail(stream->capture_ring_size, _Alignof(struct cap_slot),
                              stream->cap_n_slots, sizeof(*stream->cap_slots),
                              &slots_offs, &size))
            {
                WARN("Capture ring size overflows (%u slots).\n", stream->cap_n_slots);
                hr = E_OUTOFMEMORY;
                goto exit;
            }
            if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->capture_ring,
                                        zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
            {
                WARN("Out of memory allocating capture ring (%lu bytes).\n", (unsigned long)size);
                hr = E_OUTOFMEMORY;
            }
            else
            {
                stream->cap_slots = (struct cap_slot *)(stream->capture_ring + slots_offs);
                /* Page-aligned memory and a rounded offset cannot trip this,
                 * but never run the atomics on a misaligned word. */
                if ((UINT_PTR)stream->cap_slots & (_Alignof(struct cap_slot) - 1))
                {
                    WARN("Capture slot array misaligned at %p.\n", stream->cap_slots);
                    hr = E_FAIL;
                }
            }
        }
    }

exit:
    /* A daemon that is shutting down still accepts the connection. */
    if (hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED && core_dead)
        hr = AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (FAILED(params->result = hr))
    {
        if (stream->pw)
        {
            pw_stream_destroy(stream->pw);
            stream->pw = NULL;
        }
        free_stream(stream);
    }

    if (SUCCEEDED(hr))
    {
        list_add_tail(&g_streams, &stream->entry);
        *params->channel_count = stream->info.channels;
        *params->stream = (stream_handle)(UINT_PTR)stream;
        TRACE("created stream %p, %u channels.\n", stream, stream->info.channels);
    }
    else
        WARN("failed: %#x.\n", (unsigned)hr);
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_release_stream(void *args)
{
    struct release_stream_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    struct pipewire_period *dead_period = NULL;

    pw_thread_loop_lock(pw_loop_global);
    TRACE("stream %p.\n", stream);
    {
        UINT32 under = __atomic_load_n(&stream->underrun_count, __ATOMIC_RELAXED);
        UINT32 over = __atomic_load_n(&stream->overrun_count, __ATOMIC_RELAXED);
        UINT32 bad = __atomic_load_n(&stream->bad_buffer_count, __ATOMIC_RELAXED);
        UINT32 mark = __atomic_load_n(&stream->cb_mark, __ATOMIC_RELAXED);
        const char *err = stream->last_error[0] ? stream->last_error : NULL;

        stream_journal_flush(stream);
        TRACE("stream %p final cb_seq %u last phase %u last_error %s.\n", stream,
              stream->cb_seq, mark & 3, debugstr_a(err));
        if (under || over || bad)
            WARN("stream %p underran %u times, overran %u times, bad buffers %u, "
                 "cb_seq %u last phase %u last_error %s.\n", stream,
                 under, over, bad, stream->cb_seq, mark & 3, debugstr_a(err));
    }
    if (stream->period)
    {
        struct pipewire_period *period = stream->period;

        if (period->timer_stream == stream)
        {
            period->timer_stream = NULL;
            period->grid_valid = FALSE;
        }
        list_remove(&stream->period_entry);
        stream->period = NULL;
        if (list_empty(&period->streams))
        {
            list_remove(&period->entry);
            __atomic_store_n(&period->please_quit, 1, __ATOMIC_RELEASE);
            dead_period = period;
        }
    }
    if (stream->pw)
    {
        spa_hook_remove(&stream->stream_listener);
        pw_stream_destroy(stream->pw);
        stream->pw = NULL;
    }
    list_remove(&stream->entry);
    pw_thread_loop_unlock(pw_loop_global);

    if (dead_period)
    {
        NtWaitForSingleObject(dead_period->timer_thread, FALSE, NULL);
        NtClose(dead_period->timer_thread);
        free(dead_period->device);
        free(dead_period);
    }

    free_stream(stream);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* Claim the oldest published slot for the timer thread.  The claim exchanges
 * the whole word, so the slot owned is exactly the one the scan chose. */
static struct cap_slot *cap_claim_slot(struct pipewire_stream *stream, UINT32 *out_idx,
                                      UINT32 *out_seq)
{
    UINT32 pass;

    for (pass = 0; pass < stream->cap_n_slots; pass++)
    {
        UINT32 best = stream->cap_n_slots, best_word = 0, i;

        for (i = 0; i < stream->cap_n_slots; i++)
        {
            UINT32 w = __atomic_load_n(&stream->cap_slots[i].word, __ATOMIC_ACQUIRE);

            if (CAP_STATE(w) != CAP_FULL)
                continue;
            if (best == stream->cap_n_slots || cap_seq_before(w, best_word))
            {
                best = i;
                best_word = w;
            }
        }
        if (best == stream->cap_n_slots)
            return NULL;

        /* Fails if the producer evicted and republished the slot since the
         * scan, so nothing is delivered out of order. */
        if (__atomic_compare_exchange_n(&stream->cap_slots[best].word, &best_word,
                                        CAP_WORD(CAP_SEQ(best_word), CAP_INUSE),
                                        FALSE, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
        {
            *out_idx = best;
            *out_seq = CAP_SEQ(best_word);
            return &stream->cap_slots[best];
        }
    }
    return NULL;
}

/* Timer thread, loop lock held: ntdll (QPC) is legal here.  Touches only
 * slots it has claimed. */
static void pipewire_read(struct pipewire_stream *stream)
{
    SIZE_T max_held = stream->real_bufsize_bytes;
    struct cap_slot *slot;
    UINT32 idx, seq;

    /* The app takes one packet per event, so a longer queue would stay as latency. */
    if (is_double_buffered(stream))
        max_held = 3 * stream->period_bytes +
                   __atomic_load_n(&stream->cycle_bytes, __ATOMIC_RELAXED);

    while ((slot = cap_claim_slot(stream, &idx, &seq)))
    {
        ACPacket *p, *next;
        LARGE_INTEGER stamp;

        if (stream->held_bytes >= max_held ||
            !(p = (ACPacket *)list_head(&stream->packet_free_head)))
        {
            p = (ACPacket *)list_head(&stream->packet_filled_head);
            if (!p)
            {
                __atomic_store_n(&slot->word, CAP_WORD(seq, CAP_FULL), __ATOMIC_RELEASE);
                return;
            }
            /* Recycle the oldest packet, like the ring, and flag its
             * successor, which now follows the gap.  The free list is empty or
             * three packets are held, so the successor exists. */
            next = (ACPacket *)p->entry.next;
            next->discont = 1;
        }
        else
        {
            stream->held_bytes += stream->period_bytes;
        }
        NtQueryPerformanceCounter(&stamp, NULL);
        p->qpcpos = stamp.QuadPart;
        /* A skipped sequence means an eviction just before this slot.
         * slot->disc covers losses that remove no sequence.  cap_next_seq
         * starts at zero so slots evicted before the first claim count too. */
        p->discont = slot->disc || seq != stream->cap_next_seq;
        /* For capture clock_written counts everything captured, evicted periods included. */
        stream->clock_written += (UINT64)((seq - stream->cap_next_seq) & CAP_SEQ_MAX) *
                                 stream->period_bytes;
        p->devpos = stream->clock_written;
        stream->clock_written += stream->period_bytes;
        stream->cap_next_seq = (seq + 1) & CAP_SEQ_MAX;
        list_remove(&p->entry);
        list_add_tail(&stream->packet_filled_head, &p->entry);

        memcpy(p->data, stream->capture_ring + (SIZE_T)idx * stream->period_bytes,
               stream->period_bytes);
        __atomic_store_n(&slot->word, CAP_WORD(seq, CAP_FREE), __ATOMIC_RELEASE);
    }
}

/* Timer thread, loop lock held.  Without the wait, a late graph would add delay that never goes
 * away.  A graph that stopped for a second must not block the app. */
static BOOL graph_is_behind(struct pipewire_stream *stream, UINT64 period_usec)
{
    SIZE_T cycle = __atomic_load_n(&stream->cycle_bytes, __ATOMIC_RELAXED);
    UINT32 mark = __atomic_load_n(&stream->cb_mark, __ATOMIC_RELAXED);

    if (stream->share != AUDCLNT_SHAREMODE_EXCLUSIVE || !cycle)
        return FALSE;
    stream->stalled_usec = mark == stream->stalled_mark ? stream->stalled_usec + period_usec : 0;
    stream->stalled_mark = mark;
    return stream->stalled_usec < 1000000 &&
           __atomic_load_n(&stream->pa_held_bytes, __ATOMIC_ACQUIRE) >
           stream->held_bytes + cycle + stream->period_bytes;
}

/* Timer thread, loop lock held. */
static void pipewire_advance(struct pipewire_stream *stream, UINT64 period_usec)
{
    if (stream->dataflow == eRender)
    {
        UINT32 adv = min(stream->period_bytes, stream->held_bytes);
        LARGE_INTEGER stamp;

        /* Waiting keeps pa_held_bytes of an exclusive stream within the ring. */
        if (is_double_buffered(stream))
            stream->buffer_due =
                    __atomic_load_n(&stream->pa_held_bytes, __ATOMIC_ACQUIRE) <=
                    stream->held_bytes + __atomic_load_n(&stream->cycle_bytes, __ATOMIC_RELAXED);
        else
            stream->buffer_due = !graph_is_behind(stream, period_usec);
        if (stream->buffer_due)
        {
            stream->lcl_offs_bytes += adv;
            stream->lcl_offs_bytes %= stream->real_bufsize_bytes;
            stream->held_bytes -= adv;
            NtQueryPerformanceCounter(&stamp, NULL);
            stream->clock_qpc = stamp.QuadPart;
        }
    }
    else
    {
        pipewire_read(stream);
        stream->buffer_due = stream->held_bytes != 0;
    }

    if (!is_double_buffered(stream))
        return;

    /* Some apps wait for the event without a timeout, so a stuck graph must not stop it. */
    stream->stalled_usec = stream->buffer_due ? 0 : stream->stalled_usec + period_usec;
    if (stream->stalled_usec >= 1000000 + period_usec ||
        __atomic_load_n(&stream->disconnect, __ATOMIC_ACQUIRE))
        stream->buffer_due = TRUE;
}

static void pipewire_period_timer_loop(void *args)
{
    struct pipewire_period *period = args;
    const UINT64 period_usec = period->num * 1000000 / period->denom;
    struct pipewire_stream *stream;
    LARGE_INTEGER delay, slice;
    struct pw_time pwt;
    UINT64 now = 0, step;

    delay.QuadPart = -(INT64)period_usec * 10;

    while (!__atomic_load_n(&period->please_quit, __ATOMIC_ACQUIRE))
    {
        INT64 adjust = 0;
        int have_now = 0;

        /* release_stream waits for this thread, so a long period must not be one sleep. */
        do
        {
            slice.QuadPart = max(delay.QuadPart, -2000000);
            NtDelayExecution(FALSE, &slice);
            delay.QuadPart -= slice.QuadPart;
        } while (delay.QuadPart < 0 && !__atomic_load_n(&period->please_quit, __ATOMIC_ACQUIRE));

        pw_thread_loop_lock(pw_loop_global);

        if (period->timer_stream &&
            (!period->timer_stream->started || !period->timer_stream->pw))
        {
            period->timer_stream = NULL;
            period->grid_valid = FALSE;
        }
        if (!period->timer_stream)
        {
            LIST_FOR_EACH_ENTRY(stream, &period->streams, struct pipewire_stream, period_entry)
            {
                if (stream->started && stream->pw)
                {
                    period->timer_stream = stream;
                    period->grid_valid = FALSE;
                    break;
                }
            }
        }

        if (period->timer_stream && period->timer_stream->pw &&
            pw_stream_get_time_n(period->timer_stream->pw, &pwt, sizeof(pwt)) == 0 &&
            pwt.now && pwt.rate.denom)
        {
            struct timespec ts;
            UINT64 mono_ns;

            clock_gettime(CLOCK_MONOTONIC, &ts);
            mono_ns = (UINT64)ts.tv_sec * 1000000000 + ts.tv_nsec;

            /* pwt only advances once per graph cycle, so a period grid steered
             * by it directly jitters whenever the quantum does not divide the
             * period.  Extrapolate to now, like PA_STREAM_INTERPOLATE_TIMING.
             * A clock older than 1 s counts as absent and the wakeup
             * free-runs until the grid re-acquires. */
            if (mono_ns >= (UINT64)pwt.now && mono_ns - pwt.now < 1000000000)
            {
                now = pwt.ticks * (UINT64)pwt.rate.num * 1000000 / pwt.rate.denom
                      + (mono_ns - pwt.now) / 1000;
                have_now = 1;
            }
        }

        /* The clock only steers the wakeup.  Shared audio advances every tick regardless,
         * like winepulse, so a stalled graph cannot leave the buffer reporting full. */
        if (!have_now)
            period->grid_valid = FALSE;
        else if (!period->grid_valid)
        {
            period->last_time = now;
            period->grid_valid = TRUE;
        }
        else
        {
            adjust = (INT64)(period->last_time + period_usec) - (INT64)now;

            if (adjust > 1000000 || adjust < -1000000)
            {
                /* graph clock stalled or jumped: re-acquire the grid next tick */
                period->grid_valid = FALSE;
                adjust = 0;
            }
            else
            {
                if (adjust > (INT64)(period_usec / 2))
                    adjust = period_usec / 2;
                else if (adjust < -(INT64)(period_usec / 2))
                    adjust = -(INT64)(period_usec / 2);

                step = period->num * 1000000 + period->last_time_rem;
                period->last_time += step / period->denom;
                period->last_time_rem = step % period->denom;
            }
        }
        delay.QuadPart = -((INT64)period_usec + adjust) * 10;

        LIST_FOR_EACH_ENTRY(stream, &period->streams, struct pipewire_stream, period_entry)
        {
            if (stream->started)
                pipewire_advance(stream, period_usec);
        }

        LIST_FOR_EACH_ENTRY(stream, &period->streams, struct pipewire_stream, period_entry)
        {
            UINT32 n;

            /* Drain each tick so an error surfaces promptly even when no
             * control op touches this stream. */
            stream_journal_flush(stream);

            if ((n = __atomic_load_n(&stream->underrun_count, __ATOMIC_RELAXED)) &&
                !stream->underrun_logged)
            {
                WARN("stream %p first underrun (count %u).\n", stream, n);
                stream->underrun_logged = TRUE;
            }
            if ((n = __atomic_load_n(&stream->overrun_count, __ATOMIC_RELAXED)) &&
                !stream->overrun_logged)
            {
                WARN("stream %p first overrun (count %u).\n", stream, n);
                stream->overrun_logged = TRUE;
            }
            if ((n = __atomic_load_n(&stream->bad_buffer_count, __ATOMIC_RELAXED)) &&
                !stream->bad_buffer_logged)
            {
                WARN("stream %p first bad process buffer (count %u).\n", stream, n);
                stream->bad_buffer_logged = TRUE;
            }
            if (stream->event &&
                (!is_double_buffered(stream) || (stream->started && stream->buffer_due)))
                NtSetEvent(stream->event, NULL);
        }

        pw_thread_loop_unlock(pw_loop_global);
    }
    PsTerminateSystemThread(0);
}

/* Called with the loop lock held. */
static HRESULT pipewire_add_stream_to_period(struct pipewire_stream *stream)
{
    static const WCHAR name[] = {'w','i','n','e','p','i','p','e','w','i','r','e','_',
                                 't','i','m','e','r',0};
    struct pipewire_period *period;

    if (stream->period)
        return S_OK;

    LIST_FOR_EACH_ENTRY(period, &active_periods, struct pipewire_period, entry)
    {
        if (period->num * stream->period_denom == stream->period_num * period->denom &&
            !strcmp(period->device, stream->device))
        {
            stream->period = period;
            list_add_tail(&period->streams, &stream->period_entry);
            TRACE("stream %p joins period %p (%llu/%u s, dev %s).\n", stream, period,
                  (unsigned long long)period->num, period->denom, debugstr_a(period->device));
            return S_OK;
        }
    }

    if (!(period = calloc(1, sizeof(*period))))
        return E_OUTOFMEMORY;
    if (!(period->device = strdup(stream->device)))
    {
        free(period);
        return E_OUTOFMEMORY;
    }
    period->num = stream->period_num;
    period->denom = stream->period_denom;
    list_init(&period->streams);
    stream->period = period;
    list_add_tail(&period->streams, &stream->period_entry);
    list_add_tail(&active_periods, &period->entry);

    if (create_unix_thread(&period->timer_thread, name, pipewire_period_timer_loop, period))
    {
        ERR("Failed to create timer thread for period %llu/%u s.\n",
            (unsigned long long)stream->period_num, stream->period_denom);
        list_remove(&stream->period_entry);
        list_remove(&period->entry);
        stream->period = NULL;
        free(period->device);
        free(period);
        return E_FAIL;
    }
    TRACE("stream %p created period %p (%llu/%u s, dev %s).\n", stream, period,
          (unsigned long long)period->num, period->denom, debugstr_a(period->device));
    return S_OK;
}

static NTSTATUS pipewire_start(void *args)
{
    struct start_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    LARGE_INTEGER stamp;

    TRACE("stream %p.\n", stream);
    params->result = S_OK;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if ((stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !stream->event)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_EVENTHANDLE_NOT_SET;
        return STATUS_SUCCESS;
    }

    if (stream->started)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_NOT_STOPPED;
        return STATUS_SUCCESS;
    }

    stream->primed_cycle = 0;

    /* Publish started first: once active, the callback must not see
     * started=FALSE on a stream that is producing.  set_active precedes
     * add_stream_to_period so a failed activation leaves nothing linked. */
    __atomic_store_n(&stream->started, TRUE, __ATOMIC_RELEASE);

    if (pw_stream_set_active(stream->pw, true) < 0)
    {
        /* mirrors pulse_start's failed-uncork path */
        __atomic_store_n(&stream->started, FALSE, __ATOMIC_RELEASE);
        WARN("pw_stream_set_active failed for stream %p.\n", stream);
        params->result = E_FAIL;
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    if (FAILED(params->result = pipewire_add_stream_to_period(stream)))
    {
        if (pw_stream_set_active(stream->pw, false) < 0)
            WARN("pw_stream_set_active(false) rollback failed for stream %p.\n", stream);
        __atomic_store_n(&stream->started, FALSE, __ATOMIC_RELEASE);
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    if (is_double_buffered(stream) && stream->dataflow == eRender &&
        stream->held_bytes < 2 * stream->period_bytes)
        NtSetEvent(stream->event, NULL);

    NtQueryPerformanceCounter(&stamp, NULL);
    stream->clock_qpc = stamp.QuadPart - stream->clock_qpc;

    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_stop(void *args)
{
    struct stop_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    LARGE_INTEGER stamp;

    TRACE("stream %p.\n", stream);
    pw_thread_loop_lock(pw_loop_global);
    /* Windows treats a disconnected stream as stopped: Stop returns S_FALSE, Reset S_OK. */
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = S_FALSE;
        return STATUS_SUCCESS;
    }

    if (!stream->started)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = S_FALSE;
        return STATUS_SUCCESS;
    }

    if (pw_stream_set_active(stream->pw, false) < 0)
        WARN("pw_stream_set_active(false) failed for stream %p.\n", stream);
    /* after set_active(false): its data-loop barrier has drained any
     * in-flight callback, so no reader can still observe started=TRUE */
    __atomic_store_n(&stream->started, FALSE, __ATOMIC_RELEASE);
    NtQueryPerformanceCounter(&stamp, NULL);
    stream->clock_qpc = stamp.QuadPart - stream->clock_qpc;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* Run fn with the process callback excluded, from a control path holding the
 * thread loop lock (pw_loop_locked() needs 1.6.0).  When the data loop is the
 * thread loop, that lock already excludes the callback and fn runs inline: a
 * blocking invoke would release it around the ack wait, and below 1.6 hangs a
 * nested caller.  Otherwise fn is marshalled to run between dispatches.
 *
 * A negative return means fn did not run and the cursors are untouched.
 * -ENODEV means the pw_stream was destroyed by a core reconnect. */
static int stream_loop_locked(struct pipewire_stream *stream, spa_invoke_func_t fn)
{
    struct pw_loop *data_loop;

    if (!stream->pw || !(data_loop = pw_stream_get_data_loop(stream->pw)))
        return -ENODEV;

    if (data_loop == pw_thread_loop_get_loop(pw_loop_global))
        return fn(data_loop->loop, false, 0, NULL, 0, stream);

    return pw_loop_invoke(data_loop, fn, 0, NULL, 0, true, stream);
}

/* The device is gone only when the stream object itself is.  A loop that could
 * not be reached is a transient service failure and the ring is intact. */
static HRESULT ring_op_hresult(int res)
{
    return res == -ENODEV ? AUDCLNT_E_DEVICE_INVALIDATED : AUDCLNT_E_SERVICE_NOT_RUNNING;
}

/* ring_warned bits: a failed marshal is reported once per stream and operation. */
#define RING_OP_RESET   0
#define RING_OP_RESYNC  1
#define RING_OP_RATE    2

/* Runs on a Wine control thread under the loop lock, so logging is legal. */
static void ring_op_failed(struct pipewire_stream *stream, unsigned int op,
                           const char *what, int res)
{
    if (stream->ring_warned & (1u << op))
        return;
    stream->ring_warned |= 1u << op;
    WARN("stream %p: %s could not be run against the data loop (%d); the "
         "operation was abandoned and the ring is unchanged.\n", stream, what, res);
}

/* The render ring's read cursor belongs to the process callback.  These run
 * through stream_loop_locked so the callback cannot be in flight. */
static int do_reset_ring(struct spa_loop *loop, bool async, uint32_t seq,
                         const void *data, size_t size, void *user_data)
{
    struct pipewire_stream *stream = user_data;

    stream->pa_offs_bytes = 0;
    __atomic_store_n(&stream->pa_held_bytes, 0, __ATOMIC_RELEASE);
    return 0;
}

/* Republish the writer's cursor after an overflow.  Reads the Wine-side
 * fields, which the caller holds the thread loop lock over. */
static int do_resync_ring(struct spa_loop *loop, bool async, uint32_t seq,
                          const void *data, size_t size, void *user_data)
{
    struct pipewire_stream *stream = user_data;

    stream->pa_offs_bytes = stream->lcl_offs_bytes;
    __atomic_store_n(&stream->pa_held_bytes, stream->held_bytes, __ATOMIC_RELEASE);
    return 0;
}

static NTSTATUS pipewire_reset(void *args)
{
    struct reset_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    UINT32 i;

    TRACE("stream %p.\n", stream);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = S_OK;
        return STATUS_SUCCESS;
    }

    if (stream->started)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_NOT_STOPPED;
        return STATUS_SUCCESS;
    }

    if (stream->locked)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_BUFFER_OPERATION_PENDING;
        return STATUS_SUCCESS;
    }

    if (pw_stream_flush(stream->pw, false) < 0)
        WARN("pw_stream_flush failed for stream %p.\n", stream);

    if (stream->dataflow == eRender)
    {
        /* The read cursor goes first, so a failed marshal changes nothing. */
        int res = stream_loop_locked(stream, do_reset_ring);

        if (res < 0)
        {
            ring_op_failed(stream, RING_OP_RESET, "the render ring reset", res);
            pw_thread_loop_unlock(pw_loop_global);
            params->result = ring_op_hresult(res);
            return STATUS_SUCCESS;
        }
        stream->clock_lastpos = stream->clock_written = stream->clock_qpc = 0;
        stream->lcl_offs_bytes = 0;
        stream->held_bytes = 0;
    }
    else
    {
        ACPacket *p;
        stream->clock_lastpos = stream->clock_written = 0;
        stream->held_bytes = 0;
        /* Stop's set_active(false) barrier drained the callback, so the slots
         * are quiescent here and can be reset without an exchange. */
        for (i = 0; i < stream->cap_n_slots; i++)
        {
            stream->cap_slots[i].word = CAP_WORD(0, CAP_FREE);
            stream->cap_slots[i].disc = FALSE;
        }
        stream->cap_w_slot = 0;
        stream->cap_w_fill = 0;
        stream->cap_w_seq = 0;
        stream->cap_filling = FALSE;
        stream->cap_lost = FALSE;
        stream->cap_next_seq = 0;

        if ((p = stream->locked_ptr))
        {
            stream->locked_ptr = NULL;
            list_add_tail(&stream->packet_free_head, &p->entry);
        }
        list_move_tail(&stream->packet_free_head, &stream->packet_filled_head);
    }
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static BOOL alloc_tmp_buffer(struct pipewire_stream *stream, SIZE_T bytes)
{
    SIZE_T size;

    if (stream->tmp_buffer_bytes >= bytes)
        return TRUE;

    if (stream->tmp_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
        stream->tmp_buffer = NULL;
        stream->tmp_buffer_bytes = 0;
    }
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer,
                                zero_bits, &bytes, MEM_COMMIT, PAGE_READWRITE))
    {
        WARN("Out of memory allocating tmp buffer (%lu bytes).\n", (unsigned long)bytes);
        return FALSE;
    }

    stream->tmp_buffer_bytes = bytes;
    return TRUE;
}

/* Loop lock held. */
static UINT32 frames_since_timer_step(const struct pipewire_stream *stream, LARGE_INTEGER *stamp)
{
    UINT64 queued = min(stream->held_bytes, stream->period_bytes) / stream->frame_size;
    INT64 elapsed = stream->clock_qpc;
    LARGE_INTEGER freq;

    NtQueryPerformanceCounter(stamp, &freq);
    if (stream->share != AUDCLNT_SHAREMODE_EXCLUSIVE || stream->dataflow != eRender)
        return 0;
    if (stream->started)
        elapsed = stamp->QuadPart - elapsed;
    return min((UINT64)elapsed * stream->info.rate / freq.QuadPart, queued);
}

static UINT32 pipewire_render_padding(struct pipewire_stream *stream)
{
    LARGE_INTEGER stamp;

    return stream->held_bytes / stream->frame_size - frames_since_timer_step(stream, &stamp);
}

static UINT32 pipewire_capture_padding(struct pipewire_stream *stream)
{
    ACPacket *packet = stream->locked_ptr;
    if (!packet && !list_empty(&stream->packet_filled_head))
    {
        packet = (ACPacket *)list_head(&stream->packet_filled_head);
        stream->locked_ptr = packet;
        list_remove(&packet->entry);
    }
    return stream->held_bytes / stream->frame_size;
}

static NTSTATUS pipewire_get_render_buffer(void *args)
{
    struct get_render_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    size_t bytes;
    UINT32 wri_offs_bytes;

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (stream->locked)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        return STATUS_SUCCESS;
    }

    if (is_double_buffered(stream) && params->frames != stream->bufsize_frames)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_BUFFER_SIZE_ERROR;
        return STATUS_SUCCESS;
    }

    if (!params->frames)
    {
        pw_thread_loop_unlock(pw_loop_global);
        *params->data = NULL;
        params->result = S_OK;
        return STATUS_SUCCESS;
    }

    /* UINT64: SIZE_T is 32 bits on the i386 unixlib, where this sum wraps and
     * lets an oversized frame count past the guard. */
    if (!is_double_buffered(stream) &&
        (UINT64)pipewire_render_padding(stream) + params->frames > stream->bufsize_frames)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_BUFFER_TOO_LARGE;
        return STATUS_SUCCESS;
    }

    bytes = params->frames * stream->frame_size;
    wri_offs_bytes = (stream->lcl_offs_bytes + stream->held_bytes) % stream->real_bufsize_bytes;
    /* Windows shows a double-buffered app the same address each time. */
    if (is_double_buffered(stream) || wri_offs_bytes + bytes > stream->real_bufsize_bytes)
    {
        if (!alloc_tmp_buffer(stream, bytes))
        {
            pw_thread_loop_unlock(pw_loop_global);
            WARN("Out of memory for render wrap buffer, stream %p.\n", stream);
            params->result = E_OUTOFMEMORY;
            return STATUS_SUCCESS;
        }
        *params->data = stream->tmp_buffer;
        stream->locked = -bytes;
    }
    else
    {
        *params->data = stream->local_buffer + wri_offs_bytes;
        stream->locked = bytes;
    }

    silence_buffer(stream->info.format, *params->data, bytes);

    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static void pipewire_wrap_buffer(struct pipewire_stream *stream, BYTE *buffer, UINT32 written_bytes)
{
    UINT32 wri_offs_bytes = (stream->lcl_offs_bytes + stream->held_bytes) %
                            stream->real_bufsize_bytes;
    UINT32 chunk_bytes = stream->real_bufsize_bytes - wri_offs_bytes;

    if (written_bytes <= chunk_bytes)
    {
        memcpy(stream->local_buffer + wri_offs_bytes, buffer, written_bytes);
    }
    else
    {
        memcpy(stream->local_buffer + wri_offs_bytes, buffer, chunk_bytes);
        memcpy(stream->local_buffer, buffer + chunk_bytes, written_bytes - chunk_bytes);
    }
}

static NTSTATUS pipewire_release_render_buffer(void *args)
{
    struct release_render_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    UINT32 written_bytes;
    BYTE *buffer;

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        stream->locked = 0;
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    if (!stream->locked || (!params->written_frames && !is_double_buffered(stream)))
    {
        stream->locked = 0;
        pw_thread_loop_unlock(pw_loop_global);
        params->result = params->written_frames ? AUDCLNT_E_OUT_OF_ORDER : S_OK;
        return STATUS_SUCCESS;
    }

    /* UINT64: the product is UINT32 x UINT32 and a wrapped value would pass
     * the guard, so a huge written_frames could commit a tiny byte count. */
    if ((UINT64)params->written_frames * stream->frame_size >
        (UINT64)(stream->locked >= 0 ? stream->locked : -stream->locked))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_INVALID_SIZE;
        return STATUS_SUCCESS;
    }

    if (is_double_buffered(stream))
    {
        if (params->written_frames != stream->bufsize_frames)
        {
            pw_thread_loop_unlock(pw_loop_global);
            params->result = AUDCLNT_E_BUFFER_SIZE_ERROR;
            return STATUS_SUCCESS;
        }
        /* Windows takes a third buffer without an error and drops it. */
        if (stream->held_bytes >= 2 * stream->period_bytes)
        {
            stream->locked = 0;
            pw_thread_loop_unlock(pw_loop_global);
            params->result = S_OK;
            return STATUS_SUCCESS;
        }
    }

    if (stream->locked >= 0)
        buffer = stream->local_buffer +
                 (stream->lcl_offs_bytes + stream->held_bytes) % stream->real_bufsize_bytes;
    else
        buffer = stream->tmp_buffer;

    written_bytes = params->written_frames * stream->frame_size;
    if (params->flags & AUDCLNT_BUFFERFLAGS_SILENT)
        silence_buffer(stream->info.format, buffer, written_bytes);

    if (stream->locked < 0)
        pipewire_wrap_buffer(stream, buffer, written_bytes);

    stream->held_bytes += written_bytes;
    /* Resync before publishing: adding first would let the callback consume
     * an overfull count against a stale pa_offs_bytes. */
    if (__atomic_load_n(&stream->pa_held_bytes, __ATOMIC_RELAXED) + written_bytes >
        stream->real_bufsize_bytes)
    {
        int res;

        WARN("%p PipeWire buffer overflow.\n", stream);
        if ((res = stream_loop_locked(stream, do_resync_ring)) < 0)
        {
            /* The read cursor does not describe the ring, so publishing would
             * desync the callback.  Leave these bytes unpublished and every
             * cursor as on entry. */
            stream->held_bytes -= written_bytes;
            ring_op_failed(stream, RING_OP_RESYNC, "the render ring overflow repair", res);
            stream->locked = 0;
            pw_thread_loop_unlock(pw_loop_global);
            params->result = ring_op_hresult(res);
            return STATUS_SUCCESS;
        }
    }
    else
        __atomic_add_fetch(&stream->pa_held_bytes, written_bytes, __ATOMIC_RELEASE);
    stream->clock_written += written_bytes;
    stream->locked = 0;

    /* An app that woke late got one event for two steps of the timer. */
    if (is_double_buffered(stream) && stream->started &&
        stream->held_bytes < 2 * stream->period_bytes)
        NtSetEvent(stream->event, NULL);

    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_capture_buffer(void *args)
{
    struct get_capture_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    ACPacket *packet;

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    if (stream->locked)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        return STATUS_SUCCESS;
    }

    pipewire_capture_padding(stream);
    if ((packet = stream->locked_ptr))
    {
        *params->frames = stream->period_bytes / stream->frame_size;
        *params->flags = 0;
        if (packet->discont)
            *params->flags |= AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY;
        if (params->devpos)
            *params->devpos = packet->devpos / stream->frame_size;
        if (params->qpcpos)
            *params->qpcpos = packet->qpcpos;
        *params->data = packet->data;
    }
    else
        *params->frames = 0;
    stream->locked = *params->frames;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = *params->frames ? S_OK : AUDCLNT_S_BUFFER_EMPTY;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_release_capture_buffer(void *args)
{
    struct release_capture_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        stream->locked = 0;
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    if (!stream->locked && params->done)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        return STATUS_SUCCESS;
    }
    if (params->done && stream->locked != params->done)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_INVALID_SIZE;
        return STATUS_SUCCESS;
    }
    if (params->done)
    {
        ACPacket *packet = stream->locked_ptr;
        stream->locked_ptr = NULL;
        stream->held_bytes -= stream->period_bytes;
        list_add_tail(&stream->packet_free_head, &packet->entry);
    }
    stream->locked = 0;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_current_padding(void *args)
{
    struct get_current_padding_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (is_double_buffered(stream))
        *params->padding = stream->bufsize_frames;
    else if (stream->dataflow == eRender)
        *params->padding = pipewire_render_padding(stream);
    else
        *params->padding = pipewire_capture_padding(stream);
    pw_thread_loop_unlock(pw_loop_global);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_buffer_size(void *args)
{
    struct get_buffer_size_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    params->result = S_OK;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
    else
        *params->frames = stream->bufsize_frames;
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_latency(void *args)
{
    struct get_latency_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    REFERENCE_TIME lat;

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    lat = stream->period_bytes / stream->frame_size;
    if (is_double_buffered(stream))
        *params->latency = (lat * 10000000 + stream->info.rate / 2) / stream->info.rate;
    else
        *params->latency = (lat * 10000000) / stream->info.rate + stream->def_period;
    TRACE("stream %p latency %u ms.\n", stream, (unsigned)(*params->latency / 10000));
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_next_packet_size(void *args)
{
    struct get_next_packet_size_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    pipewire_capture_padding(stream);
    if (stream->locked_ptr)
        *params->frames = stream->period_bytes / stream->frame_size;
    else
        *params->frames = 0;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_frequency(void *args)
{
    struct get_frequency_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    *params->freq = stream->info.rate;
    if (stream->share == AUDCLNT_SHAREMODE_SHARED)
        *params->freq *= stream->frame_size;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_position(void *args)
{
    struct get_position_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    LARGE_INTEGER stamp;

    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    *params->pos = stream->clock_written;
    if (stream->dataflow == eRender)
        *params->pos -= stream->held_bytes;

    if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE || params->device)
        *params->pos /= stream->frame_size;

    *params->pos += frames_since_timer_step(stream, &stamp);

    if (*params->pos < stream->clock_lastpos)
        *params->pos = stream->clock_lastpos;
    else
        stream->clock_lastpos = *params->pos;
    pw_thread_loop_unlock(pw_loop_global);

    if (params->qpctime)
        *params->qpctime = stamp.QuadPart;

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_set_volumes(void *args)
{
    struct set_volumes_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    unsigned int i;

    /* Windows keeps these volumes for an exclusive stream but does not apply them. */
    if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
        return STATUS_SUCCESS;

    pw_thread_loop_lock(pw_loop_global);
    if (stream_valid(stream))
        for (i = 0; i < stream->info.channels; i++)
        {
            float v = params->volumes[i] * params->master_volume *
                      params->session_volumes[i];
            __atomic_store(&stream->vol[i], &v, __ATOMIC_RELEASE);
        }
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_set_event_handle(void *args)
{
    struct set_event_handle_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    HRESULT hr = S_OK;

    TRACE("stream %p event %p.\n", stream, params->event);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
    else if (!(stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        hr = AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
    else if (stream->event && !is_double_buffered(stream))
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    else
        stream->event = params->event;
    pw_thread_loop_unlock(pw_loop_global);

    params->result = hr;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_set_sample_rate(void *args)
{
    struct set_sample_rate_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    HRESULT hr = S_OK;
    float ratio;
    SIZE_T period_bytes;
    int rc;

    TRACE("stream %p rate %u.\n", stream, (unsigned)params->rate);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
        goto exit;
    }
    if (stream->dataflow != eRender)
    {
        hr = E_NOTIMPL;
        goto exit;
    }
    if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
    {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        goto exit;
    }
    if (stream->locked)
    {
        hr = AUDCLNT_E_BUFFER_OPERATION_PENDING;
        goto exit;
    }

    /* Fail rates PulseAudio rejects with winepulse's error code.  The negated
     * comparison also catches NaN. */
    if (!(params->rate >= 1.0f && params->rate <= (float)PW_MAX_RATE))
    {
        WARN("Unsupported sample rate %u.\n", (unsigned)params->rate);
        hr = E_OUTOFMEMORY;
        goto exit;
    }

    if (!calc_period_bytes(stream->period_num, (UINT32)params->rate, stream->period_denom,
                           stream->frame_size, &period_bytes))
    {
        WARN("Invalid period after rate change: %llu us at %u Hz.\n",
             (unsigned long long)stream->period_num, (unsigned)params->rate);
        hr = E_INVALIDARG;
        goto exit;
    }

    /* The rate control cannot be undone, so empty the ring first: if that
     * fails, the stream is still coherent at the old rate.  The storage is not
     * cleared: zero occupancy already plays silence, and clearing bytes the
     * callback may be reading would race. */
    if ((rc = stream_loop_locked(stream, do_reset_ring)) < 0)
    {
        ring_op_failed(stream, RING_OP_RATE, "the render ring reset for a rate change", rc);
        hr = ring_op_hresult(rc);
        goto exit;
    }
    stream->clock_lastpos = stream->clock_written = 0;
    stream->lcl_offs_bytes = 0;
    stream->held_bytes = 0;

    ratio = params->rate / (float)stream->rate_connected;
    if (pw_stream_set_control(stream->pw, SPA_PROP_rate, 1, &ratio, 0) < 0)
    {
        /* The ring is already empty.  On failure the cursors still describe
         * the old rate and the buffered audio is gone. */
        WARN("pw_stream_set_control(rate) failed for stream %p.\n", stream);
        hr = E_NOTIMPL;
        goto exit;
    }

    if (pw_stream_flush(stream->pw, false) < 0)
        WARN("pw_stream_flush failed for stream %p.\n", stream);

    stream->period_bytes = period_bytes;
    stream->info.rate = params->rate;

exit:
    pw_thread_loop_unlock(pw_loop_global);
    params->result = hr;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_is_started(void *args)
{
    struct is_started_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    pw_thread_loop_lock(pw_loop_global);
    params->result = stream_valid(stream) && stream->started ? S_OK : S_FALSE;
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_loopback_capture_device(void *args)
{
    struct get_loopback_capture_device_params *params = args;
    const char *device = params->device;
    const char *sink;
    UINT32 needed;

    /* create_stream sets PW_KEY_STREAM_CAPTURE_SINK to the sink name returned here. */
    pthread_mutex_lock(&device_lists_mutex);
    if (device && device[0])
    {
        if (!device_is_sink(device))
        {
            pthread_mutex_unlock(&device_lists_mutex);
            WARN("loopback target %s is not a sink.\n", debugstr_a(device));
            params->result = E_FAIL;
            return STATUS_SUCCESS;
        }
        sink = device;
    }
    else
        sink = g_default_sink;

    needed = strlen(sink) + 1;
    if (params->ret_device_len < needed || !params->ret_device)
    {
        pthread_mutex_unlock(&device_lists_mutex);
        params->ret_device_len = needed;
        params->result = STATUS_BUFFER_TOO_SMALL;
        return STATUS_SUCCESS;
    }
    memcpy(params->ret_device, sink, needed);
    pthread_mutex_unlock(&device_lists_mutex);
    TRACE("loopback capture from sink %s.\n", debugstr_a(params->ret_device));
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_midi_get_driver(void *args)
{
    static const WCHAR driver[] = {'a','l','s','a',0};

    /* Delegate MIDI to winealsa, exactly as winepulse does. */
    memcpy(args, driver, sizeof(driver));
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_not_implemented(void *args)
{
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    pipewire_process_attach,
    pipewire_process_detach,
    pipewire_main_loop_start,
    pipewire_main_loop_stop,
    pipewire_get_endpoint_ids,
    pipewire_create_stream,
    pipewire_release_stream,
    pipewire_start,
    pipewire_stop,
    pipewire_reset,
    pipewire_get_render_buffer,
    pipewire_release_render_buffer,
    pipewire_get_capture_buffer,
    pipewire_release_capture_buffer,
    pipewire_is_format_supported,
    pipewire_get_loopback_capture_device,
    pipewire_get_mix_format,
    pipewire_get_device_period,
    pipewire_get_buffer_size,
    pipewire_get_latency,
    pipewire_get_current_padding,
    pipewire_get_next_packet_size,
    pipewire_get_frequency,
    pipewire_get_position,
    pipewire_set_volumes,
    pipewire_set_event_handle,
    pipewire_set_sample_rate,
    pipewire_test_connect,
    pipewire_is_started,
    pipewire_get_prop_value,
    pipewire_midi_get_driver,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_wait_endpoint_change,
    pipewire_get_disconnect_reason,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64

typedef UINT PTR32;

static NTSTATUS pipewire_wow64_process_attach(void *args)
{
    SYSTEM_BASIC_INFORMATION info;

    NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL);
    zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;

    return pipewire_process_attach( args );
}

static NTSTATUS pipewire_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size
    };
    pipewire_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        DWORD flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
        AUDIO_STREAM_CATEGORY category;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream),
        .category = params32->category
    };
    pipewire_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_release_stream(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
    } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
    };
    pipewire_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_render_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        UINT32 frames;
        HRESULT result;
        PTR32 data;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data
    };
    pipewire_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos)
    };
    pipewire_get_capture_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_is_format_supported(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        PTR32 fmt_in;
        HRESULT result;
    } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    pipewire_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_loopback_capture_device(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        PTR32 ret_device;
        UINT32 ret_device_len;
        HRESULT result;
    } *params32 = args;

    struct get_loopback_capture_device_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .ret_device = ULongToPtr(params32->ret_device),
        .ret_device_len = params32->ret_device_len,
    };

    pipewire_get_loopback_capture_device(&params);
    params32->result = params.result;
    params32->ret_device_len = params.ret_device_len;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_mix_format(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 fmt;
        HRESULT result;
    } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt),
    };
    pipewire_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_device_period(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        HRESULT result;
        PTR32 def_period;
        PTR32 min_period;
    } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    pipewire_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_buffer_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_buffer_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    pipewire_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_latency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 latency;
    } *params32 = args;
    struct get_latency_params params =
    {
        .stream = params32->stream,
        .latency = ULongToPtr(params32->latency)
    };
    pipewire_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_current_padding(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 padding;
    } *params32 = args;
    struct get_current_padding_params params =
    {
        .stream = params32->stream,
        .padding = ULongToPtr(params32->padding)
    };
    pipewire_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_next_packet_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_next_packet_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    pipewire_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_frequency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 freq;
    } *params32 = args;
    struct get_frequency_params params =
    {
        .stream = params32->stream,
        .freq = ULongToPtr(params32->freq)
    };
    pipewire_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_position(void *args)
{
    struct
    {
        stream_handle stream;
        BOOL device;
        HRESULT result;
        PTR32 pos;
        PTR32 qpctime;
    } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime)
    };
    pipewire_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_set_volumes(void *args)
{
    struct
    {
        stream_handle stream;
        float master_volume;
        PTR32 volumes;
        PTR32 session_volumes;
    } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return pipewire_set_volumes(&params);
}

static NTSTATUS pipewire_wow64_set_event_handle(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 event;
        HRESULT result;
    } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event)
    };
    pipewire_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_test_connect(void *args)
{
    struct
    {
        PTR32 name;
        enum driver_priority priority;
    } *params32 = args;
    struct test_connect_params params =
    {
        .name = ULongToPtr(params32->name),
    };
    pipewire_test_connect(&params);
    params32->priority = params.priority;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_prop_value(void *args)
{
    struct propvariant32
    {
        WORD vt;
        WORD pad1, pad2, pad3;
        union
        {
            ULONG ulVal;
            PTR32 ptr;
            ULARGE_INTEGER uhVal;
        };
    } *value32;
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer; /* caller allocated buffer to hold value's strings */
        PTR32 buffer_size;
    } *params32 = args;
    PROPVARIANT value;
    struct get_prop_value_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .guid = ULongToPtr(params32->guid),
        .prop = ULongToPtr(params32->prop),
        .value = &value,
        .buffer = ULongToPtr(params32->buffer),
        .buffer_size = ULongToPtr(params32->buffer_size)
    };
    pipewire_get_prop_value(&params);
    params32->result = params.result;
    if (SUCCEEDED(params.result))
    {
        value32 = UlongToPtr(params32->value);
        value32->vt = value.vt;
        switch (value.vt)
        {
        case VT_UI4:
            value32->ulVal = value.ulVal;
            break;
        case VT_LPWSTR:
        case VT_CLSID:
            value32->ptr = params32->buffer;
            break;
        default:
            FIXME("Unhandled vt %04x\n", value.vt);
        }
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    pipewire_wow64_process_attach,
    pipewire_process_detach,
    pipewire_main_loop_start,
    pipewire_main_loop_stop,
    pipewire_wow64_get_endpoint_ids,
    pipewire_wow64_create_stream,
    pipewire_wow64_release_stream,
    pipewire_start,
    pipewire_stop,
    pipewire_reset,
    pipewire_wow64_get_render_buffer,
    pipewire_release_render_buffer,
    pipewire_wow64_get_capture_buffer,
    pipewire_release_capture_buffer,
    pipewire_wow64_is_format_supported,
    pipewire_wow64_get_loopback_capture_device,
    pipewire_wow64_get_mix_format,
    pipewire_wow64_get_device_period,
    pipewire_wow64_get_buffer_size,
    pipewire_wow64_get_latency,
    pipewire_wow64_get_current_padding,
    pipewire_wow64_get_next_packet_size,
    pipewire_wow64_get_frequency,
    pipewire_wow64_get_position,
    pipewire_wow64_set_volumes,
    pipewire_wow64_set_event_handle,
    pipewire_set_sample_rate,
    pipewire_wow64_test_connect,
    pipewire_is_started,
    pipewire_wow64_get_prop_value,
    pipewire_midi_get_driver,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_wait_endpoint_change,
    pipewire_get_disconnect_reason,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);

#endif /* _WIN64 */
