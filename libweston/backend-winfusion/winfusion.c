/*
 * Copyright © 2010-2011 Benjamin Franzke
 * Copyright © 2012 Intel Corporation
 * Copyright © 2013 Jason Ekstrand
 * Copyright 2022 Collabora, Ltd.
 * Copyright © 2025 Junyu Long
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>
#include <libweston/backend-winfusion.h>
#include <libweston/windowed-output-api.h>
#include "linux-explicit-synchronization.h"
#include "linux-drm-syncobj.h"
#include "pixel-formats.h"
#include "pixman-renderer.h"
#include "shared/weston-drm-fourcc.h"
#include "shared/timespec-util.h"
#include "renderer-gl/gl-renderer.h"
#include "backend.h"
#include "libweston-internal.h"
#include "shared/weston-egl-ext.h"
#include "winfusion-ahb.h"

#define DEFAULT_OUTPUT_REPAINT_REFRESH 60000 // (mHz) = 60Hz
#define MAX_OUTPUT_REPAINT_REFRESH 1000000 // (mHz) = 1000Hz
#define WINFUSION_HEAD_MAKE "weston"
#define WINFUSION_HEAD_MODEL "winfusion"
#define WINFUSION_SEAT_NAME "winfusion"
#define WINFUSION_TOUCH_DEVICE_PATH "winfusion-touch"
/*
 * Async AHB present pool.
 *
 * SurfaceControl reports the release of frame N in the completion callback of
 * frame N+1's transaction, and the release fence it carries only signals once
 * display hardware stops sampling, so a slot is held for roughly three frame
 * periods even in steady state. A three-slot pool therefore has zero slack:
 * one late callback or missed SurfaceFlinger deadline exhausts every slot at
 * once and each following repaint waits a frame for a free slot, which shows
 * up as pool stalls. The default of four gives one frame of headroom;
 * WESTON_WINFUSION_AHB_SLOTS overrides the count for on-device tuning.
 */
#define AHB_DEFAULT_SLOT_COUNT 4
#define AHB_MIN_SLOT_COUNT 2
#define AHB_MAX_SLOT_COUNT 8

enum winfusion_ahb_slot_state {
    WINFUSION_AHB_SLOT_FREE,
    WINFUSION_AHB_SLOT_RENDERING,
    WINFUSION_AHB_SLOT_CONSUMER_BUSY,
    WINFUSION_AHB_SLOT_RELEASE_FENCE,
    WINFUSION_AHB_SLOT_QUARANTINED,
};

struct winfusion_output;

struct winfusion_ahb_slot {
    struct winfusion_output *output;
    AHardwareBuffer *buffer;
    weston_renderbuffer_t render_buffer;
    bool backend_owns_buffer;
    uint32_t buffer_id;
    uint64_t frame_id;
    enum winfusion_ahb_slot_state state;
    struct wl_event_source *producer_fence_source;
    int producer_fence_fd;
    struct wl_event_source *consumer_fence_source;
    int consumer_fence_fd;
    struct timespec entry;
};

struct winfusion_backend {
    struct weston_backend base;
    struct weston_compositor *compositor;

    struct weston_seat winfusion_seat;
    struct weston_touch_device *winfusion_touch_device;

    const struct pixel_format_info **formats;
    unsigned int formats_count;

    int refresh;
    struct winfusion_output *output;
    uint32_t next_buffer_id;
};

struct winfusion_head {
    struct weston_head base;
};

struct winfusion_output {
    struct weston_output base;
    struct winfusion_backend *backend;

    struct weston_mode mode;
    struct wl_event_source *finish_frame_timer;
    weston_renderbuffer_t render_buffer;
    /* Async AHB present pool, used by pixman and GL GPU-direct output. */
    struct winfusion_ahb_slot *ahb_slots;
    unsigned int ahb_slot_count;
    uint64_t ahb_next_frame_id;
    bool ahb_use_async;
    /* GL AHB present: GPU-direct (preferred) or readback fallback. */
    AHardwareBuffer *gl_readback_ahb;
    weston_renderbuffer_t gl_readback_rb;
    uint32_t *gl_read_pixels; /* tightly packed; only for readback path */
    uint32_t gl_ahb_stride;
    bool gl_use_ahb;
    bool gl_use_gpu_direct;
    bool gl_fence_warned;
    /* A pool stall or a failed pixman lock/unlock needs a paced retry on
     * the next frame-timer tick, for both the pixman and GL paths. */
    bool repaint_retry;
    /* A pool stall is reported once per stall, and several stalls in a row are
     * one episode: the flag says a stall has already been reported since the
     * last frame that got a slot, so a compositor that has stopped presenting
     * is one line rather than one line per frame timer tick. */
    bool pool_stall_reported;
    /* Readback path only: the AHB is R8G8B8A8, which as a native uint32 is
     * ABGR8888, so a swizzle is only needed if GL reads back ARGB8888. */
    bool gl_readback_swizzle;
    /* Direct present: GL renders straight into the Android ANativeWindow.
     * No AHardwareBuffer round-trip and no Java-side recomposition. */
    bool gl_use_window;
    /* The Android Surface is gone (app backgrounded). Presenting is paused
     * until a new window arrives; the output stays enabled and its renderer
     * state is recreated in place on return. */
    bool surface_absent;

    /* Rolling 1 Hz repaint statistics, see winfusion_output_account_frame(). */
    struct timespec stat_since;
    struct timespec stat_prev_present;
    uint64_t stat_render_ns;
    uint64_t stat_present_ns;
    uint64_t stat_idle_ns;
    uint32_t stat_frames;
    uint32_t stat_pool_stalls;
    uint32_t stat_stale_releases;
    uint32_t stat_consumer_fence_failures;
};

static const uint32_t winfusion_pixel_formats[] = {
        DRM_FORMAT_XBGR8888
};

// backend func
static struct winfusion_backend * winfusion_backend_create(struct weston_compositor *,
        struct weston_winfusion_backend_config *);
static void winfusion_backend_destroy(struct weston_backend *);

// head func
static int winfusion_head_create(struct weston_backend *, const char *);
static void winfusion_head_destroy(struct weston_head *);

// output func
static struct weston_output *
        winfusion_output_create(struct weston_backend *, const char *);
static void winfusion_output_destroy(struct weston_output *);
static int winfusion_output_enable(struct weston_output *);
static int winfusion_output_enable_pixman(struct winfusion_output *);
static int winfusion_output_enable_gl(struct winfusion_output *);
static int winfusion_output_enable_gl_window(struct winfusion_output *);
static int winfusion_output_disable(struct weston_output *);
static void winfusion_output_disable_pixman(struct winfusion_output *);
static void winfusion_output_disable_gl(struct winfusion_output *);
static bool winfusion_output_set_window(const struct weston_backend *,
                                        ANativeWindow *);
static void winfusion_release_output_buffer(const struct weston_backend *,
                                            uint32_t, uint64_t, int);
static int winfusion_output_set_size(struct weston_output *, int, int);
static int winfusion_output_start_repaint_loop(struct weston_output *);
static int winfusion_output_repaint_pixman(struct weston_output *);
static int winfusion_output_repaint_gl(struct weston_output *);

// input func
static int winfusion_input_create(struct winfusion_backend *);
static void winfusion_input_destroy(struct winfusion_backend *);

// backend api
void winfusion_input_touch(const struct weston_backend *, int, int, float, float);
void winfusion_input_keyboard(const struct weston_backend *, int, int);
void winfusion_input_pointer(const struct weston_backend *, int, float, float);
void winfusion_input_button(const struct weston_backend *, int, int);
void winfusion_input_axis(const struct weston_backend *, int, float, bool, int);

// common func
static int finish_frame_handler(void *data);
static int winfusion_output_producer_fence_handler(int, uint32_t, void *);
static int winfusion_output_consumer_fence_handler(int, uint32_t, void *);
static void config_init_to_defaults(struct weston_winfusion_backend_config *);
static inline struct winfusion_head *
        to_winfusion_head(const struct weston_head *);
static inline struct winfusion_backend *
        to_winfusion_backend(const struct weston_backend *);
static inline struct winfusion_output *
        to_winfusion_output(const struct weston_output *);
static inline struct weston_winfusion_backend_api *
        get_winfusion_backend_api(const struct weston_compositor *);
static struct winfusion_ahb_slot *
winfusion_output_find_ahb_slot(struct winfusion_output *, uint32_t, uint64_t);
static void winfusion_output_release_ahb_slots(struct winfusion_output *);
static void winfusion_output_finish_slot(struct winfusion_ahb_slot *);
static void winfusion_output_finish_slot_with_acquire_fence(
        struct winfusion_ahb_slot *, int);
static uint32_t winfusion_output_count_quarantined_slots(
        struct winfusion_output *);
static unsigned int winfusion_ahb_slot_count_from_env(void);
static int winfusion_output_ensure_ahb_pool(struct winfusion_output *);
static void winfusion_output_clear_consumer_fence(struct winfusion_ahb_slot *);
static void winfusion_output_finish_consumer_fence(struct winfusion_ahb_slot *);
static void winfusion_output_quarantine_slot(struct winfusion_ahb_slot *,
                                             const char *, unsigned int,
                                             int);
