/*
 * Client-owned placement for the WinFusion compositor.
 *
 * Implementation of the compositor side of winfusion_desktop_v1. See
 * winfusion-desktop.h for the design, and protocol/winfusion-desktop-v1.xml
 * for the contract.
 *
 * Everything a client tells us is remembered per surface and applied as soon
 * as the shell has a view for it, so requests may arrive before as well as
 * after the surface is mapped. Applying is idempotent and deduplicated: a
 * request whose value did not change costs nothing, and no request ever
 * generates a configure event on its own.
 *
 * Copyright © 2026 WinFusion
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "config.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libweston/desktop.h>
#include <libweston/shell-utils.h>

#include "winfusion-desktop.h"
#include "winfusion-desktop-v1-server-protocol.h"

#include "shared/helpers.h"
#include "shared/xalloc.h"

/*
 * One protocol object, i.e. the placement wishes for one wl_surface.
 */
struct winfusion_surface {
	struct wl_resource *resource;
	struct winfusion_desktop *owner;
	struct weston_surface *surface;
	struct wl_listener surface_destroy;
	struct wl_list link;		/* winfusion_desktop::surfaces */

	bool has_role;
	int role;

	bool has_layer;
	int layer;

	bool has_position;
	int x, y;

	bool has_stacking;
	/* Borrowed: cleared from the destructor of the object it points to, so
	 * it is always either NULL or a live object. */
	struct winfusion_surface *sibling;
	bool below;

	/* Whether the statement above has already been applied to the view.
	 *
	 * The place in the layer is the one thing a statement here is not
	 * "where the surface is" but "where the client put it": the client only
	 * ever says "this surface is in front now", and it says it again the
	 * next time it puts the same surface in front. So the statement has to
	 * be applied when it arrives, exactly once -- never again as part of
	 * reapplying what the surface stated. A view is not at the front of its
	 * layer for long: every other raise, and every surface the client did
	 * not state anything about, appends above it. Reapplying the statement
	 * on each commit would take the front back from whichever window was
	 * raised after, once per commit, and the order on screen would be the
	 * order in which windows happen to repaint -- which for a desktop
	 * holding a game and a taskbar means the taskbar is always on top. */
	bool stacking_applied;

	/* The desktop's enlargement for this surface, added to the view's
	 * transformation list while the desktop has a factor other than 1.
	 *
	 * Kept per surface because the list belongs to the view, but its matrix
	 * is always the one the desktop states, so every surface of a desktop is
	 * enlarged by the same factor about the same origin. The origin is the
	 * desktop's own, which is the global origin: the client places the
	 * desktop at (0, 0) and every window of it relative to that, so scaling
	 * about the global origin enlarges the desktop as one picture. The
	 * centring that goes with it is folded into the matrix as a translation,
	 * since the enlargement has to be about the desktop's origin and the
	 * result centred on the output -- doing it in that order is what makes a
	 * mode change keep the desktop centred rather than drifting. */
	struct weston_transform desktop_scale;
	bool desktop_scale_added;

	/* The rectangle of the desktop the view may paint, in the surface's own
	 * coordinates, as it is on the view now; zero when no clip is on.
	 *
	 * Tracked rather than recomputed so that a clip is only stated when it
	 * changes: weston_view_set_mask() dirties the view, and a window that
	 * keeps repainting would otherwise be dirtied on every commit by a clip
	 * that says the same thing. See placement_apply_clip(). */
	struct {
		int x, y, w, h;
	} desktop_clip;
	bool desktop_clip_added;

	/* A window the client placed so that it covers the desktop still has
	 * to be given the focus -- see placement_apply().
	 *
	 * focus_pending is the wish, set while the window is in the fullscreen
	 * layer and the focus has not been given for this stay there;
	 * focus_given is the fact, set once placement_activate() has given it.
	 * The two are what makes the rule level-triggered rather than
	 * edge-triggered: the placements in between are the ones that arrive
	 * before the view is on screen -- the layer is stated from a window
	 * change, which Wine makes before the window has a buffer to paint --
	 * and the shell itself may already have put the view in the layer, in
	 * which case there is no layer change to trigger anything. */
	bool focus_pending;
	bool focus_given;

	/* Diagnostic only, to be removed with report_placement(): the last
	 * placement state reported for this surface, so that a transition is
	 * never hidden behind the one-line-per-second limit. */
	struct {
		bool valid;
		int layer, bp, mapped, smapped, content, pn, vlb;
		time_t at;
	} reported;
};

/*
 * One compositor round. The per-surface objects are owned by their
 * wl_resource; this bookkeeping struct lives and dies with the compositor
 * it was created for. It cannot be permanent: the shell it points to is
 * freed when that compositor is destroyed, and the app process runs a new
 * compositor for every container, so a leftover instance would dangle.
 */
struct winfusion_desktop {
	struct desktop_shell *shell;
	struct wl_list link;		/* global instance list */
	struct wl_list surfaces;
	/* The surface the client last stated as its foreground one, or NULL.
	 * Activation is a property of the desktop, not of the surface, so a
	 * surface that is (re)mapped later can still claim it. Borrowed:
	 * cleared from the destructor of the object it points to. */
	struct winfusion_surface *foreground;

	/* How much the whole desktop is enlarged by, stated by the client
	 * through zwp_winfusion_desktop_v1.set_scale. 1.0 until it says
	 * otherwise, which is what a desktop that fills the output wants.
	 *
	 * The enlarging is applied to every surface of the desktop from here
	 * rather than by the client, and that is the point of stating it at all:
	 * a surface whose contents the client does not draw -- a Vulkan
	 * swapchain, which the host's WSI attaches directly to the wl_surface
	 * this compositor shows -- would otherwise be enlarged here while its
	 * producer kept drawing at the unenlarged size, and the two would no
	 * longer agree. Enlarging every surface by the same factor about the
	 * same origin leaves each one stating its own true size.
	 *
	 * The transform is created once per surface and its matrix rewritten
	 * when the factor changes, because the list it lives in is part of the
	 * view's state and churning it would dirty every view on every
	 * statement. */
	double scale;

	/* The enlargement the views currently carry, as it was computed: the
	 * factor, the desktop it was computed on, and the output it was
	 * centred on. The client states the factor on every placement it
	 * makes, and most of those statements change nothing -- but a factor
	 * that is unchanged does not mean the enlargement is: what it is
	 * computed from is the desktop the client has stated, and a desktop of
	 * 800x480 on a 1280x720 output is enlarged by the same 1.5 as one of
	 * 640x480, and lands somewhere else entirely. Comparing all of it is
	 * what keeps a statement that changes nothing from redrawing the
	 * output. */
	double scaled_scale;
	int scaled_desk_w, scaled_desk_h;
	int scaled_output_w, scaled_output_h;

	/* Watches every surface the compositor creates, so that a sub-surface
	 * committing on its own -- the Vulkan/OpenGL swapchain of a game, which
	 * the host WSI attaches straight to a sub-surface of the window -- gets
	 * the same rescue a placed surface gets. See subsurface_watch_commit(). */
	struct wl_listener surface_created;

	/* Takes the instance off the global list and frees it when its
	 * compositor dies. See winfusion_desktop_compositor_destroy(). */
	struct wl_listener compositor_destroy;
};

static struct wl_list winfusion_desktops;	/* struct winfusion_desktop::link */
static bool winfusion_desktops_initialized;

static struct winfusion_desktop *
instance_for_surface(struct weston_surface *surface)
{
	struct winfusion_desktop *instance;
	struct winfusion_surface *state;

	if (!winfusion_desktops_initialized)
		return NULL;

	wl_list_for_each(instance, &winfusion_desktops, link) {
		wl_list_for_each(state, &instance->surfaces, link) {
			if (state->surface == surface)
				return instance;
		}
	}

	return NULL;
}

static struct winfusion_surface *
state_for_surface(struct weston_surface *surface)
{
	struct winfusion_desktop *instance = instance_for_surface(surface);
	struct winfusion_surface *state;

	if (!instance)
		return NULL;

	wl_list_for_each(state, &instance->surfaces, link) {
		if (state->surface == surface)
			return state;
	}

	return NULL;
}

/*
 * The layer a role naturally belongs to, for clients that state the role but
 * not the layer.
 *
 * A panel stays where it is put: the band above the ordinary windows is the
 * whole point of it, and a taskbar that a window could bury by being raised
 * is a taskbar that comes and goes. What is allowed over it is the window
 * that covers the desktop, and a client says that with the fullscreen layer
 * -- which is a statement about the window, not a promotion of it, so a
 * window that stops covering the desktop states the normal layer again and
 * yields the taskbar back.
 *
 * An always-on-top surface shares the panel band, and the client orders it
 * among the panels; that is the only other thing the band is for.
 */
static int
role_default_layer(int role)
{
	switch (role) {
	case WINFUSION_ROLE_DESKTOP:
		return WINFUSION_LAYER_BACKGROUND;
	case WINFUSION_ROLE_PANEL:
	case WINFUSION_ROLE_OVERRIDE:
		return WINFUSION_LAYER_TOP;
	default:
		return WINFUSION_LAYER_NORMAL;
	}
}

int
winfusion_desktop_layer(struct weston_surface *surface)
{
	struct winfusion_surface *state = state_for_surface(surface);

	if (!state)
		return -1;
	if (state->has_layer)
		return state->layer;
	if (state->has_role)
		return role_default_layer(state->role);

	return -1;
}

struct weston_layer_entry *
winfusion_desktop_layer_entry(struct desktop_shell *shell, int layer)
{
	switch (layer) {
	case WINFUSION_LAYER_BACKGROUND:
		return &shell->background_layer.view_list;
	case WINFUSION_LAYER_TOP:
		return &shell->panel_layer.view_list;
	case WINFUSION_LAYER_FULLSCREEN:
		return &shell->fullscreen_layer.view_list;
	default:
		return &get_current_workspace(shell)->layer.view_list;
	}
}

int
winfusion_desktop_role(struct weston_surface *surface)
{
	struct winfusion_surface *state = state_for_surface(surface);

	return state && state->has_role ? state->role : -1;
}

/* Defined further down, next to the reasoning behind it. */
static int view_has_paint_node(struct weston_view *view);
static bool placement_ensure_paint_node(struct winfusion_surface *state,
					struct shell_surface *shsurf);

/*
 * Dump the background layer's view list, top to bottom.
 *
 * Temporary diagnostic, kept until the "desktop only appears once something
 * else is opened" report is settled on a device. It answers the one question
 * static reading cannot: which views the background layer actually holds at
 * the moment a placement is applied, in which order, and whether the shell's
 * own background is still among them, still mapped and still painted.
 *
 * Callers pass a short tag naming the call site. The numbers per view are the
 * same ones report_placement() prints for a placed surface -- pn, mask and td
 * are what decide whether a view can be painted at all -- because the shell's
 * own background is the one view in the scene nothing ever re-places, so it is
 * the one view whose paint node and output_mask could be stuck without anyone
 * noticing: it is also the bottom-most view, so a screen that shows neither it
 * nor the desktop window is exactly what an unpainted background looks like.
 */
