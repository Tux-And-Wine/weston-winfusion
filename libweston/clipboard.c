/*
 * Copyright © 2012 Intel Corporation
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

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/uio.h>

#include <libweston/libweston.h>
#include "libweston-internal.h"
#include "shared/helpers.h"

/* 一份剪贴板内容。源客户端一次 offer 多个 mime，每个 mime 各有一条独立的
 * 管子和一份字节拷贝，不能共用一块 buffer。 */
struct clipboard_data {
	struct wl_list link;
	struct wl_display *display;
	char *mime_type;
	struct wl_array contents;
	struct wl_event_source *event_source;
	int fd;
};

struct clipboard_source {
	struct weston_data_source base;
	struct wl_list data_list;
	struct clipboard *clipboard;
	uint32_t serial;
	int refcount;
};

struct clipboard {
	struct weston_seat *seat;
	struct wl_listener selection_listener;
	struct wl_listener destroy_listener;
	struct clipboard_source *source;
};

static void clipboard_client_create(struct clipboard_data *data, int fd);

static void
clipboard_data_destroy(struct clipboard_data *data)
{
	if (data->event_source)
		wl_event_source_remove(data->event_source);
	free(data->mime_type);
	wl_array_release(&data->contents);
	wl_list_remove(&data->link);
	free(data);
}

static void
clipboard_source_unref(struct clipboard_source *source)
{
	struct clipboard_data *data, *tmp;
	char **s;
	size_t i, n;

	source->refcount--;
	if (source->refcount > 0)
		return;

	/* clipboard_data_destroy 会摘掉自己的 link，这里用 _safe 遍历 */
	wl_list_for_each_safe(data, tmp, &source->data_list, link)
		clipboard_data_destroy(data);

	wl_signal_emit(&source->base.destroy_signal,
		       &source->base);

	/* mime 名字是逐个 strdup 的，要逐条释放 */
	s = source->base.mime_types.data;
	n = source->base.mime_types.size / sizeof *s;
	for (i = 0; i < n; i++)
		free(s[i]);
	wl_array_release(&source->base.mime_types);
	free(source);
}

static int
clipboard_data_read(int fd, uint32_t mask, void *data_)
{
	struct clipboard_data *data = data_;
	char *p;
	int len, size;

	if (data->contents.alloc - data->contents.size < 1024) {
		if (wl_array_add(&data->contents, 1024) == NULL) {
			/* 分配失败就别再往下读了，直接把这条 mime 的拷贝作废 */
			len = -1;
			goto done;
		}
		data->contents.size -= 1024;
	}

	p = data->contents.data + data->contents.size;
	size = data->contents.alloc - data->contents.size;
	len = read(fd, p, size);

 done:
	if (len <= 0) {
		/* 读完或读失败：这条 mime 的拷贝到此为止，其余 mime 不受影响 */
		wl_event_source_remove(data->event_source);
		close(data->fd);
		data->event_source = NULL;
	} else {
		data->contents.size += len;
	}

	return 1;
}

static struct clipboard_data *
clipboard_source_find(struct clipboard_source *source, const char *mime_type)
{
	struct clipboard_data *data;

	wl_list_for_each(data, &source->data_list, link)
		if (strcmp(data->mime_type, mime_type) == 0)
			return data;

	return NULL;
}

static void
clipboard_source_accept(struct weston_data_source *source,
			uint32_t serial, const char *mime_type)
{
	/* 记录对方实际接受了哪个 mime，后续来取数据时按它匹配。
	 * 这里的 offer 是合成器自己伪造的，不会真的去应答，
	 * 所以不做任何回调，只把选择记下来。 */
	if (mime_type && clipboard_source_find(container_of(source,
							    struct clipboard_source,
							    base), mime_type))
		source->accepted = true;
}

