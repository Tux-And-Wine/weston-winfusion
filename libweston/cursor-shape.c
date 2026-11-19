/*
 * wp_cursor_shape_manager_v1 的服务端实现：标准光标改由合成器按 Xcursor
 * 主题画。
 *
 * 光标图形本来一律由客户端给（wl_pointer.set_cursor 传一张 wl_surface），
 * 合成器只负责摆位置。容器里的 wine 走的正是这条路，把 Windows 的 HCURSOR
 * 位图直接贴上来，所以 XCURSOR_THEME / XCURSOR_SIZE 这类变量一直没有意义。
 *
 * 这个文件补上另一半：宣出 cursor-shape 协议后，客户端遇到标准光标（箭头、
 * 工字、手型这些）只说"要哪种形状"，图由这里按主题画；程序自己画的光标依旧
 * 走位图那条老路，不受影响。
 *
 * 主题读不出来时不宣 global（缓冲内存都不够这种极端情况）：宣了却画不出来，
 * 客户端会停发标准光标的位图，结果是连光标都没有，比现在还糟。
 *
 * 主题与尺寸取环境变量 XCURSOR_THEME（缺省 default）、XCURSOR_SIZE（缺省 32，
 * 再按输出缩放放大）与 XCURSOR_PATH（缺省用 xcursor 自带的那几条路径）。
 *
 * rootfs 里没装图标主题时回落到内置那套小图（cursor-data.h，箭头只有
 * 10x16），所以这个 global 一定能宣出来；要换外观就往 rootfs 的
 * /usr/share/icons 里放一套主题，或者用 XCURSOR_THEME 指过去。
 */

#include "config.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <libweston/libweston.h>
#include "shared/helpers.h"
#include "shared/xalloc.h"
#include "xcursor.h"
/* 没装主题时的兜底图形，与 libwayland-cursor 用的是同一份 */
#include "cursor-data.h"

#include "cursor-shape-v1-server-protocol.h"

#define CURSOR_SHAPE_COUNT (WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE + 1)
#define CURSOR_NAME_CANDIDATES 3
#define CURSOR_SHAPE_VERSION 2

/* 主题里的一只光标。
 *
 * Xcursor 的"动画"就是同一个 nominal size 下的若干张图（每张自带 delay），
 * 所以这里按帧存，不再只留第一张；单帧的仍然按静态用。 */
struct theme_frame {
	uint32_t *pixels;
	int width;
	int height;
	int32_t hotspot_x;
	int32_t hotspot_y;
	/* 这一帧停留多少毫秒；0 表示主题没写 */
	int delay;
};

struct theme_cursor {
	char *name;
	struct theme_frame *frames;
	unsigned int frame_count;
	/* 一轮的总时长；0 表示不播动画（单帧，或所有帧的 delay 都是 0） */
	unsigned int duration;
};

static struct {
	/* 这份缓存是按 size 挑出来的，尺寸变了要整份重载 */
	int size;
	bool loaded;
	/* 内置兜底没有多尺寸可选，尺寸变了也不用重载 */
	bool builtin;
	/* 加载时用的主题名。XCURSOR_THEME 可能在合成器创建之后才 setenv
	 * （app 侧设置容器环境变量那一步），名字变了必须整份重载，否则会
	 * 一直用创建时那份——那通常是读不到主题时的内置兜底。 */
	char *name;
	struct theme_cursor *cursors;
	size_t count;
} theme;

static struct wl_listener compositor_destroy_listener;
static struct wl_listener seat_created_listener;
static bool seat_listener_added;
static bool cursor_shape_enabled;

/* 当前活着的 device，只为了让 compositor 销毁时能把它们挂着的动画定时器
 * 一并摘掉。定时器属于 compositor 的 event loop，而 device 由客户端的
 * wl_resource 管生命周期，两头收尾的时机对不上。
 * 链表在 weston_compositor_enable_cursor_shape() 里初始化：每轮 compositor
 * 都从空表开始，上一轮的 device 在 destroy 阶段已经全部收掉了。 */
static struct wl_list device_list;

static const char *
theme_name(void)
{
	const char *name = getenv("XCURSOR_THEME");

	return (name && name[0]) ? name : "default";
}

static int
theme_target_size(int scale)
{
	const char *env = getenv("XCURSOR_SIZE");
	int size = 32;

	if (env && env[0]) {
		int parsed = atoi(env);

		if (parsed > 0)
			size = parsed;
	}

	if (scale > 1)
		size *= scale;

	/* 太小看不见、太大糊成一片，两头都夹一下 */
	return size < 8 ? 8 : (size > 256 ? 256 : size);
}

static void
theme_unload(void)
{
	size_t i;

	for (i = 0; i < theme.count; i++) {
		struct theme_cursor *cursor = &theme.cursors[i];
		unsigned int f;

		for (f = 0; f < cursor->frame_count; f++)
			free(cursor->frames[f].pixels);
		free(cursor->frames);
		free(cursor->name);
	}

	free(theme.cursors);
	theme.cursors = NULL;
	free(theme.name);
	theme.name = NULL;
	theme.count = 0;
	theme.size = 0;
	theme.loaded = false;
	theme.builtin = false;
}

static struct theme_cursor *
theme_find(const char *name)
{
	size_t i;

	if (!name)
		return NULL;

	for (i = 0; i < theme.count; i++) {
		if (strcmp(theme.cursors[i].name, name) == 0)
			return &theme.cursors[i];
	}

	return NULL;
}

/* 双线性取一个像素。源图是预乘 ARGB（Xcursor 与内置素材都是这个约定），
 * 所以四个通道直接线性插值就是对的，透明边缘不会渗出黑边。坐标是像素中心
 * 坐标系，可以落在像素之间，调用方负责夹到 [0, 尺寸-1]。 */
