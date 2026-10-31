#ifndef WINFUSION_AHB_H
#define WINFUSION_AHB_H

#include <stdint.h>
#include <wayland-server-core.h>

struct weston_compositor;

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

/*
 * A wl_buffer backed by an AHardwareBuffer that a producer process shared
 * with the compositor through a socket. The compositor imports it as an
 * EGLImage, so frames never touch the CPU.
 *
 * On non-Android builds these functions are stubs that always fail.
 */
struct winfusion_ahb_buffer {
	struct weston_compositor *compositor;
	struct wl_resource *buffer_resource;

#ifdef __ANDROID__
	AHardwareBuffer *ahb;
#endif
	int32_t width;
	int32_t height;
	int32_t stride; /* in bytes */
	uint32_t format; /* DRM fourcc */
};

struct winfusion_ahb_buffer *
winfusion_ahb_buffer_get(struct weston_compositor *compositor,
			 struct wl_resource *resource);

int
winfusion_ahb_setup(struct weston_compositor *compositor);

#endif /* WINFUSION_AHB_H */
