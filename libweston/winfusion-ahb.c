/*
 * Zero-copy client buffers backed by AHardwareBuffer.
 *
 * The Android-side producer (the Vulkan driver) allocates a real
 * gralloc-backed AHardwareBuffer and serializes its handle into a socketpair,
 * preceded by a layout header; the client relays the peer end of the socket.
 * This side recovers the handle, exposes the buffer as a wl_buffer, and the
 * GL renderer imports it as an EGLImage (EGL_ANDROID_image_native_buffer) so
 * compositing samples the very buffer the producer rendered into.
 */

#include "config.h"

#ifdef __ANDROID__

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <android/hardware_buffer.h>

#include <libweston/libweston.h>

#include "shared/weston-drm-fourcc.h"
#include "shared/weston-assert.h"
#include "shared/helpers.h"
#include "pixel-formats.h"
#include "libweston-internal.h"
#include "winfusion-buffer-v1-server-protocol.h"
#include "winfusion-ahb.h"

#define WINFUSION_AHB_SOCKET_MAGIC 0x57464148u
#define WINFUSION_AHB_BGRA_8888 5u

/* How long a producer may take to finish writing the header. */
#define WINFUSION_AHB_HEADER_TIMEOUT_MS 1000

/*
 * Qualcomm gralloc stores its layout flags in the integer area of the native
 * handle, right after the fds, and marks that area with this signature. The
 * signature identifies the vendor's metadata format, not a compression state:
 * it says "the word that follows is a Qualcomm layout word".
 *
 * The word itself is a bitfield. Bit 27 (0x08000000) is UBWC, the flag that
 * says the allocation is compressed and macro-tiled. When it is set, the
 * stride field describes a macrotile pitch rather than a row pitch, so this
 * file must not use it to check the allocation size; the flag is only carried
 * back as the modifier. Sampling is unaffected: the GL renderer imports the
 * buffer as an EGLImage and the driver derives the real layout from the
 * native handle.
 */
#define WINFUSION_QCOM_LAYOUT_MAGIC \
	((uint32_t)('g' << 24) | (uint32_t)('m' << 16) | \
	 (uint32_t)('s' << 8) | (uint32_t)'m')
#define WINFUSION_QCOM_LAYOUT_UBWC 0x08000000u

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

/*
 * Dual of write_full(): the producer may write the header in several chunks,
 * so never assume a single read returns all of it. A premature EOF (the peer
 * closed after writing less than requested) is an error.
 *
 * The wait is bounded because this runs on the compositor's own event loop,
 * in the context of servicing a client request: a peer that holds the socket
 * open and never finishes the header would otherwise stall every other client
 * for as long as it liked. Timing out leaves the socket to be closed and the
 * request to fail, which the producer sees as a normal import error.
 */
static bool
read_full(int fd, void *data, size_t size, int timeout_ms)
{
	uint8_t *p = data;

	while (size > 0) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t ret;
		int ready;

		ready = poll(&pfd, 1, timeout_ms);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (ready == 0)
			return false;

		ret = read(fd, p, size);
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
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_XBGR2101010:
		*ahb_format = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
		return true;
	default:
		return false;
	}
}

struct winfusion_ahb_state {
	struct weston_compositor *compositor;
};

/*
 * The inverse of winfusion_ahb_format_from_drm(): which DRM fourcc a given
 * AHardwareBuffer format's memory actually is.
 *
 * The two enums name the same four bytes from opposite ends. DRM names the
 * little-endian word, so ARGB8888 is 0xAARRGGBB and its bytes run B,G,R,A;
 * AHARDWAREBUFFER_ names the channel order of the bytes, so RGBA_8888 is
 * R,G,B,A and BGRA_8888 is B,G,R,A. A producer that picks the fourcc by word
 * name and then allocates with the look-alike enum therefore hands over a
 * buffer whose real layout is the other one -- the same pixels, described in
 * the other convention.
 *
 * The allocation is the truth: it is what the GPU wrote and what EGL imports.
 * Deriving the fourcc from it keeps everything downstream (pixel format,
 * swizzle) describing the memory that actually exists. Returns 0 for a format
 * this compositor cannot describe, which is the one case worth refusing.
 *
 * The recovered fourcc is deliberately the opaque form (XBGR*), because
 * AHARDWAREBUFFER_FORMAT_* has no separate "with alpha" spelling: variants of
 * one format are told apart by usage flags, not by the format value. A buffer
 * is therefore always described as opaque here.
 *
 * What that costs: pixel_format_is_opaque() keys off opaque_substitute, and
 * surface-state.c:469 feeds it straight into surface->is_opaque. So a producer
 * that declared an alpha form (DRM_FORMAT_ABGR8888 / ABGR2101010) and therefore
 * really did write meaningful alpha gets composited as a fully opaque surface --
 * its transparent pixels come out as whatever colour sits underneath the alpha.
 * The 8-bit wrap chain hits this as well (it declares ABGR8888 and allocates
 * R8G8B8A8); it has only gone unnoticed because wine's swapchains are opaque in
 * practice. Fixing it properly needs the alpha-ness carried end to end (either a
 * protocol field or a fourcc that keeps A instead of X), not a patch here.
 */