static bool winfusion_wait_fence_fd(int, short *, int *);

WL_EXPORT int
weston_backend_init(struct weston_compositor *compositor,
                    struct weston_backend_config *config_base)
{
    struct winfusion_backend *backend;
    struct weston_winfusion_backend_config config = {{ 0, }};

    if (!config_base ||
        config_base->struct_version != WESTON_WINFUSION_BACKEND_CONFIG_VERSION ||
        config_base->struct_size > sizeof(struct weston_winfusion_backend_config)) {

        weston_log("winfusion backend config structure is invalid.\n");
        return -1;
    }

    if (!compositor->user_data) {
        weston_log("winfusion backend needs user_data but got null.\n");
        return -1;
    }

    if (((struct weston_winfusion_backend_api *) compositor->user_data)->magic !=
            WESTON_WINFUSION_BACKEND_API_MAGIC) {
        weston_log("user_data is not winfusion backend api.\n");
        return -1;
    }

    config_init_to_defaults(&config);
    memcpy(&config, config_base, config_base->struct_size);

    if (!(backend = winfusion_backend_create(compositor, &config)))
        return -1;

    return 0;
}

static const struct weston_windowed_output_api winfusion_windowsed_output_api = {
        winfusion_output_set_size,
        winfusion_head_create,
};

static struct winfusion_backend *
winfusion_backend_create(struct weston_compositor *compositor,
                         struct weston_winfusion_backend_config *config)
{
    struct winfusion_backend *backend;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(compositor);
    int ret;

    if (!(backend = zalloc(sizeof(*backend))))
        return NULL;

    backend->compositor = compositor;

    /* 键盘自动重复。winfusion 的前后端都不给 compositor->kb_repeat_rate 赋值，
     * weston_compositor_create() 的 zalloc 把它留成 0，而 0 的意思是"本 compositor
     * 不产生重复"，于是 weston 给客户端发的是 repeat_info(0, 0)。Wine 的 wayland 驱动
     * 收到 rate == 0 会执行 NtUserCallOneParam(FALSE, SetKeyboardAutoRepeat)，把自己
     * server 端的自动重复整个关掉（dlls/winewayland.drv/wayland_keyboard.c 的
     * keyboard_handle_repeat_info）—— 表现就是按住退格只删一个字符、按住方向键不动。
     *
     * 反过来只要这里给一个正的 rate，Wine 就会按 Windows 的原生方式自己产生重复：
     * server/queue.c 的 key_repeat_timeout() 依 desktop->key_repeat.delay/period 反复
     * 投递 WM_KEYDOWN（速率与延迟经 SPI_SETKEYBOARDSPEED/DELAY 换算）。这才是"按住不放"
     * 应有的语义，游戏里轮询 GetAsyncKeyState 也不受影响。
     *
     * 注意：不要指望应用层把重复事件转进来。libweston/input.c 的 notify_key() 对
     * "已经在按下的键"会直接丢掉再来的 PRESSED（"Ignore server-generated repeats."），
     * 所以从 Android 转发的重复按下到不了 Wine —— 唯一的重复来源就是这里。
     *
     * 40/400 是 weston 自己的默认值（见 frontend/main.c 的 --key-repeat-rate 默认），
     * Wine 会换算成 SPI speed 15 / delay 1。
     */
    compositor->kb_repeat_rate = 40;
    compositor->kb_repeat_delay = 400;
    if (api)
        api->release_output_buffer = winfusion_release_output_buffer;
    if (api)
        api->set_window = winfusion_output_set_window;
    wl_list_insert(&compositor->backend_list, &backend->base.link);

    backend->base.supported_presentation_clocks =
            WESTON_PRESENTATION_CLOCKS_SOFTWARE;
    backend->base.destroy = winfusion_backend_destroy;
    backend->base.create_output = winfusion_output_create;

    // TODO: support decorate here?

    backend->formats_count = ARRAY_LENGTH(winfusion_pixel_formats);
    backend->formats = pixel_format_get_array(
            winfusion_pixel_formats, backend->formats_count);

    if (config->refresh > 0)
        backend->refresh = MIN(config->refresh, MAX_OUTPUT_REPAINT_REFRESH);
    else
        backend->refresh = DEFAULT_OUTPUT_REPAINT_REFRESH;

    if (!compositor->renderer) {
        if (config->renderer == WESTON_RENDERER_GL) {
            const struct gl_renderer_display_options options = {
                    .egl_platform = EGL_PLATFORM_ANDROID_KHR,
                    .egl_native_display = EGL_DEFAULT_DISPLAY,
                    .egl_surface_type = EGL_WINDOW_BIT,
                    .formats = backend->formats,
                    .formats_count = backend->formats_count
            };

            ret = weston_compositor_init_renderer(
                    compositor,
                    WESTON_RENDERER_GL,
                    &options.base);
        } else if (config->renderer == WESTON_RENDERER_PIXMAN) {
            ret = weston_compositor_init_renderer(
                    compositor, WESTON_RENDERER_PIXMAN, NULL);
        } else if (config->renderer == WESTON_RENDERER_AUTO || config->renderer == WESTON_RENDERER_NOOP) {
            ret = noop_renderer_init(compositor);
        } else {
            weston_log("Error: unsupported renderer: %d.\n", config->renderer);
            ret = -1;
        }

        if (ret < 0)
            goto err_free;

        /* weston_compositor_init_renderer() only advertises zwp_linux_dmabuf
         * once the renderer can import dma-bufs, which on GL hinges on EGL
         * exposing EGL_EXT_image_dma_buf_import. Without it, Vulkan clients
         * silently fall back to a per-frame shm copy, so state it plainly. */
        weston_log("winfusion: client dmabuf import %s\n",
                   compositor->renderer->import_dmabuf ?
                   "available (zwp_linux_dmabuf advertised)" :
                   "UNAVAILABLE (clients will fall back to shm copies)");

        /* Support zwp_linux_explicit_synchronization_unstable_v1 to enable
         * testing. */
        if (linux_explicit_synchronization_setup(compositor) < 0)
            weston_log("Error: initializing explicit "
                       " synchronization support failed.\n");

        if (compositor->renderer->type == WESTON_RENDERER_GL) {
            if ((compositor->capabilities & WESTON_CAP_EXPLICIT_SYNC) &&
                linux_drm_syncobj_setup(
                    compositor, compositor->renderer->gl->get_drm_device(
                        compositor)) < 0)
                weston_log("winfusion: linux-drm-syncobj-v1 unavailable\n");

            if (winfusion_ahb_setup(compositor) < 0)
                weston_log("Error: initializing winfusion AHB buffers failed.\n");
        }
    }

    if (winfusion_input_create(backend)) {
        weston_log("Failed to create winfusion input.\n");
        goto err_free;
    }

    ret = weston_plugin_api_register(
            compositor,
            WESTON_WINDOWED_OUTPUT_API_NAME_WINFUSION,
            &winfusion_windowsed_output_api,
            sizeof(winfusion_windowsed_output_api));

    if (ret < 0) {
        weston_log("Failed to registry output API.\n");
        goto err_free;
    }

    return backend;

err_free:
    if (api)
        api->release_output_buffer = NULL;
    if (api)
        api->set_window = NULL;
    wl_list_remove(&backend->base.link);
    free(backend);
    return NULL;
}

static void winfusion_backend_destroy(struct weston_backend *backend_base)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_compositor *compositor = backend->compositor;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(compositor);
    struct weston_head *head_base, *head_next;

    winfusion_input_destroy(backend);

    wl_list_remove(&backend->base.link);

    wl_list_for_each_safe(head_base, head_next, &compositor->head_list,
                          compositor_link) {
        if (to_winfusion_head(head_base))
            winfusion_head_destroy(head_base);
    }

    free(backend->formats);
    if (api)
        api->release_output_buffer = NULL;
    if (api)
        api->set_window = NULL;
    free(backend);
}

static int winfusion_head_create(struct weston_backend *backend_base,
        const char *name)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct winfusion_head *head;

    if (!name) {
        weston_log("Head name can't be null.\n");
        return -1;
    }

    if (!(head = zalloc(sizeof(*head))))
        return -1;

    weston_head_init(&head->base, name);
    head->base.backend = &backend->base;

    weston_head_set_connection_status(&head->base, true);
    weston_compositor_add_head(backend->compositor, &head->base);

    return 0;
}

static void winfusion_head_destroy(struct weston_head *head_base)
{
    struct winfusion_head *head = to_winfusion_head(head_base);

    weston_head_release(&head->base);
    free(head);
}

static unsigned int
winfusion_ahb_slot_count_from_env(void)
{
    const char *value = getenv("WESTON_WINFUSION_AHB_SLOTS");
    char *end = NULL;
    unsigned long count;

    if (!value || !*value)
        return AHB_DEFAULT_SLOT_COUNT;

    errno = 0;
    count = strtoul(value, &end, 10);
    if (errno || !end || *end || count < AHB_MIN_SLOT_COUNT ||
        count > AHB_MAX_SLOT_COUNT) {
        weston_log("winfusion: ignoring WESTON_WINFUSION_AHB_SLOTS=%s "
                   "(want %d..%d)\n", value, AHB_MIN_SLOT_COUNT,
                   AHB_MAX_SLOT_COUNT);
        return AHB_DEFAULT_SLOT_COUNT;
    }

    return (unsigned int) count;
}