static void
log_background_layer(struct desktop_shell *shell, const char *tag)
{
	struct weston_view *view;
	int n = 0;

	wl_list_for_each(view, &shell->background_layer.view_list.link,
			layer_link.link) {
		weston_log("winfusion-desktop: bg[%s] #%d view=%p surface=%p "
			   "label=%s mapped=%d has_content=%d "
			   "layer_role=%d is_opaque=%d alpha=%.2f "
			   "pn=%d mask=%#x td=%d\n",
			   tag, n++, view, view->surface,
			   view->surface->label ? view->surface->label : "(none)",
			   weston_view_is_mapped(view),
			   weston_surface_has_content(view->surface),
			   winfusion_desktop_layer(view->surface),
			   view->surface->is_opaque, (double)view->alpha,
			   view_has_paint_node(view),
			   (unsigned int)view->output_mask,
			   view->transform.dirty);
	}

	weston_log("winfusion-desktop: bg[%s] total=%d layer_linked=%d\n",
		   tag, n, !wl_list_empty(&shell->background_layer.link));
}

/* The same dump, for the shell's own background commit handler. Kept separate
 * so winfusion-desktop.c stays the only file that knows how the layer is
 * laid out. */
void
winfusion_desktop_log_background_layer(struct desktop_shell *shell, const char *tag)
{
	log_background_layer(shell, tag);
}

/*
 * Whether the background layer holds a surface a client placed there.
 *
 * Only the desktop role maps to the background layer, so a placed surface of
 * any other role does not count: it lives in another layer and cannot be
 * covered by the shell's background in the first place.
 */
static bool
background_layer_has_placed_surface(struct desktop_shell *shell)
{
	struct weston_view *view;

	wl_list_for_each(view, &shell->background_layer.view_list.link,
			layer_link.link) {
		if (winfusion_desktop_layer(view->surface) ==
		    WINFUSION_LAYER_BACKGROUND)
			return true;
	}

	return false;
}

/* How many views the background layer holds, and where in it a view sits,
 * counting from the top: 0 is the topmost view, -1 means "not in the layer at
 * all". Those two numbers are what says whether a placed desktop is in the
 * layer, and whether the shell's own background is still in front of it. */
static int
background_layer_count(struct desktop_shell *shell)
{
	struct weston_view *view;
	int n = 0;

	wl_list_for_each(view, &shell->background_layer.view_list.link,
			layer_link.link)
		n++;

	return n;
}

static int
background_layer_index(struct desktop_shell *shell, struct weston_view *needle)
{
	struct weston_view *view;
	int n = 0;

	wl_list_for_each(view, &shell->background_layer.view_list.link,
			layer_link.link) {
		if (view == needle)
			return n;
		n++;
	}

	return -1;
}

/*
 * Whether the compositor has ever painted this view.
 *
 * A paint node comes into being only when weston_output_build_z_order_list()
 * has run over the view at least once, so an empty list means "never been on
 * screen" -- the one fact this file needs. It is asked as a yes/no question on
 * purpose: struct weston_paint_node is defined in libweston-internal.h, which a
 * shell-side file must not include, and wl_list_for_each() would need that
 * definition to compute the member offset. wl_list_empty() only looks at the
 * list head, which is all the public header describes.
 */
static int
view_has_paint_node(struct weston_view *view)
{
	return !wl_list_empty(&view->paint_node_list);
}

struct weston_layer_entry *
winfusion_desktop_layer_background_entry(struct desktop_shell *shell)
{
	struct weston_layer_entry *head = &shell->background_layer.view_list;
	struct weston_layer_entry *tail;

	/* Nothing placed in this layer: the background belongs at the top of
	 * it, as it always did. */
	if (!background_layer_has_placed_surface(shell))
		return head;

	/* The view list runs top to bottom and its sentinel entry is the top
	 * end, so the last entry before the sentinel is the bottom one. Moving
	 * the background to that entry lands it just below, i.e. at the bottom
	 * of the layer. The list is non-empty here -- it holds at least the
	 * placed surface just found -- so that entry is a real view.
	 *
	 * The caller is the background surface's own commit handler, so that
	 * entry can be the background view's own layer_link. Returning it would
	 * be a silent no-op rather than an answer: weston_view_move_to_layer()
	 * starts with `if (layer == &view->layer_link) return;`. When the layer
	 * holds nothing below the background there is no entry that would put it
	 * anywhere else, and the head -- which is where it already is -- says the
	 * same thing without pretending to have moved it. */
	tail = container_of(head->link.prev, struct weston_layer_entry, link);
	if (tail->link.prev == &head->link)
		return head;

	return tail;
}

bool
winfusion_desktop_may_activate(struct weston_surface *surface)
{
	/* A surface whose placement the client states is never activated by the
	 * compositor's own policy. The client is the window manager of the
	 * desktop those surfaces belong to, and it says when the focus moves
	 * through the activate request. Surfaces the client never mentioned keep
	 * the plain xdg-shell behaviour. */
	return winfusion_desktop_role(surface) < 0;
}

bool
winfusion_desktop_can_focus(struct weston_surface *surface)
{
	int role = winfusion_desktop_role(surface);

	/* An ordinary window of a placed desktop holds the focus when the client
	 * asks for it, and so does an always-on-top application window; a
	 * structural surface (the taskbar, the tray) never does. */
	return role < 0 || role == WINFUSION_ROLE_NORMAL ||
	       role == WINFUSION_ROLE_OVERRIDE;
}

bool
winfusion_desktop_may_fullscreen(struct weston_surface *surface)
{
	/* A surface that places itself is never fullscreen: the client fixes its
	 * geometry, and the layer it picked has to win over the fullscreen
	 * layer. */
	return winfusion_desktop_role(surface) < 0;
}

bool
winfusion_desktop_may_maximize(struct weston_surface *surface)
{
	/* A surface that places itself is never maximized either, and for the
	 * same reason: a maximized window is one whose geometry the client
	 * decided, so maximizing it here would hand the same window to a second
	 * window manager that only knows about this compositor's own panels. */
	return winfusion_desktop_role(surface) < 0;
}

bool
winfusion_desktop_may_minimize(struct weston_surface *surface)
{
	/* Nor minimized: hiding the surface would hide it behind the client's
	 * back, and the client would keep believing its window is on screen.
	 * Wine itself takes a minimized window off the desktop and puts it back
	 * where it was, so the client's placement stays the last word for a
	 * minimize/restore cycle too. */
	return winfusion_desktop_role(surface) < 0;
}

/*
 * Placement helpers. They do nothing until the shell has a view for the
 * surface.
 */

static bool placement_activate(struct winfusion_surface *state);

/* What applying a placement did, for the caller to act on and to report. */
struct placement_result {
	bool moved;		/* the view was put in its layer */
	bool layer_changed;	/* ... and that layer is not the one it was in */
};

/*
 * Put the view in the layer the client picked.
 *
 * Note what this deliberately does NOT check: whether the view is mapped.
 * Being in a visible layer is the only thing that makes a weston view mapped
 * -- weston_view_move_to_layer() is the one place that sets view->is_mapped,
 * and it does so only when the target layer is in the compositor's layer
 * list. Requiring the view to be mapped before moving it therefore makes both
 * conditions each other's prerequisite, and a surface that ever ends up
 * unmapped (parked in a layer the compositor never linked, for instance)
 * could never be placed at all: every request would be dropped here and the
 * window would stay off screen for good, silently. Asking to be put in a
 * layered layer is asking to be mapped, so just ask.
 *
 * A view that is already in the layer it belongs in is left exactly where it
 * stands in that layer, and that is not an optimisation: this runs on every
 * commit, because what a client stated has to be the last word over the
 * compositor's own policy, and moving the view to the layer again would move
 * it to the top of it again. That is the bug the taskbar kept showing: the
 * order inside a layer is the order the client stated there, and it is taken
 * apart once per commit of every window if a commit puts the committing
 * window back in front. On a desktop where a window repaints every frame, the
 * last one to repaint then owns the front.
 *
 * Only a layer change has to be applied here, and a view that moves to
 * another layer needs nothing else: it is inserted at the head of the new
 * layer, which is already the front of it. Its stacking statement is left
 * spent rather than made live again -- restating it there would put the view
 * above whatever the client has raised since, in a layer where the client
 * never said it was in front.
 *
 * The desktop surface is the one surface this leaves alone in a way worth
 * spelling out. It shares the background layer with the shell client's own
 * background surface, and a client surface is inserted into a layer when it is
 * mapped -- which for the shell's background happens long before Wine's
 * desktop window exists. The layer's view list runs top to bottom and
 * winfusion_desktop_layer_entry() returns its head, so the map of the desktop
 * window puts it in front of the shell's background, which is what lets the
 * wallpaper be seen instead of a flat colour; the shell's own background keeps
 * itself at the bottom of that layer from its commit handler. Nothing here has
 * to move it for the wallpaper to show.
 */
static void
placement_apply_layer(struct winfusion_surface *state, struct shell_surface *shsurf,
		      struct placement_result *result)
{
	struct weston_view *view = shsurf->view;
	struct weston_layer_entry *entry;
	int layer;

	layer = winfusion_desktop_layer(state->surface);
	if (layer < 0 || !view)
		return;

	entry = winfusion_desktop_layer_entry(shsurf->shell, layer);

	if (view->layer_link.layer == entry->layer)
		return;

	result->layer_changed = true;

	weston_view_move_to_layer(view, entry);
	result->moved = true;
}

static void
placement_apply_position(struct winfusion_surface *state, struct shell_surface *shsurf)
{
	struct weston_view *view = shsurf->view;
	struct weston_geometry geometry;

	if (!state->has_position || !view)
		return;

	/* What the client states is the window frame, i.e. the area the
	 * compositor must show at that spot. The buffer carries the frame at
	 * its geometry origin, which is not (0, 0) whenever the client puts
	 * something outside the frame (Wine keeps the caption there while a
	 * window is maximized). Positioning the buffer origin at the stated
	 * point would then move the frame by that origin -- for a maximized
	 * Wine window, exactly its caption height, off the top of the screen.
	 * Subtract the origin so the frame lands where the client said. */
	geometry = weston_desktop_surface_get_geometry(shsurf->desktop_surface);

	weston_view_set_position(view,
				 (struct weston_coord_global){
					 .c = weston_coord(state->x - geometry.x,
							   state->y - geometry.y),
				 });
}