static void
clipboard_source_send(struct weston_data_source *base,
		      const char *mime_type, int32_t fd)
{
	struct clipboard_source *source =
		container_of(base, struct clipboard_source, base);
	struct clipboard_data *data = clipboard_source_find(source, mime_type);

	/* 按 mime 精确匹配，不再只认第一个：源客户端一次 offer 多个 mime
	 * （比如 wine 复制文件时同时给 text/uri-list 和 UTF-8），
	 * 只认 s[0] 会让其余类型永远拿不到字节。 */
	if (data)
		clipboard_client_create(data, fd);
	else
		close(fd);
}

static void
clipboard_source_cancel(struct weston_data_source *base)
{
	struct clipboard_source *source =
		container_of(base, struct clipboard_source, base);
	struct clipboard *clipboard = source->clipboard;

	/* 源被合成器取消后，这份镜像不能再被回填成一个有效选择 */
	source->base.accepted = false;
	if (clipboard->source == source)
		clipboard->source = NULL;
}

static struct clipboard_source *
clipboard_source_create(struct clipboard *clipboard, char **mime_types,
			size_t mime_count, uint32_t serial)
{
	struct clipboard_source *source;
	size_t i, built = 0;

	source = zalloc(sizeof *source);
	if (source == NULL)
		return NULL;

	wl_list_init(&source->data_list);
	wl_array_init(&source->base.mime_types);
	source->base.resource = NULL;
	source->base.accept = clipboard_source_accept;
	source->base.send = clipboard_source_send;
	source->base.cancel = clipboard_source_cancel;
	source->base.seat = clipboard->seat;
	wl_signal_init(&source->base.destroy_signal);
	source->refcount = 1;
	source->clipboard = clipboard;
	source->serial = serial;

	/* 源 offer 的所有 mime 都要留名，否则被取消时无法逐条回填 */
	for (i = 0; i < mime_count; i++) {
		char **s = wl_array_add(&source->base.mime_types, sizeof *s);

		if (s == NULL)
			goto err_mime;
		*s = strdup(mime_types[i]);
		if (*s == NULL)
			goto err_mime;
		built++;
	}

	return source;

 err_mime:
	{
		char **s = source->base.mime_types.data;

		while (built-- > 0)
			free(s[built]);
	}
	wl_array_release(&source->base.mime_types);
	free(source);

	return NULL;
}

/* 把源里某个 mime 的内容抓进镜像：向源要一条管子，读端挂到事件循环上。 */
static int
clipboard_source_fetch(struct clipboard_source *source, const char *mime_type)
{
	struct wl_display *display = source->clipboard->seat->compositor->wl_display;
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	struct clipboard_data *data;
	int p[2];

	if (pipe2(p, O_CLOEXEC) == -1)
		return -1;

	data = zalloc(sizeof *data);
	if (data == NULL)
		goto err_alloc;

	data->mime_type = strdup(mime_type);
	if (data->mime_type == NULL)
		goto err_name;

	data->display = display;
	wl_array_init(&data->contents);
	data->fd = p[0];

	/* send() 把写端交给源客户端，由它负责关闭。这里立刻把 p[1] 作废，
	 * 下面的错误路径只关读端，避免关到同一个 fd。 */
	source->base.send(&source->base, mime_type, p[1]);
	p[1] = -1;

	data->event_source = wl_event_loop_add_fd(loop, p[0], WL_EVENT_READABLE,
						  clipboard_data_read, data);
	if (data->event_source == NULL)
		goto err_source;

	wl_list_insert(source->data_list.prev, &data->link);

	return 0;

 err_source:
	close(p[0]);
	wl_array_release(&data->contents);
	free(data->mime_type);
 err_name:
	free(data);
 err_alloc:
	return -1;
}

struct clipboard_client {
	struct wl_event_source *event_source;
	size_t offset;
	struct clipboard_data *data;
};

