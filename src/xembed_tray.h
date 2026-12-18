/* SPDX-License-Identifier: 0BSD */
/*
 * xembed_tray.h - Freedesktop System Tray (XEmbed, _NET_SYSTEM_TRAY_S<n>)
 * manager for the curvewm bar. Pure xcb (+ composite/damage in capture mode).
 *
 * Legacy tray icons (GTK2 StatusIcon, Wine, old Qt, ...) find us through the
 * _NET_SYSTEM_TRAY_S<screen> selection, send SYSTEM_TRAY_REQUEST_DOCK, and we
 * reparent their window. Two ways of showing them:
 *
 *   XEMBED_MODE_NATIVE  (curvewm-x11 on a real X server)
 *       The icon window becomes a child of a bar window and is moved onto
 *       its slot with xembed_tray_place(). The X server draws it and
 *       delivers clicks to it directly. Advertises the default visual.
 *
 *   XEMBED_MODE_CAPTURE (curvewm on Wayland, through Xwayland)
 *       Icons live inside an off-screen override-redirect container whose
 *       children are Composite-redirected. Damage events tell us when to
 *       re-read pixels (NameWindowPixmap + GetImage); the bar blits them.
 *       Clicks are forwarded as synthetic ButtonPress/ButtonRelease.
 *       Advertises a 32-bit ARGB visual when available.
 *
 * Icons are removed immediately on UnmapNotify / DestroyNotify /
 * ReparentNotify-away, and when their _XEMBED_INFO says "not mapped".
 */
#ifndef CURVE_XEMBED_TRAY_H
#define CURVE_XEMBED_TRAY_H

#include <stdbool.h>
#include <stdint.h>
#include <xcb/xcb.h>

#define XEMBED_TRAY_ICON_SIZE 18
#define XEMBED_TRAY_MAX_ICONS 32

enum xembed_mode {
	XEMBED_MODE_NATIVE = 0,
	XEMBED_MODE_CAPTURE,
};

struct xembed_tray;

/*
 * Create the manager on an existing xcb connection and try to acquire
 * _NET_SYSTEM_TRAY_S<screen_num>. Returns NULL if the selection is owned by
 * another live tray or required extensions are missing (capture mode needs
 * Composite + Damage). on_change(data) fires whenever icons appear, vanish
 * or (capture mode) their pixels change. bg_rgb (0xRRGGBB) is the
 * background drawn behind icons that are not ARGB.
 */
struct xembed_tray *xembed_tray_create(xcb_connection_t *conn, int screen_num,
	enum xembed_mode mode, uint32_t bg_rgb,
	void (*on_change)(void *data), void *data);

/*
 * Same as xembed_tray_create(), with an optional on_window(data, win, owned)
 * callback fired synchronously before sel_win/container/icon windows are mapped
 * or reparented (owned=true) and after they are removed/destroyed (owned=false).
 * Used by the Wayland background XEmbed worker so curvewm's main loop can check
 * owned XWayland window IDs from a lock-protected set without blocking on XCB.
 */
struct xembed_tray *xembed_tray_create_with_hook(xcb_connection_t *conn,
	int screen_num, enum xembed_mode mode, uint32_t bg_rgb,
	void (*on_change)(void *data),
	void (*on_window)(void *data, xcb_window_t win, bool owned),
	void *data);

/* Release the selection, unembed all icons back to the root window. */
void xembed_tray_destroy(struct xembed_tray *t);

/* Feed every event from the connection here first. Returns true if the event
 * belonged to the tray (caller must then ignore it). The caller still frees ev. */
bool xembed_tray_handle_event(struct xembed_tray *t, xcb_generic_event_t *ev);

/* True if win is one of our windows (selection owner, container, or an
 * embedded icon). curvewm uses this to skip them in its XWayland handling;
 * curvewm-x11 uses it to never manage them as normal clients. */
bool xembed_tray_owns_window(const struct xembed_tray *t, xcb_window_t win);

/* Number of icons currently docked and mapped. */
int xembed_tray_count(const struct xembed_tray *t);

/* CAPTURE mode: 18x18 premultiplied ARGB pixels of icon idx (NULL until the
 * first capture succeeded, or always NULL in NATIVE mode). */
const uint32_t *xembed_tray_icon_pixels(const struct xembed_tray *t, int idx, int *w, int *h);

/* NATIVE mode: make icon idx a child of parent at (x, y) and size x size and
 * map it. Call after every bar redraw for every visible slot. */
void xembed_tray_place(struct xembed_tray *t, int idx, xcb_window_t parent,
	int x, int y, int size);

/* NATIVE mode: hide every icon (e.g. bar hidden by a fullscreen window). */
void xembed_tray_hide_all(struct xembed_tray *t);

/* CAPTURE mode: forward a click (button 1..5) on icon idx; root_x/root_y are
 * the pointer position in X root coordinates (used for popup placement). */
void xembed_tray_click(struct xembed_tray *t, int idx, int button, int root_x, int root_y);

/* Change the background colour used behind non-ARGB icons (theme switch). */
void xembed_tray_set_bg(struct xembed_tray *t, uint32_t bg_rgb);

#endif /* CURVE_XEMBED_TRAY_H */
