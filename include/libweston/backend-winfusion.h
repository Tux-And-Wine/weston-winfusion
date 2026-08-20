/*
 * Copyright © 2016 Benoit Gschwind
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

#ifndef WESTON_COMPOSITOR_WINFUSION_H
#define WESTON_COMPOSITOR_WINFUSION_H

#ifdef  __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <android/hardware_buffer.h>
#include <libweston/libweston.h>
#include <EGL/egl.h>

#define WESTON_WINFUSION_BACKEND_CONFIG_VERSION 1
#define WESTON_WINFUSION_BACKEND_API_MAGIC 0x57494241

struct weston_winfusion_backend_config {
    struct weston_backend_config base;

    /** Select the renderer to use */
    enum weston_renderer_type renderer;

    /** Output repaint refresh rate (in mHz). Supported values range from 0
     * mHz to 1,000,000 mHz. */
    int refresh;
};

struct weston_winfusion_backend_api {
    uint32_t magic;

    void *handle;
    struct weston_backend* backend;

    EGLDisplay display;
    EGLNativeWindowType window;

    /**
     * Set by the backend while the renderer presents straight into
     * `window`. The host must then not drive its own compositing pass on
     * that Surface, and no repaint buffer callbacks will arrive.
     */
    bool direct_present;

    /**
     * Swap the Android ANativeWindow backing the output without tearing down
     * the Weston output itself. This keeps the renderer, the desktop shell
     * state and the AHB slot pool alive across Android Surface recreation
     * (app background/foreground). For the direct-present path the EGL
     * surface is recreated in place because it references the window; for the
     * AHB paths the window is only a lifecycle token and is simply swapped.
     *
     * Ownership of `window` transfers to the backend; a NULL window releases
     * the current one without replacing it. Returns false on failure.
     */
    bool (*set_window)(const struct weston_backend *backend_base,
                       ANativeWindow *window);

    // impl on winfusion side
    bool (*update_xkb_rules) (const void* handle, const char **rule, const char **model,
                              const char** layout);

    void (*notify_output_create)(const void* handle);

    void (*notify_output_destroy)(const void* handle);

    void (*notify_output_set_size)(const void* handle, int width, int height);

    /**
     * Unified present path for renderer output frames as AHardwareBuffer.
     * Used by Pixman today; GL/Vulkan backends should call the same entry
     * when they present offscreen AHB frames instead of an EGL window.
     */
    void (*notify_output_repaint_buffer)(const void* handle, AHardwareBuffer* buffer);

    /**
     * Legacy alias for notify_output_repaint_buffer. Kept so existing
     * WinFusion builds continue to work until they migrate.
     */
    void (*notify_output_repaint_pixman)(const void* handle, AHardwareBuffer* buffer);

    void (*notify_backend_destroy)(const void* handle);

    // impl on backend side
    void (*input_touch)(const struct weston_backend *backend_base, int touchId, int touchType,
                        float x, float y);

    void (*input_keyboard)(const struct weston_backend *backend_base, int keyCode, int keyState);

    void (*input_pointer)(const struct weston_backend *backend_base, int pointerType, float x,
                          float y);

    void (*input_button)(const struct weston_backend *backend_base, int buttonCode,
                         int buttonState);

    void (*input_axis)(const struct weston_backend *backend_base, int axisType, float value,
                       bool hasDiscrete, int discrete);

    /**
     * Asynchronously present a reusable AHardwareBuffer frame. The buffer
     * remains owned by Weston; buffer_id is stable for its lifetime and
     * frame_id identifies this handoff. The host must eventually call
     * release_output_buffer() for every accepted frame.
     *
     * Returns true once the host has accepted responsibility for releasing
     * the frame. Pixman may use this callback when the async contract is
     * available; GL readback and legacy paths remain synchronous.
     */
    bool (*notify_output_repaint_buffer_async)(const void* handle,
                                               AHardwareBuffer* buffer,
                                               uint32_t buffer_id,
                                               uint64_t frame_id);

    /**
     * Present an AHardwareBuffer through a native host layer. Returning true
     * transfers ownership of acquire_fence_fd to the host. Returning false
     * leaves the fd owned by Weston for its producer-fence fallback.
     */
    bool (*notify_output_repaint_buffer_native)(const void* handle,
                                                AHardwareBuffer* buffer,
                                                uint32_t buffer_id,
                                                uint64_t frame_id,
                                                int acquire_fence_fd);

    /**
     * Return an asynchronously presented buffer to the backend. This must be
     * called on the compositor thread. Ownership of a non-negative fence_fd
     * transfers to the backend, including for stale or duplicate releases.
     * A negative fd means the frame was not sampled or the host completed a
     * blocking compatibility wait before releasing it.
     */
    void (*release_output_buffer)(const struct weston_backend *backend_base,
                                  uint32_t buffer_id, uint64_t frame_id,
                                  int fence_fd);
};

#ifdef  __cplusplus
}
#endif

#endif /* WESTON_COMPOSITOR_WINFUSION_H */