/*
 * Allocate the async present pool. The slot count is fixed for the lifetime of
 * the output; enable and disable only fill and drain the slots, so a mode
 * change or renderer switch reuses the same array.
 */
static int
winfusion_output_ensure_ahb_pool(struct winfusion_output *output)
{
    unsigned int count = winfusion_ahb_slot_count_from_env();

    if (output->ahb_slots)
        return 0;

    output->ahb_slots = zalloc(count * sizeof(*output->ahb_slots));
    if (!output->ahb_slots)
        return -1;

    output->ahb_slot_count = count;

    for (unsigned int i = 0; i < count; i++) {
        output->ahb_slots[i].output = output;
        output->ahb_slots[i].producer_fence_fd = -1;
        output->ahb_slots[i].consumer_fence_fd = -1;
        output->ahb_slots[i].state = WINFUSION_AHB_SLOT_FREE;
    }

    return 0;
}

static void
winfusion_output_free_ahb_pool(struct winfusion_output *output)
{
    free(output->ahb_slots);
    output->ahb_slots = NULL;
    output->ahb_slot_count = 0;
}

static struct weston_output *
winfusion_output_create(struct weston_backend * backend_base, const char *name)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_compositor *compositor = backend->compositor;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(compositor);
    struct winfusion_output *output;

    if (!name) {
        weston_log("Output name con't be null.\n");
        return NULL;
    }

    if (!(output = zalloc(sizeof(*output))))
        return NULL;

    if (winfusion_output_ensure_ahb_pool(output) < 0) {
        free(output);
        return NULL;
    }

    weston_output_init(&output->base, compositor, name);

    output->base.destroy = winfusion_output_destroy;
    output->base.enable = winfusion_output_enable;
    output->base.disable = winfusion_output_disable;
    output->base.attach_head = NULL;
    output->base.detach_head = NULL;

    output->backend = backend;
    backend->output = output;

    weston_compositor_add_pending_output(&output->base, compositor);

    if (api && api->notify_output_create)
        api->notify_output_create(api->handle);

    return &output->base;
}

static void winfusion_output_destroy(struct weston_output *output_base)
{
    struct winfusion_output *output = to_winfusion_output(output_base);
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output_base->compositor);

    winfusion_output_disable(&output->base);
    if (output->backend->output == output)
        output->backend->output = NULL;
    weston_output_release(&output->base);

    winfusion_output_free_ahb_pool(output);
    free(output);

    if (api && api->notify_output_destroy)
        api->notify_output_destroy(api->handle);
}

static int winfusion_output_enable(struct weston_output *output_base)
{
    struct winfusion_output *output = to_winfusion_output(output_base);
    struct winfusion_backend *backend = output->backend;
    struct wl_event_loop *loop = wl_display_get_event_loop(backend->compositor->wl_display);
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(backend->compositor);
    int ret;

    /* Only the GL window path sets this; every other path presents through
     * a buffer handed to the host. */
    if (api)
        api->direct_present = false;
    output->surface_absent = false;

    output->finish_frame_timer = wl_event_loop_add_timer(
            loop, finish_frame_handler, output);
    if (!output->finish_frame_timer) {
        weston_log("Failed to add finish frame timer to event loop.\n");
        return -1;
    }

    switch (backend->compositor->renderer->type) {
        case WESTON_RENDERER_GL:
            ret = winfusion_output_enable_gl(output);
            if (ret < 0)
                goto err_timer;
            output->base.repaint = winfusion_output_repaint_gl;
            break;
        case WESTON_RENDERER_PIXMAN:
            ret = winfusion_output_enable_pixman(output);
            if (ret < 0)
                goto err_timer;
            output->base.repaint = winfusion_output_repaint_pixman;
            break;
        case WESTON_RENDERER_NOOP:
            ret = 0;
            break;
        case WESTON_RENDERER_VULKAN:
            weston_log("winfusion backend: vulkan renderer not supported\n");
            ret = -1;
            break;
        case WESTON_RENDERER_AUTO:
            unreachable("Cannot have auto renderer at runtime");
    }

    output->base.start_repaint_loop = winfusion_output_start_repaint_loop;
    output->base.assign_planes = NULL;
    output->base.set_backlight = NULL;
    output->base.set_dpms = NULL;
    output->base.switch_mode = NULL;

    return 0;

err_timer:
    wl_event_source_remove(output->finish_frame_timer);
    output->finish_frame_timer = NULL;
    return -1;
}

static int winfusion_output_enable_pixman(struct winfusion_output *output)
{
    const struct pixman_renderer_output_options options = {
            .use_shadow = false,
            .fb_size = {
                    .width = output->base.current_mode->width,
                    .height = output->base.current_mode->height
            },
            .format = pixel_format_get_info(winfusion_pixel_formats[0])
    };
    const struct weston_renderer *renderer = output->base.compositor->renderer;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);
    unsigned int i;

    if (renderer->pixman->output_create(&output->base, &options) < 0) {
        weston_log("Failed to create pixman renderer for output\n");
        return -1;
    }

    for (i = 0; i < output->ahb_slot_count; i++) {
        struct winfusion_ahb_slot *slot = &output->ahb_slots[i];

        slot->render_buffer = renderer->create_renderbuffer(
                &output->base, options.format, NULL, 0, NULL, NULL);
        if (!slot->render_buffer) {
            weston_log("Failed to create pixman AHardwareBuffer[%u]\n", i);
            goto err_slots;
        }

        slot->buffer = renderer->pixman->renderbuffer_get_ahb(
                slot->render_buffer);
        if (!slot->buffer) {
            weston_log("Failed to get pixman AHardwareBuffer[%u]\n", i);
            goto err_slots;
        }

        output->backend->next_buffer_id++;
        if (!output->backend->next_buffer_id)
            output->backend->next_buffer_id++;
        slot->buffer_id = output->backend->next_buffer_id;
        slot->backend_owns_buffer = false;
        slot->state = WINFUSION_AHB_SLOT_FREE;
    }

    output->ahb_use_async = api &&
            (api->notify_output_repaint_buffer_native ||
             api->notify_output_repaint_buffer_async) &&
            api->release_output_buffer;
    weston_log("Pixman output using %u-slot AHardwareBuffer present "
               "(%s host release)\n",
               output->ahb_slot_count,
               output->ahb_use_async ? "async" : "legacy synchronous");

    return 0;

err_slots:
    winfusion_output_release_ahb_slots(output);
    renderer->pixman->output_destroy(&output->base);

    return -1;
}

static void
winfusion_output_release_ahb_slots(struct winfusion_output *output)
{
    bool producer_busy = false;
    unsigned int i;

    output->ahb_use_async = false;

    for (i = 0; i < output->ahb_slot_count; i++) {
        if (output->ahb_slots[i].producer_fence_source)
            producer_busy = true;
    }

    /* A producer fence means this GL context may still reference a slot.
     * Teardown is allowed one blocking wait before destroying renderbuffers. */
    if (producer_busy)
        glFinish();

    for (i = 0; i < output->ahb_slot_count; i++) {
        struct winfusion_ahb_slot *slot = &output->ahb_slots[i];

        if (slot->producer_fence_source) {
            wl_event_source_remove(slot->producer_fence_source);
            slot->producer_fence_source = NULL;
        }
        if (slot->producer_fence_fd >= 0) {
            close(slot->producer_fence_fd);
            slot->producer_fence_fd = -1;
        }
        winfusion_output_clear_consumer_fence(slot);
        if (slot->render_buffer) {
            output->base.compositor->renderer->destroy_renderbuffer(
                    slot->render_buffer);
            slot->render_buffer = NULL;
        }
        if (slot->buffer && slot->backend_owns_buffer)
            AHardwareBuffer_release(slot->buffer);
        slot->buffer = NULL;
        slot->backend_owns_buffer = false;
        slot->buffer_id = 0;
        slot->frame_id = 0;
        slot->state = WINFUSION_AHB_SLOT_FREE;
    }
    output->render_buffer = NULL;
}

static void
winfusion_output_release_gl_ahb(struct winfusion_output *output)
{
    winfusion_output_release_ahb_slots(output);

    if (output->gl_readback_rb) {
        output->base.compositor->renderer->destroy_renderbuffer(
                output->gl_readback_rb);
        output->gl_readback_rb = NULL;
    }
    if (output->gl_readback_ahb) {
        AHardwareBuffer_release(output->gl_readback_ahb);
        output->gl_readback_ahb = NULL;
    }
    free(output->gl_read_pixels);
    output->gl_read_pixels = NULL;
    output->gl_ahb_stride = 0;
    output->gl_use_ahb = false;
    output->gl_use_gpu_direct = false;
    output->gl_readback_swizzle = false;
}

