/* SPDX-License-Identifier: 0BSD */
/*
 * xembed_worker.h - Background pthread host for Wayland CAPTURE-mode XEmbed
 * system tray management.
 *
 * Isolates all XCB connection, atom interning, Composite/Damage capture, and
 * X11 event handling off curvewm's main Wayland event loop thread so a busy or
 * Wayland-blocked Xwayland can never A-B-A deadlock the compositor.
 */
#ifndef CURVE_XEMBED_WORKER_H
#define CURVE_XEMBED_WORKER_H

#include "xembed_tray.h"

#include <stdbool.h>
#include <stdint.h>
#include <xcb/xcb.h>

struct xembed_worker;

struct xembed_worker_snapshot {
	int count;
	bool has_pixels[XEMBED_TRAY_MAX_ICONS];
	uint32_t pixels[XEMBED_TRAY_MAX_ICONS][XEMBED_TRAY_ICON_SIZE * XEMBED_TRAY_ICON_SIZE];
};

/*
 * Spawn the background XEmbed worker thread for the given XWayland DISPLAY
 * (e.g. ":0"). Returns immediately without performing any blocking XCB call
 * on the calling thread. Returns NULL only on allocation/pipe/thread failure.
 */
struct xembed_worker *xembed_worker_start(const char *display_name, uint32_t bg_rgb);

/* Stop and join the worker thread, releasing all resources. Bounded wait with
 * XCB socket shutdown fallback so teardown can never hang. */
void xembed_worker_stop(struct xembed_worker *w);

/* Non-blocking pipe read fd to watch on wl_event_loop (WL_EVENT_READABLE). */
int xembed_worker_notify_fd(const struct xembed_worker *w);

/* Drain pending notification bytes from notify_fd. Returns true if the worker
 * is still alive, false if it has exited (e.g. Xwayland disconnected). */
bool xembed_worker_drain_notify(struct xembed_worker *w);

/* Interned _NET_WM_WINDOW_TYPE_DIALOG atom from Xwayland (XCB_ATOM_NONE until ready). */
xcb_atom_t xembed_worker_dialog_atom(struct xembed_worker *w);

/* True if win is owned by the XEmbed manager (sel_win, container, or icon).
 * Non-blocking lock-protected lookup; safe from curvewm's main loop. */
bool xembed_worker_owns_window(struct xembed_worker *w, xcb_window_t win);

/* Number of currently active docked XEmbed icons (non-blocking snapshot read). */
int xembed_worker_count(struct xembed_worker *w);

/* Copy the full active icon pixel snapshot into *out (non-blocking). Returns count. */
int xembed_worker_snapshot(struct xembed_worker *w, struct xembed_worker_snapshot *out);

/* Enqueue a synthetic click on active icon idx (non-blocking). */
void xembed_worker_click(struct xembed_worker *w, int idx, int button, int root_x, int root_y);

/* Enqueue a background colour update on theme change (non-blocking). */
void xembed_worker_set_bg(struct xembed_worker *w, uint32_t bg_rgb);

#endif /* CURVE_XEMBED_WORKER_H */