/*
 * The bounding box of everything the client placed, in the desktop's own
 * coordinates.
 *
 * This is the desktop: it has no surface of its own that states its size, it
 * is the sum of the surfaces the client placed on it, and the client places
 * them all relative to the desktop's origin. The desktop window is the
 * bottom-most of them and is the size of the mode the desktop last set, so it
 * is what this comes out as -- but it is measured from the surfaces rather
 * than assumed, because a desktop whose window has not been created yet, or
 * whose client stated a size for one window and not another, still has to be
 * centring correctly.
 *
 * Returns false when nothing placed has a position yet, in which case there is
 * no desktop to enlarge and nothing to centre.
 */
static bool
desktop_bounds(struct winfusion_desktop *instance, int *width, int *height)
{
	struct winfusion_surface *state;
	int x1 = INT32_MAX, y1 = INT32_MAX, x2 = INT32_MIN, y2 = INT32_MIN;
	bool any = false;

	wl_list_for_each(state, &instance->surfaces, link) {
		struct shell_surface *shsurf;
		struct weston_geometry geometry;
		int w, h;

		if (!state->has_position || !state->surface)
			continue;

		shsurf = get_shell_surface(state->surface);
		if (!shsurf || !shsurf->desktop_surface)
			continue;

		/* What the client places is the window frame, and the frame is
		 * the buffer less whatever the client put outside it -- Wine
		 * keeps the caption above the visible area while a window is
		 * maximized. Reading the frame rather than the buffer is what
		 * keeps such a window from enlarging the desktop by its caption
		 * height, and it is the same rectangle
		 * placement_apply_position() positions. */
		geometry = weston_desktop_surface_get_geometry(shsurf->desktop_surface);

		w = state->surface->width - geometry.x * 2;
		h = state->surface->height - geometry.y * 2;
		if (w <= 0 || h <= 0)
			continue;

		/* The desktop window is the desktop itself, and its size is
		 * the size of the mode the desktop last set -- which is the
		 * piece of geometry the client's factor is a statement about,
		 * so it is what the enlargement has to be computed from. It
		 * is preferred over the sum of everything the client placed,
		 * and not merely preferred: a window of the client's that is
		 * larger than the desktop -- a launcher left at the size of
		 * the mode the desktop had before -- sticks out of it, and
		 * taking the sum would enlarge the desktop, and centre it, by
		 * a rectangle the desktop does not have. */
		if (state->has_role && state->role == WINFUSION_ROLE_DESKTOP) {
			*width = w;
			*height = h;
			return true;
		}

		if (state->x < x1) x1 = state->x;
		if (state->y < y1) y1 = state->y;
		if (state->x + w > x2) x2 = state->x + w;
		if (state->y + h > y2) y2 = state->y + h;
		any = true;
	}

	if (!any || x2 <= x1 || y2 <= y1)
		return false;

	*width = x2 - x1;
	*height = y2 - y1;

	return true;
}

/*
 * The matrix that shows the desktop enlarged by the stated factor and centred
 * on the output.
 *
 * The desktop's own origin is the global origin -- the client places the
 * desktop at (0, 0) and every window of it relative to that -- so enlarging
 * about the global origin enlarges the desktop as one picture, with the
 * windows keeping their places inside it. The result has to land in the middle
 * of the output rather than in its corner, which is a translation applied
 * after the scale, and the two are folded into the one matrix the view's
 * transform list carries.
 *
 * A desktop larger than the output keeps the factor the client stated, which
 * the client only states when it is above 1: what such a desktop asks for is a
 * screen of its size, which the output cannot be made into, and shrinking it
 * would show the desktop smaller than its windows are laid out.
 */
static void
desktop_scale_matrix(struct winfusion_desktop *instance,
		     struct weston_matrix *matrix)
{
	struct weston_output *output;
	int desk_w, desk_h, shown_w, shown_h;

	weston_matrix_init(matrix);

	if (instance->scale <= 1.0)
		return;

	if (!desktop_bounds(instance, &desk_w, &desk_h))
		return;

	output = weston_shell_utils_get_default_output(instance->shell->compositor);
	if (!output || output->width <= 0 || output->height <= 0)
		return;

	shown_w = (int)round(desk_w * instance->scale);
	shown_h = (int)round(desk_h * instance->scale);

	weston_matrix_scale(matrix, instance->scale, instance->scale, 1.0f);

	/* Centre: the enlargement is about the desktop's origin, so a point of
	 * the desktop that ends up at x is moved to x * scale, and the whole
	 * picture is then slid so that it starts where the output's margin
	 * does. */
	weston_matrix_translate(matrix,
				(output->width - shown_w) / 2.0f,
				(output->height - shown_h) / 2.0f, 0.0f);
}

/*
 * Whether the enlargement is on this view, and putting it there or taking it
 * off.
 *
 * The transform lives in this state but is linked into the view's list, and
 * that is a link across two objects with different lifetimes, so the two weston
 * calls that manage such a transform cannot be used here:
 * weston_view_add_transform() starts by removing the transform from whatever
 * list it is on, which reads the link's neighbours and dereferences NULL when
 * they are not a list at all, and weston_view_remove_transform() trusts the
 * link to be on the view it was handed. Neither can be asked whether it
 * already holds it, which is the only question there is here. So the list is
 * read instead, and a link is only ever followed once it has been found in the
 * list it is on.
 */
static bool
view_holds_scale(struct weston_view *view, struct weston_transform *transform)
{
	struct weston_transform *t;

	wl_list_for_each(t, &view->geometry.transformation_list, link)
		if (t == transform)
			return true;

	return false;
}

static void
view_drop_scale(struct weston_view *view, struct weston_transform *transform)
{
	if (!view_holds_scale(view, transform))
		return;

	wl_list_remove(&transform->link);
	wl_list_init(&transform->link);

	weston_view_geometry_dirty(view);
}

static void
view_take_scale(struct weston_view *view, struct weston_transform *transform)
{
	/* The link is put into a state of its own before the view is given it,
	 * so that a link which was left unlinked -- which is what a transform
	 * that has been off, and one that was never on, both look like -- is
	 * whole and empty rather than pointing nowhere. */
	if (!view_holds_scale(view, transform)) {
		wl_list_init(&transform->link);
		wl_list_insert(&view->geometry.transformation_list,
			       &transform->link);
	}

	weston_view_geometry_dirty(view);
}

/*
 * Put the desktop's enlargement on a view, or take it off again.
 *
 * The transform object lives in the surface's own state and is added to the
 * view's list exactly once, so that stating the same factor again is a matrix
 * rewrite rather than a list change: the list is part of the view's state, and
 * churning it would dirty every view and force a full repaint on every
 * statement.
 *
 * Every surface the client placed carries the transform, including the ones
 * its layers put in different bands and the ones it never got round to giving
 * a size: what is being enlarged is the desktop they all make up, not any one
 * of them.
 */
static void
placement_apply_scale(struct winfusion_desktop *instance,
		      struct winfusion_surface *state)
{
	struct shell_surface *shsurf;
	struct weston_view *view;
	struct weston_matrix matrix;

	if (!state->surface)
		return;

	shsurf = get_shell_surface(state->surface);
	if (!shsurf || !(view = shsurf->view))
		return;

	/* A view that hangs off another one -- the sub-surface a Vulkan
	 * swapchain is attached to, the pop-up of a window -- already inherits
	 * that one's enlargement, and one of its own would enlarge it twice.
	 * What is enlarged is the desktop, and the windows the client placed
	 * on it are what that is made of.
	 *
	 * Nothing is added here, and anything that was there is taken off:
	 * that the view has a parent today does not mean it had one when this
	 * was last run, and the one thing this must never leave behind is its
	 * own enlargement on a view that is also inheriting one. */
	if (view->geometry.parent) {
		view_drop_scale(view, &state->desktop_scale);
		state->desktop_scale_added = false;
		return;
	}

	if (instance->scale <= 1.0) {
		view_drop_scale(view, &state->desktop_scale);
		state->desktop_scale_added = false;
		return;
	}

	desktop_scale_matrix(instance, &matrix);

	/* Stating the same enlargement again says nothing about this view, and
	 * the difference is not academic: taking the transform dirties the
	 * view, and a dirty view is what the placement path turns into a
	 * repaint (see the two comments on that below -- the view list is only
	 * rebuilt inside a repaint, so a rebuild that is asked for has to come
	 * with one). A window whose place is restated on every commit would
	 * then redraw the whole desktop on every commit.
	 *
	 * The matrix is rewritten every time, and a rewritten matrix is not
	 * noticed on its own: the total transform is cached and only recomputed
	 * when the view is dirtied. So an unchanged one must not be written
	 * back at all -- but the early return is only sound while the view
	 * really does still carry this transform, which is what the list is
	 * asked. */
	if (state->desktop_scale_added &&
	    view_holds_scale(view, &state->desktop_scale) &&
	    memcmp(&matrix, &state->desktop_scale.matrix, sizeof matrix) == 0)
		return;

	state->desktop_scale.matrix = matrix;
	view_take_scale(view, &state->desktop_scale);
	state->desktop_scale_added = true;
}

/* Reapply the desktop's enlargement to every surface the client placed.
 *
 * The enlargement moves every view of the desktop, and the view a client's
 * drawn content actually lives in is often not the one the shell was handed:
 * a Vulkan swapchain is a sub-surface of the window surface. So a statement
 * about the enlargement is also the moment to make sure those views were
 * measured again -- they are reached the same way a placement reaches them
 * (see placement_ensure_paint_node()).
 *
 * Nothing is forced here on the strength of the walk: the caller redraws the
 * whole output anyway, because enlarging the desktop changes where every part
 * of it lands and the area the desktop covered before is outside every view's
 * damage (see winfusion_desktop_set_scale()).
 */
static void
placement_apply_scale_all(struct winfusion_desktop *instance)
{
	struct winfusion_surface *state;

	wl_list_for_each(state, &instance->surfaces, link) {
		struct shell_surface *shsurf;

		placement_apply_scale(instance, state);

		if (!state->surface)
			continue;
		if (!(shsurf = get_shell_surface(state->surface)))
			continue;
		/* The view is what the walk starts from, and the shell has none
		 * for a surface it has not mapped yet. */
		if (!shsurf->view)
			continue;

		placement_ensure_paint_node(state, shsurf);
	}
}