static int winfusion_output_enable_gl_ahb(struct winfusion_output *output)
{
    const struct weston_mode *mode = output->base.current_mode;
    const struct weston_renderer *renderer = output->base.compositor->renderer;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);
    AHardwareBuffer_Desc desc = {};
    unsigned int i;

    const struct gl_renderer_fbo_options fbo_options = {
            .fb_size = {
                    .width = mode->width,
                    .height = mode->height,
            },
            .area = {
                    .x = 0,
                    .y = 0,
                    .width = mode->width,
                    .height = mode->height,
            },
    };

    if (!renderer->gl->output_fbo_create)
        return -1;

    if (renderer->gl->output_fbo_create(&output->base, &fbo_options) < 0) {
        weston_log("Failed to create gl FBO output state\n");
        return -1;
    }

    /* 1) GPU-direct: AHB as FBO color attachment (no glReadPixels). */
    if (renderer->gl->create_ahb_renderbuffer) {
        desc.width = mode->width;
        desc.height = mode->height;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        /* GPU-direct slots are only ever sampled by the host through an
         * EGLImage, which requires the same extensions that made
         * create_ahb_renderbuffer() succeed in the first place. CPU_READ is
         * deliberately absent: it would force the allocator into a
         * CPU-readable heap and add GPU writeback cost for nothing. The
         * readback fallback below uses its own buffer with CPU_READ. */
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

        for (i = 0; i < output->ahb_slot_count; i++) {
            struct winfusion_ahb_slot *slot = &output->ahb_slots[i];

            if (AHardwareBuffer_allocate(&desc, &slot->buffer)) {
                weston_log("Failed to allocate GL AHardwareBuffer[%u]\n", i);
                goto gpu_fail;
            }
            slot->backend_owns_buffer = true;
            slot->render_buffer =
                    renderer->gl->create_ahb_renderbuffer(&output->base,
                                                          slot->buffer);
            if (!slot->render_buffer) {
                weston_log("Failed to create AHB FBO renderbuffer[%u]\n", i);
                goto gpu_fail;
            }
            output->backend->next_buffer_id++;
            if (!output->backend->next_buffer_id)
                output->backend->next_buffer_id++;
            slot->buffer_id = output->backend->next_buffer_id;
            slot->state = WINFUSION_AHB_SLOT_FREE;
        }

        output->render_buffer = output->ahb_slots[0].render_buffer;
        output->gl_use_ahb = true;
        output->gl_use_gpu_direct = true;
        output->ahb_use_async = api &&
                (api->notify_output_repaint_buffer_native ||
                 api->notify_output_repaint_buffer_async) &&
                api->release_output_buffer;
        weston_log("GL output using GPU-direct %u-slot AHardwareBuffer present "
                   "(%s host release)\n",
                   output->ahb_slot_count,
                   output->ahb_use_async ? "async" : "legacy synchronous");
        return 0;

gpu_fail:
        winfusion_output_release_gl_ahb(output);
        weston_log("GPU-direct AHB unavailable, trying readback path\n");
        /* FBO output state from the first output_fbo_create remains valid. */
    }

    /* 2) Fallback: FBO + glReadPixels into AHB. */
    {
        /* gl-renderer picks read_format from EXT_read_format_bgra, so the
         * renderbuffer has to follow it rather than assume ARGB8888. */
        const struct pixel_format_info *format =
                output->base.compositor->read_format;

        desc = (AHardwareBuffer_Desc){
                .width = mode->width,
                .height = mode->height,
                .layers = 1,
                .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                         AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
        };
        if (!format)
            goto err;
        if (AHardwareBuffer_allocate(&desc, &output->gl_readback_ahb))
            goto err;
        AHardwareBuffer_describe(output->gl_readback_ahb, &desc);
        output->gl_ahb_stride = desc.stride;
        output->gl_read_pixels =
                calloc((size_t) mode->width * mode->height, sizeof(uint32_t));
        if (!output->gl_read_pixels)
            goto err;
        output->gl_readback_rb = renderer->create_renderbuffer(
                &output->base, format, output->gl_read_pixels,
                (int) mode->width * 4, NULL, NULL);
        if (!output->gl_readback_rb)
            goto err;

        output->render_buffer = output->gl_readback_rb;
        output->gl_use_ahb = true;
        output->gl_use_gpu_direct = false;
        /* The AHB holds R8G8B8A8, i.e. ABGR8888 read as a native uint32.
         * Only ARGB8888 readback needs its red and blue channels swapped. */
        output->gl_readback_swizzle =
                format->format == DRM_FORMAT_ARGB8888;
        weston_log("GL output using AHardwareBuffer present (readback, %s, swizzle=%s)\n",
                   format->drm_format_name,
                   output->gl_readback_swizzle ? "yes" : "no");
        return 0;
    }

err:
    winfusion_output_release_gl_ahb(output);
    renderer->gl->output_destroy(&output->base);
    return -1;
}

static int winfusion_output_enable_gl_window(struct winfusion_output *output)
{
    struct winfusion_backend *backend = output->backend;
    const struct weston_renderer *renderer = output->base.compositor->renderer;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);
    const struct weston_mode *mode = output->base.current_mode;
    const struct gl_renderer_output_options options = {
            .window_for_legacy = (EGLNativeWindowType) api->window,
            .window_for_platform = api->window,
            .fb_size = {
                    .width = mode->width,
                    .height = mode->height,
            },
            .area = {
                    .x = 0,
                    .y = 0,
                    .width = mode->width,
                    .height = mode->height,
            },
            .formats = backend->formats,
            .formats_count = backend->formats_count,
            /* Weston paces composition with its output timer. Keep the Android
             * swap non-vsynced so it cannot block Wayland request dispatch. */
            .swap_interval_zero = true,
    };

    if (!renderer->gl->output_window_create) {
        weston_log("winfusion: direct-window unavailable: renderer has no "
                   "window-output support\n");
        return -1;
    }

    if (renderer->gl->output_window_create(&output->base, &options) < 0) {
        weston_log("winfusion: direct-window unavailable: EGL window "
                   "creation failed\n");
        return -1;
    }

    output->render_buffer = NULL;
    output->gl_use_window = true;
    api->direct_present = true;
    weston_log("GL output presenting directly into the Android window\n");

    return 0;
}

static int winfusion_output_enable_gl(struct winfusion_output *output)
{
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);

    /*
     * Present straight into the Android ANativeWindow when one is available.
     * This keeps the frame on the GPU the whole way: no AHardwareBuffer
     * round-trip, no per-frame EGLImage churn and no second full-screen
     * composition pass on the Java side. It requires that nothing else has
     * an EGL connection to the same Surface, which is why the Java view
     * leaves its own renderer unstarted for this path.
     */
    if (!api)
        weston_log("winfusion: direct-window unavailable: no host API\n");
    else if (!api->window)
        weston_log("winfusion: direct-window unavailable: no Android window\n");
    else if (winfusion_output_enable_gl_window(output) == 0)
        return 0;

    /* Offscreen fallback for when there is no usable window. */
    if (winfusion_output_enable_gl_ahb(output) == 0)
        return 0;

    weston_log("Failed to enable any GL present path\n");
    return -1;
}

static int winfusion_output_disable(struct weston_output *output_base)
{
    struct winfusion_output *output = to_winfusion_output(output_base);
    struct winfusion_backend *backend;

    if (!output->base.enabled)
        return 0;

    backend = output->backend;

    if (output->finish_frame_timer) {
        wl_event_source_remove(output->finish_frame_timer);
        output->finish_frame_timer = NULL;
    }
    switch (backend->compositor->renderer->type) {
        case WESTON_RENDERER_GL:
            winfusion_output_disable_gl(output);
            break;
        case WESTON_RENDERER_PIXMAN:
            winfusion_output_disable_pixman(output);
            break;
        case WESTON_RENDERER_NOOP:
            break;
        case WESTON_RENDERER_VULKAN:
            unreachable("vulkan renderer cannot be enabled with winfusion backend");
        case WESTON_RENDERER_AUTO:
            unreachable("cannot have auto renderer at runtime");
    }

    return 0;
}

static void winfusion_output_disable_pixman(struct winfusion_output *output)
{
    struct weston_renderer *renderer = output->base.compositor->renderer;

    winfusion_output_release_ahb_slots(output);
    output->repaint_retry = false;
    renderer->pixman->output_destroy(&output->base);
}

static void winfusion_output_disable_gl(struct winfusion_output *output)
{
    struct weston_compositor *compositor = output->base.compositor;
    const struct weston_renderer *renderer = compositor->renderer;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(compositor);

    winfusion_output_release_gl_ahb(output);
    output->gl_use_window = false;
    output->repaint_retry = false;
    if (api)
        api->direct_present = false;
    renderer->gl->output_destroy(&output->base);
}

/*
 * Swap the Android ANativeWindow without tearing down the Weston output.
 *
 * The AHB present paths (pixman, GL GPU-direct, GL readback) never render into
 * the ANativeWindow; it is only a lifecycle token, so the output state, shell
 * state and AHB slot pool are kept intact and only the window pointer is
 * exchanged. The direct-present path binds an EGLSurface to the window, so its
 * renderer output state has to be rebuilt against the new window.
 *
 * Ownership of `window` transfers to the backend on success; the caller must
 * not release it afterwards. The previous window, if any, is released here.
 */