static uint32_t
winfusion_ahb_drm_from_ahb(uint32_t ahb_format)
{
	switch (ahb_format) {
	case AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM:
		return DRM_FORMAT_XBGR8888;
	case AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM:
		return DRM_FORMAT_XBGR8888;
	case WINFUSION_AHB_BGRA_8888:
		return DRM_FORMAT_ARGB8888;
	case AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM:
		return DRM_FORMAT_XBGR2101010;
	default:
		return 0;
	}
}

/*
 * The one place that decides, for a given DRM fourcc, how many bytes a pixel
 * takes. Stride conversion and the reported geometry both derive from here, so
 * neither can drift away from the format the client asked for.
 *
 * Whether the allocation is linear or compressed is not something this side
 * needs to know: the buffer is imported as an EGLImage and the driver works
 * out the layout from the native handle. The computed pitch here is only what
 * both ends of the socket header compare, and the modifier is only reported.
 */
static uint32_t
winfusion_ahb_bytes_per_pixel(uint32_t drm_format)
{
	switch (drm_format) {
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_XBGR2101010:
		return 4;
	default:
		return 0;
	}
}

static bool
winfusion_ahb_get_layout(AHardwareBuffer *ahb, uint32_t drm_format,
			 uint64_t *size, uint64_t *modifier, uint32_t *stride)
{
	const struct winfusion_native_handle *handle;
	struct stat statbuf;
	AHardwareBuffer_Desc desc;
	const uint32_t bpp = winfusion_ahb_bytes_per_pixel(drm_format);
	bool compressed = false;

	if (bpp == 0)
		return false;

	handle = AHardwareBuffer_getNativeHandle(ahb);
	if (!handle || handle->num_fds < 1)
		return false;

	/*
	 * The signature says which vendor's layout word follows. Only under this
	 * one does the UBWC bit mean what the mask says; reading another vendor's
	 * word through this test would call an unrelated flag "compressed".
	 *
	 * A compressed allocation is no longer refused: the buffer is handed to
	 * the GL renderer as an EGLImage, and the driver works out the real
	 * layout from the native handle itself, so nothing here needs to
	 * describe it. The flag is only reported back as the modifier so both
	 * sides of the socket header agree on what is being handed over.
	 */
	if (handle->num_ints >= 2 &&
	    (uint32_t)handle->data[handle->num_fds] == WINFUSION_QCOM_LAYOUT_MAGIC &&
	    ((uint32_t)handle->data[handle->num_fds + 1] &
	     WINFUSION_QCOM_LAYOUT_UBWC))
		compressed = true;

	if (fstat(handle->data[0], &statbuf) < 0 || statbuf.st_size <= 0)
		return false;

	AHardwareBuffer_describe(ahb, &desc);
	if (desc.stride == 0 || desc.height == 0 || desc.width == 0)
		return false;

	/*
	 * The stride field is a pitch in pixels, so the byte pitch is bpp times
	 * it. A linear allocation covers exactly height rows of that pitch, but
	 * most grallocs pad the last row (and some tile the whole buffer), so
	 * the allocation is normally a bit larger than height * pitch. Only a
	 * smaller allocation cannot hold the described image; anything at least
	 * that big is fine, because the buffer is handed to the GL renderer as
	 * an EGLImage and the driver interprets the real layout itself -- the
	 * pitch reported here is only what both sides compare in the socket
	 * header.
	 */
	if (!compressed &&
	    (uint64_t)desc.height * desc.stride * bpp > (uint64_t)statbuf.st_size)
		return false;

	*stride = desc.stride * bpp;
	*size = statbuf.st_size;
	*modifier = compressed ? DRM_FORMAT_MOD_QCOM_COMPRESSED
			      : DRM_FORMAT_MOD_LINEAR;
	return true;
}

