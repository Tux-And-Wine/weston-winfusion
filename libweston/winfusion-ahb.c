/*
 * Zero-copy client buffers backed by AHardwareBuffer.
 *
 * The compositor allocates a real gralloc-backed AHardwareBuffer, writes its
 * handle into the socket supplied by the client, and exposes it as a wl_buffer;
 * the GL renderer imports it as an EGLImage (EGL_ANDROID_image_native_buffer)
 * so compositing samples the very buffer the client rendered into.
 */

#include "config.h"

#ifdef __ANDROID__

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <android/hardware_buffer.h>

#include <libweston/libweston.h>

#include "shared/weston-drm-fourcc.h"
#include "shared/weston-assert.h"
#include "pixel-formats.h"
#include "libweston-internal.h"
#include "winfusion-buffer-v1-server-protocol.h"
#include "winfusion-ahb.h"

#define WINFUSION_AHB_SOCKET_MAGIC 0x57464148u
#define WINFUSION_AHB_BGRA_8888 5u
#define WINFUSION_AHB_QCOM_COMPRESSED ((UINT64_C(0x05) << 56) | UINT64_C(1))

struct winfusion_native_handle {
	int version;
	int num_fds;
	int num_ints;
	int data[];
};

extern const struct winfusion_native_handle *
AHardwareBuffer_getNativeHandle(const AHardwareBuffer *buffer);

struct winfusion_ahb_socket_header {
	uint32_t magic;
	uint32_t version;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t stride;
	uint64_t size;
	uint64_t modifier;
};

static bool
write_full(int fd, const void *data, size_t size)
{
	const uint8_t *p = data;

	while (size > 0) {
		ssize_t ret = write(fd, p, size);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		p += ret;
		size -= ret;
	}

	return true;
}

/*
 * Dual of write_full(): the producer may write the header in several chunks,
 * so never assume a single read returns all of it. A premature EOF (the peer
 * closed after writing less than requested) is an error.
 */
static bool
read_full(int fd, void *data, size_t size)
{
	uint8_t *p = data;

	while (size > 0) {
		ssize_t ret = read(fd, p, size);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (ret == 0)
			return false;
		p += ret;
		size -= ret;
	}

	return true;
}

/* Single owner of the DRM fourcc <-> AHardwareBuffer format mapping, shared by
 * the allocate and the import direction. */
static bool
winfusion_ahb_format_from_drm(uint32_t drm_format, uint32_t *ahb_format)
{
	switch (drm_format) {
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XBGR8888:
		*ahb_format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
		return true;
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		*ahb_format = WINFUSION_AHB_BGRA_8888;
		return true;
	default:
		return false;
	}
}

struct winfusion_ahb_state {
	struct weston_compositor *compositor;
};

static bool
winfusion_ahb_get_layout(AHardwareBuffer *ahb, uint64_t *size,
			 uint64_t *modifier)
{
	const struct winfusion_native_handle *handle;
	struct stat statbuf;
	const uint32_t qcom_magic =
		('g' << 24) | ('m' << 16) | ('s' << 8) | 'm';

	handle = AHardwareBuffer_getNativeHandle(ahb);
	if (!handle || handle->num_fds < 1 || handle->num_ints < 2)
		return false;

	if ((uint32_t)handle->data[handle->num_fds] != qcom_magic)
		return false;

	if (fstat(handle->data[0], &statbuf) < 0 || statbuf.st_size <= 0)
		return false;

	*size = statbuf.st_size;
	*modifier = handle->data[handle->num_fds + 1] & 0x08000000 ?
		WINFUSION_AHB_QCOM_COMPRESSED : DRM_FORMAT_MOD_LINEAR;
	return true;
}

static bool
winfusion_ahb_supported(void)
{
	const uint32_t formats[] = {
		AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		WINFUSION_AHB_BGRA_8888,
	};

	for (unsigned int i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
		AHardwareBuffer_Desc desc = {
			.width = 4,
			.height = 4,
			.layers = 1,
			.format = formats[i],
			.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
				 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT,
		};
		AHardwareBuffer *ahb = NULL;
		uint64_t size, modifier;

		if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb)
			return false;

		bool supported = winfusion_ahb_get_layout(ahb, &size, &modifier);
		AHardwareBuffer_release(ahb);
		if (!supported)
			return false;
	}

	return true;
}

static void
winfusion_ahb_buffer_destroy(struct winfusion_ahb_buffer *buffer)
{
	if (buffer->ahb)
		AHardwareBuffer_release(buffer->ahb);
	free(buffer);
}

static void
destroy_winfusion_ahb_wl_buffer(struct wl_resource *resource)
{
	struct winfusion_ahb_buffer *buffer;

	buffer = wl_resource_get_user_data(resource);
	weston_assert_ptr_not_null(buffer->compositor, buffer);

	winfusion_ahb_buffer_destroy(buffer);
}