static int
clipboard_client_data(int fd, uint32_t mask, void *data)
{
	struct clipboard_client *client = data;
	struct wl_array *contents = &client->data->contents;
	char *p;
	size_t size;
	int len;

	size = contents->size;
	p = contents->data;
	len = write(fd, p + client->offset, size - client->offset);
	if (len > 0)
		client->offset += len;

	if (client->offset == size || len <= 0) {
		close(fd);
		wl_event_source_remove(client->event_source);
		free(client);
	}

	return 1;
}

static void
clipboard_client_create(struct clipboard_data *data, int fd)
{
	struct clipboard_client *client;
	struct wl_event_loop *loop;

	if (!data->event_source)
		return;

	client = zalloc(sizeof *client);
	if (client == NULL) {
		close(fd);
		return;
	}

	loop = wl_display_get_event_loop(data->display);

	client->data = data;
	client->event_source =
		wl_event_loop_add_fd(loop, fd, WL_EVENT_WRITABLE,
				     clipboard_client_data, client);
}

static void
clipboard_set_selection(struct wl_listener *listener, void *data)
{
	struct clipboard *clipboard =
		container_of(listener, struct clipboard, selection_listener);
	struct weston_seat *seat = data;
	struct weston_data_source *source = seat->selection_data_source;
	char **mime_types;
	size_t mime_count, i;
	struct clipboard_source *cached;

	if (source == NULL) {
		if (clipboard->source)
			weston_seat_set_selection(seat,
						  &clipboard->source->base,
						  clipboard->source->serial);
		return;
	} else if (source->accept == clipboard_source_accept) {
		/* Callback for our data source. */
		return;
	}

	/* 客户端自己 set_selection 的时候不需要合成器再抓一份镜像去喂它：
	 * 它本来就持有自己的数据，而这次抓取会在“剪贴板里还是旧内容”的
	 * 窗口期内被 weston_seat_set_selection 的 serial 守卫整条丢掉，
	 * 连 source->cancel 都不发，源客户端只能一直等。
	 * 直接放弃这一轮的镜像，等下次真正有人来取数据时再按需回填。 */
	if (source->set_selection)
		return;

	if (clipboard->source)
		clipboard_source_unref(clipboard->source);

	clipboard->source = NULL;

	mime_types = source->mime_types.data;
	mime_count = source->mime_types.size / sizeof *mime_types;
	if (mime_count == 0)
		return;

	cached = clipboard_source_create(clipboard, mime_types, mime_count,
					 seat->selection_serial);
	if (cached == NULL)
		return;

	/* 逐个 mime 各抓一份。源客户端是按 mime 分别开的管子，少抓一个
	 * 后续来取那个类型时就没数据可给。 */
	for (i = 0; i < mime_count; i++) {
		if (clipboard_source_fetch(cached, mime_types[i]) == -1)
			break;
	}

	/* 一个 mime 都没抓到就没有回填价值，留着只会让后续读到空内容 */
	if (wl_list_empty(&cached->data_list)) {
		clipboard_source_unref(cached);
		return;
	}

	clipboard->source = cached;
}

static void
clipboard_destroy(struct wl_listener *listener, void *data)
{
	struct clipboard *clipboard =
		container_of(listener, struct clipboard, destroy_listener);

	wl_list_remove(&clipboard->selection_listener.link);
	wl_list_remove(&clipboard->destroy_listener.link);

	free(clipboard);
}

struct clipboard *
clipboard_create(struct weston_seat *seat)
{
	struct clipboard *clipboard;

	clipboard = zalloc(sizeof *clipboard);
	if (clipboard == NULL)
		return NULL;

	clipboard->seat = seat;
	clipboard->selection_listener.notify = clipboard_set_selection;
	clipboard->destroy_listener.notify = clipboard_destroy;

	wl_signal_add(&seat->selection_signal,
		      &clipboard->selection_listener);
	wl_signal_add(&seat->destroy_signal,
		      &clipboard->destroy_listener);

	return clipboard;
}
