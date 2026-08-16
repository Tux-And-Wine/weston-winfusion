/*
 * Copyright 2026 WinFusion
 * SPDX-License-Identifier: MIT
 */

#ifndef WESTON_LINUX_DRM_SYNCOBJ_H
#define WESTON_LINUX_DRM_SYNCOBJ_H

#include <stdbool.h>

struct weston_buffer;
struct weston_compositor;
struct weston_surface;
struct weston_surface_state;

int
linux_drm_syncobj_setup(struct weston_compositor *compositor,
			const char *drm_device);

bool
linux_drm_syncobj_surface_commit(struct weston_surface *surface);

void
linux_drm_syncobj_surface_apply(struct weston_surface *surface,
				struct weston_surface_state *state);

bool
linux_drm_syncobj_buffer_release(struct weston_buffer *buffer,
					 int fence_fd);

void
linux_drm_syncobj_surface_destroy(struct weston_surface *surface);

void
linux_drm_syncobj_state_init(struct weston_surface_state *state);

void
linux_drm_syncobj_state_fini(struct weston_surface_state *state);

void
linux_drm_syncobj_state_move(struct weston_surface_state *dst,
			     struct weston_surface_state *src);

#endif /* WESTON_LINUX_DRM_SYNCOBJ_H */