/*
 * Keep a view inside the desktop.
 *
 * The desktop is the screen of the desktop it is: the client chose its size and
 * places every window of it relative to its origin, so a window that sticks out
 * of it is showing a part of itself no monitor of that desktop could show. A
 * window left at the size of the mode the desktop had before is exactly that --
 * a game changing the mode takes the desktop down to its own size with it, and
 * every window of the desktop that was laid out for the mode before is then
 * larger than the desktop.
 *
 * Leaving such a window unclipped is not merely a matter of a few pixels of it
 * being visible where nothing should be: the desktop is enlarged as one picture
 * (see placement_apply_scale()), so the window is enlarged with it and the part
 * of it that sticks out of the desktop lands in the output's margins, over the
 * area the enlargement leaves for the desktop to be centred in -- which is the
 * one area that is meant to show nothing at all. Clipping the view to the
 * desktop's rectangle is what puts the window back inside the picture, and it
 * is what a real desktop does with a window larger than its screen.
 *
 * The clip is only stated when the window is not wholly inside the desktop, and
 * only restated when it changes: weston_view_set_mask() dirties the view, and a
 * window the size of the desktop -- a covering window, the common case, and one
 * that has nothing to clip -- must not be dirtied on every commit for it.
 *
 * The rectangle weston_view_set_mask() reads is in the surface's own
 * coordinates, and the surface's origin is the frame's position less the
 * geometry origin -- the same pair placement_apply_position() takes from the
 * state, so the two agree about where the frame is.
 */
static bool
desktop_clip_rect(struct winfusion_desktop *instance,
		  struct winfusion_surface *state, struct shell_surface *shsurf,
		  int *x, int *y, int *w, int *h)
{
	struct weston_geometry geometry;
	int desk_w, desk_h, frame_w, frame_h;

	if (!state->has_position || !state->surface)
		return false;

	if (!desktop_bounds(instance, &desk_w, &desk_h))
		return false;

	geometry = weston_desktop_surface_get_geometry(shsurf->desktop_surface);

	frame_w = state->surface->width - geometry.x * 2;
	frame_h = state->surface->height - geometry.y * 2;
	if (frame_w <= 0 || frame_h <= 0)
		return false;

	if (state->x >= 0 && state->y >= 0 &&
	    state->x + frame_w <= desk_w && state->y + frame_h <= desk_h)
		return false;

	*x = geometry.x - state->x;
	*y = geometry.y - state->y;
	*w = desk_w;
	*h = desk_h;

	return true;
}

static void
placement_apply_clip(struct winfusion_desktop *instance,
		     struct winfusion_surface *state)
{
	struct shell_surface *shsurf;
	struct weston_view *view;
	int x, y, w, h;

	if (!state->surface)
		return;

	shsurf = get_shell_surface(state->surface);
	if (!shsurf || !(view = shsurf->view))
		return;

	/* A view that hangs off another one inherits its parent's clip -- weston
	 * transfers a parent's scissor to its children -- and weston refuses to
	 * set a mask on a view that has a parent at all. */
	if (view->geometry.parent)
		return;

	if (!desktop_clip_rect(instance, state, shsurf, &x, &y, &w, &h)) {
		if (state->desktop_clip_added) {
			weston_view_set_mask_infinite(view);
			state->desktop_clip_added = false;
			state->desktop_clip.x = 0;
			state->desktop_clip.y = 0;
			state->desktop_clip.w = 0;
			state->desktop_clip.h = 0;
		}
		return;
	}

	if (state->desktop_clip_added &&
	    state->desktop_clip.x == x && state->desktop_clip.y == y &&
	    state->desktop_clip.w == w && state->desktop_clip.h == h)
		return;

	weston_view_set_mask(view, x, y, w, h);

	state->desktop_clip.x = x;
	state->desktop_clip.y = y;
	state->desktop_clip.w = w;
	state->desktop_clip.h = h;
	state->desktop_clip_added = true;
}

/* Reapply the desktop's clip to every surface the client placed. */
static void
placement_apply_clip_all(struct winfusion_desktop *instance)
{
	struct winfusion_surface *state;

	wl_list_for_each(state, &instance->surfaces, link)
		placement_apply_clip(instance, state);
}

/*
 * Apply the place in the layer the client stated, once.
 *
 * The client states it the way winex11 asks a window manager to raise an X
 * window: with no sibling and below = 0, meaning "this surface is in front of
 * its layer now". A statement about being in front is a statement about what
 * the client just did, not about where the surface stands -- the next raise
 * anywhere takes the front away from it again -- so it must be applied when it
 * arrives and never be applied again afterwards. That is what
 * stacking_applied guards, and it is the second half of keeping the order on
 * screen; placement_apply_layer() is the first.
 *
 * The sibling form stays in the protocol for clients that know their own
 * neighbour, but is not used by any of them: a sibling can only be a surface
 * of the same client, and a window's neighbour on a Wine desktop is as likely
 * to be the taskbar or another application, which is a different one.
 */
static void
placement_apply_stacking(struct winfusion_surface *state, struct shell_surface *shsurf)
{
	struct weston_view *view = shsurf->view;
	struct weston_view *sibling_view;
	struct weston_layer_entry *head;

	if (!state->has_stacking || state->stacking_applied ||
	    !view || !weston_view_is_mapped(view))
		return;

	/* Stacking is stated relative to a layer, so a view that is in none has
	 * nothing to be stacked against. */
	if (!view->layer_link.layer)
		return;

	/* Whatever comes of it below -- including a statement this layer cannot
	 * honour, and a view that is already where it was asked to be -- the
	 * statement is spent. Applying it again on the next commit, or on the
	 * next request that re-applies what the surface stated, would take the
	 * front back from whichever window was raised since. */
	state->stacking_applied = true;

	if (state->sibling) {
		sibling_view = state->sibling->surface ?
			get_default_view(state->sibling->surface) : NULL;

		/* Stated relative to a surface that is gone: leave the order
		 * alone rather than invent one. */
		if (!sibling_view || sibling_view == view)
			return;

		/* Stacking never moves a surface to another layer. */
		if (sibling_view->layer_link.layer != view->layer_link.layer)
			return;

		/* The view list of a layer runs top to bottom, so inserting
		 * right after an entry lands just below it, and inserting
		 * right before it lands just above it. A view already linked
		 * next to its sibling is already where it was asked to be, and
		 * moving it there again would only churn the layer. */
		if (state->below) {
			if (view->layer_link.link.prev ==
			    &sibling_view->layer_link.link)
				return;
			weston_view_move_to_layer(view,
						  &sibling_view->layer_link);
		} else {
			if (view->layer_link.link.next ==
			    &sibling_view->layer_link.link)
				return;
			weston_view_move_before_layer_entry(view,
							    &sibling_view->layer_link);
		}
		return;
	}

	/* No sibling: the request is about the two ends of the surface's own
	 * layer. The list runs top to bottom and its sentinel entry is the top
	 * end, so the request is to the head or to the tail of the list. */
	head = &view->layer_link.layer->view_list;
	if (state->below) {
		if (view->layer_link.link.next == &head->link)
			return;
		weston_view_move_before_layer_entry(view, head);
	} else {
		if (view->layer_link.link.prev == &head->link)
			return;
		weston_view_move_to_layer(view, head);
	}
}

/*
 * Ask every output for a full repaint.
 *
 * Damage is what tells the renderer which parts of the output to redraw, and
 * moving a view into a layer produces none of it: that bookkeeping returns
 * early while the view's transform is still dirty, and it schedules no
 * repaint either. Damage on its own is not enough to bring a view that has
 * never been painted back, though -- see placement_ensure_paint_node() for
 * the other half -- which is why the two are always asked for together.
 *
 * weston_output_damage() is exactly the two steps below, but it is not
 * exported, while both of them are.
 */
static void
force_full_repaint(struct weston_surface *surface)
{
	struct weston_output *output;

	wl_list_for_each(output, &surface->compositor->output_list, link) {
		output->full_repaint_needed = true;
		weston_output_schedule_repaint(output);
	}
}

/* The same, for a change that belongs to no one surface. */
static void
force_full_repaint_all(struct weston_compositor *compositor)
{
	struct weston_output *output;

	wl_list_for_each(output, &compositor->output_list, link) {
		output->full_repaint_needed = true;
		weston_output_schedule_repaint(output);
	}
}

/*
 * Make sure the view is not merely in the scene graph but actually painted,
 * and say whether that took flagging it -- in which case a repaint has to be
 * forced for it (see the caller).
 *
 * Being in a layer is not the same as being painted. The renderer walks the
 * output's *paint node* list, not the compositor's view list, and a view owns
 * a paint node only after weston_output_build_z_order_list() has run over it.
 * That in turn runs only when the output has been flagged for it, and exactly
 * two things flag it: a view list rebuild -- which is what moving the view
 * into its layer asks for, once -- and a later change of the view's
 * output_mask. A view that is placed while its surface is still being set up
 * can therefore be measured once (against an empty surface, or before the
 * shell has mapped it), be denied a paint node, and then never be looked at
 * again: it is in the view list, but in no damage and in no paint node list.
 *
 * Damage cannot recover that on its own, which is why a full repaint asked
 * for on the placement alone was not enough to make the desktop appear: the
 * renderer does not know the view exists, so there is nothing for it to paint
 * in the damaged region, however large. The desktop showed up only once an
 * unrelated window rebuilt the view list for its own reasons.
 *
 * weston_view_geometry_dirty() is the public call that flags both of the
 * things that are missing at once: it marks the view's transform dirty again,
 * so the next rebuild measures it against the buffer it now has, and it asks
 * for the view list to be rebuilt, which is what makes that rebuild -- and
 * with it the z order build and the paint node -- happen at all.
 *
 * Flagging is not enough on its own, though, and this is the part worth
 * spelling out, because it is silent when it goes wrong. Two different
 * numbers have to be right before a view can be painted at all:
 *
 *  - output_mask says which outputs the view covers, and the z order build
 *    skips, silently and without a log, any view whose mask does not have
 *    the output's bit: `if (!(view->output_mask & (1u << output->id)))
 *    continue;`. A view with mask 0 is simply never given a paint node.
 *
 *  - output_mask is computed only by weston_view_update_transform(), and that
 *    function returns immediately unless the view's transform is dirty.
 *
 * A view that is placed while its surface still has no buffer has an empty
 * bounding box, so the very first measurement -- the one weston_view_move_to_layer()
 * makes, and the one the shell makes while mapping -- reads an area of zero
 * and stores mask 0. The transform is left clean, so every later call to
 * weston_view_update_transform() returns early, and the mask never gets a
 * second look. The view stays in the layer, in the view list, and out of the
 * screen, until something unrelated moves it and happens to dirty its
 * transform.
 *
 * So the dirty flag is followed immediately by the recomputation it was
 * asking for, rather than being left to the next rebuild to notice. The
 * recomputation is what turns mask 0 into the output's bit -- and going
 * through weston_view_set_output_mask() it flags paint_node_list_needs_rebuild
 * for the outputs it newly covers, so the z order build and the paint node
 * follow from it directly.
 *
 * It is asked for only while the view owns no paint node, so a window that is
 * already painted -- every frame of a game -- never pays for it, and not at
 * all before the surface carries a buffer: a view with no content is dropped
 * from the z order list on purpose, and asking for a repaint on each of its
 * commits would spend a frame on something that cannot appear anyway.
 *
 * It is not asked only about the view the client placed. A sub-surface is a
 * view of its own with a transform of its own, and it is where a client that
 * draws through one keeps the thing it actually draws into: a Vulkan
 * swapchain lives in a sub-surface of the window surface, with the window
 * surface itself carrying nothing but what Wine painted into its device
 * context. Asking only about the shell's view for the surface the client
 * placed never looked at such a view, so a sub-surface view that ended up
 * with mask 0 stayed in the view list, out of every paint node list, and
 * received no frame callback and no presentation feedback for as long as it
 * lived. The client's present loop then blocks on the compositor while its
 * last frame stays frozen on the screen, which is the report this was written
 * for.
 *
 * The views that belong to this one are the ones whose parent_view points
 * back at it. A surface has more than one view only when it has more than one
 * parent, so that check is part of the walk rather than an optimisation.
 *
 * Only a view that is mapped, whose surface carries content and that is not
 * being painted is touched: a sub-surface that is simply not on screen yet is
 * not this function's business, and a view that is already painted -- every
 * frame of a game -- costs one empty list check.
 */