static uint32_t
sample_bilinear(const uint32_t *src, int width, int height,
		double fx, double fy)
{
	int x0, y0, x1, y1;
	double tx, ty;
	double w00, w01, w10, w11;
	uint32_t p00, p01, p10, p11;
	double a, r, g, b;

	if (fx < 0.0)
		fx = 0.0;
	if (fy < 0.0)
		fy = 0.0;
	if (fx > width - 1)
		fx = width - 1;
	if (fy > height - 1)
		fy = height - 1;

	x0 = (int) fx;
	y0 = (int) fy;
	x1 = (x0 + 1 < width) ? x0 + 1 : x0;
	y1 = (y0 + 1 < height) ? y0 + 1 : y0;
	tx = fx - x0;
	ty = fy - y0;

	p00 = src[(size_t) y0 * width + x0];
	p01 = src[(size_t) y0 * width + x1];
	p10 = src[(size_t) y1 * width + x0];
	p11 = src[(size_t) y1 * width + x1];

	w00 = (1.0 - tx) * (1.0 - ty);
	w01 = tx * (1.0 - ty);
	w10 = (1.0 - tx) * ty;
	w11 = tx * ty;

	a = ((p00 >> 24) & 0xff) * w00 + ((p01 >> 24) & 0xff) * w01 +
	    ((p10 >> 24) & 0xff) * w10 + ((p11 >> 24) & 0xff) * w11;
	r = ((p00 >> 16) & 0xff) * w00 + ((p01 >> 16) & 0xff) * w01 +
	    ((p10 >> 16) & 0xff) * w10 + ((p11 >> 16) & 0xff) * w11;
	g = ((p00 >> 8) & 0xff) * w00 + ((p01 >> 8) & 0xff) * w01 +
	    ((p10 >> 8) & 0xff) * w10 + ((p11 >> 8) & 0xff) * w11;
	b = (p00 & 0xff) * w00 + (p01 & 0xff) * w01 +
	    (p10 & 0xff) * w10 + (p11 & 0xff) * w11;

	return ((uint32_t) (a + 0.5) << 24) | ((uint32_t) (r + 0.5) << 16) |
	       ((uint32_t) (g + 0.5) << 8) | (uint32_t) (b + 0.5);
}

/* 把一帧重采样到目标尺寸。
 *
 * 必须能任意缩放，不能只做整数倍放大：很多主题（尤其 Windows .ani 转出来的
 * 那类）只带一档尺寸，比如 64。xcursor 只能从现有几档里挑最接近的一档，
 * 挑完还是 64 —— XCURSOR_SIZE 设成 32 也毫无变化。所以这里按目标尺寸自己
 * 重采样一遍。
 *
 * 两条约束决定观感，缺一条都能一眼看出来：
 *
 * 1. 等比。素材不是方的 —— 内置那份箭头是 10x16（libwayland-cursor 的 SuSE
 *    图形），主题里的 xterm 9x16、hand1 13x16 同理。按 dst_width x dst_height
 *    硬拉会把箭头压扁：32x32 时横向 3.2 倍、纵向 2 倍，看上去就是"被拉伸
 *    变形"。所以只取一个统一系数（能完整塞进目标框的最大等比），输出尺寸由
 *    源图比例决定，热点跟着同一个系数走。
 * 2. 双线性。原来取最近邻，放大时边缘是硬台阶（锯齿）。光标正好是放大器
 *    下面最显眼的东西，那一圈台阶挡不住。
 */
static bool
theme_frame_fill(struct theme_frame *frame, const uint32_t *src,
		 int width, int height, int32_t hotspot_x, int32_t hotspot_y,
		 int delay, int dst_width, int dst_height)
{
	double scale;
	int out_width, out_height;
	int x, y;

	if (!src || width <= 0 || height <= 0 ||
	    dst_width <= 0 || dst_height <= 0)
		return false;

	scale = (double) dst_width / width;
	if ((double) dst_height / height < scale)
		scale = (double) dst_height / height;

	out_width = (int) (width * scale + 0.5);
	out_height = (int) (height * scale + 0.5);
	if (out_width < 1)
		out_width = 1;
	if (out_height < 1)
		out_height = 1;

	frame->pixels = malloc((size_t) out_width * out_height *
			       sizeof(*frame->pixels));
	if (!frame->pixels)
		return false;

	/* 采样点取目标像素中心：整体放大不会偏半个像素，箭头尖和热点仍然对齐。 */
	for (y = 0; y < out_height; y++) {
		double sy = ((y + 0.5) * height / out_height) - 0.5;

		for (x = 0; x < out_width; x++) {
			double sx = ((x + 0.5) * width / out_width) - 0.5;

			frame->pixels[(size_t) y * out_width + x] =
				sample_bilinear(src, width, height, sx, sy);
		}
	}

	frame->width = out_width;
	frame->height = out_height;
	frame->hotspot_x = (int32_t) (hotspot_x * (double) out_width / width + 0.5);
	frame->hotspot_y = (int32_t) (hotspot_y * (double) out_height / height + 0.5);
	/* 热点必须落在图内：越界的话 surface 摆位会把整个光标推出指针位置，
	 * 表现出来是"点击点偏了一块"。 */
	if (frame->hotspot_x >= out_width)
		frame->hotspot_x = out_width - 1;
	if (frame->hotspot_y >= out_height)
		frame->hotspot_y = out_height - 1;
	if (frame->hotspot_x < 0)
		frame->hotspot_x = 0;
	if (frame->hotspot_y < 0)
		frame->hotspot_y = 0;
	frame->delay = delay;
	return true;
}

static void
theme_frames_free(struct theme_frame *frames, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		free(frames[i].pixels);
	free(frames);
}

/* 把一组帧挂到主题表上。frames 的所有权转到这里，失败时自己收掉。 */
static void
theme_install(const char *name, struct theme_frame *frames,
	      unsigned int frame_count, unsigned int duration)
{
	struct theme_cursor *grown;
	struct theme_cursor *cursor;

	grown = realloc(theme.cursors,
			(theme.count + 1) * sizeof(*theme.cursors));
	if (!grown) {
		theme_frames_free(frames, frame_count);
		return;
	}

	theme.cursors = grown;
	cursor = &theme.cursors[theme.count];

	cursor->name = strdup(name);
	if (!cursor->name) {
		theme_frames_free(frames, frame_count);
		return;
	}

	cursor->frames = frames;
	cursor->frame_count = frame_count;
	cursor->duration = duration;
	theme.count++;
}

