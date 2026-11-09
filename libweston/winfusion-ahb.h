#ifndef WINFUSION_AHB_H
#define WINFUSION_AHB_H

#include <stdbool.h>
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
	/* 生产者实际分配出来的布局：线性，或 Qualcomm 的 UBWC。只用于向
	 * weston_buffer 如实汇报，采样本身由 EGLImage 交给驱动解释。 */
	uint64_t modifier;
	/*
	 * 生产侧声明的 fourcc 与实际分配出来的 AHardwareBuffer 分处两个命名体系，
	 * 一旦生产者按 B8G8R8A8 渲染（字节序 B,G,R,A）而 AHB 实际是 R8G8B8A8，
	 * 采样侧读到的通道就是反的。这个标记只表示「这个缓冲要被采样时交换红蓝」，
	 * 由导入时两个 fourcc 的对应关系决定，其它路径（同格式、Mali 的 RGBA）
	 * 一律为 false，不受影响。
	 */
	bool swap_red_blue;
};

struct winfusion_ahb_buffer *
winfusion_ahb_buffer_get(struct weston_compositor *compositor,
			 struct wl_resource *resource);

int
winfusion_ahb_setup(struct weston_compositor *compositor);

#endif /* WINFUSION_AHB_H */