static bool
view_is_unpainted(struct weston_view *view)
{
	if (!weston_view_is_mapped(view) ||
	    !weston_surface_is_mapped(view->surface) ||
	    !weston_surface_has_content(view->surface))
		return false;

	/* Only "no paint node at all" is this function's business.
	 *
	 * A view that owns a paint node is in the scene graph, and the states
	 * that are "not on screen" beyond that cannot be told apart from here.
	 * weston_output_repaint() skips a paint node whose *visible region* is
	 * empty, and paint_node_update_late() clears output_visibility_mask for
	 * exactly that condition -- but a view that is merely covered by an
	 * opaque view above it arrives at the same state, and there a client
	 * waiting for a frame callback is supposed to wait: that is what frame
	 * throttling is. Treating that as a fault dirties the view and asks for
	 * a whole-output repaint on every commit of every covered window, which
	 * is a repaint storm rather than a rescue.
	 *
	 * So the test stays the one without a false positive: a view with no
	 * paint node is in no paint node list at all, and is skipped both by the
	 * z order build and by the repaint. */
	return !view_has_paint_node(view);
}

static bool
ensure_descendant_paint_nodes(struct weston_view *view)
{
	struct weston_view *child;
	pixman_box32_t bb;
	bool touched = false;

	if (view_is_unpainted(view)) {
		weston_view_geometry_dirty(view);
		weston_view_update_transform(view);

		bb = *pixman_region32_extents(&view->transform.boundingbox);
		weston_log("winfusion-desktop: rescued sub-surface view %p "
			   "(surface %p, label %s): pn=%d mask=%#x vis=%#x "
			   "bb=%dx%d\n",
			   view, view->surface,
			   view->surface->label ? view->surface->label : "(none)",
			   view_has_paint_node(view), view->output_mask,
			   view->output_visibility_mask,
			   bb.x2 - bb.x1, bb.y2 - bb.y1);

		touched = true;
	}

	wl_list_for_each(child, &view->geometry.child_list,
			 geometry.parent_link) {
		if (child->parent_view != view)
			continue;
		if (ensure_descendant_paint_nodes(child))
			touched = true;
	}

	return touched;
}

static bool
placement_ensure_paint_node(struct winfusion_surface *state,
			    struct shell_surface *shsurf)
{
	struct weston_view *view = shsurf->view;
	bool touched = false;

	if (!weston_surface_is_mapped(state->surface) ||
	    !weston_surface_has_content(state->surface))
		return false;

	if (view_is_unpainted(view)) {
		weston_view_geometry_dirty(view);
		weston_view_update_transform(view);

		touched = true;
	}

	/* The view the renderer actually sees is often not this one but a
	 * sub-surface of it, so the walk has to reach that far. */
	if (ensure_descendant_paint_nodes(view))
		touched = true;

	return touched;
}

/*
 * Name the layer a view is in, for the report below.
 *
 * Which layer a view ended up in is the whole subject of the band the client
 * put it in, and a pointer does not say it: the client asks for a band by
 * number, so the log has to answer "did this surface land in that band", and
 * that is unreadable when the field is an address.
 */
static const char *
layer_name(struct desktop_shell *shell, struct weston_layer *layer)
{
	if (!layer) return "none";
	if (layer == &shell->background_layer) return "background";
	if (layer == &shell->panel_layer) return "panel";
	if (layer == &shell->fullscreen_layer) return "fullscreen";
	if (layer == &shell->input_panel_layer) return "input-panel";
	if (layer == &shell->lock_layer) return "lock";
	if (layer == &get_current_workspace(shell)->layer) return "workspace";

	return "other";
}

/*
 * Describe the placement state of a surface the client places, on a single
 * line.
 *
 * Temporary diagnostic, kept until the "the desktop only appears once
 * something else is opened" report is settled on a device. It is called on
 * every commit as well as on every request, so it does not print every time:
 * it prints whenever any of the numbers below that decide whether the view
 * can be painted changes, and otherwise at most once per second. A
 * transition is therefore never hidden behind the limit -- which matters,
 * because the whole question is whether a handful of these numbers ever
 * reach the values that make a view paintable.
 *
 * The numbers, in the order they appear:
 *
 *   role     the placement role the client stated, or -1 for none
 *   layer    the layer the client asked for
 *   vlay     the layer the view is actually in, right now
 *   bp       where the view sits in the background layer: 0 is the topmost
 *            view there, -1 means the view is not in that layer at all
 *   bgn      how many views the background layer holds, the shell's own
 *            background included
 *   mapped   weston_view_is_mapped(view)
 *   smapped  weston_surface_is_mapped(surface) -- a view is mapped by being
 *            put in a visible layer, a surface by carrying a buffer
 *   content  the surface has a buffer
 *   pn       the view owns a paint node, i.e. the compositor has painted it
 *   mask     view->output_mask: zero means the z order build skips the view
 *            without a word, whatever else is true of it
 *   bb       the size of the view's bounding box: an empty one is what
 *            produces mask 0 in the first place, so it says whether the
 *            measurement was of the buffer that is on screen now
 *   iso      the surface's buffer carries no alpha, i.e. the whole surface is
 *            opaque by construction
 *   opq      the size of the opaque region the view claims. This is the one
 *            number that can hide a view that is otherwise perfectly
 *            paintable: the renderer does not paint a view that is fully
 *            covered by an opaque one above it, so a view that claims to be
 *            opaque without being so -- an alpha-carrying buffer that GDI
 *            left at zero alpha -- hides everything below it and draws
 *            nothing itself, and what shows through is then the compositor's
 *            cleared output rather than any colour in this stack. A view with
 *            no paint node is not painted either, but a view that is painted
 *            and transparent looks exactly the same on screen
 *   td       view->transform.dirty: a clean transform is never remeasured
 *   vlb      compositor->view_list_needs_rebuild
 *   pnr      output->paint_node_list_needs_rebuild
 *   moved    the request moved the view this time
 *   lchg     the request changed the view's layer this time
 *
 * A healthy desktop window reads: bp=0, smapped=1, content=1, pn=1, mask
 * with the output's bit set, bb the size of the output, its opq no larger
 * than its bb, and -- when its opq does cover bb -- iso=1, i.e. a buffer
 * without alpha to back the claim up.
 */
static void
report_placement(struct winfusion_surface *state, struct shell_surface *shsurf,
		 int layer, const struct placement_result *result)
{
	struct weston_view *view = shsurf->view;
	struct weston_output *output = view->output;
	time_t now = time(NULL);
	int bp, mapped, smapped, content, pn, vlb, pnr, iso;
	pixman_box32_t bb, opq;
	bool changed;

	bp = background_layer_index(shsurf->shell, view);
	mapped = weston_view_is_mapped(view);
	smapped = weston_surface_is_mapped(state->surface);
	content = weston_surface_has_content(state->surface);
	pn = view_has_paint_node(view);
	vlb = state->surface->compositor->view_list_needs_rebuild;
	pnr = output ? output->paint_node_list_needs_rebuild : false;
	iso = state->surface->is_opaque;
	bb = *pixman_region32_extents(&view->transform.boundingbox);
	opq = *pixman_region32_extents(&view->transform.opaque);

	changed = !state->reported.valid ||
		  state->reported.layer != layer || state->reported.bp != bp ||
		  state->reported.mapped != mapped ||
		  state->reported.smapped != smapped ||
		  state->reported.content != content ||
		  state->reported.pn != pn || state->reported.vlb != vlb;

	if (!changed && now == state->reported.at)
		return;

	state->reported.valid = true;
	state->reported.at = now;
	state->reported.layer = layer;
	state->reported.bp = bp;
	state->reported.mapped = mapped;
	state->reported.smapped = smapped;
	state->reported.content = content;
	state->reported.pn = pn;
	state->reported.vlb = vlb;

	weston_log("winfusion-desktop: state label=%s role=%d layer=%d vlay=%s "
		   "bp=%d bgn=%d mapped=%d smapped=%d content=%d pn=%d mask=%#x "
		   "s=%dx%d at=%d,%d bb=%dx%d+%d+%d clip=%dx%d iso=%d opq=%dx%d "
		   "alpha=%.2f td=%d vlb=%d pnr=%d moved=%d lchg=%d\n",
		   state->surface->label ? state->surface->label : "(none)",
		   state->has_role ? state->role : -1,
		   layer, layer_name(shsurf->shell, view->layer_link.layer),
		   bp, background_layer_count(shsurf->shell),
		   mapped, smapped, content, pn,
		   (unsigned int)view->output_mask,
		   state->surface->width, state->surface->height,
		   state->x, state->y,
		   bb.x2 - bb.x1, bb.y2 - bb.y1, bb.x1, bb.y1,
		   state->desktop_clip.w, state->desktop_clip.h,
		   iso,
		   opq.x2 - opq.x1, opq.y2 - opq.y1,
		   (double)view->alpha,
		   view->transform.dirty, vlb, pnr,
		   result->moved, result->layer_changed);
}

/*
 * Whether the compositor's keyboard focus has gone to nothing at all.
 *
 * Every seat that has a keyboard is asked, and the answer is only yes when
 * none of them is focused on a surface: a seat whose focus is another window
 * is a seat somebody is listening to, and a window that was given the focus
 * and lost it to another window must not take it back. What this is for is
 * the case the client cannot state and cannot see: the focused surface was
 * destroyed, or the seat was reset, and the focus is on nobody.
 */
static bool
seat_keyboard_focus_is_none(struct weston_compositor *compositor)
{
	struct weston_seat *seat;
	bool seen = false;

	wl_list_for_each(seat, &compositor->seat_list, link) {
		struct weston_keyboard *keyboard = weston_seat_get_keyboard(seat);

		if (!keyboard)
			continue;
		seen = true;
		if (keyboard->focus)
			return false;
	}

	return seen;
}