static bool
winfusion_output_set_window(const struct weston_backend *backend_base,
                            ANativeWindow *window)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct winfusion_output *output = backend->output;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(backend->compositor);
    ANativeWindow *old_window;
    const struct weston_renderer *renderer;
    bool ret = true;

    old_window = api->window;
    if (old_window == window) {
        if (window)
            ANativeWindow_release(window);
        return true;
    }

    api->window = window;

    if (!output || !output->base.enabled)
        goto release_old;

    if (window == NULL) {
        /* Surface went away: pause presenting but keep the output, shell and
         * AHB slot pool alive. For the direct-present path the EGLSurface
         * references the dead window, so drop its renderer state in place
         * (keeping gl_use_window set as the mode) and stop the repaint loop
         * until a new window arrives. */
        if (output->gl_use_window) {
            renderer = backend->compositor->renderer;
            if (output->base.renderer_state)
                renderer->gl->output_destroy(&output->base);
            api->direct_present = false;
        }
        output->surface_absent = true;
        /* Silently pausing presenting is a frozen screen with a healthy log:
         * every client keeps running, the compositor keeps its state, and
         * nothing is drawn because there is nothing to draw into. Say so, and
         * say when it comes back. */
        weston_log("winfusion-backend: Android Surface went away; presenting "
                   "paused, the screen keeps its last frame\n");
        goto release_old;
    }

    if (output->gl_use_window) {
        /* Recreate the EGLSurface against the new window in place, without
         * disabling the output (which would notify clients and shell of a
         * hot-unplug). Clear the flag first so that, if the window path can
         * no longer be set up and we fall back to AHB, gl_use_window does not
         * stay stale. */
        renderer = backend->compositor->renderer;
        if (output->base.renderer_state)
            renderer->gl->output_destroy(&output->base);
        output->gl_use_window = false;
        if (winfusion_output_enable_gl_window(output) != 0 &&
            winfusion_output_enable_gl_ahb(output) != 0) {
            output->surface_absent = true;
            ret = false;
            weston_log("winfusion-backend: no present path for the new "
                       "Surface; presenting stays paused\n");
            goto release_old;
        }
    }
    if (output->surface_absent)
        weston_log("winfusion-backend: Android Surface present again; "
                   "presenting resumes\n");
    output->surface_absent = false;

release_old:
    if (old_window)
        ANativeWindow_release(old_window);

    return ret;
}

static int
winfusion_output_set_size(struct weston_output *output_base, int width, int height)
{
    struct winfusion_output *output = to_winfusion_output(output_base);
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output_base->compositor);
    struct weston_head *head_base;
    int output_width, output_height;

    if (!output)
        return -1;

    wl_list_for_each(head_base, &output->base.head_list, output_link) {
        weston_head_set_monitor_strings(head_base, WINFUSION_HEAD_MAKE,
                                        WINFUSION_HEAD_MODEL, NULL);
        weston_head_set_physical_size(
                head_base, width, height);
    }

    output_width = width * output->base.current_scale;
    output_height = height * output->base.current_scale;

    output->mode.flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED;
    output->mode.width = output_width;
    output->mode.height = output_height;
    output->mode.refresh = output->backend->refresh;
    wl_list_insert(&output->base.mode_list, &output->mode.link);

    output->base.current_mode = &output->mode;
    weston_output_copy_native_mode(&output->base, &output->mode);
    output->base.native_scale = output->base.current_scale;

    return 0;
}

static int winfusion_output_start_repaint_loop(struct weston_output *output_base)
{
    struct timespec ts;

    weston_compositor_read_presentation_clock(output_base->compositor, &ts);
    weston_output_finish_frame(output_base, &ts,
                               WP_PRESENTATION_FEEDBACK_INVALID);

    return 0;
}

static int winfusion_output_repaint_pixman(struct weston_output *output_base)
{
    struct winfusion_output *output = to_winfusion_output(output_base);
    struct weston_compositor *compositor;
    const struct pixman_renderer_interface *pixman;
    struct winfusion_ahb_slot *slot = NULL;
    struct timespec entry;
    pixman_region32_t damage;
    bool ready;
    int producer_fence_fd = -1;

    compositor = output->base.compositor;
    pixman = compositor->renderer->pixman;

    clock_gettime(CLOCK_MONOTONIC, &entry);

    if (output->surface_absent) {
        weston_output_arm_frame_timer(output_base,
                                      output->finish_frame_timer);
        return 0;
    }

    for (unsigned int i = 0; i < output->ahb_slot_count; i++) {
        if (output->ahb_slots[i].state == WINFUSION_AHB_SLOT_FREE) {
            slot = &output->ahb_slots[i];
            break;
        }
    }
    if (!slot) {
        output->stat_pool_stalls++;
        /* A stall means the compositor has stopped presenting: every slot is
         * held by a frame the consumer has not released, so there is nothing
         * to render into and the screen keeps whatever it last showed. That
         * is a frozen picture with a live compositor and nothing in the log
         * to say so -- the 1 Hz stat line is written when a frame is
         * presented, so it stops on the very frame that would have explained
         * this. Reported once per stall, not once per timer tick. */
        if (!output->pool_stall_reported) {
            output->pool_stall_reported = true;
            weston_log("winfusion-backend: present pool stalled: no free AHB "
                       "slot (%u slots, %u quarantined); presenting is "
                       "paused until the consumer releases one\n",
                       output->ahb_slot_count,
                       winfusion_output_count_quarantined_slots(output));
        }
        output->repaint_retry = true;
        weston_output_arm_frame_timer(output_base,
                                      output->finish_frame_timer);
        return 0;
    }
    output->pool_stall_reported = false;

    output->ahb_next_frame_id++;
    if (!output->ahb_next_frame_id)
        output->ahb_next_frame_id++;
    slot->frame_id = output->ahb_next_frame_id;
    slot->entry = entry;
    slot->state = WINFUSION_AHB_SLOT_RENDERING;

    pixman_region32_init(&damage);

    weston_output_flush_damage_for_primary_plane(output_base, &damage);

    compositor->renderer->repaint_output(output_base, &damage,
                                         slot->render_buffer);

    pixman_region32_fini(&damage);

    ready = pixman->renderbuffer_release_image(slot->render_buffer,
                                               &producer_fence_fd);
    if (!slot->buffer || !ready) {
        if (producer_fence_fd >= 0)
            close(producer_fence_fd);
        slot->state = WINFUSION_AHB_SLOT_FREE;
        output_base->full_repaint_needed = true;
        output->repaint_retry = true;
        weston_output_arm_frame_timer(output_base,
                                      output->finish_frame_timer);
        return 0;
    }

    winfusion_output_finish_slot_with_acquire_fence(slot, producer_fence_fd);

    return 0;
}

static void
winfusion_copy_to_ahb(void *dst, uint32_t dst_stride_px, const uint32_t *src,
                      uint32_t width, uint32_t height, bool swizzle)
{
    uint32_t y, x;

    for (y = 0; y < height; y++) {
        uint32_t *drow = (uint32_t *) ((uint8_t *) dst +
                                       (size_t) y * dst_stride_px * 4);
        const uint32_t *srow = src + (size_t) y * width;

        if (!swizzle) {
            memcpy(drow, srow, (size_t) width * 4);
            continue;
        }

        for (x = 0; x < width; x++) {
            uint32_t p = srow[x];
            drow[x] = ((p & 0x00ff0000) >> 16) |
                      (p & 0x0000ff00) |
                      ((p & 0x000000ff) << 16) |
                      (p & 0xff000000);
        }
    }
}

/*
 * Accumulate per-frame timings and emit one line per second.
 *
 * "render" covers repaint_output(), which on the direct-present path also
 * contains the blocking eglSwapBuffers(); "present" is the AHB hand-off to
 * Java; "idle" is the time spent outside repaint, i.e. waiting on the frame
 * timer and on clients. Comparing the three tells us whether the compositor
 * is GPU bound, copy bound, or simply idling because clients are slow.
 */
static void winfusion_output_account_frame(struct winfusion_output *output,
                                           const struct timespec *entry,
                                           const struct timespec *rendered,
                                           const struct timespec *presented)
{
    int64_t elapsed_ns;
    uint32_t quarantined_slots;

    if (output->stat_prev_present.tv_sec || output->stat_prev_present.tv_nsec)
        output->stat_idle_ns += (uint64_t)
                timespec_sub_to_nsec(entry, &output->stat_prev_present);
    output->stat_prev_present = *presented;

    output->stat_render_ns += (uint64_t) timespec_sub_to_nsec(rendered, entry);
    output->stat_present_ns += (uint64_t)
            timespec_sub_to_nsec(presented, rendered);
    output->stat_frames++;

    if (!output->stat_since.tv_sec && !output->stat_since.tv_nsec)
        output->stat_since = *entry;

    elapsed_ns = timespec_sub_to_nsec(presented, &output->stat_since);
    if (elapsed_ns < 1000000000)
        return;

    quarantined_slots = winfusion_output_count_quarantined_slots(output);

    weston_log("winfusion frames: %.1f fps over %.2fs (%s) "
               "render %.2f ms, present %.2f ms, gap %.2f ms, "
               "pool-stalls %u, stale-releases %u, "
               "consumer-fence-failures %u, quarantined %u\n",
               output->stat_frames * 1000000000.0 / (double) elapsed_ns,
               elapsed_ns / 1000000000.0,
               output->base.compositor->renderer->type ==
                       WESTON_RENDERER_PIXMAN ? "pixman-ahb" :
               output->gl_use_window ? "window" :
               output->gl_use_gpu_direct ? "ahb-direct" : "ahb-readback",
               output->stat_render_ns / 1000000.0 / output->stat_frames,
               output->stat_present_ns / 1000000.0 / output->stat_frames,
               output->stat_idle_ns / 1000000.0 / output->stat_frames,
               output->stat_pool_stalls, output->stat_stale_releases,
               output->stat_consumer_fence_failures, quarantined_slots);

    output->stat_since = *presented;
    output->stat_render_ns = 0;
    output->stat_present_ns = 0;
    output->stat_idle_ns = 0;
    output->stat_frames = 0;
    output->stat_pool_stalls = 0;
    output->stat_stale_releases = 0;
    output->stat_consumer_fence_failures = 0;
}