/* xcursor 回调过来的是**同一只光标、同一档尺寸的全部帧**（xcursor.c 先按
 * best_size 过滤，nimage 就是帧数），所以这里逐张收成一帧，顺序原样保留 ——
 * 动画帧序号就是这个顺序。 */
static void
theme_load_callback(struct xcursor_images *images, void *data)
{
	struct theme_frame *frames;
	unsigned int count = 0;
	unsigned int duration = 0;
	int i;

	if (!images)
		return;

	if (!images->name || images->nimage <= 0 || theme_find(images->name))
		goto out;

	frames = xcalloc(images->nimage, sizeof(*frames));

	for (i = 0; i < images->nimage; i++) {
		struct xcursor_image *image = images->images[i];

		if (!image || !image->pixels || image->width == 0 ||
		    image->height == 0)
			continue;

		if (!theme_frame_fill(&frames[count], image->pixels,
				      image->width, image->height,
				      image->xhot, image->yhot,
				      image->delay,
				      theme.size, theme.size))
			continue;

		if (frames[count].delay > 0)
			duration += frames[count].delay;
		count++;
	}

	if (count == 0) {
		free(frames);
		goto out;
	}

	/* 单帧、或者主题一帧延时都没写：当静态图，别让定时器空转 */
	if (count == 1 || duration == 0)
		duration = 0;

	/* 有些主题（Windows 的 .ani 转过来的那类）给每只光标都凑满帧数，
	 * 只有真该动的那几只有区别，箭头的 9 帧其实是同一张图。这种按静态处理，
	 * 否则每秒十来次重建光标 surface，白烧电。 */
	if (duration > 0) {
		unsigned int f;

		for (f = 1; f < count; f++) {
			if (frames[f].width != frames[0].width ||
			    frames[f].height != frames[0].height ||
			    memcmp(frames[f].pixels, frames[0].pixels,
				   (size_t) frames[0].width *
				   frames[0].height * sizeof(*frames[0].pixels)) != 0)
				break;
		}
		if (f == count)
			duration = 0;
	}

	theme_install(images->name, frames, count, duration);

out:
	xcursor_images_destroy(images);
}

/* 主题读不出来时的兜底：libwayland-cursor 里那份 SuSE 1999 的图形。
 *
 * 尺寸都是十几像素的小图（箭头 10x16、xterm 9x16、hand1 13x16），不是方的。
 * rootfs 里不一定会装图标主题（bionic-rootfs 就没装），但"没有主题"不该
 * 等于"没有标准光标"。跟主题那条路一样按请求尺寸重采样（等比 + 双线性，
 * 见 theme_frame_fill），所以才 32px 也能看清、且不会被拉扁。
 */
static void
theme_load_builtin(int size)
{
	size_t i;

	for (i = 0; i < ARRAY_LENGTH(cursor_metadata); i++) {
		const struct cursor_metadata *meta = &cursor_metadata[i];
		struct theme_frame *frame;

		if (theme_find(meta->name))
			continue;

		frame = xcalloc(1, sizeof(*frame));
		if (!theme_frame_fill(frame, &cursor_data[meta->offset],
				      meta->width, meta->height,
				      meta->hotspot_x, meta->hotspot_y,
				      0, size, size)) {
			free(frame);
			continue;
		}

		/* 内置图形只有一帧，duration 给 0 就是静态 */
		theme_install(meta->name, frame, 1, 0);
	}

	/* 内置图形按请求的尺寸缩放过，记下这个尺寸好判是否要重载 */
	theme.size = size;
}

static bool
theme_load(int size)
{
	const char *name = theme_name();

	theme_unload();
	theme.size = size;
	theme.loaded = true;
	theme.name = strdup(name);

	xcursor_load_theme(name, size, theme_load_callback, NULL);

	/* 箭头是每套主题都该有的；两个常用名字都没有就当没读到主题 */
	if (theme_find("default") || theme_find("left_ptr"))
		return true;

	theme_unload();
	theme.loaded = true;
	theme.builtin = true;
	theme.name = strdup(name);
	theme_load_builtin(size);

	if (theme.count > 0) {
		weston_log("cursor-shape: 找不到 Xcursor 主题 %s，改用内置图形\n",
			   name);
		return true;
	}

	theme_unload();
	return false;
}

static bool
theme_ensure(int scale)
{
	int size = theme_target_size(scale);
	const char *name = theme_name();

	/* 尺寸和主题名都没变才复用。内置兜底只按名字判：它没有多尺寸可选，
	 * 但主题名一变（环境变量晚到、或者换了主题）就得重新去读。 */
	if (theme.loaded && theme.name && strcmp(theme.name, name) == 0 &&
	    (theme.builtin || theme.size == size))
		return true;

	return theme_load(size);
}