static void
placement_apply(struct winfusion_surface *state)
{
	struct placement_result result = { false, false };
	struct shell_surface *shsurf;
	bool needs_paint_node;
	int layer;

	if (!state->surface)
		return;

	shsurf = get_shell_surface(state->surface);
	layer = winfusion_desktop_layer(state->surface);

	/* The client stated a placement but the shell has no view for that
	 * surface yet, so there is nothing to apply. The client is told to
	 * state it again once the surface is mapped. */
	if (!shsurf || !shsurf->view)
		return;

	/* The layer comes first: the stacking position is relative to it. */
	placement_apply_layer(state, shsurf, &result);
	placement_apply_position(state, shsurf);
	placement_apply_stacking(state, shsurf);

	/* The desktop's enlargement, which is a property of the desktop rather
	 * than of this surface, but is carried by every surface of it and so is
	 * (re)applied here: a surface the client places after the factor was
	 * stated, and one whose view the shell has only just made, would
	 * otherwise never be given it. Stating the same factor again is a
	 * matrix rewrite and costs no repaint of its own. */
	placement_apply_scale(state->owner, state);

	/* The desktop's clip likewise, and after the position this placement
	 * just restated: the clip is the desktop's rectangle expressed in the
	 * surface's coordinates, which is a rectangle that moves with the view.
	 * A window the client moved back inside the desktop gets its clip taken
	 * off here too. */
	placement_apply_clip(state->owner, state);

	/* Being in the scene graph is not the same as being on the screen, and
	 * two separate things have to hold before the view can be painted:
	 *
	 *  - the view must own a paint node, because the renderer walks the
	 *    paint node list rather than the view list. Creating one is the job
	 *    of placement_ensure_paint_node(), which reports back whether it had
	 *    to flag the view for it;
	 *
	 *  - the region it covers has to be damaged, which is what the repaint
	 *    below asks for. A newly created paint node damages nothing by
	 *    itself -- it is only flushed once the surface carries damage of its
	 *    own -- so the flag and the repaint are both needed, and neither
	 *    alone is enough.
	 *
	 * A layer change always needs the repaint; a view that is already in the
	 * layer it belongs in needs one while it has yet to be painted at all.
	 * Both are asked for only when something actually changed, so a window
	 * that is already painted -- every frame of a game -- never pays for
	 * this. */
	needs_paint_node = placement_ensure_paint_node(state, shsurf);

	/* The third thing that can be pending here is the view list itself.
	 *
	 * A view list rebuild -- and with it the measure of every view on it,
	 * and the z order build that follows -- happens only inside a repaint:
	 * weston_compositor_build_view_list() is called from the repaint path.
	 * weston_view_geometry_dirty() therefore only asks for half of what it
	 * needs: it raises compositor->view_list_needs_rebuild and leaves the
	 * repaint to whoever was going to cause one anyway, and it does not
	 * schedule one at all.
	 *
	 * Asking for a repaint whenever that flag is set looks like the answer
	 * and is not. The flag is global to the compositor and it stays set from
	 * the first view that was dirtied until the next repaint rebuilds the
	 * list, so on a desktop with a few windows committing it is set nearly
	 * all the time -- and this function runs on *every* commit of every
	 * surface the client places (winfusion_desktop_reapply_placement()).
	 * Reading it here therefore turned every commit of every window into a
	 * whole-output repaint: a full redraw of the picture several times a
	 * second, on top of whatever the clients are already asking for, which
	 * is a great way to saturate the present path and leave the screen
	 * showing the one frame it managed to get out.
	 *
	 * So the repaint is asked for on what this placement actually changed --
	 * a layer, or a view that had to be flagged for painting -- and nothing
	 * else. A placement that only restated what was already true is a no-op,
	 * and a no-op does not owe the output a repaint. */
	if (result.layer_changed || needs_paint_node)
		force_full_repaint(state->surface);

	/* A window the client places so that it covers the desktop is the one
	 * the user is looking at, and it is given the focus here.
	 *
	 * The focus is the compositor's to give and not the client's to state:
	 * what the client states is where a window goes and that it is in
	 * front, and Wine's own agreement about the focus arrives the other way
	 * round -- the keyboard focus this gives the window is what the driver
	 * turns into WM_WAYLAND_SET_FOREGROUND, which is what makes Wine's
	 * foreground window the one the user is looking at. So a window that is
	 * never given the focus is a window Wine never makes the foreground
	 * one, and a game waits for that before it draws its first frame: full
	 * screen, nothing before the user touches the screen, and the whole
	 * desktop painted by the first frame only. That is what a window of a
	 * desktop the compositor draws used to get for free from the window
	 * manager this replaces, and it is not something the client can ask for
	 * on its own -- it only ever asks once it already has the focus (see
	 * WAYLAND_ActivateWindow()).
	 *
	 * Owed for as long as the window is the one covering the desktop, and
	 * not only on the change into that layer. The shell puts a placed view
	 * in the layer the client stated as soon as it maps it -- map() calls
	 * shell_surface_update_layer() before it reapplies the placement -- so a
	 * window that was stated as covering the desktop before it had a view
	 * never sees a layer change, and the edge-triggered rule owed it nothing
	 * at all: full screen, first frame waiting for a focus nobody was going
	 * to give, and it came alive only when the user clicked something.
	 * focus_given keeps the rule from giving the focus more than once per
	 * stay in that layer, so a game is not taken out of the focus it holds
	 * by another window of its own repainting.
	 *
	 * The window also keeps the focus: a seat whose keyboard focus has gone
	 * to nobody -- the focused surface was destroyed, the seat was reset --
	 * is given it again. That is the case the client can neither state nor
	 * see, and without it the window stays on screen and out of the keyboard
	 * for good. A focus that moved to another window is left alone, because
	 * that window is a window somebody is listening to; this is not a
	 * focus-stealing policy, it is the client's foreground window being kept
	 * reachable. placement_activate() refuses a focus it cannot give, so a
	 * wish is kept across the placements in between and spent at whichever
	 * one follows. */
	if (layer == WINFUSION_LAYER_FULLSCREEN)
	{
		if (!state->focus_given && !state->focus_pending)
		{
			state->focus_pending = true;
			weston_log("winfusion-desktop: fullscreen focus owed surface=%p label=%s\n",
				   state->surface,
				   state->surface->label ? state->surface->label : "(none)");
		}
		else if (state->focus_given &&
			 seat_keyboard_focus_is_none(state->surface->compositor))
		{
			state->focus_pending = true;
			weston_log("winfusion-desktop: fullscreen focus re-owed surface=%p label=%s\n",
				   state->surface,
				   state->surface->label ? state->surface->label : "(none)");
		}
	}
	else if (state->focus_pending || state->focus_given)
	{
		/* Not covering the desktop any more: the wish is spent, and a
		 * new stay in that layer owes a new focus. */
		state->focus_pending = false;
		state->focus_given = false;
	}

	if (state->focus_pending && placement_activate(state))
	{
		weston_log("winfusion-desktop: fullscreen focus given surface=%p label=%s\n",
			   state->surface,
			   state->surface->label ? state->surface->label : "(none)");
		state->focus_pending = false;
		state->focus_given = true;
	}

	report_placement(state, shsurf, layer, &result);

	/* Temporary, with the dump itself. The shell's own background is the
	 * one view in that layer nothing ever re-places -- it goes in once, on
	 * its first commit -- so a placement that changed something is the
	 * moment its paint node and output_mask are worth seeing: those are
	 * what decide whether the view *below* the one being placed is on
	 * screen at all. */
	if (result.moved || result.layer_changed || needs_paint_node)
		winfusion_desktop_log_background_layer(shsurf->shell, "place");
}

void
winfusion_desktop_reapply(struct weston_surface *surface)
{
	struct winfusion_surface *state = state_for_surface(surface);

	if (!state)
		return;

	placement_apply(state);

	/* A surface that was asked for the focus before it was mapped gets it
	 * now. */
	if (state->owner && state->owner->foreground == state)
		placement_activate(state);
}

void
winfusion_desktop_reapply_placement(struct weston_surface *surface)
{
	struct winfusion_surface *state = state_for_surface(surface);

	/* Whatever the compositor's own policy did to the surface, the
	 * placement the client stated is the last word: the client is the window
	 * manager of the desktop those surfaces belong to. */
	if (state)
		placement_apply(state);
}

void
winfusion_desktop_raise(struct weston_surface *surface)
{
	struct winfusion_surface *state = state_for_surface(surface);
	struct shell_surface *shsurf;
	struct weston_view *view;
	struct weston_layer_entry *head;

	if (!state || !state->surface)
		return;

	shsurf = get_shell_surface(state->surface);
	if (!shsurf)
		return;

	view = shsurf->view;
	if (!view || !weston_view_is_mapped(view) || !view->layer_link.layer)
		return;

	/* The view list of a layer runs top to bottom, so inserting at its head
	 * puts the view on top of everything else in that layer. That is what
	 * desktop-shell's own activation does through
	 * shell_surface_update_layer(), and it is deliberately limited to the
	 * layer the client picked: raising never moves a surface to another
	 * layer, so a window can never jump over the taskbar. */
	head = &view->layer_link.layer->view_list;
	if (view->layer_link.link.prev == &head->link)
		return;

	weston_view_move_to_layer(view, head);
}

/*
 * Give this surface the focus, and report whether it was given.
 *
 * The refusals are the ones desktop-shell's own policy would make: a
 * structural surface is never the foreground, and a view that is not on
 * screen has nothing to give the focus to. The latter is what the caller
 * keeps its wish for -- see placement_apply().
 */
static bool
placement_activate(struct winfusion_surface *state)
{
	struct shell_surface *shsurf;
	struct weston_seat *seat;
	bool given = false;

	if (!state->surface)
		return false;

	/* A structural surface is never the foreground, exactly as when the
	 * compositor's own policy would have decided to activate it. */
	if (!winfusion_desktop_can_focus(state->surface))
		return false;

	shsurf = get_shell_surface(state->surface);
	if (!shsurf || !shsurf->view)
		return false;

	if (!weston_view_is_mapped(shsurf->view))
		return false;

	wl_list_for_each(seat, &shsurf->shell->compositor->seat_list, link)
	{
		activate(shsurf->shell, shsurf->view, seat,
			 WESTON_ACTIVATE_FLAG_CONFIGURE);
		given = true;
	}

	return given;
}

/*
 * Protocol requests.
 *
 * The implementations are declared ahead of their definitions because the
 * stacking request checks that an incoming object really is one of ours with
 * wl_resource_instance_of(), which needs the implementation table.
 */