static void
winfusion_output_notify_ahb(struct winfusion_output *output,
                            AHardwareBuffer *buffer)
{
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);

    if (!buffer || !api)
        return;

    if (api->notify_output_repaint_buffer)
        api->notify_output_repaint_buffer(api->handle, buffer);
    else if (api->notify_output_repaint_pixman)
        api->notify_output_repaint_pixman(api->handle, buffer);
}

static struct winfusion_ahb_slot *
winfusion_output_find_ahb_slot(struct winfusion_output *output,
                               uint32_t buffer_id, uint64_t frame_id)
{
    for (unsigned int i = 0; i < output->ahb_slot_count; i++) {
        struct winfusion_ahb_slot *slot = &output->ahb_slots[i];

        if (slot->buffer_id == buffer_id && slot->frame_id == frame_id &&
            slot->state != WINFUSION_AHB_SLOT_FREE)
            return slot;
    }
    return NULL;
}

static void
winfusion_output_clear_consumer_fence(struct winfusion_ahb_slot *slot)
{
    int fd = slot->consumer_fence_fd;

    if (slot->consumer_fence_source) {
        wl_event_source_remove(slot->consumer_fence_source);
        slot->consumer_fence_source = NULL;
    }
    slot->consumer_fence_fd = -1;
    if (fd >= 0)
        close(fd);
}

static uint32_t
winfusion_output_count_quarantined_slots(struct winfusion_output *output)
{
    uint32_t count = 0;

    for (unsigned int i = 0; i < output->ahb_slot_count; i++) {
        if (output->ahb_slots[i].state ==
            WINFUSION_AHB_SLOT_QUARANTINED)
            count++;
    }

    return count;
}

static void
winfusion_output_finish_consumer_fence(struct winfusion_ahb_slot *slot)
{
    struct winfusion_output *output = slot->output;

    winfusion_output_clear_consumer_fence(slot);
    slot->state = WINFUSION_AHB_SLOT_FREE;
    if (output->base.enabled)
        weston_output_schedule_repaint(&output->base);
}

static void
winfusion_output_quarantine_slot(struct winfusion_ahb_slot *slot,
                                 const char *reason, unsigned int event_mask,
                                 int error)
{
    struct winfusion_output *output = slot->output;
    bool disable_async = output->ahb_use_async;

    winfusion_output_clear_consumer_fence(slot);
    slot->state = WINFUSION_AHB_SLOT_QUARANTINED;
    output->stat_consumer_fence_failures++;
    output->ahb_use_async = false;

    if (disable_async) {
        weston_log("winfusion: consumer fence %s for slot %u "
                   "(events %#x, errno %d); quarantining slot and "
                   "disabling async host handoff\n",
                   reason, slot->buffer_id, event_mask, error);
    }
    if (output->base.enabled)
        weston_output_schedule_repaint(&output->base);
}

static bool
winfusion_wait_fence_fd(int fd, short *revents, int *error)
{
    struct pollfd pfd = {
            .fd = fd,
            .events = POLLIN,
    };
    int ret;

    do {
        ret = poll(&pfd, 1, -1);
    } while (ret < 0 && errno == EINTR);

    *revents = pfd.revents;
    *error = ret < 0 ? errno : 0;
    return ret > 0 && (pfd.revents & POLLIN) &&
           !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL));
}

static void
winfusion_output_finish_slot(struct winfusion_ahb_slot *slot)
{
    struct winfusion_output *output = slot->output;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);
    struct timespec rendered, presented;
    bool accepted = false;

    clock_gettime(CLOCK_MONOTONIC, &rendered);
    if (output->ahb_use_async && api &&
        api->notify_output_repaint_buffer_native) {
        slot->state = WINFUSION_AHB_SLOT_CONSUMER_BUSY;
        accepted = api->notify_output_repaint_buffer_native(
                api->handle, slot->buffer, slot->buffer_id, slot->frame_id,
                -1);
        if (accepted) {
            clock_gettime(CLOCK_MONOTONIC, &presented);
            winfusion_output_account_frame(output, &slot->entry, &rendered,
                                           &presented);
            weston_output_arm_frame_timer(&output->base,
                                          output->finish_frame_timer);
            return;
        }
        slot->state = WINFUSION_AHB_SLOT_RENDERING;
    }
    if (output->ahb_use_async && api &&
        api->notify_output_repaint_buffer_async) {
        slot->state = WINFUSION_AHB_SLOT_CONSUMER_BUSY;
        accepted = api->notify_output_repaint_buffer_async(
                api->handle, slot->buffer, slot->buffer_id, slot->frame_id);
        if (!accepted && slot->state != WINFUSION_AHB_SLOT_CONSUMER_BUSY)
            accepted = true;
        if (!accepted && !slot->backend_owns_buffer) {
            winfusion_output_notify_ahb(output, slot->buffer);
            slot->state = WINFUSION_AHB_SLOT_FREE;
            accepted = true;
        }
    } else {
        winfusion_output_notify_ahb(output, slot->buffer);
        slot->state = WINFUSION_AHB_SLOT_FREE;
        accepted = true;
    }
    clock_gettime(CLOCK_MONOTONIC, &presented);
    winfusion_output_account_frame(output, &slot->entry, &rendered,
                                   &presented);

    if (!accepted)
        slot->state = WINFUSION_AHB_SLOT_FREE;

    /* Pace presentation at the configured refresh rate instead of finishing
     * the frame with WESTON_FINISH_FRAME_TEARING: tearing flags make the
     * core schedule the next repaint immediately (next_present = now), which
     * turns the async AHB path into an uncontrolled tight repaint loop that
     * bypasses the output refresh. finish_frame_handler() reports this frame
     * through weston_output_finish_frame_from_timer(). */
    weston_output_arm_frame_timer(&output->base, output->finish_frame_timer);
}

static void
winfusion_output_finish_slot_with_acquire_fence(
        struct winfusion_ahb_slot *slot, int acquire_fence_fd)
{
    struct winfusion_output *output = slot->output;
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(output->base.compositor);
    struct wl_event_loop *loop;
    bool accepted = false;

    if (acquire_fence_fd < 0) {
        winfusion_output_finish_slot(slot);
        return;
    }

    if (output->ahb_use_async && api &&
        api->notify_output_repaint_buffer_native) {
        struct timespec rendered, presented;

        clock_gettime(CLOCK_MONOTONIC, &rendered);
        slot->state = WINFUSION_AHB_SLOT_CONSUMER_BUSY;
        accepted = api->notify_output_repaint_buffer_native(
                api->handle, slot->buffer, slot->buffer_id, slot->frame_id,
                acquire_fence_fd);
        if (accepted) {
            clock_gettime(CLOCK_MONOTONIC, &presented);
            winfusion_output_account_frame(output, &slot->entry, &rendered,
                                           &presented);
            weston_output_arm_frame_timer(&output->base,
                                          output->finish_frame_timer);
            return;
        }
        slot->state = WINFUSION_AHB_SLOT_RENDERING;
    }

    loop = wl_display_get_event_loop(output->base.compositor->wl_display);
    slot->producer_fence_fd = acquire_fence_fd;
    slot->producer_fence_source = wl_event_loop_add_fd(
            loop, acquire_fence_fd, WL_EVENT_READABLE,
            winfusion_output_producer_fence_handler, slot);
    if (!slot->producer_fence_source) {
        short revents;
        int error;

        if (!winfusion_wait_fence_fd(acquire_fence_fd, &revents, &error)) {
            close(acquire_fence_fd);
            slot->producer_fence_fd = -1;
            slot->state = WINFUSION_AHB_SLOT_QUARANTINED;
            weston_log("winfusion: producer fence wait failed for slot %u "
                       "(events %#x, errno %d); quarantining slot\n",
                       slot->buffer_id, (unsigned int) revents, error);
            weston_output_arm_frame_timer(&output->base,
                                          output->finish_frame_timer);
            return;
        }
        close(acquire_fence_fd);
        slot->producer_fence_fd = -1;
        winfusion_output_finish_slot(slot);
    }
}