/*
 * Probe one (AHardwareBuffer format, DRM fourcc) pair the way the import path
 * will consume it: allocate a 4x4 buffer and read its layout back.
 *
 * Each pair is one AHardwareBuffer format with the DRM format that maps to it;
 * probing two AHardwareBuffer formats against a single DRM format would test a
 * mapping no client can ever produce.
 */
static bool
winfusion_ahb_probe_format(uint32_t ahb_format, uint32_t drm_format)
{
	AHardwareBuffer_Desc desc = {
		.width = 4,
		.height = 4,
		.layers = 1,
		.format = ahb_format,
		.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
			 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT,
	};
	AHardwareBuffer *ahb = NULL;
	uint64_t size = 0, modifier = 0;
	uint32_t stride = 0;
	bool supported;

	if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb)
		return false;

	supported = winfusion_ahb_get_layout(ahb, drm_format, &size, &modifier,
					     &stride);
	AHardwareBuffer_release(ahb);
	return supported;
}

static bool
winfusion_ahb_supported(void)
{
	/*
	 * Only the 8-bit pairs gate the protocol: they are what every client
	 * that exists today presents, so if any of them is missing the
	 * zero-copy path must not be advertised at all.
	 */
	static const struct {
		uint32_t ahb_format;
		uint32_t drm_format;
	} required[] = {
		{ AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, DRM_FORMAT_ABGR8888 },
		{ WINFUSION_AHB_BGRA_8888, DRM_FORMAT_ARGB8888 },
	};

	for (unsigned int i = 0; i < ARRAY_LENGTH(required); i++) {
		if (!winfusion_ahb_probe_format(required[i].ahb_format,
						required[i].drm_format))
			return false;
	}

	/*
	 * 10-bit is additive: it is only ever requested by a client that asks
	 * for such a swapchain, so a device that cannot allocate it must keep
	 * the 8-bit zero-copy path it already had. Probe it for the log, never
	 * for the gate.
	 *
	 * Note that nothing on this stack produces a 10-bit buffer yet, so the
	 * import cases above are reachable only by a client that is itself
	 * extended: bionic-vulkan-wrapper's wsi_winfusion advertises exactly one
	 * surface format (VK_FORMAT_R8G8B8A8_UNORM) and rejects every other
	 * imageFormat in create_swapchain, and mesa-bionic's winfusion AHB path
	 * has the same 8-bit-only whitelist (wsi_wl_ahb_format_supported). The
	 * line below is therefore the only thing this probe currently drives:
	 * it says whether the *device* could allocate such a buffer, which is a
	 * precondition for extending those two producers, nothing more.
	 *
	 * Also worth knowing before extending them: the compositor's own output
	 * side is 8-bit only (winfusion_pixel_formats[] in backend-winfusion),
	 * so a client's 10-bit content would still be reduced to 8-bit when the
	 * output is composited for the Android surface.
	 */
	if (!winfusion_ahb_probe_format(AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM,
					DRM_FORMAT_ABGR2101010))
		weston_log("winfusion-ahb: R10G10B10A2 cannot be allocated here, "
			   "10-bit swapchains stay on the fallback path\n");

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
	uint32_t actual_format;
	uint64_t modifier;
	uint64_t allocation_size;
	uint32_t stride;
	/* One line for the whole session: a producer that does this does it on
	 * every frame, and nothing about it needs reporting twice. */
	static bool warned_format_mismatch;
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

	if (!read_full(socket_fd, &header, sizeof header,
		       WINFUSION_AHB_HEADER_TIMEOUT_MS)) {
		wl_resource_post_error(resource, 0,
			"failed to read AHardwareBuffer socket header");
		goto out_close;
	}

	if (header.magic != WINFUSION_AHB_SOCKET_MAGIC || header.version != 1 ||
	    header.stride == 0 || header.size == 0) {
		wl_resource_post_error(resource, 0,
			"bad AHardwareBuffer socket header: magic 0x%x version %u "
			"modifier 0x%"PRIx64,
			header.magic, header.version, header.modifier);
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

	/*
	 * The header is the producer's claim, so it is checked against itself
	 * before anything is allocated from it: a claim whose pitch cannot hold
	 * one row of the declared width, or whose size cannot hold the declared
	 * rows, is refused rather than trusted to describe an import.
	 */
	{
		const uint32_t bpp = winfusion_ahb_bytes_per_pixel(format);
		const uint64_t row_bytes = (uint64_t)width * bpp;

		if (bpp == 0 || header.stride < row_bytes ||
		    header.size < (uint64_t)height * header.stride) {
			wl_resource_post_error(resource, 0,
				"inconsistent AHardwareBuffer header: %ux%u "
				"stride %u size %"PRIu64,
				width, height, header.stride, header.size);
			goto out_close;
		}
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

	/*
	 * The allocation's own format is the truth, not the fourcc the producer
	 * declared next to it: the fourcc only says what the producer meant, and
	 * the two enums name the same four bytes from opposite ends (DRM names
	 * the little-endian word, AHARDWAREBUFFER_ names the channel byte order).
	 * Deriving the fourcc from the buffer is what makes the buffer below
	 * describe what the GPU actually wrote and what EGL will import.
	 */
	actual_format = winfusion_ahb_drm_from_ahb(desc.format);
	if (actual_format == 0) {
		wl_resource_post_error(resource, 0,
			"unsupported AHardwareBuffer format %u", desc.format);
		goto out_release;
	}

	if (desc.format != ahb_format && !warned_format_mismatch) {
		warned_format_mismatch = true;
		weston_log("winfusion-ahb: producer declared DRM format 0x%x "
			   "but allocated AHardwareBuffer format %u; importing it "
			   "as 0x%x\n", format, desc.format, actual_format);
	}

	if (!winfusion_ahb_get_layout(buffer->ahb, actual_format, &allocation_size,
				       &modifier, &stride)) {
		wl_resource_post_error(resource, 0,
			"failed to inspect imported AHardwareBuffer layout");
		goto out_release;
	}

	buffer->width = desc.width;
	buffer->height = desc.height;
	buffer->stride = stride;
	buffer->format = actual_format;
	buffer->modifier = modifier;

	/*
	 * 两个 fourcc 只有红蓝相反时才算「生产者与分配不一致」：声明 ARGB8888
	 * （小端字节 B,G,R,A）而实际是 RGBA 分配，或者反过来。这种缓冲采样时
	 * 通道 0 拿到的是蓝、通道 2 拿到的是红，必须交换回来；同格式（含 Mali
	 * 上生产者本来就用 R8G8B8A8 的情形）不交换。
	 */
	buffer->swap_red_blue =
		(format == DRM_FORMAT_ARGB8888 &&
		 actual_format == DRM_FORMAT_ABGR8888) ||
		(format == DRM_FORMAT_ABGR8888 &&
		 actual_format == DRM_FORMAT_ARGB8888);

	if (buffer->width != width || buffer->height != height) {
		wl_resource_post_error(resource, 0,
			"buffer geometry mismatch: client asked %dx%d, "
			"buffer is %dx%d",
			width, height, buffer->width, buffer->height);
		goto out_release;
	}

	/*
	 * What the header claimed and what the recovered handle turns out to be
	 * must agree on the geometry: a mismatch there means the producer
	 * described one allocation and sent another, and sampling it would read
	 * rows at the wrong offset for the rest of the buffer's life. The format
	 * enum is deliberately not part of this test -- a producer that picked
	 * the fourcc by word order and allocated by byte order is describing the
	 * same pixels in the other convention, which is not a reason to drop the
	 * client's connection.
	 */
	if (header.stride != buffer->stride ||
	    header.size != allocation_size || header.modifier != modifier) {
		wl_resource_post_error(resource, 0,
			"buffer layout mismatch: true stride %u size %"PRIu64
			" modifier 0x%"PRIx64", header stride %u size %"PRIu64
			" modifier 0x%"PRIx64,
			buffer->stride, allocation_size, modifier,
			header.stride, header.size, header.modifier);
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
			      &zwp_winfusion_buffer_v1_interface, 1,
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