/* shape -> 主题里的光标名。第一个命中就用，所以常用名排前面，别名排后面。 */
static const char * const shape_cursor_names[CURSOR_SHAPE_COUNT][CURSOR_NAME_CANDIDATES] = {
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT] = { "default", "left_ptr", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CONTEXT_MENU] = { "context-menu", "left_ptr", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP] = { "help", "question_arrow", "left_ptr" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER] = { "pointer", "hand2", "hand1" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS] = { "progress", "left_ptr_watch", "watch" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT] = { "wait", "watch", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL] = { "cell", "crosshair", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR] = { "crosshair", "cross", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT] = { "text", "xterm", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT] = { "vertical-text", "xterm", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS] = { "alias", "link", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY] = { "copy", NULL, NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE] = { "move", "fleur", "all-scroll" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP] = { "no-drop", "no_drop", "dnd-no-drop" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED] = { "not-allowed", "crossed_circle", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB] = { "grab", "hand1", "openhand" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING] = { "grabbing", "hand2", "closedhand" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE] = { "e-resize", "right_side", "sb_h_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE] = { "n-resize", "top_side", "sb_v_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE] = { "ne-resize", "top_right_corner", "fd_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE] = { "nw-resize", "top_left_corner", "bd_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE] = { "s-resize", "bottom_side", "sb_v_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE] = { "se-resize", "bottom_right_corner", "fd_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE] = { "sw-resize", "bottom_left_corner", "bd_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE] = { "w-resize", "left_side", "sb_h_double_arrow" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE] = { "ew-resize", "sb_h_double_arrow", "e-resize" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE] = { "ns-resize", "sb_v_double_arrow", "n-resize" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE] = { "nesw-resize", "fd_double_arrow", "ne-resize" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE] = { "nwse-resize", "bd_double_arrow", "nw-resize" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE] = { "col-resize", "sb_h_double_arrow", "ew-resize" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE] = { "row-resize", "sb_v_double_arrow", "ns-resize" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL] = { "all-scroll", "fleur", "move" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN] = { "zoom-in", "magnifier_plus", "zoom" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT] = { "zoom-out", "magnifier_minus", "zoom" },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK] = { "dnd-ask", "left_ptr", NULL },
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE] = { "all-resize", "all-scroll", "fleur" },
};

static const struct theme_cursor *
shape_cursor(uint32_t shape)
{
	size_t i;

	for (i = 0; i < CURSOR_NAME_CANDIDATES; i++) {
		struct theme_cursor *cursor =
			theme_find(shape_cursor_names[shape][i]);

		if (cursor)
			return cursor;
	}

	return NULL;
}

/* 按指针所在输出的缩放选尺寸：高分屏上 32px 的图放大后是糊的。 */
static int
pointer_scale(struct weston_pointer *pointer)
{
	struct weston_output *output;
	int scale = 1;

	if (pointer->focus && pointer->focus->output)
		return MAX(1, pointer->focus->output->current_scale);

	wl_list_for_each(output, &pointer->seat->compositor->output_list, link)
		scale = MAX(scale, output->current_scale);

	return scale;
}

/* 日志限流用：上一次打出来的形状与尺寸，两者都没变就别重复刷屏 */
static uint32_t logged_shape = 0xffffffffu;
static int logged_scale;

/* 指针上当前装着哪只光标。
 *
 * 必须全局，不能按 device 记：光标属于整个指针（一个 seat 一个），而 device
 * 是每个客户端一个 —— 容器里 explorer.exe 和 wfm.exe 各有一个。按 device 记
 * 的话，B 之前装过 default，等你从 A 的窗口（装着 ew-resize）移回来、B 再发
 * set_shape(default) 时，B 会认为"我记的就是 default，不用装"，而指针上其实
 * 还是 A 的 ew-resize，于是那个箭头就定死在那儿切不回来。 */
static struct {
	struct weston_pointer *pointer;
	uint32_t shape;
	int scale;
	bool valid;
	/* 是谁装上去的。动画只允许这个 device 续，否则多个进程的定时器
	 * 会轮流往同一个光标上装帧（就是"两个图案来回抽"）。 */
	struct cursor_shape_device *owner;
} current_cursor;

/* 帧没写延时时的兜底，与 libXcursor 的默认节奏同量级 */
#define CURSOR_ANIM_FALLBACK_DELAY 100

struct cursor_shape_device {
	struct wl_list link;		/* 挂在 device_list 上，见 handle_compositor_destroy() */
	struct wl_resource *resource;
	struct weston_pointer *pointer;
	struct wl_listener pointer_destroy_listener;
	bool pointer_listener_added;

	/* 指针焦点变了要看一眼：焦点掉到合成器背景上时得由我们把默认箭头
	 * 装回去，否则光标会定在客户端最后设的那个形状上 */
	struct wl_listener focus_listener;
	bool focus_listener_added;

	/* 动画：只有主题里这只光标是多帧才建定时器，单帧的不占资源 */
	struct wl_event_source *timer;
	unsigned int frame;
};

/* 这个 device 的客户端是不是当前该管光标的那个。
 *
 * 只有在"确实有焦点、而且焦点属于别的客户端"时才判假 —— 焦点暂时为空
 * （指针还没进任何窗口，容器刚起来时很常见）不能拦，否则光标会定在上一个
 * 形状上不再更新。 */
static bool
device_owns_cursor(struct cursor_shape_device *device, struct wl_client *client)
{
	struct weston_pointer *pointer = device->pointer;
	struct wl_resource *focus_resource;

	if (!pointer)
		return false;

	if (!pointer->focus || !pointer->focus->surface->resource)
		return true;

	focus_resource = pointer->focus->surface->resource;

	return wl_resource_get_client(focus_resource) == client;
}

static void
device_stop_animation(struct cursor_shape_device *device)
{
	if (device->timer)
		wl_event_source_timer_update(device->timer, 0);
}

