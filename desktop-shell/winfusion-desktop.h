/*
 * Client-owned placement for the WinFusion compositor.
 *
 * Compositor side of the winfusion_desktop_v1 protocol: a client states the
 * position, the layer, the stacking and the activation of its own surfaces,
 * and this module translates that into libweston operations.
 *
 * Nothing in here knows anything about a particular toolkit or application:
 * every decision comes from the client, this module only carries it out. That
 * is what makes it possible for a client that owns a whole nested desktop to
 * have the compositor display a faithful copy of it, which xdg-shell's own
 * placement policy cannot express.
 *
 * The layers themselves belong to desktop-shell, so desktop-shell keeps the
 * last word on which layer a surface ends up in: it asks this module for the
 * layer the client asked for and uses that when it recomputes a surface's
 * placement (shell_surface_calculate_layer_link() in shell.c).
 */

#ifndef WINFUSION_DESKTOP_H
#define WINFUSION_DESKTOP_H

#include <stdbool.h>

#include "shell.h"

/* The bands a client-placed surface can be put in, bottom to top. They are the
 * bands of the desktop the client mirrors: the canvas, the windows on it, the
 * panels, and the window that covers the whole desktop -- which is the only
 * one of them that is ever allowed over a panel. */
enum winfusion_layer {
	WINFUSION_LAYER_BACKGROUND = 0,
	WINFUSION_LAYER_NORMAL = 1,
	WINFUSION_LAYER_TOP = 2,
	WINFUSION_LAYER_FULLSCREEN = 3,
};

enum winfusion_role {
	WINFUSION_ROLE_NORMAL = 0,
	WINFUSION_ROLE_DESKTOP = 1,
	WINFUSION_ROLE_PANEL = 2,
	WINFUSION_ROLE_OVERRIDE = 3,
};

/* Publish the global. Called once from wet_shell_init(). */
int
winfusion_desktop_setup(struct desktop_shell *shell);

/* Layer the client asked for, taking the declared role into account, or -1
 * when the client asked for neither. */
int
winfusion_desktop_layer(struct weston_surface *surface);

/* The layer entry matching a layer index as returned by the above. */
struct weston_layer_entry *
winfusion_desktop_layer_entry(struct desktop_shell *shell, int layer);

/* Where desktop-shell's own background surface belongs inside the background
 * layer.
 *
 * The background surface is the shell client's, not a placed one, and
 * desktop-shell moves it every time that surface is committed. Normally it
 * belongs at the head of the layer, above everything else in it. Once a client
 * has placed its own desktop window in that layer, however, putting the
 * background back on top would hide the client's wallpaper and shortcut icons
 * again -- on every background commit, not just once. In that case this
 * returns the entry just above the bottom of the layer, so the background
 * yields the head to the placed desktop while keeping its own view (and the
 * startup fade it ends).
 *
 * Never returns NULL: the background layer always has a view list to fall back
 * to. */
struct weston_layer_entry *
winfusion_desktop_layer_background_entry(struct desktop_shell *shell);

/* Dump the background layer's view list, top to bottom, to the compositor
 * log. Temporary diagnostic, kept until the "the desktop only appears once
 * something else is opened" report is settled on a device: it is the only way
 * to see which views the layer really holds, in which order, and whether the
 * shell's own background is among them and still mapped. */
void
winfusion_desktop_log_background_layer(struct desktop_shell *shell, const char *tag);

/* Role the client declared, or -1 when it declared none. */
int
winfusion_desktop_role(struct weston_surface *surface);

/* Whether the compositor's own policy may give this surface the keyboard
 * focus. False for every surface whose placement the client states, so that
 * mapping one of them does not steal the focus from what the client made the
 * foreground window. */
bool
winfusion_desktop_may_activate(struct weston_surface *surface);

/* Whether the surface can hold the keyboard focus at all. A structural
 * surface (the taskbar, the tray) never can, whether the compositor or the
 * client asks for it; an ordinary window and an always-on-top one both can. */
bool
winfusion_desktop_can_focus(struct weston_surface *surface);

/* Whether the compositor's own policy may make this surface fullscreen. */
bool
winfusion_desktop_may_fullscreen(struct weston_surface *surface);

/* Whether the compositor's own policy may maximize this surface. False for
 * every surface whose placement the client states: a maximized window is one
 * whose geometry the client decides, and the client is the window manager of
 * the desktop it placed. Maximizing it from here would give the same window
 * two window managers, and the two would disagree about where it goes. */
bool
winfusion_desktop_may_maximize(struct weston_surface *surface);

/* Whether the compositor's own policy may minimize (hide) this surface. False
 * for every surface whose placement the client states: minimizing would take
 * the surface off screen behind the client's back, and the client would keep
 * believing its window is still there. The client hides and restores its own
 * windows, and its placement says where a restored one goes. */
bool
winfusion_desktop_may_minimize(struct weston_surface *surface);

/* Apply what the client asked for so far. Called by desktop-shell once it has
 * a shell_surface and a view for the surface; before that the requests are
 * only remembered. Cheap and idempotent, so it is safe to call it whenever a
 * surface is (re)mapped. */
void
winfusion_desktop_reapply(struct weston_surface *surface);

/* Apply the placement alone, without the activation that may be owed to the
 * surface. Used where the client's placement has to be restored after the
 * compositor's own policy has moved the surface, but nothing about the focus
 * has changed. */
void
winfusion_desktop_reapply_placement(struct weston_surface *surface);

/* Raise a client-placed surface to the top of the layer it picked. Called when
 * the client makes it the foreground window, which is what a click on its
 * taskbar entry does. desktop-shell's own activation normally raises the view
 * as a side effect of shell_surface_update_layer(), but that step is skipped
 * for a surface whose placement the client states -- so the focus would move
 * while the stacking stayed put, and the window the user picked would stay
 * buried under the one that had the focus. */
void
winfusion_desktop_raise(struct weston_surface *surface);

#endif /* WINFUSION_DESKTOP_H */