static void
winfusion_ahb_wl_buffer_destroy(struct wl_client *client,
				struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface winfusion_ahb_buffer_implementation = {
	winfusion_ahb_wl_buffer_destroy
};

static void
winfusion_ahb_create_buffer(struct wl_client *client,
			    struct wl_resource *resource,
			    uint32_t buffer_id,
			    int32_t width,
			    int32_t height,
			    uint32_t format,
			    int32_t socket_fd)
{
	struct winfusion_ahb_state *state =
		wl_resource_get_user_data(resource);
	struct winfusion_ahb_buffer *buffer;
	AHardwareBuffer_Desc desc = { 0 };
	struct winfusion_ahb_socket_header header;
	uint32_t ahb_format;
	uint64_t modifier;
	uint64_t allocation_size;
	int ret;

	if (width < 1 || height < 1) {
		wl_resource_post_error(resource, 0,
			"invalid width %d or height %d", width, height);
		goto out_close;
	}

	buffer = zalloc(sizeof *buffer);
	if (!buffer) {
		wl_resource_post_no_memory(resource);
		goto out_close;
	}

	buffer->compositor = state->compositor;

	if (!winfusion_ahb_format_from_drm(format, &ahb_format)) {
		wl_resource_post_error(resource, 0,
			"unsupported DRM format 0x%x", format);
		free(buffer);
		goto out_close;
	}

	desc.width = width;
	desc.height = height;
	desc.layers = 1;
	desc.format = ahb_format;
	desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
		     AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;

	ret = AHardwareBuffer_allocate(&desc, &buffer->ahb);
	if (ret != 0 || !buffer->ahb) {
		wl_resource_post_no_memory(resource);
		free(buffer);
		goto out_close;
	}

	AHardwareBuffer_describe(buffer->ahb, &desc);
	if (!winfusion_ahb_get_layout(buffer->ahb, &allocation_size,
				       &modifier)) {
		wl_resource_post_error(resource, 0,
			"failed to inspect AHardwareBuffer layout");
		goto out_release;
	}

	buffer->width = desc.width;
	buffer->height = desc.height;
	buffer->stride = desc.stride * 4;
	buffer->format = format;

	if (buffer->width != width || buffer->height != height ||
	    buffer->format != format) {
		wl_resource_post_error(resource, 0,
			"buffer geometry mismatch: client asked %dx%d, "
			"buffer is %dx%d",
			width, height, buffer->width, buffer->height);
		goto out_release;
	}

	header = (struct winfusion_ahb_socket_header) {
		.magic = WINFUSION_AHB_SOCKET_MAGIC,
		.version = 2,
		.width = buffer->width,
		.height = buffer->height,
		.format = buffer->format,
		.stride = buffer->stride,
		.size = allocation_size,
		.modifier = modifier,
	};

	if (!write_full(socket_fd, &header, sizeof header) ||
	    AHardwareBuffer_sendHandleToUnixSocket(buffer->ahb, socket_fd) != 0) {
		wl_resource_post_error(resource, 0,
			"failed to export AHardwareBuffer");
		goto out_release;
	}

	buffer->buffer_resource = wl_resource_create(client,
						     &wl_buffer_interface,
						     1, buffer_id);
	if (!buffer->buffer_resource) {
		wl_resource_post_no_memory(resource);
		goto out_release;
	}

	wl_resource_set_implementation(buffer->buffer_resource,
				       &winfusion_ahb_buffer_implementation,
				       buffer,
				       destroy_winfusion_ahb_wl_buffer);

	close(socket_fd);
	return;

out_release:
	winfusion_ahb_buffer_destroy(buffer);
out_close:
	close(socket_fd);
}

/*
 * The request travels client to compositor, but the client is not the writer of
 * socket_fd: an Android-side producer allocated the buffer, wrote the header
 * plus the serialized handle into a socketpair, and the client only relays the
 * peer end. Nothing here may assume the client understands the payload.
 */
static void
winfusion_ahb_import_buffer(struct wl_client *client,
			    struct wl_resource *resource,
			    uint32_t buffer_id,
			    int32_t width,
			    int32_t height,
			    uint32_t format,
			    int32_t socket_fd)
{
	struct winfusion_ahb_state *state =
		wl_resource_get_user_data(resource);
	struct winfusion_ahb_buffer *buffer;
	AHardwareBuffer_Desc desc = { 0 };
	struct winfusion_ahb_socket_header header;
	uint32_t ahb_format;
	uint64_t modifier;
	uint64_t allocation_size;
	int ret;

	if (width < 1 || height < 1) {
		wl_resource_post_error(resource, 0,
			"invalid width %d or height %d", width, height);
		goto out_close;
	}

	if (!winfusion_ahb_format_from_drm(format, &ahb_format)) {
		wl_resource_post_error(resource, 0,
			"unsupported DRM format 0x%x", format);
		goto out_close;
	}

	if (!read_full(socket_fd, &header, sizeof header)) {
		wl_resource_post_error(resource, 0,
			"failed to read AHardwareBuffer socket header");
		goto out_close;
	}

	if (header.magic != WINFUSION_AHB_SOCKET_MAGIC || header.version != 2 ||
	    header.stride == 0 || header.size == 0 ||
	    (header.modifier != DRM_FORMAT_MOD_LINEAR &&
	     header.modifier != WINFUSION_AHB_QCOM_COMPRESSED)) {
		wl_resource_post_error(resource, 0,
			"bad AHardwareBuffer socket header: magic 0x%x version %u",
			header.magic, header.version);
		goto out_close;
	}

	if (header.width != (uint32_t)width ||
	    header.height != (uint32_t)height ||
	    header.format != format) {
		wl_resource_post_error(resource, 0,
			"header mismatch: request %dx%d format 0x%x, "
			"header %ux%u format 0x%x",
			width, height, format,
			header.width, header.height, header.format);
		goto out_close;
	}

	buffer = zalloc(sizeof *buffer);
	if (!buffer) {
		wl_resource_post_no_memory(resource);
		goto out_close;
	}

	buffer->compositor = state->compositor;

	ret = AHardwareBuffer_recvHandleFromUnixSocket(socket_fd, &buffer->ahb);
	if (ret != 0 || !buffer->ahb) {
		wl_resource_post_error(resource, 0,
			"failed to receive AHardwareBuffer handle: %d", ret);
		free(buffer);
		goto out_close;
	}

	AHardwareBuffer_describe(buffer->ahb, &desc);
	if (!winfusion_ahb_get_layout(buffer->ahb, &allocation_size,
				       &modifier)) {
		wl_resource_post_error(resource, 0,
			"failed to inspect imported AHardwareBuffer layout");
		goto out_release;
	}

	buffer->width = desc.width;
	buffer->height = desc.height;
	buffer->stride = desc.stride * 4;
	buffer->format = format;

	if (buffer->width != width || buffer->height != height) {
		wl_resource_post_error(resource, 0,
			"buffer geometry mismatch: client asked %dx%d, "
			"buffer is %dx%d",
			width, height, buffer->width, buffer->height);
		goto out_release;
	}

	if (desc.format != ahb_format || header.stride != buffer->stride ||
	    header.size != allocation_size || header.modifier != modifier) {
		wl_resource_post_error(resource, 0,
			"buffer layout mismatch: format %u stride %u size %"PRIu64
			" modifier 0x%"PRIx64,
			desc.format, buffer->stride, allocation_size, modifier);
		goto out_release;
	}

	buffer->buffer_resource = wl_resource_create(client,
						     &wl_buffer_interface,
						     1, buffer_id);
	if (!buffer->buffer_resource) {
		wl_resource_post_no_memory(resource);
		goto out_release;
	}

	wl_resource_set_implementation(buffer->buffer_resource,
				       &winfusion_ahb_buffer_implementation,
				       buffer,
				       destroy_winfusion_ahb_wl_buffer);

	close(socket_fd);
	return;

out_release:
	winfusion_ahb_buffer_destroy(buffer);
out_close:
	close(socket_fd);
}

static const struct zwp_winfusion_buffer_v1_interface
winfusion_buffer_implementation = {
	winfusion_ahb_create_buffer,
	winfusion_ahb_import_buffer,
};

static void
bind_winfusion_buffer(struct wl_client *client,
		      void *data, uint32_t version, uint32_t id)
{
	struct winfusion_ahb_state *state = data;
	struct wl_resource *resource;

	resource = wl_resource_create(client, &zwp_winfusion_buffer_v1_interface,
				      version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(resource,
				       &winfusion_buffer_implementation,
				       state, NULL);
}

WL_EXPORT struct winfusion_ahb_buffer *
winfusion_ahb_buffer_get(struct weston_compositor *compositor,
			 struct wl_resource *resource)
{
	struct winfusion_ahb_buffer *buffer;

	if (!resource)
		return NULL;

	if (!wl_resource_instance_of(resource, &wl_buffer_interface,
				     &winfusion_ahb_buffer_implementation))
		return NULL;

	buffer = wl_resource_get_user_data(resource);
	weston_assert_ptr_not_null(compositor, buffer);
	weston_assert_ptr_eq(compositor, buffer->buffer_resource, resource);

	return buffer;
}

WL_EXPORT int
winfusion_ahb_setup(struct weston_compositor *compositor)
{
	struct winfusion_ahb_state *state;

	if (!winfusion_ahb_supported()) {
		weston_log("winfusion: private AHardwareBuffer protocol unavailable\n");
		return 0;
	}

	state = zalloc(sizeof *state);
	if (!state)
		return -1;

	state->compositor = compositor;

	if (!wl_global_create(compositor->wl_display,
			      &zwp_winfusion_buffer_v1_interface, 2,
			      state, bind_winfusion_buffer)) {
		free(state);
		return -1;
	}

	return 0;
}

#else /* !__ANDROID__ */

#include <libweston/libweston.h>
#include "winfusion-ahb.h"

WL_EXPORT struct winfusion_ahb_buffer *
winfusion_ahb_buffer_get(struct weston_compositor *compositor,
			 struct wl_resource *resource)
{
	return NULL;
}

WL_EXPORT int
winfusion_ahb_setup(struct weston_compositor *compositor)
{
	return -1;
}

#endif /* __ANDROID__ */