static int
device_animation_tick(void *data)
{
	struct cursor_shape_device *device = data;
	struct weston_pointer *pointer = device->pointer;
	const struct theme_cursor *cursor;
	const struct theme_frame *frame;
	unsigned int delay;

	if (!pointer || !current_cursor.valid || current_cursor.pointer != pointer)
		goto stop;

	/* 只有把它装上去的那个 device 有资格续帧 */
	if (current_cursor.owner != device)
		goto stop;

	/* 客户端换回位图光标（或者撤了光标）时 pointer->sprite 就不再是这份
	 * 自绘 surface 了，动画到此为止，别去抢客户端的图。 */
	if (pointer->sprite != pointer->shape_view)
		goto stop;

	/* 光标已经归别的客户端管了就得停。启动阶段焦点在不同 wine 窗口之间
	 * 换过手，每个曾经拿到过焦点的进程都起过自己的动画定时器；不在这儿拦
	 * 住，它们会一直按各自的帧号往同一个指针上装图，交替起来就是"两个图案
	 * 来回抽"。 */
	if (!device_owns_cursor(device,
				wl_resource_get_client(device->resource))) {
		static bool logged_unfocused_stop;

		if (!logged_unfocused_stop) {
			weston_log("cursor-shape: 有客户端在失焦后继续跑动画，"
				   "已停掉（多进程抢光标的判据）\n");
			logged_unfocused_stop = true;
		}

		/* 丢掉所有权，让下一次 set_shape（wine 在 enter 时必发一次）能
		 * 把动画接上；不然这一个瞬时的失焦会让动画永久停住。 */
		if (current_cursor.owner == device)
			current_cursor.owner = NULL;
		goto stop;
	}

	/* 每次重查一遍主题表，而不是缓存指针：主题会因为 XCURSOR_THEME /
	 * XCURSOR_SIZE 变化整份重载，缓存下来的指针会指到已释放的帧上。 */
	cursor = shape_cursor(current_cursor.shape);
	if (!cursor || cursor->frame_count <= 1 || cursor->duration == 0)
		goto stop;

	device->frame = (device->frame + 1) % cursor->frame_count;
	frame = &cursor->frames[device->frame];

	/* 同尺寸换帧走快路径：不重建 surface/view，只换缓冲。尺寸变了或控制权
	 * 已经不在我们手上时它返回 false，退回到完整重建。 */
	if (!weston_pointer_update_cursor_image(pointer, frame->width,
						frame->height, frame->pixels,
						frame->hotspot_x,
						frame->hotspot_y))
		if (!weston_pointer_set_cursor_image(pointer, frame->width,
						     frame->height,
						     frame->pixels,
						     frame->hotspot_x,
						     frame->hotspot_y))
			goto stop;

	/* 续期必须自己调。wayland 的 wl_timer_heap_dispatch() 里写明了
	 * "Because wl_event_loop_dispatch ignores return codes, do the same
	 *  here as well" —— 回调返回值被丢掉，光 return delay 只会让定时器
	 * 停下再也不响（现象就是永远停在第一帧）。 */
	delay = frame->delay > 0 ? frame->delay : CURSOR_ANIM_FALLBACK_DELAY;
	wl_event_source_timer_update(device->timer, delay);
	return 0;

stop:
	device_stop_animation(device);
	return 0;
}

static void
device_start_animation(struct cursor_shape_device *device,
		       const struct theme_cursor *cursor)
{
	struct weston_pointer *pointer = device->pointer;
	struct wl_event_loop *loop;
	unsigned int delay;

	if (!cursor || cursor->frame_count <= 1 || cursor->duration == 0) {
		device_stop_animation(device);
		return;
	}

	if (!pointer || !pointer->seat)
		return;

	if (!device->timer) {
		loop = wl_display_get_event_loop(
			pointer->seat->compositor->wl_display);
		device->timer = wl_event_loop_add_timer(loop,
							device_animation_tick,
							device);
		if (!device->timer)
			return;
	}

	device->frame = 0;
	delay = cursor->frames[0].delay;
	wl_event_source_timer_update(device->timer,
				     delay > 0 ? delay :
				     CURSOR_ANIM_FALLBACK_DELAY);
}

/* 真正把某只形状装到指针上。调用方负责过主题、串号、焦点那些闸。
 * 成功返回那只光标的帧表（给调用方打日志用），失败返回 NULL。 */
static const struct theme_cursor *
install_cursor_shape(struct cursor_shape_device *device, uint32_t shape,
		     int scale)
{
	struct weston_pointer *pointer = device->pointer;
	const struct theme_cursor *cursor;

	cursor = shape_cursor(shape);
	if (!cursor) {
		/* 主题里没有这个形状：宁可什么都没有，也别留着上一个图标 */
		device_stop_animation(device);
		weston_pointer_clear_cursor_image(pointer);
		current_cursor.valid = false;
		return NULL;
	}

	/* 先试快路径：同一套主题里各光标尺寸通常一样，尺寸没变就只换图、
	 * 表面原地复用。完整重建会先加一个新 view 再收旧的，那一瞬图层里
	 * 同时有两个光标 —— 渲染线程撞上就是"两个图案叠着抽"。 */
	if (!weston_pointer_update_cursor_image(pointer,
						cursor->frames[0].width,
						cursor->frames[0].height,
						cursor->frames[0].pixels,
						cursor->frames[0].hotspot_x,
						cursor->frames[0].hotspot_y) &&
	    !weston_pointer_set_cursor_image(pointer,
					     cursor->frames[0].width,
					     cursor->frames[0].height,
					     cursor->frames[0].pixels,
					     cursor->frames[0].hotspot_x,
					     cursor->frames[0].hotspot_y)) {
		weston_log("cursor-shape: out of memory for %s\n", cursor->name);
		device_stop_animation(device);
		current_cursor.valid = false;
		return NULL;
	}

	current_cursor.pointer = pointer;
	current_cursor.shape = shape;
	current_cursor.scale = scale;
	current_cursor.valid = true;
	current_cursor.owner = device;
	device_start_animation(device, cursor);

	return cursor;
}

/* 还没有任何客户端说话时，屏幕上也得有个指针。
 *
 * Android 那一层默认把系统指针收掉了（TYPE_NULL，指针交给容器画），而合成器
 * 要等到有客户端绑定 cursor-shape 才会画 —— 也就是容器里的 wine 起来之后。
 * 于是同一块屏幕上先后是两只不同的指针：wine 起来前根本没画（或者看见的是
 * 其余来源的那一只），wine 起来后才是这里按 XCURSOR_SIZE 画的那只，尺寸自然
 * 对不上，调大小也只影响后一段。
 *
 * 所以在 seat 建好、还没有客户端说话的时候先装一只默认箭头；客户端一开口
 * （set_shape 或 set_cursor）就按原来的规则接管，这里不需要额外让位逻辑。 */
