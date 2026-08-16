/*
 * Copyright 2026 WinFusion
 * SPDX-License-Identifier: MIT
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm/drm.h>
#include <libweston/libweston.h>

#include "libweston-internal.h"
#include "linux-drm-syncobj-v1-server-protocol.h"
#include "linux-drm-syncobj.h"
#include "shared/fd-util.h"
#include "shared/helpers.h"

struct weston_drm_syncobj_manager {
	struct weston_compositor *compositor;
	int drm_fd;
	uint32_t ref_count;
	struct wl_listener display_destroy;
};

struct weston_drm_syncobj_timeline {
	struct weston_drm_syncobj_manager *manager;
	uint32_t handle;
	uint32_t ref_count;
};

struct weston_drm_syncobj_surface {
	struct wl_resource *resource;
	struct weston_surface *surface;
};

struct weston_drm_syncobj_release {
	struct wl_list link;
	struct weston_drm_syncobj_timeline *timeline;
	uint64_t point;
	int fence_fd;
};

static int
drm_ioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret < 0 && errno == EINTR);

	return ret;
}

static int
syncobj_get_cap(int fd, uint64_t capability, uint64_t *value)
{
	struct drm_get_cap get_cap = {
		.capability = capability,
	};
	int ret = drm_ioctl(fd, DRM_IOCTL_GET_CAP, &get_cap);

	if (ret == 0)
		*value = get_cap.value;
	return ret;
}

static int
syncobj_create(int fd, uint32_t flags, uint32_t *handle)
{
	struct drm_syncobj_create create = {
		.flags = flags,
	};
	int ret = drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &create);

	if (ret == 0)
		*handle = create.handle;
	return ret;
}

static int
syncobj_destroy(int fd, uint32_t handle)
{
	struct drm_syncobj_destroy destroy = {
		.handle = handle,
	};

	return drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
}

static int
syncobj_fd_to_handle(int fd, int syncobj_fd, uint32_t *handle)
{
	struct drm_syncobj_handle import = {
		.fd = syncobj_fd,
	};
	int ret = drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &import);

	if (ret == 0)
		*handle = import.handle;
	return ret;
}

static int
syncobj_import_sync_file(int fd, uint32_t handle, int sync_file_fd)
{
	struct drm_syncobj_handle import = {
		.handle = handle,
		.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
		.fd = sync_file_fd,
	};

	return drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &import);
}

static int
syncobj_export_sync_file(int fd, uint32_t handle, int *sync_file_fd)
{
	struct drm_syncobj_handle export = {
		.handle = handle,
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
		.fd = -1,
	};
	int ret = drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export);

	if (ret == 0)
		*sync_file_fd = export.fd;
	return ret;
}

static int
syncobj_transfer(int fd, uint32_t dst_handle, uint64_t dst_point,
		 uint32_t src_handle, uint64_t src_point)
{
	struct drm_syncobj_transfer transfer = {
		.src_handle = src_handle,
		.dst_handle = dst_handle,
		.src_point = src_point,
		.dst_point = dst_point,
	};

	return drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &transfer);
}

static int
syncobj_timeline_signal(int fd, uint32_t handle, uint64_t point)
{
	struct drm_syncobj_timeline_array signal = {
		.handles = (uintptr_t)&handle,
		.points = (uintptr_t)&point,
		.count_handles = 1,
	};

	return drm_ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &signal);
}

static struct weston_drm_syncobj_timeline *
timeline_ref(struct weston_drm_syncobj_timeline *timeline)
{
	if (timeline)
		timeline->ref_count++;
	return timeline;
}

static void
manager_unref(struct weston_drm_syncobj_manager *manager)
{
	if (--manager->ref_count > 0)
		return;
	close(manager->drm_fd);
	free(manager);
}

static void
release_point_signal(struct weston_drm_syncobj_timeline *timeline,
		     uint64_t point)
{
	if (!timeline)
		return;
	if (syncobj_timeline_signal(timeline->manager->drm_fd,
				    timeline->handle, point) != 0)
		weston_log("linux-drm-syncobj: release signal failed: %s\n",
			   strerror(errno));
}

static void
timeline_unref(struct weston_drm_syncobj_timeline *timeline)
{
	if (!timeline || --timeline->ref_count > 0)
		return;

	syncobj_destroy(timeline->manager->drm_fd, timeline->handle);
	manager_unref(timeline->manager);
	free(timeline);
}

void
linux_drm_syncobj_state_init(struct weston_surface_state *state)
{
	state->drm_syncobj_acquire_timeline = NULL;
	state->drm_syncobj_acquire_point = 0;
	state->drm_syncobj_release_timeline = NULL;
	state->drm_syncobj_release_point = 0;
}

void
linux_drm_syncobj_state_fini(struct weston_surface_state *state)
{
	timeline_unref(state->drm_syncobj_acquire_timeline);
	timeline_unref(state->drm_syncobj_release_timeline);
	linux_drm_syncobj_state_init(state);
}

void
linux_drm_syncobj_state_move(struct weston_surface_state *dst,
			     struct weston_surface_state *src)
{
	linux_drm_syncobj_state_fini(dst);
	dst->drm_syncobj_acquire_timeline = src->drm_syncobj_acquire_timeline;
	dst->drm_syncobj_acquire_point = src->drm_syncobj_acquire_point;
	dst->drm_syncobj_release_timeline = src->drm_syncobj_release_timeline;
	dst->drm_syncobj_release_point = src->drm_syncobj_release_point;
	linux_drm_syncobj_state_init(src);
}

static void
timeline_destroy(struct wl_resource *resource)
{
	timeline_unref(wl_resource_get_user_data(resource));
}

static void
timeline_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_implementation = {
	timeline_handle_destroy,
};

static struct weston_drm_syncobj_timeline *
timeline_from_resource(struct wl_resource *resource)
{
	if (!wl_resource_instance_of(resource,
				     &wp_linux_drm_syncobj_timeline_v1_interface,
				     &timeline_implementation))
		return NULL;

	return wl_resource_get_user_data(resource);
}

static void
surface_resource_destroy(struct wl_resource *resource)
{
	struct weston_drm_syncobj_surface *sync =
		wl_resource_get_user_data(resource);

	if (!sync)
		return;
	if (sync->surface) {
		linux_drm_syncobj_state_fini(&sync->surface->pending);
		sync->surface->drm_syncobj_surface = NULL;
	}
	free(sync);
}

static void
surface_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
surface_set_point(struct wl_resource *resource,
		  struct wl_resource *timeline_resource,
		  uint32_t point_hi, uint32_t point_lo,
		  bool acquire)
{
	struct weston_drm_syncobj_surface *sync =
		wl_resource_get_user_data(resource);
	struct weston_drm_syncobj_timeline *timeline;
	struct weston_drm_syncobj_timeline **dst;
	uint64_t *point;

	if (!sync || !sync->surface) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
			"surface no longer exists");
		return;
	}

	timeline = timeline_from_resource(timeline_resource);
	if (!timeline) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
			"invalid timeline resource");
		return;
	}

	if (acquire) {
		dst = &sync->surface->pending.drm_syncobj_acquire_timeline;
		point = &sync->surface->pending.drm_syncobj_acquire_point;
	} else {
		dst = &sync->surface->pending.drm_syncobj_release_timeline;
		point = &sync->surface->pending.drm_syncobj_release_point;
	}

	timeline_unref(*dst);
	*dst = timeline_ref(timeline);
	*point = (uint64_t)point_hi << 32 | point_lo;
}

static void
surface_handle_set_acquire_point(struct wl_client *client,
				 struct wl_resource *resource,
				 struct wl_resource *timeline_resource,
				 uint32_t point_hi, uint32_t point_lo)
{
	surface_set_point(resource, timeline_resource, point_hi, point_lo, true);
}

static void
surface_handle_set_release_point(struct wl_client *client,
				 struct wl_resource *resource,
				 struct wl_resource *timeline_resource,
				 uint32_t point_hi, uint32_t point_lo)
{
	surface_set_point(resource, timeline_resource, point_hi, point_lo, false);
}

static const struct wp_linux_drm_syncobj_surface_v1_interface surface_implementation = {
	surface_handle_destroy,
	surface_handle_set_acquire_point,
	surface_handle_set_release_point,
};

static void
manager_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
manager_handle_get_surface(struct wl_client *client,
			   struct wl_resource *resource, uint32_t id,
			   struct wl_resource *surface_resource)
{
	struct weston_surface *surface = wl_resource_get_user_data(surface_resource);
	struct weston_drm_syncobj_surface *sync;

	if (surface->drm_syncobj_surface) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
			"wl_surface@%"PRIu32" already has a syncobj object",
			wl_resource_get_id(surface_resource));
		return;
	}

	sync = zalloc(sizeof *sync);
	if (!sync) {
		wl_client_post_no_memory(client);
		return;
	}

	sync->resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_surface_v1_interface,
		wl_resource_get_version(resource), id);
	if (!sync->resource) {
		free(sync);
		wl_client_post_no_memory(client);
		return;
	}

	sync->surface = surface;
	surface->drm_syncobj_surface = sync;
	wl_resource_set_implementation(sync->resource, &surface_implementation,
				       sync, surface_resource_destroy);
}

static void
manager_handle_import_timeline(struct wl_client *client,
			       struct wl_resource *resource, uint32_t id,
			       int32_t syncobj_fd)
{
	struct weston_drm_syncobj_manager *manager =
		wl_resource_get_user_data(resource);
	struct weston_drm_syncobj_timeline *timeline;
	struct wl_resource *timeline_resource;
	int ret;

	timeline = zalloc(sizeof *timeline);
	if (!timeline) {
		close(syncobj_fd);
		wl_client_post_no_memory(client);
		return;
	}

	timeline->manager = manager;
	manager->ref_count++;
	timeline->ref_count = 1;
	ret = syncobj_fd_to_handle(manager->drm_fd, syncobj_fd,
				   &timeline->handle);
	close(syncobj_fd);
	if (ret != 0) {
		manager_unref(manager);
		free(timeline);
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
			"failed to import DRM syncobj timeline: %s", strerror(errno));
		return;
	}

	timeline_resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_timeline_v1_interface,
		wl_resource_get_version(resource), id);
	if (!timeline_resource) {
		timeline_unref(timeline);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(timeline_resource, &timeline_implementation,
				       timeline, timeline_destroy);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_implementation = {
	manager_handle_destroy,
	manager_handle_get_surface,
	manager_handle_import_timeline,
};

static void
manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_manager_v1_interface, version, id);

	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_implementation,
				       data, NULL);
}

static void
manager_display_destroy(struct wl_listener *listener, void *data)
{
	struct weston_drm_syncobj_manager *manager =
		container_of(listener, struct weston_drm_syncobj_manager,
			     display_destroy);

	wl_list_remove(&manager->display_destroy.link);
	manager_unref(manager);
}

WL_EXPORT int
linux_drm_syncobj_setup(struct weston_compositor *compositor,
			const char *drm_device)
{
	struct weston_drm_syncobj_manager *manager;
	uint64_t capability = 0;
	int drm_fd;

	if (!drm_device)
		return -1;
	drm_fd = open(drm_device, O_RDWR | O_CLOEXEC);
	if (drm_fd < 0)
		return -1;

	if (syncobj_get_cap(drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &capability) != 0 ||
	    capability == 0) {
		close(drm_fd);
		return -1;
	}

	manager = zalloc(sizeof *manager);
	if (!manager) {
		close(drm_fd);
		return -1;
	}
	manager->compositor = compositor;
	manager->drm_fd = drm_fd;
	manager->ref_count = 1;
	manager->display_destroy.notify = manager_display_destroy;
	wl_display_add_destroy_listener(compositor->wl_display,
					&manager->display_destroy);

	if (!wl_global_create(compositor->wl_display,
			      &wp_linux_drm_syncobj_manager_v1_interface, 1,
			      manager, manager_bind)) {
		wl_list_remove(&manager->display_destroy.link);
		free(manager);
		close(drm_fd);
		return -1;
	}

	return 0;
}

bool
linux_drm_syncobj_surface_commit(struct weston_surface *surface)
{
	struct weston_drm_syncobj_surface *sync = surface->drm_syncobj_surface;
	struct weston_surface_state *state = &surface->pending;
	struct weston_buffer *buffer = state->buffer_ref.buffer;
	struct weston_drm_syncobj_timeline *acquire = state->drm_syncobj_acquire_timeline;
	struct weston_drm_syncobj_timeline *release = state->drm_syncobj_release_timeline;

	if (!sync)
		return true;

	if ((acquire || release) && !buffer) {
		wl_resource_post_error(sync->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
			"syncobj point set without a buffer");
		return false;
	}
	if (buffer && !acquire) {
		wl_resource_post_error(sync->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
			"buffer attached without an acquire point");
		return false;
	}
	if (buffer && !release) {
		wl_resource_post_error(sync->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
			"buffer attached without a release point");
		return false;
	}
	if (buffer && buffer->type != WESTON_BUFFER_DMABUF &&
	    buffer->type != WESTON_BUFFER_AHB) {
		wl_resource_post_error(sync->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER,
			"buffer type does not support syncobj explicit sync");
		return false;
	}
	if (acquire == release && acquire &&
	    state->drm_syncobj_acquire_point >= state->drm_syncobj_release_point) {
		wl_resource_post_error(sync->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
			"acquire and release points conflict");
		return false;
	}

	return true;
}

void
linux_drm_syncobj_surface_apply(struct weston_surface *surface,
				struct weston_surface_state *state)
{
	struct weston_drm_syncobj_timeline *acquire = state->drm_syncobj_acquire_timeline;
	struct weston_drm_syncobj_timeline *release = state->drm_syncobj_release_timeline;
	struct weston_drm_syncobj_release *pending_release;
	uint32_t temporary = 0;
	int sync_file_fd = -1;
	int ret;

	if (!acquire) {
		linux_drm_syncobj_state_fini(state);
		return;
	}

	ret = syncobj_create(acquire->manager->drm_fd, 0, &temporary);
	if (ret == 0)
		ret = syncobj_transfer(acquire->manager->drm_fd,
				       temporary, 0, acquire->handle,
				       state->drm_syncobj_acquire_point);
	if (ret == 0)
		ret = syncobj_export_sync_file(acquire->manager->drm_fd,
					  temporary, &sync_file_fd);
	if (temporary)
		syncobj_destroy(acquire->manager->drm_fd, temporary);
	if (ret == 0) {
		fd_update(&surface->acquire_fence_fd, sync_file_fd);
	} else {
		if (surface->buffer_ref.buffer->resource)
			weston_buffer_send_server_error(surface->buffer_ref.buffer,
				"Failed to export syncobj acquire fence");
		else
			weston_log("linux-drm-syncobj: acquire fence export failed: %s\n",
				   strerror(errno));
		linux_drm_syncobj_state_fini(state);
		return;
	}

	pending_release = zalloc(sizeof *pending_release);
	if (pending_release) {
		pending_release->timeline = timeline_ref(release);
		pending_release->point = state->drm_syncobj_release_point;
		pending_release->fence_fd = -1;
		wl_list_insert(surface->buffer_ref.buffer->drm_syncobj_release_list.prev,
			       &pending_release->link);
	} else {
		struct weston_drm_syncobj_surface *sync = surface->drm_syncobj_surface;
		release_point_signal(release, state->drm_syncobj_release_point);
		if (sync)
			wl_client_post_no_memory(wl_resource_get_client(sync->resource));
	}
	linux_drm_syncobj_state_fini(state);
}

WL_EXPORT bool
linux_drm_syncobj_buffer_release(struct weston_buffer *buffer, int fence_fd)
{
	struct weston_drm_syncobj_release *release, *tmp;
	bool success = true;

	if (fence_fd >= 0) {
		wl_list_for_each(release, &buffer->drm_syncobj_release_list, link) {
			int duplicate = fcntl(fence_fd, F_DUPFD_CLOEXEC, 0);

			if (duplicate < 0) {
				success = false;
				continue;
			}
			fd_update(&release->fence_fd, duplicate);
		}
		return success;
	}

	wl_list_for_each_safe(release, tmp, &buffer->drm_syncobj_release_list, link) {
		uint32_t temporary = 0;
		int ret;

		if (release->fence_fd >= 0) {
			ret = syncobj_create(release->timeline->manager->drm_fd,
					     0, &temporary);
			if (ret == 0)
				ret = syncobj_import_sync_file(
					release->timeline->manager->drm_fd,
					temporary, release->fence_fd);
			if (ret == 0)
				ret = syncobj_transfer(
					release->timeline->manager->drm_fd,
					release->timeline->handle, release->point,
					temporary, 0);
			if (temporary)
				syncobj_destroy(release->timeline->manager->drm_fd,
						temporary);
		} else {
			ret = syncobj_timeline_signal(release->timeline->manager->drm_fd,
					      release->timeline->handle,
					      release->point);
		}

		if (ret != 0) {
			weston_log("linux-drm-syncobj: release failed: %s\n",
				   strerror(errno));
			success = false;
		}
		fd_clear(&release->fence_fd);
		wl_list_remove(&release->link);
		timeline_unref(release->timeline);
		free(release);
	}

	return success;
}

void
linux_drm_syncobj_surface_destroy(struct weston_surface *surface)
{
	struct weston_drm_syncobj_surface *sync = surface->drm_syncobj_surface;

	if (!sync)
		return;
	sync->surface = NULL;
	surface->drm_syncobj_surface = NULL;
}