static void winfusion_surface_destroy(struct wl_client *client, struct wl_resource *resource);
static void winfusion_surface_set_role(struct wl_client *client, struct wl_resource *resource, uint32_t role);
static void winfusion_surface_set_position(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y);
static void winfusion_surface_set_layer(struct wl_client *client, struct wl_resource *resource, uint32_t layer);
static void winfusion_surface_set_stacking(struct wl_client *client, struct wl_resource *resource, struct wl_resource *sibling_resource, int32_t below);
static void winfusion_surface_activate(struct wl_client *client, struct wl_resource *resource);

static const struct zwp_winfusion_surface_v1_interface
winfusion_surface_implementation = {
	.destroy = winfusion_surface_destroy,
	.set_role = winfusion_surface_set_role,
	.set_position = winfusion_surface_set_position,
	.set_layer = winfusion_surface_set_layer,
	.set_stacking = winfusion_surface_set_stacking,
	.activate = winfusion_surface_activate,
};

static void
winfusion_surface_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
winfusion_surface_set_role(struct wl_client *client, struct wl_resource *resource,
			   uint32_t role)
{
	struct winfusion_surface *state = wl_resource_get_user_data(resource);

	if (!state)
		return;

	if (role > WINFUSION_ROLE_OVERRIDE) {
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_METHOD,
				       "winfusion_surface_v1.set_role: unknown role %u",
				       role);
		return;
	}

	weston_log("winfusion-desktop: set_role %u surface=%p label=%s\n",
		   role, state->surface,
		   state->surface && state->surface->label ?
		   state->surface->label : "(none)");

	/* A window can be made always-on-top, or stop being it, at any time,
	 * so the role is not a one-shot: the last one stated wins. */
	if (state->has_role && state->role == (int)role)
		return;

	state->has_role = true;
	state->role = role;
	placement_apply(state);
}

static void
winfusion_surface_set_position(struct wl_client *client, struct wl_resource *resource,
			       int32_t x, int32_t y)
{
	struct winfusion_surface *state = wl_resource_get_user_data(resource);

	if (!state)
		return;

	if (state->has_position && state->x == x && state->y == y)
		return;

	state->has_position = true;
	state->x = x;
	state->y = y;
	placement_apply(state);
}

static void
winfusion_surface_set_layer(struct wl_client *client, struct wl_resource *resource,
			    uint32_t layer)
{
	struct winfusion_surface *state = wl_resource_get_user_data(resource);

	if (!state)
		return;

	if (layer > WINFUSION_LAYER_FULLSCREEN) {
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_METHOD,
				       "winfusion_surface_v1.set_layer: unknown layer %u",
				       layer);
		return;
	}

	weston_log("winfusion-desktop: set_layer %u surface=%p label=%s\n",
		   layer, state->surface,
		   state->surface && state->surface->label ?
		   state->surface->label : "(none)");

	if (state->has_layer && state->layer == (int)layer)
		return;

	state->has_layer = true;
	state->layer = layer;
	placement_apply(state);
}

static void
winfusion_surface_set_stacking(struct wl_client *client, struct wl_resource *resource,
			       struct wl_resource *sibling_resource, int32_t below)
{
	struct winfusion_surface *state = wl_resource_get_user_data(resource);
	struct winfusion_surface *sibling = NULL;

	if (!state)
		return;

	if (sibling_resource) {
		if (!wl_resource_instance_of(sibling_resource,
					     &zwp_winfusion_surface_v1_interface,
					     &winfusion_surface_implementation)) {
			wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
					       "winfusion_surface_v1.set_stacking: bad sibling");
			return;
		}
		sibling = wl_resource_get_user_data(sibling_resource);
		if (!sibling || sibling->owner != state->owner) {
			wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
					       "winfusion_surface_v1.set_stacking: foreign sibling");
			return;
		}
	}

	if (sibling == state)
		sibling = NULL;

	/* Temporary, with the report in placement_apply(): whether the client
	 * states an order at all, and what it states it against, is the other
	 * half of the "who is in front" question and is not visible anywhere
	 * else. A window Wine never raises -- the taskbar -- must never show up
	 * here, and every line that does appear has to be followed by the view
	 * actually moving (report ... moved=1 lchg=0) or by nothing being
	 * needed because it is already in front. */
	weston_log("winfusion-desktop: set_stacking surface=%p label=%s "
		   "sibling=%p sibling_label=%s below=%d prev_applied=%d\n",
		   state->surface,
		   state->surface && state->surface->label ?
		   state->surface->label : "(none)",
		   sibling ? sibling->surface : NULL,
		   sibling && sibling->surface && sibling->surface->label ?
		   sibling->surface->label : "(none)",
		   below != 0, state->stacking_applied);

	/* A statement is spent by being applied, and this is a new one: the same
	 * one stated again is the client raising the same window a second time,
	 * so it has to be applied again too. */
	state->stacking_applied = false;
	state->has_stacking = true;
	state->sibling = sibling;
	state->below = below != 0;
	placement_apply(state);
}

static void
winfusion_surface_activate(struct wl_client *client, struct wl_resource *resource)
{
	struct winfusion_surface *state = wl_resource_get_user_data(resource);

	if (!state)
		return;

	/* Temporary, with the report in placement_apply(). This request is the
	 * only way a raise that Wine did not restack for ever reaches the
	 * compositor -- the taskbar button path is the one that depends on it
	 * (click_taskbar_button() -> SetForegroundWindow()) -- so whether it
	 * arrives, and for which window, is worth seeing on a device. */
	weston_log("winfusion-desktop: activate surface=%p label=%s canfocus=%d\n",
		   state->surface,
		   state->surface && state->surface->label ?
		   state->surface->label : "(none)",
		   state->surface && winfusion_desktop_can_focus(state->surface));

	if (state->owner)
		state->owner->foreground = state;

	placement_activate(state);
}

/*
 * Object lifetime. A wl_resource cannot be shared between two protocol
 * objects, so both the resource and our own state are torn down here.
 */

/*
 * Every path that frees a winfusion_surface must call this first.
 *
 * state->sibling is a bare pointer with no reference count behind it: it is
 * only ever set from a wl_resource that the client holds open, so the surface
 * it names stays alive for as long as the client keeps the statement, and a
 * wl_resource may not be shared between two protocol objects. The one hole in
 * that reasoning is our own side -- freeing a state whose address another
 * state still stores leaves that pointer dangling, and placement_apply()
 * would then read freed memory and move a view next to it. There is exactly
 * one caller today, winfusion_surface_destroy_resource(), which runs before
 * the state is freed; keep it that way.
 */
static void
winfusion_surface_clear_sibling_references(struct winfusion_surface *dead)
{
	struct winfusion_desktop *instance = dead->owner;
	struct winfusion_surface *state;

	if (!instance)
		return;

	wl_list_for_each(state, &instance->surfaces, link) {
		if (state->sibling != dead)
			continue;
		/* Drop the whole statement rather than only the reference: a
		 * statement left without its sibling reads as "the end of the
		 * layer", which is not what was asked for, and would sink the
		 * view to the bottom of its layer the next time anything is
		 * applied to it. The view keeps the place it has, which is what
		 * was asked for with the dead surface taken out of it, and the
		 * client restates the order when it changes its stacking again. */
		state->sibling = NULL;
		state->has_stacking = false;
		state->below = false;
	}
}

/*
 * Take this surface's enlargement off the view it was placed on.
 *
 * Like the sibling reference above, this is about a pointer that crosses an
 * object boundary: the view's transformation list holds a pointer into this
 * state, and the view outlives the state whenever the client drops the
 * placement object before it drops the window -- the view's list is walked on
 * the way to destroying the view, so what it points at has to still be there.
 * Every path that frees a winfusion_surface must call this first, as well.
 */
static void
winfusion_surface_drop_scale(struct winfusion_surface *state)
{
	struct shell_surface *shsurf;
	struct weston_view *view;

	if (!state->desktop_scale_added)
		return;

	state->desktop_scale_added = false;

	shsurf = state->surface ? get_shell_surface(state->surface) : NULL;
	view = shsurf ? shsurf->view : NULL;

	if (view)
		view_drop_scale(view, &state->desktop_scale);

	/* Whether or not the view could be reached, the link must not be left
	 * pointing anywhere: in the case where it could not be reached the
	 * view is already gone, and its list went with it. Putting the link
	 * back into a state of its own is the one thing that reads nothing
	 * through it. */
	wl_list_init(&state->desktop_scale.link);
}

static void
winfusion_surface_destroy_resource(struct wl_resource *resource)
{
	struct winfusion_surface *state = wl_resource_get_user_data(resource);

	if (!state)
		return;

	if (state->owner && state->owner->foreground == state)
		state->owner->foreground = NULL;

	winfusion_surface_clear_sibling_references(state);
	winfusion_surface_drop_scale(state);

	wl_list_remove(&state->link);
	if (state->surface) {
		wl_list_remove(&state->surface_destroy.link);
		wl_list_init(&state->surface_destroy.link);
		state->surface = NULL;
	}

	state->resource = NULL;
	state->owner = NULL;
	free(state);
}

static void
winfusion_surface_handle_surface_destroy(struct wl_listener *listener, void *data)
{
	struct winfusion_surface *state =
		container_of(listener, struct winfusion_surface, surface_destroy);

	wl_list_remove(&state->surface_destroy.link);
	wl_list_init(&state->surface_destroy.link);
	state->surface = NULL;

	/* The view is going away with the surface, and the transform lived in
	 * this state and was linked into the view's list. Nothing may be read
	 * through that link any more -- the view may already be gone, and
	 * reading a link whose list has been freed is worse than forgetting
	 * it -- so the link is only put back into a state of its own.
	 * winfusion_surface_drop_scale() would take it off the view properly,
	 * but it reads the link's neighbours to do it, and reaching the view
	 * here would mean asking a surface that is being destroyed for its
	 * shell surface. Nothing follows this link again either: the surface is
	 * gone, so no placement is ever applied to this state, and that is the
	 * only thing that would touch it. */
	state->desktop_scale_added = false;
	wl_list_init(&state->desktop_scale.link);
}

static void
winfusion_desktop_get_surface(struct wl_client *client, struct wl_resource *resource,
			      uint32_t id, struct wl_resource *surface_resource)
{
	struct winfusion_desktop *instance = wl_resource_get_user_data(resource);
	struct weston_surface *surface;
	struct winfusion_surface *state;

	if (!instance)
		return;

	surface = wl_resource_get_user_data(surface_resource);
	if (!surface) {
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
				       "winfusion_desktop_v1.get_surface: not a surface");
		return;
	}

	weston_log("winfusion-desktop: get_surface surface=%p label=%s\n",
		   surface, surface->label ? surface->label : "(none)");

	if (state_for_surface(surface)) {
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_METHOD,
				       "winfusion_desktop_v1.get_surface: surface already has placement");
		return;
	}

	state = zalloc(sizeof *state);
	if (!state) {
		wl_client_post_no_memory(client);
		return;
	}

	/* A zeroed link is not an empty list: it points at nothing, and
	 * removing it from a list it is not on dereferences NULL. Every link
	 * this state hands to the compositor starts out as an empty list of
	 * its own, and is only ever followed after having been found in a
	 * list. */
	wl_list_init(&state->desktop_scale.link);

	state->resource = wl_resource_create(client, &zwp_winfusion_surface_v1_interface,
					     wl_resource_get_version(resource), id);
	if (!state->resource) {
		free(state);
		wl_client_post_no_memory(client);
		return;
	}

	state->owner = instance;
	state->surface = surface;

	state->surface_destroy.notify = winfusion_surface_handle_surface_destroy;
	wl_signal_add(&surface->destroy_signal, &state->surface_destroy);

	wl_list_insert(&instance->surfaces, &state->link);
	wl_resource_set_implementation(state->resource,
				       &winfusion_surface_implementation,
				       state, winfusion_surface_destroy_resource);
}