static void
install_boot_cursor(struct weston_pointer *pointer)
{
	const struct theme_cursor *cursor;
	int scale;

	if (!pointer || pointer->shape_surface || current_cursor.valid)
		return;

	scale = pointer_scale(pointer);
	if (!theme_ensure(scale))
		return;

	cursor = shape_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	if (!cursor || cursor->frame_count == 0)
		return;

	if (!weston_pointer_set_cursor_image(pointer,
					     cursor->frames[0].width,
					     cursor->frames[0].height,
					     cursor->frames[0].pixels,
					     cursor->frames[0].hotspot_x,
					     cursor->frames[0].hotspot_y))
		return;

	current_cursor.pointer = pointer;
	current_cursor.shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
	current_cursor.scale = scale;
	current_cursor.valid = true;
	/* 这只不属于任何客户端，动画也就不该有 owner（没人给它续帧） */
	current_cursor.owner = NULL;
}

static void
handle_seat_created(struct wl_listener *listener, void *data)
{
	struct weston_seat *seat = data;

	install_boot_cursor(weston_seat_get_pointer(seat));
}

/* 指针离开所有客户端表面之后，等这么久还没有客户端来设光标，才由我们自己
 * 装回默认箭头。
 *
 * 不能一离开就装：wine 的窗口边框和它映射出来的 surface 不总是完全重合，
 * 指针压在边框上时 wine 会说"这是缩放手柄"、而合成器这边看焦点已经不在
 * 客户端表面上。两边每个移动事件各装一次，图标就来回跳（用户看到的"闪烁
 * 抽搐"）。这条延时给了客户端"先说话"的机会：只要它在延时内发了 set_shape，
 * 我们就让位（见 install_cursor_shape() 的调用方）。 */
#define CURSOR_DEFAULT_RESTORE_DELAY 300

static struct wl_event_source *default_restore_timer;
static struct cursor_shape_device *default_restore_device;

static int
default_cursor_timeout(void *data)
{
	/* device 可能已经销毁：数据指针走全局变量，销毁时会被清掉，
	 * 不能把 device 直接挂在定时器的 user data 上。 */
	struct cursor_shape_device *device = default_restore_device;
	struct weston_pointer *pointer;
	int scale;

	if (!device)
		return 0;

	pointer = device->pointer;

	if (!pointer || (pointer->focus && pointer->focus->surface->resource))
		return 0;

	scale = pointer_scale(pointer);
	if (!theme_ensure(scale))
		return 0;

	if (current_cursor.valid && current_cursor.pointer == pointer &&
	    current_cursor.shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT &&
	    pointer->shape_view)
		return 0;

	if (install_cursor_shape(device, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT,
				 scale))
		weston_log("cursor-shape: 指针停在客户端表面之外，装回默认箭头\n");

	return 0;
}

static void
default_restore_disarm(void)
{
	default_restore_device = NULL;
	if (default_restore_timer)
		wl_event_source_timer_update(default_restore_timer, 0);
}

static void
default_restore_arm(struct cursor_shape_device *device)
{
	struct weston_pointer *pointer = device->pointer;
	struct wl_event_loop *loop;

	if (!pointer || !pointer->seat)
		return;

	if (!default_restore_timer) {
		loop = wl_display_get_event_loop(
			pointer->seat->compositor->wl_display);
		default_restore_timer = wl_event_loop_add_timer(
			loop, default_cursor_timeout, NULL);
		if (!default_restore_timer)
			return;
	}

	default_restore_device = device;
	wl_event_source_timer_update(default_restore_timer,
				     CURSOR_DEFAULT_RESTORE_DELAY);
}

/* 指针底下没有客户端表面了 —— 比如移到 wine 桌面窗口外面的合成器背景上。
 *
 * 这时候不会有任何客户端再发 set_shape：wine 那侧收到 leave 之后
 * focused_hwnd 就是 NULL，而它只在 enter 之后才设光标。光标于是定在最后
 * 一个形状上（最常见的是缩放手柄）再也不变。正常桌面这时是 shell 自己画
 * 一个箭头，这里补上同一件事 —— 但只在这个位置停住一阵之后才补，见上面
 * CURSOR_DEFAULT_RESTORE_DELAY 的说明。 */
static void
pointer_focus_changed(struct wl_listener *listener, void *data)
{
	struct cursor_shape_device *device =
		container_of(listener, struct cursor_shape_device,
			     focus_listener);
	struct weston_pointer *pointer = device->pointer;

	if (!pointer)
		return;

	/* 还在某个客户端表面上：光标归客户端管，别插手 */
	if (pointer->focus && pointer->focus->surface->resource) {
		default_restore_disarm();
		return;
	}

	default_restore_arm(device);
}