static int
winfusion_output_producer_fence_handler(int fd, uint32_t mask, void *data)
{
    struct winfusion_ahb_slot *slot = data;

    assert(fd == slot->producer_fence_fd);

    if (!(mask & WL_EVENT_READABLE))
        glFinish();

    wl_event_source_remove(slot->producer_fence_source);
    slot->producer_fence_source = NULL;
    slot->producer_fence_fd = -1;
    close(fd);

    winfusion_output_finish_slot(slot);
    return 0;
}

static int
winfusion_output_consumer_fence_handler(int fd, uint32_t mask, void *data)
{
    struct winfusion_ahb_slot *slot = data;

    assert(fd == slot->consumer_fence_fd);

    if ((mask & WL_EVENT_READABLE) &&
        !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
        winfusion_output_finish_consumer_fence(slot);
    else
        winfusion_output_quarantine_slot(slot, "event failed", mask, 0);

    return 0;
}

static bool
winfusion_output_schedule_gl_fence(struct winfusion_output *output,
                                   struct winfusion_ahb_slot *slot)
{
    const struct weston_renderer *renderer =
            output->base.compositor->renderer;
    int fd;

    assert(!slot->producer_fence_source);
    assert(slot->producer_fence_fd < 0);

    if (!slot->buffer)
        return false;

    if (!renderer->gl->create_fence_fd)
        return false;

    fd = renderer->gl->create_fence_fd(&output->base);
    if (fd < 0)
        return false;

    winfusion_output_finish_slot_with_acquire_fence(slot, fd);
    return true;
}

static void
winfusion_release_output_buffer(const struct weston_backend *backend_base,
                                uint32_t buffer_id, uint64_t frame_id,
                                int fence_fd)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct winfusion_output *output = backend->output;
    struct winfusion_ahb_slot *slot;
    struct wl_event_loop *loop;
    short revents;
    int add_fd_error;
    int error;

    if (!output)
        goto stale;

    slot = winfusion_output_find_ahb_slot(output, buffer_id, frame_id);
    if (!slot || slot->state != WINFUSION_AHB_SLOT_CONSUMER_BUSY)
        goto stale;

    if (fence_fd < 0) {
        winfusion_output_finish_consumer_fence(slot);
        return;
    }

    loop = wl_display_get_event_loop(output->base.compositor->wl_display);
    slot->consumer_fence_fd = fence_fd;
    slot->state = WINFUSION_AHB_SLOT_RELEASE_FENCE;
    errno = 0;
    slot->consumer_fence_source = wl_event_loop_add_fd(
            loop, fence_fd, WL_EVENT_READABLE,
            winfusion_output_consumer_fence_handler, slot);
    if (slot->consumer_fence_source)
        return;
    add_fd_error = errno;

    /* Without an event source the fence still owns consumer completion.
     * Wait here rather than making the slot reusable prematurely. */
    if (winfusion_wait_fence_fd(fence_fd, &revents, &error))
        winfusion_output_finish_consumer_fence(slot);
    else
        winfusion_output_quarantine_slot(slot, "wait failed",
                                         (unsigned int) revents,
                                         error ? error : add_fd_error);
    return;

stale:
    if (output)
        output->stat_stale_releases++;
    if (fence_fd >= 0)
        close(fence_fd);
}

static int winfusion_output_repaint_gl(struct weston_output *output_base)
{
    struct winfusion_output *output = to_winfusion_output(output_base);
    struct weston_compositor *compositor;
    weston_renderbuffer_t render_buffer = NULL;
    AHardwareBuffer *present_ahb = NULL;
    struct winfusion_ahb_slot *slot = NULL;
    struct timespec t_entry, t_rendered, t_presented;
    pixman_region32_t damage;

    compositor = output->base.compositor;

    clock_gettime(CLOCK_MONOTONIC, &t_entry);

    if (output->surface_absent) {
        weston_output_arm_frame_timer(output_base,
                                      output->finish_frame_timer);
        return 0;
    }

    if (output->gl_use_ahb && output->gl_use_gpu_direct) {
        for (unsigned int i = 0; i < output->ahb_slot_count; i++) {
            if (output->ahb_slots[i].state ==
                WINFUSION_AHB_SLOT_FREE) {
                slot = &output->ahb_slots[i];
                break;
            }
        }
        if (!slot) {
            output->stat_pool_stalls++;
            /* See the pixman path: a stall is a frozen screen with no other
             * trace of it, because the 1 Hz stat line only runs on a frame
             * that was presented. */
            if (!output->pool_stall_reported) {
                output->pool_stall_reported = true;
                weston_log("winfusion-backend: present pool stalled: no free "
                           "AHB slot (%u slots, %u quarantined); presenting "
                           "is paused until the consumer releases one\n",
                           output->ahb_slot_count,
                           winfusion_output_count_quarantined_slots(output));
            }
            output->repaint_retry = true;
            weston_output_arm_frame_timer(output_base,
                                          output->finish_frame_timer);
            return 0;
        }
        output->pool_stall_reported = false;

        output->ahb_next_frame_id++;
        if (!output->ahb_next_frame_id)
            output->ahb_next_frame_id++;
        slot->frame_id = output->ahb_next_frame_id;
        slot->entry = t_entry;
        slot->state = WINFUSION_AHB_SLOT_RENDERING;
    }

    pixman_region32_init(&damage);
    weston_output_flush_damage_for_primary_plane(output_base, &damage);

    if (output->gl_use_window) {
        /* repaint_output() ends in eglSwapBuffers() on the Android window,
         * which presents the frame without waiting for vsync. The output
         * timer below independently paces composition, while Wayland clients
         * remain free to replace their current mailbox buffer. */
        compositor->renderer->repaint_output(output_base, &damage, NULL);
        pixman_region32_fini(&damage);
        clock_gettime(CLOCK_MONOTONIC, &t_rendered);
        if (compositor->renderer->gl->output_swap_interval_zero(output_base))
            weston_output_arm_frame_timer(output_base,
                                          output->finish_frame_timer);
        else
            wl_event_source_timer_update(output->finish_frame_timer, 1);
        winfusion_output_account_frame(output, &t_entry, &t_rendered,
                                       &t_rendered);
        return 0;
    }

    if (output->gl_use_ahb && output->gl_use_gpu_direct) {
        render_buffer = slot->render_buffer;
        compositor->renderer->repaint_output(output_base, &damage,
                                             render_buffer);
        present_ahb = slot->buffer;
        output->render_buffer = render_buffer;
    } else if (output->gl_use_ahb && output->render_buffer &&
               output->gl_read_pixels) {
        render_buffer = output->render_buffer;
        compositor->renderer->repaint_output(output_base, &damage,
                                             render_buffer);
        {
            void *dst = NULL;
            int ret = AHardwareBuffer_lock(
                    output->gl_readback_ahb,
                    AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                    -1, NULL, &dst);
            if (!ret && dst) {
                winfusion_copy_to_ahb(
                        dst, output->gl_ahb_stride,
                        output->gl_read_pixels,
                        (uint32_t) output->base.current_mode->width,
                        (uint32_t) output->base.current_mode->height,
                        output->gl_readback_swizzle);
                AHardwareBuffer_unlock(output->gl_readback_ahb, NULL);
                present_ahb = output->gl_readback_ahb;
            }
        }
    } else {
        compositor->renderer->repaint_output(output_base, &damage, NULL);
    }

    pixman_region32_fini(&damage);

    if (output->gl_use_gpu_direct &&
        winfusion_output_schedule_gl_fence(output, slot))
        return 0;

    if (output->gl_use_gpu_direct) {
        if (!output->gl_fence_warned) {
            weston_log("GPU-direct AHB native fence unavailable; "
                       "falling back to blocking glFinish()\n");
            output->gl_fence_warned = true;
        }
        glFinish();
        winfusion_output_finish_slot(slot);
        return 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &t_rendered);

    weston_output_arm_frame_timer(output_base, output->finish_frame_timer);

    winfusion_output_notify_ahb(output, present_ahb);

    clock_gettime(CLOCK_MONOTONIC, &t_presented);
    winfusion_output_account_frame(output, &t_entry, &t_rendered, &t_presented);

    return 0;
}