/*
 * The geometry the enlargement is computed from: the desktop as the client has
 * stated it, and the output it is centred on.
 *
 * Both are read here rather than inside the matrix because the enlargement has
 * to be identified without computing it: whether a statement changes anything
 * is the question, and the factor alone cannot answer it -- the desktop can
 * change size without the factor changing, and so can the output.
 */
static void
desktop_scale_geometry(struct winfusion_desktop *instance,
		       int *desk_w, int *desk_h, int *output_w, int *output_h)
{
	struct weston_output *output;

	if (!desktop_bounds(instance, desk_w, desk_h)) {
		*desk_w = 0;
		*desk_h = 0;
	}

	output = weston_shell_utils_get_default_output(instance->shell->compositor);
	*output_w = output ? output->width : 0;
	*output_h = output ? output->height : 0;
}

static void
winfusion_desktop_set_scale(struct wl_client *client, struct wl_resource *resource,
			    uint32_t scale)
{
	struct winfusion_desktop *instance = wl_resource_get_user_data(resource);
	double factor = scale / 120.0;
	int desk_w, desk_h, output_w, output_h;

	if (!instance)
		return;

	/* A factor below 1 says the desktop is to be shrunk to fit, which is not
	 * what the request is for: a desktop is a fixed piece of geometry the
	 * client chose, and one larger than the output is shown at its own size
	 * rather than shrunk, because shrinking it would show the desktop
	 * smaller than its windows are laid out. So the factor is only ever
	 * taken as an enlargement, and anything else reads as "not enlarged".
	 */
	if (factor < 1.0)
		factor = 1.0;

	desktop_scale_geometry(instance, &desk_w, &desk_h, &output_w, &output_h);

	/* The geometry goes in the line as well as the factor, for two reasons.
	 * It is what the enlargement is computed from, so a statement that
	 * changes nothing but the size is visible here rather than silent; and
	 * it dates the line, which the factor alone cannot -- a build that
	 * carries this line apart from one that does not is a build whose
	 * compositor is the one that was meant to be installed. */
	weston_log("winfusion-desktop: set_scale %u/120 (%lf), was %lf,"
		   " desktop %dx%d, output %dx%d\n",
		   scale, factor, instance->scale, desk_w, desk_h, output_w, output_h);

	/* The statement is taken as "the desktop may have changed" every time,
	 * and what it would be enlarged by is compared rather than the factor
	 * alone. A factor that is unchanged says nothing: the factor is
	 * computed from the desktop, and the desktop is stated by the same
	 * client on the same connection, so a resize and the factor that goes
	 * with it can be stated together and the size can arrive after the
	 * factor does. Comparing the whole enlargement is what makes such a
	 * statement a change rather than a no-op. */
	if (factor == instance->scaled_scale &&
	    desk_w == instance->scaled_desk_w &&
	    desk_h == instance->scaled_desk_h &&
	    output_w == instance->scaled_output_w &&
	    output_h == instance->scaled_output_h)
		return;

	instance->scale = factor;
	instance->scaled_scale = factor;
	instance->scaled_desk_w = desk_w;
	instance->scaled_desk_h = desk_h;
	instance->scaled_output_w = output_w;
	instance->scaled_output_h = output_h;

	placement_apply_scale_all(instance);
	placement_apply_clip_all(instance);

	/* Enlarging the desktop changes where every part of it lands, so the
	 * whole output has to be redrawn: the enlarge is a view transform,
	 * which damages the view's own region, and the area the desktop used to
	 * cover but no longer does -- or the other way round -- is outside every
	 * view's damage. */
	force_full_repaint_all(instance->shell->compositor);
}

static const struct zwp_winfusion_desktop_v1_interface
winfusion_desktop_implementation = {
	.get_surface = winfusion_desktop_get_surface,
	.set_scale = winfusion_desktop_set_scale,
};

static void
bind_winfusion_desktop(struct wl_client *client, void *data,
		       uint32_t version, uint32_t id)
{
	struct winfusion_desktop *instance = data;
	struct wl_resource *resource;

	resource = wl_resource_create(client, &zwp_winfusion_desktop_v1_interface,
				      version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(resource, &winfusion_desktop_implementation,
				       instance, NULL);
}

/* A sub-surface is where a swapchain lives, and it commits on its own: the
 * window surface above it stops committing once it has its dummy buffer, so
 * nothing in the placement path runs for the frames that matter. A sub-surface
 * view that has lost its paint node -- to a view list rebuild, to a layer
 * change, to a scale statement -- is then never given one again, and a client
 * waiting for a frame callback or a presentation feedback on it waits forever:
 * vkWaitForPresentKHR and eglSwapBuffers block, the render thread stops, and
 * the window freezes on its last frame while the rest of the desktop keeps
 * working. That is the "fullscreen, moves for a few seconds, then dead" report.
 *
 * The rescue is the one placement_ensure_paint_node() already performs, run
 * from the sub-surface's own commit. It is a no-op for a view that owns a paint
 * node -- the only case where it acts is "no paint node at all" -- so a game
 * that is painting normally pays two pointer walks per frame and nothing else.
 */
struct subsurface_watch
{
	struct wl_listener commit;
	struct wl_listener destroy;
	struct weston_surface *surface;
};

static void
subsurface_watch_destroy(struct wl_listener *listener, void *data)
{
	struct subsurface_watch *watch =
		wl_container_of(listener, watch, destroy);

	wl_list_remove(&watch->commit.link);
	wl_list_remove(&watch->destroy.link);
	free(watch);
}

static void
subsurface_watch_commit(struct wl_listener *listener, void *data)
{
	struct subsurface_watch *watch =
		wl_container_of(listener, watch, commit);
	struct weston_surface *surface = watch->surface;
	struct weston_view *view, *root;
	struct winfusion_surface *state;
	struct shell_surface *shsurf;

	if (wl_list_empty(&surface->views))
		return;
	view = wl_container_of(surface->views.next, view, surface_link);

	/* Only a view that hangs off another one needs this: a top-level is
	 * placed by the client and already goes through the placement path on
	 * every commit of its own. */
	if (!view->geometry.parent)
		return;

	root = view;
	while (root->geometry.parent)
		root = root->geometry.parent;

	/* The root has to belong to a desktop this shell manages the placement
	 * of; anything else is a plain desktop and keeps the plain behaviour. */
	state = state_for_surface(root->surface);
	if (!state)
		return;

	shsurf = get_shell_surface(root->surface);
	if (shsurf && shsurf->view &&
	    placement_ensure_paint_node(state, shsurf))
		force_full_repaint(surface);
}

static void
winfusion_desktop_surface_created(struct wl_listener *listener, void *data)
{
	struct weston_surface *surface = data;
	struct subsurface_watch *watch;

	watch = zalloc(sizeof *watch);
	if (!watch)
		return;

	watch->surface = surface;
	watch->commit.notify = subsurface_watch_commit;
	watch->destroy.notify = subsurface_watch_destroy;
	wl_signal_add(&surface->commit_signal, &watch->commit);
	wl_signal_add(&surface->destroy_signal, &watch->destroy);
}

/* The compositor is going away, and the shell it owns with it: this instance
 * must not stay on the global list, or the next compositor round would walk
 * a bookkeeping struct whose shell pointer has been freed. The watches die
 * with their surfaces, so only the instance itself is left to clean up.
 *
 * The per-surface states normally die before this, with their client
 * resources (the frontend destroys all clients before the compositor).
 * Should any remain, orphan them rather than free them: their wl_resource
 * still owns them, and their destructors tolerate a NULL owner. */
static void
winfusion_desktop_compositor_destroy(struct wl_listener *listener, void *data)
{
	struct winfusion_desktop *instance =
		wl_container_of(listener, instance, compositor_destroy);
	struct winfusion_surface *state, *next;

	wl_list_remove(&instance->surface_created.link);
	wl_list_remove(&instance->compositor_destroy.link);

	wl_list_for_each_safe(state, next, &instance->surfaces, link) {
		/* Take the scale transform off any view that still holds it:
		 * a transform left linked into a live view would dangle when
		 * the state is freed. Views are reached through the surface,
		 * not the shell surface: shell_destroy runs before this
		 * listener and may already have destroyed the shell surface
		 * and its view, and a view that is gone is no longer in the
		 * surface's list, so nothing is read through a freed link. */
		if (state->desktop_scale_added) {
			struct weston_view *view;

			state->desktop_scale_added = false;
			if (state->surface) {
				wl_list_for_each(view, &state->surface->views,
						 surface_link)
					view_drop_scale(view, &state->desktop_scale);
			}
			wl_list_init(&state->desktop_scale.link);
		}
		wl_list_remove(&state->link);
		wl_list_init(&state->link);
		state->owner = NULL;
		state->sibling = NULL;
		state->has_stacking = false;
		state->below = false;
	}

	wl_list_remove(&instance->link);
	free(instance);
}

int
winfusion_desktop_setup(struct desktop_shell *shell)
{
	struct winfusion_desktop *instance;

	if (!winfusion_desktops_initialized) {
		wl_list_init(&winfusion_desktops);
		winfusion_desktops_initialized = true;
	}

	instance = zalloc(sizeof *instance);
	if (!instance)
		return -1;

	instance->shell = shell;
	instance->scale = 1.0;
	wl_list_init(&instance->surfaces);

	if (!wl_global_create(shell->compositor->wl_display,
			      &zwp_winfusion_desktop_v1_interface, 1,
			      instance, bind_winfusion_desktop)) {
		free(instance);
		return -1;
	}

	wl_list_insert(&winfusion_desktops, &instance->link);

	instance->surface_created.notify = winfusion_desktop_surface_created;
	wl_signal_add(&shell->compositor->create_surface_signal,
		      &instance->surface_created);

	instance->compositor_destroy.notify = winfusion_desktop_compositor_destroy;
	wl_signal_add(&shell->compositor->destroy_signal,
		      &instance->compositor_destroy);

	return 0;
}