static void
device_set_shape(struct wl_client *client, struct wl_resource *resource,
		 uint32_t serial, uint32_t shape)
{
	struct cursor_shape_device *device = wl_resource_get_user_data(resource);
	struct weston_pointer *pointer;
	const struct theme_cursor *cursor;
	int scale;

	if (!device)
		return;

	if (shape == 0 || shape >= CURSOR_SHAPE_COUNT) {
		wl_resource_post_error(resource,
				       WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
				       "invalid shape %u", shape);
		return;
	}

	pointer = device->pointer;
	if (!pointer) {
		/* tablet tool 那条路给的是 NULL pointer，走到这儿说明客户端
		 * 拿 pointer device 却拿到了空指针，属于我们建错了。 */
		weston_log("cursor-shape: set_shape 到达，但 device 没有 wl_pointer\n");
		return;
	}

	/* 只有拿到指针焦点的那个客户端能改光标 —— 与 wl_pointer.set_cursor
	 * 同一条规则。容器里同时跑着 explorer、wfm 等好几个 wine 进程，各自
	 * 都有 cursor-shape device 且都盯着同一个 weston_pointer；不设这道闸
	 * 它们就会轮流改同一个光标，看上去是两个图案叠着来回抽。 */
	/* 用 device_owns_cursor() 而不是直接比 focus：焦点暂时为空时要放行，
	 * 否则容器刚起来那一段、或者指针一时没有焦点时，光标会定在旧形状上。 */
	if (!device_owns_cursor(device, client)) {
		/* 只提示一次：真出现说明有别的进程在抢光标，是排查这条线的判据 */
		static bool logged_focus_drop;

		if (!logged_focus_drop) {
			weston_log("cursor-shape: 丢弃非焦点客户端的 set_shape"
				   "（有别的进程在改同一个光标）\n");
			logged_focus_drop = true;
		}
		return;
	}

	/* 协议要求 serial 必须是最近一次 wl_pointer.enter 的 serial，wine 传的
	 * 正是它。这里判漏的后果是"光标永远不动"，很难查，所以不静默丢。 */
	if (pointer->focus_serial - serial > UINT32_MAX / 2) {
		weston_log("cursor-shape: set_shape 的 serial %u 不是最近一次"
			   " enter（%u），丢弃\n", serial, pointer->focus_serial);
		return;
	}

	scale = pointer_scale(pointer);
	/* 查的是**指针上真实装着的那只**，不是这个 device 自己记的：别的客户端
	 * 刚把光标换成别的，这里若按自己的旧记录跳过，就切不回来了。 */
	if (current_cursor.valid && current_cursor.pointer == pointer &&
	    current_cursor.shape == shape && current_cursor.scale == scale &&
	    pointer->shape_view) {
		/* 形状没变一般直接返回，但动画可能中途因为失焦被停掉过，而
		 * wine 在 enter 时重发的正是**同一个**形状 —— 走的就是这一条。
		 * 不在这儿把定时器接上，动画会永久停住（"极低概率停住"就是
		 * 这么来的）。只有当前没人持有时才接手，避免多进程抢。 */
		if (current_cursor.owner == NULL) {
			current_cursor.owner = device;
			device_start_animation(device, shape_cursor(shape));
		}
		return;
	}

	if (!theme_ensure(scale))
		return;

	if (!install_cursor_shape(device, shape, scale))
		return;

	/* 客户端自己发了形状：它对这个位置的看法比我们准（窗口边框、客户区
	 * 的判定都在它那边），把"等一阵没人管就装默认箭头"的兜底撤掉，
	 * 免得两边各装一次、图标来回跳。 */
	default_restore_disarm();

	cursor = shape_cursor(shape);
	if (cursor && (logged_shape != shape || logged_scale != scale)) {
		if (cursor->frame_count > 1 && cursor->duration > 0)
			weston_log("cursor-shape: 形状 %u -> %s %dx%d，scale %d%s，"
				   "动画 %u 帧 / 一轮 %ums\n",
				   shape, cursor->name,
				   cursor->frames[0].width,
				   cursor->frames[0].height,
				   scale, theme.builtin ? "（内置图形）" : "",
				   cursor->frame_count, cursor->duration);
		else
			weston_log("cursor-shape: 形状 %u -> %s %dx%d，scale %d%s\n",
				   shape, cursor->name,
				   cursor->frames[0].width,
				   cursor->frames[0].height,
				   scale, theme.builtin ? "（内置图形）" : "");
		logged_shape = shape;
		logged_scale = scale;
	}
}

static void
device_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wp_cursor_shape_device_v1_interface device_implementation = {
	.destroy = device_destroy,
	.set_shape = device_set_shape,
};

static void
device_handle_pointer_destroy(struct wl_listener *listener, void *data)
{
	struct cursor_shape_device *device =
		container_of(listener, struct cursor_shape_device,
			     pointer_destroy_listener);

	/* 指针没了，全局那份"现在装着哪只光标"也跟着失效，免得下一个指针
	 * 复用到同一块地址时被旧的形状判断挡掉。 */
	if (current_cursor.pointer == device->pointer) {
		current_cursor.pointer = NULL;
		current_cursor.valid = false;
	}

	if (device->focus_listener_added) {
		wl_list_remove(&device->focus_listener.link);
		device->focus_listener_added = false;
	}

	if (default_restore_device == device)
		default_restore_disarm();

	device->pointer = NULL;
	device->pointer_listener_added = false;
}

static void
device_handle_resource_destroy(struct wl_resource *resource)
{
	struct cursor_shape_device *device = wl_resource_get_user_data(resource);

	if (device->pointer_listener_added)
		wl_list_remove(&device->pointer_destroy_listener.link);

	if (device->focus_listener_added)
		wl_list_remove(&device->focus_listener.link);

	if (current_cursor.owner == device)
		current_cursor.valid = false;

	if (default_restore_device == device)
		default_restore_disarm();

	if (device->timer) {
		wl_event_source_remove(device->timer);
		device->timer = NULL;
	}

	wl_list_remove(&device->link);

	free(device);
}

static struct wl_resource *
device_create(struct wl_client *client, struct wl_resource *manager,
	      uint32_t id, struct wl_resource *target)
{
	struct cursor_shape_device *device;
	struct weston_pointer *pointer;

	if (target)
		pointer = wl_resource_get_user_data(target);
	else
		pointer = NULL;

	device = zalloc(sizeof(*device));
	if (!device) {
		wl_client_post_no_memory(client);
		return NULL;
	}

	device->resource = wl_resource_create(client,
			&wp_cursor_shape_device_v1_interface,
			wl_resource_get_version(manager), id);
	if (!device->resource) {
		free(device);
		wl_client_post_no_memory(client);
		return NULL;
	}

	device->pointer = pointer;
	if (pointer) {
		/* 盯指针对象的销毁，而不是那个 wl_pointer 资源：资源可以比
		 * weston_pointer 活得久（比如设备拔掉、座位收掉时），盯着资源
		 * 会在指针被释放之后留下一个野指针。 */
		device->pointer_destroy_listener.notify =
			device_handle_pointer_destroy;
		wl_signal_add(&pointer->destroy_signal,
			      &device->pointer_destroy_listener);
		device->pointer_listener_added = true;

		/* 焦点掉到合成器背景上时要把默认箭头装回去，见
		 * pointer_focus_changed()。多个 device 挂同一个指针没关系：
		 * 装完第一份之后 current_cursor 就挡住了后面的重复安装。 */
		device->focus_listener.notify = pointer_focus_changed;
		wl_signal_add(&pointer->focus_signal, &device->focus_listener);
		device->focus_listener_added = true;
	}

	wl_resource_set_implementation(device->resource, &device_implementation,
				       device, device_handle_resource_destroy);

	wl_list_insert(&device_list, &device->link);

	return device->resource;
}