static int winfusion_input_create(struct winfusion_backend *backend)
{
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(backend->compositor);
    struct xkb_keymap *keymap = NULL;
    struct xkb_rule_names rules = {0};
    struct weston_seat* seat = &backend->winfusion_seat;

    // init seat for input
    weston_seat_init(seat, backend->compositor, WINFUSION_SEAT_NAME);

    // update xkb rules
    if (!api || !api->update_xkb_rules)
        goto error_free;

    if (!api->update_xkb_rules(api->handle, &rules.rules, &rules.model, &rules.layout)) {
        weston_log("Failed to update xkb rules.\n");
        goto error_free;
    }

    // init keyboard
    if (!(keymap = xkb_keymap_new_from_names(
            backend->compositor->xkb_context,
            &rules,
            XKB_KEYMAP_COMPILE_NO_FLAGS))) {
        weston_log("Faild to get keymap.\n");
        goto error_free;
    }

    if (weston_seat_init_keyboard(seat, keymap)) {
        weston_log("Failed to init keyboard for winfusion seat.\n");
        goto error_free;
    }

    xkb_keymap_unref(keymap);

    // init pointer
    if (weston_seat_init_pointer(seat)) {
        weston_log("Failed to init pointer for winfusion seat.\n");
        goto error_free;
    }

    // init touch
    if (weston_seat_init_touch(seat)) {
        weston_log("Failed to init touch for winfusion seat.\n");
        goto error_free;
    }

    if (!(backend->winfusion_touch_device = weston_touch_create_touch_device(
            seat->touch_state, WINFUSION_TOUCH_DEVICE_PATH, NULL, NULL, NULL))) {
        weston_log("Failed to create touch device.\n");
        goto error_free;
    }

    // setup backend side api
    api->input_touch = winfusion_input_touch;
    api->input_keyboard = winfusion_input_keyboard;
    api->input_pointer = winfusion_input_pointer;
    api->input_button = winfusion_input_button;
    api->input_axis = winfusion_input_axis;

    return 0;

error_free:
    if (backend->winfusion_touch_device) {
        weston_touch_device_destroy(backend->winfusion_touch_device);
        backend->winfusion_touch_device = NULL;
    }

    weston_seat_release(&backend->winfusion_seat);

    return -1;
}

static void winfusion_input_destroy(struct winfusion_backend *backend)
{
    struct weston_winfusion_backend_api *api =
            get_winfusion_backend_api(backend->compositor);

    weston_touch_device_destroy(backend->winfusion_touch_device);
    weston_seat_release(&backend->winfusion_seat);

    // detach backend side api
    if (api) {
        api->input_touch = NULL;
        api->input_keyboard = NULL;
        api->input_pointer = NULL;
        api->input_button = NULL;
        api->input_axis = NULL;
    }
}

void winfusion_input_touch(const struct weston_backend *backend_base, int touchId,
        int touchType, float x, float y)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_touch_event event;
    struct timespec ts;
    struct weston_coord_global pos;
    struct weston_coord_global *pos_p;

    pos.c.x = x;
    pos.c.y = y;

    weston_log("winfusion-input: touch id=%d type=%d at %f,%f\n",
               touchId, touchType, (double)x, (double)y);

    weston_compositor_get_time(&ts);

    if (touchType == WL_TOUCH_UP)
        pos_p = NULL;
    else
        pos_p = &pos;

    weston_touch_event_init(&event, &ts, &backend->winfusion_seat,
                            backend->winfusion_touch_device,
                            touchType, touchId, pos_p);
    notify_touch(&event);
    notify_touch_frame(backend->winfusion_touch_device);
}

void winfusion_input_keyboard(const struct weston_backend *backend_base,
        int keyCode, int keyState)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_key_event event;
    struct timespec ts;

    weston_compositor_get_time(&ts);

    /* The input entry points of this backend -- touch, keyboard, pointer,
     * button and axis, all defined in this file -- are the only place where
     * what the Android side sends becomes an event on the seat. Everything
     * that decides whether a client sees it happens after this (the shell's
     * focus rules, the pointer's focus), so a report of "the game does not
     * respond to the mouse or the keyboard at all" has to start here:
     * whether the event arrives at all, and as what. Printed for every one
     * of them except motion, which arrives per frame and would drown the
     * log. */
    weston_log("winfusion-input: key code=%d state=%d\n", keyCode, keyState);

    weston_key_event_init(&event, &ts, &backend->winfusion_seat,
                          keyCode, keyState, STATE_UPDATE_AUTOMATIC);
    notify_key(&event);
}

void winfusion_input_pointer(const struct weston_backend *backend_base,
        int pointerType, float x, float y)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_pointer_motion_event motionEvent;
    struct timespec ts;
    struct weston_coord_global pos;
    struct weston_coord rel;
    uint32_t mask = 0;

    pos.c.x = x;
    pos.c.y = y;
    rel.x = x;
    rel.y = y;
    weston_compositor_get_time(&ts);

    if (pointerType == WESTON_POINTER_MOTION_ABS) {
        mask = WESTON_POINTER_MOTION_ABS;
    } else if (pointerType == WESTON_POINTER_MOTION_REL) {
        mask = WESTON_POINTER_MOTION_REL;
    }

    weston_pointer_motion_event_init(&motionEvent, &ts,
                                     &backend->winfusion_seat, mask,
                                     &pos, &rel, NULL);
    notify_motion(&motionEvent);
    notify_pointer_frame(&backend->winfusion_seat);
}

/* Give the pointer a position, so that a click which arrives before any
 * motion still has somewhere to land.
 *
 * weston throws a button away when the pointer has no focus resource
 * (weston_pointer_send_button(), libweston/input.c:730), and the focus only
 * ever comes from a motion. That makes a click with no motion in front of it
 * a click that is discarded before any client sees it, and there are two
 * ordinary ways to get one: a tap on the on-screen touchpad is a press and a
 * release with nothing in between (the finger did not move, so there was
 * nothing to send), and the first click after the compositor started has no
 * motion in front of it either. Both were reported as "the click does
 * nothing, not even a selection", with a taskbar that cannot be clicked and
 * a title bar whose buttons and right-click menu are all dead.
 *
 * Placing the pointer is the backend's job rather than the client's: a click
 * has to mean something. The position used is the one weston already believes
 * the pointer is at (pointer->pos, which is where a relative device would
 * have started from) -- this does not invent a place, it only makes the
 * pending button and the pointer agree.
 */
static void
winfusion_input_place_pointer(struct winfusion_backend *backend,
                              struct timespec *ts)
{
    struct weston_pointer *pointer = weston_seat_get_pointer(&backend->winfusion_seat);
    struct weston_pointer_motion_event motion;
    struct weston_coord_global pos;
    struct weston_coord rel;

    if (weston_pointer_has_focus_resource(pointer))
        return;

    pos = pointer->pos;
    rel.x = 0;
    rel.y = 0;

    weston_log("winfusion-input: pointer had no position, placing it at "
               "%d,%d so a click can land\n", (int) pos.c.x, (int) pos.c.y);

    weston_pointer_motion_event_init(&motion, ts, &backend->winfusion_seat,
                                     WESTON_POINTER_MOTION_ABS, &pos, &rel,
                                     NULL);
    notify_motion(&motion);
    notify_pointer_frame(&backend->winfusion_seat);
}

void winfusion_input_button(const struct weston_backend *backend_base,
        int buttonCode, int buttonState)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_pointer_button_event event;
    struct timespec ts;

    weston_compositor_get_time(&ts);

    weston_log("winfusion-input: button code=%d state=%d\n",
               buttonCode, buttonState);

    winfusion_input_place_pointer(backend, &ts);

    weston_pointer_button_event_init(&event, &ts, &backend->winfusion_seat,
                                     buttonCode, buttonState);
    notify_button(&event);
    notify_pointer_frame(&backend->winfusion_seat);
}

void winfusion_input_axis(const struct weston_backend *backend_base, int axisType,
        float value, bool hasDiscrete, int discrete)
{
    struct winfusion_backend *backend = to_winfusion_backend(backend_base);
    struct weston_pointer_axis_event axisEvent;
    struct timespec ts;

    weston_compositor_get_time(&ts);

    weston_log("winfusion-input: axis type=%d value=%f discrete=%d/%d\n",
               axisType, (double)value, hasDiscrete, discrete);

    weston_pointer_axis_event_init(&axisEvent, &ts, &backend->winfusion_seat,
                                   axisType, value, hasDiscrete, discrete);
    notify_axis(&axisEvent);
    notify_pointer_frame(&backend->winfusion_seat);
}

static void config_init_to_defaults(struct weston_winfusion_backend_config *config)
{
    config->refresh = DEFAULT_OUTPUT_REPAINT_REFRESH;
}

static int finish_frame_handler(void *data)
{
    struct winfusion_output *output = data;

    if (output->gl_use_window && !output->surface_absent &&
        !output->base.compositor->renderer->gl->output_swap_interval_zero(
                &output->base)) {
        struct timespec now;

        weston_compositor_read_presentation_clock(output->base.compositor,
                                                  &now);
        weston_output_finish_frame(&output->base, &now,
                                   WESTON_FINISH_FRAME_TEARING);
        return 1;
    }

    weston_output_finish_frame_from_timer(&output->base);
    if (output->repaint_retry) {
        output->repaint_retry = false;
        weston_output_schedule_repaint(&output->base);
    }

    return 1;
}

static inline struct winfusion_head *
to_winfusion_head(const struct weston_head *head_base)
{
    if (head_base->backend->destroy != winfusion_backend_destroy)
        return NULL;
    return container_of(head_base, struct winfusion_head, base);
}

static inline struct winfusion_backend *
to_winfusion_backend(const struct weston_backend *backend_base)
{
    return container_of(backend_base, struct winfusion_backend, base);
}

static inline struct winfusion_output *
to_winfusion_output(const struct weston_output *output_base)
{
    return container_of(output_base, struct winfusion_output, base);
}

static inline struct weston_winfusion_backend_api *
get_winfusion_backend_api(const struct weston_compositor *compositor_base)
{
    return (struct weston_winfusion_backend_api *) compositor_base->user_data;
}