static void
manager_get_pointer(struct wl_client *client, struct wl_resource *resource,
		    uint32_t id, struct wl_resource *pointer)
{
	/* 客户端肯为 wl_pointer 取 device，说明它认可 cursor-shape 这条路。
	 * 后面再也没有 set_shape 的话，问题就在客户端那边的形状判定上。 */
	weston_log("cursor-shape: 客户端取 pointer device\n");
	device_create(client, resource, id, pointer);
}

static void
manager_get_tablet_tool_v2(struct wl_client *client,
			   struct wl_resource *resource, uint32_t id,
			   struct wl_resource *tablet_tool)
{
	/* 数位笔没接：建个 device 让协议自洽，set_shape 是空操作。 */
	device_create(client, resource, id, NULL);
}

static void
manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wp_cursor_shape_manager_v1_interface manager_implementation = {
	.destroy = manager_destroy,
	.get_pointer = manager_get_pointer,
	.get_tablet_tool_v2 = manager_get_tablet_tool_v2,
};

static void
bind_manager(struct wl_client *client, void *data, uint32_t version,
	     uint32_t id)
{
	struct wl_resource *resource;

	resource = wl_resource_create(client,
				      &wp_cursor_shape_manager_v1_interface,
				      version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(resource, &manager_implementation,
				       NULL, NULL);

	/* 有没有客户端来绑这个 global，决定了"光标被顶掉"到底是客户端不支持
	 * 协议，还是它支持但判定不出形状。这条日志是判断第一步。 */
	weston_log("cursor-shape: 客户端绑定 wp_cursor_shape_manager_v1 v%u\n",
		   version);
}

/* compositor 收尾。这里必须把挂在本轮 event loop 上的定时器与缓存全部清掉。
 *
 * 这个文件的状态是**跨 compositor 复用**的 static：app 每启动一个容器就新建一个
 * compositor（Launcher.startWeston → new Weston()），容器退出时销毁。event loop
 * 随 compositor 一起释放，而 default_restore_timer / device->timer 这些指针不会
 * 自己变空 —— 下一轮启动时它们仍指向上一轮已释放的 wl_event_source，
 * wl_event_source_timer_update() 往里写就是野内存。实测第二次启动容器后，
 * 游戏一销毁窗口就 SIGSEGV 在 default_restore_arm()（栈：weston_surface_unmap →
 * weston_pointer_clear_focus → weston_pointer_set_focus → focus_signal）。
 *
 * 此刻 loop 还活着（wl_display_destroy 在这之后），所以可以正规 remove。 */
static void
handle_compositor_destroy(struct wl_listener *listener, void *data)
{
	struct cursor_shape_device *device;

	if (seat_listener_added) {
		wl_list_remove(&seat_created_listener.link);
		seat_listener_added = false;
	}

	default_restore_device = NULL;
	if (default_restore_timer) {
		wl_event_source_remove(default_restore_timer);
		default_restore_timer = NULL;
	}

	/* device 自己由客户端的 wl_resource 收尾（可能晚于这一步），这里只摘掉
	 * 它们的定时器。 */
	wl_list_for_each(device, &device_list, link) {
		if (device->timer) {
			wl_event_source_remove(device->timer);
			device->timer = NULL;
		}
	}

	/* 缓存里的指针跟着 compositor 走了，留着会让下一轮的逻辑误判"已经装过"。 */
	current_cursor.pointer = NULL;
	current_cursor.owner = NULL;
	current_cursor.valid = false;

	theme_unload();
	cursor_shape_enabled = false;
}

WL_EXPORT bool
weston_compositor_enable_cursor_shape(struct weston_compositor *compositor)
{
	struct wl_global *global;
	struct weston_seat *seat;
	const char *path = getenv("XCURSOR_PATH");

	if (cursor_shape_enabled)
		return true;

	if (!theme_ensure(1)) {
		weston_log("cursor-shape: 主题 %s 与内置图形都没装上"
			   "（XCURSOR_PATH=%s），标准光标继续由客户端自己画\n",
			   theme_name(), path ? path : "默认路径");
		return false;
	}

	global = wl_global_create(compositor->wl_display,
				  &wp_cursor_shape_manager_v1_interface,
				  CURSOR_SHAPE_VERSION, compositor,
				  bind_manager);
	if (!global) {
		theme_unload();
		return false;
	}

	weston_compositor_add_destroy_listener_once(compositor,
			&compositor_destroy_listener,
			handle_compositor_destroy);
	cursor_shape_enabled = true;
	/* 上一轮的 device 已经随客户端的 wl_resource 收掉了，这里从空表重新开始，
	 * 免得 handle_compositor_destroy() 遍历到已经不存在的节点。 */
	wl_list_init(&device_list);

	/* 客户端还没来之前先把默认箭头装上，见 install_boot_cursor()。
	 * 这里 enable 是在 create 阶段调的，seat 正常还没有；真要是已经有了
	 * （改成运行中 enable）就顺手补一遍。 */
	seat_created_listener.notify = handle_seat_created;
	wl_signal_add(&compositor->seat_created_signal, &seat_created_listener);
	seat_listener_added = true;
	wl_list_for_each(seat, &compositor->seat_list, link)
		install_boot_cursor(weston_seat_get_pointer(seat));

	weston_log("cursor-shape: %s，尺寸 %dpx，标准光标由合成器画\n",
		   theme.builtin ? "内置图形" : theme_name(), theme.size);

	return true;
}
