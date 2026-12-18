/* SPDX-License-Identifier: 0BSD */
/*
 * xembed_tray.c - Freedesktop System Tray (XEmbed, _NET_SYSTEM_TRAY_S<n>)
 * manager for the curvewm bar. Pure xcb (+ xcb-composite and xcb-damage in
 * capture mode). See xembed_tray.h for the public contract.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "xembed_tray.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/xproto.h>

/* Freedesktop System Tray opcodes (_NET_SYSTEM_TRAY_OPCODE ClientMessage). */
#define SYSTEM_TRAY_REQUEST_DOCK   0
#define SYSTEM_TRAY_BEGIN_MESSAGE  1
#define SYSTEM_TRAY_CANCEL_MESSAGE 2

/* _NET_SYSTEM_TRAY_ORIENTATION value for a horizontal bar. */
#define SYSTEM_TRAY_ORIENTATION_HORZ 0

/* XEmbed protocol constants (version 0). */
#define XEMBED_PROTOCOL_VERSION 0
#define XEMBED_EMBEDDED_NOTIFY  0
#define XEMBED_MAPPED           (1u << 0)

/* Off-screen position for the CAPTURE mode override-redirect container. */
#define CAPTURE_CONTAINER_X (-4096)
#define CAPTURE_CONTAINER_Y (-4096)

struct xembed_icon {
	xcb_window_t win;
	xcb_window_t parent;
	xcb_visualid_t visual;
	uint8_t depth;
	bool is_argb;

	/* active: _XEMBED_INFO allows mapping (counted in xembed_tray_count).
	 * mapped: window is currently mapped on the X server (false after hide_all). */
	bool active;
	bool mapped;

	/* Number of expected UnmapNotify events caused by our own unmap/reparent. */
	int ignore_unmap;

	/* CAPTURE mode state. */
	int slot;
	xcb_damage_damage_t damage;
	bool has_pixels;
	uint32_t pixels[XEMBED_TRAY_ICON_SIZE * XEMBED_TRAY_ICON_SIZE];
};

struct xembed_tray {
	xcb_connection_t *conn;
	xcb_screen_t *screen;
	int screen_num;
	enum xembed_mode mode;
	uint32_t bg_rgb;

	void (*on_change)(void *data);
	void (*on_window)(void *data, xcb_window_t win, bool owned);
	void *cb_data;

	/* Interned protocol atoms. */
	xcb_atom_t atom_selection;
	xcb_atom_t atom_opcode;
	xcb_atom_t atom_orientation;
	xcb_atom_t atom_visual;
	xcb_atom_t atom_manager;
	xcb_atom_t atom_xembed;
	xcb_atom_t atom_xembed_info;

	/* Selection owner window (1x1 unmapped) and selection ownership flag. */
	xcb_window_t sel_win;
	bool has_selection;

	/* CAPTURE mode container and extension event bases. */
	xcb_window_t container;
	xcb_colormap_t argb_colormap;
	uint8_t container_depth;
	uint8_t damage_event_base;
	uint8_t composite_event_base;
	uint32_t used_slots;

	/* Embedded icons (ordered by docking time). */
	struct xembed_icon icons[XEMBED_TRAY_MAX_ICONS];
	int n_icons;
};

/* ---------- Small X11 / visual helpers ---------- */

static xcb_screen_t *find_screen(xcb_connection_t *conn, int screen_num) {
	if (!conn || screen_num < 0) return NULL;
	xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn));
	for (int i = 0; it.rem > 0; i++, xcb_screen_next(&it)) {
		if (i == screen_num) return it.data;
	}
	return NULL;
}

static xcb_atom_t intern_atom(xcb_connection_t *conn, const char *name) {
	xcb_intern_atom_cookie_t ck =
		xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name);
	xcb_intern_atom_reply_t *rep = xcb_intern_atom_reply(conn, ck, NULL);
	if (!rep) return XCB_ATOM_NONE;
	xcb_atom_t atom = rep->atom;
	free(rep);
	return atom;
}

/* Find a 32-bit TrueColor visual on screen, or 0 if none exists. */
static xcb_visualid_t find_argb_visual(xcb_screen_t *screen) {
	xcb_depth_iterator_t dit = xcb_screen_allowed_depths_iterator(screen);
	for (; dit.rem > 0; xcb_depth_next(&dit)) {
		if (dit.data->depth != 32) continue;
		xcb_visualtype_iterator_t vit = xcb_depth_visuals_iterator(dit.data);
		for (; vit.rem > 0; xcb_visualtype_next(&vit)) {
			if (vit.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR) {
				return vit.data->visual_id;
			}
		}
	}
	return 0;
}

/* Look up xcb_visualtype_t for a visual ID on screen. */
static const xcb_visualtype_t *find_visual_type(xcb_screen_t *screen,
		xcb_visualid_t vis) {
	if (!screen || vis == 0) return NULL;
	xcb_depth_iterator_t dit = xcb_screen_allowed_depths_iterator(screen);
	for (; dit.rem > 0; xcb_depth_next(&dit)) {
		xcb_visualtype_iterator_t vit = xcb_depth_visuals_iterator(dit.data);
		for (; vit.rem > 0; xcb_visualtype_next(&vit)) {
			if (vit.data->visual_id == vis) return vit.data;
		}
	}
	return NULL;
}

static uint32_t mask_shift(uint32_t mask) {
	uint32_t shift = 0;
	if (mask == 0) return 0;
	while ((mask & 1u) == 0) {
		mask >>= 1;
		shift++;
	}
	return shift;
}

static uint32_t extract_channel(uint32_t pixel, uint32_t mask) {
	if (mask == 0) return 0;
	uint32_t shift = mask_shift(mask);
	uint32_t maxv = mask >> shift;
	uint32_t val = (pixel & mask) >> shift;
	if (maxv == 255u) return val;
	if (maxv == 0) return 0;
	return (val * 255u + maxv / 2u) / maxv;
}

static uint32_t pack_channel(uint32_t val8, uint32_t mask) {
	if (mask == 0) return 0;
	uint32_t shift = mask_shift(mask);
	uint32_t maxv = mask >> shift;
	uint32_t scaled = (maxv == 255u) ? val8 : (val8 * maxv + 127u) / 255u;
	return (scaled << shift) & mask;
}

/* Convert 0xRRGGBB into a pixel value suitable for a non-32-bit window. */
static uint32_t rgb_to_pixel(const struct xembed_tray *t, xcb_visualid_t vis,
		uint32_t rgb) {
	const xcb_visualtype_t *vt = find_visual_type(t->screen, vis);
	if (!vt) vt = find_visual_type(t->screen, t->screen->root_visual);
	if (!vt || (vt->_class != XCB_VISUAL_CLASS_TRUE_COLOR &&
			vt->_class != XCB_VISUAL_CLASS_DIRECT_COLOR)) {
		return rgb & 0x00FFFFFFu;
	}
	uint32_t r = (rgb >> 16) & 0xFFu;
	uint32_t g = (rgb >> 8) & 0xFFu;
	uint32_t b = rgb & 0xFFu;
	return pack_channel(r, vt->red_mask) |
		pack_channel(g, vt->green_mask) |
		pack_channel(b, vt->blue_mask);
}

static void notify_change(struct xembed_tray *t) {
	if (t && t->on_change) {
		t->on_change(t->cb_data);
	}
}

static void notify_window(struct xembed_tray *t, xcb_window_t win, bool owned) {
	if (t && t->on_window && win != XCB_NONE) {
		t->on_window(t->cb_data, win, owned);
	}
}

/* Find internal icon array index by X window ID, or -1 if absent. */
static int find_icon_by_win(const struct xembed_tray *t, xcb_window_t win) {
	if (!t || win == XCB_NONE) return -1;
	for (int i = 0; i < t->n_icons; i++) {
		if (t->icons[i].win == win) return i;
	}
	return -1;
}

/* Find internal icon array index by Damage ID (or drawable), or -1. */
static int find_icon_by_damage(const struct xembed_tray *t,
		xcb_damage_damage_t dmg, xcb_drawable_t drawable) {
	if (!t) return -1;
	for (int i = 0; i < t->n_icons; i++) {
		if ((dmg != XCB_NONE && t->icons[i].damage == dmg) ||
				(drawable != XCB_NONE && t->icons[i].win == drawable)) {
			return i;
		}
	}
	return -1;
}

/* Map external visible icon index (0..count-1) to internal icons[] slot. */
static struct xembed_icon *get_active_icon(struct xembed_tray *t, int idx) {
	if (!t || idx < 0) return NULL;
	int seen = 0;
	for (int i = 0; i < t->n_icons; i++) {
		if (!t->icons[i].active) continue;
		if (seen == idx) return &t->icons[i];
		seen++;
	}
	return NULL;
}

static const struct xembed_icon *get_active_icon_const(const struct xembed_tray *t,
		int idx) {
	if (!t || idx < 0) return NULL;
	int seen = 0;
	for (int i = 0; i < t->n_icons; i++) {
		if (!t->icons[i].active) continue;
		if (seen == idx) return &t->icons[i];
		seen++;
	}
	return NULL;
}

static int alloc_container_slot(struct xembed_tray *t) {
	for (int i = 0; i < XEMBED_TRAY_MAX_ICONS; i++) {
		if ((t->used_slots & (1u << i)) == 0) {
			t->used_slots |= (1u << i);
			return i;
		}
	}
	return -1;
}

static void free_container_slot(struct xembed_tray *t, int slot) {
	if (slot >= 0 && slot < XEMBED_TRAY_MAX_ICONS) {
		t->used_slots &= ~(1u << slot);
	}
}

/* Read _XEMBED_INFO flags; returns true if XEMBED_MAPPED is set or property is missing. */
static bool read_xembed_mapped(struct xembed_tray *t, xcb_window_t win) {
	xcb_get_property_cookie_t ck = xcb_get_property(
		t->conn, 0, win, t->atom_xembed_info, XCB_ATOM_ANY, 0, 2);
	xcb_get_property_reply_t *rep = xcb_get_property_reply(t->conn, ck, NULL);
	if (!rep) return true;

	bool mapped = true;
	if (rep->format == 32 && xcb_get_property_value_length(rep) >= 8) {
		const uint32_t *vals = (const uint32_t *)xcb_get_property_value(rep);
		mapped = (vals[1] & XEMBED_MAPPED) != 0;
	}
	free(rep);
	return mapped;
}

static void send_xembed_notify(struct xembed_tray *t, xcb_window_t icon_win,
		xcb_window_t embedder) {
	xcb_client_message_event_t cm;
	memset(&cm, 0, sizeof(cm));
	cm.response_type = XCB_CLIENT_MESSAGE;
	cm.format = 32;
	cm.window = icon_win;
	cm.type = t->atom_xembed;
	cm.data.data32[0] = XCB_CURRENT_TIME;
	cm.data.data32[1] = XEMBED_EMBEDDED_NOTIFY;
	cm.data.data32[2] = 0;
	cm.data.data32[3] = embedder;
	cm.data.data32[4] = XEMBED_PROTOCOL_VERSION;
	xcb_send_event(t->conn, 0, icon_win, XCB_EVENT_MASK_NO_EVENT,
		(const char *)&cm);
}

/* ---------- CAPTURE mode pixel readback ---------- */

static uint32_t read_raw_pixel(const uint8_t *row, int x, uint8_t bpp,
		uint8_t byte_order) {
	if (bpp == 32) {
		const uint8_t *p = row + (size_t)x * 4u;
		if (byte_order == XCB_IMAGE_ORDER_LSB_FIRST) {
			return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
				((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
		}
		return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
			((uint32_t)p[2] << 8) | (uint32_t)p[3];
	}
	if (bpp == 24) {
		const uint8_t *p = row + (size_t)x * 3u;
		if (byte_order == XCB_IMAGE_ORDER_LSB_FIRST) {
			return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
				((uint32_t)p[2] << 16);
		}
		return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) |
			(uint32_t)p[2];
	}
	if (bpp == 16) {
		const uint8_t *p = row + (size_t)x * 2u;
		if (byte_order == XCB_IMAGE_ORDER_LSB_FIRST) {
			return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
		}
		return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
	}
	return 0;
}

static bool capture_icon_pixels(struct xembed_tray *t, struct xembed_icon *icon) {
	if (!t || !icon || t->mode != XEMBED_MODE_CAPTURE || !icon->mapped) {
		return false;
	}

	xcb_pixmap_t pm = xcb_generate_id(t->conn);
	xcb_void_cookie_t nwp_ck =
		xcb_composite_name_window_pixmap_checked(t->conn, icon->win, pm);
	xcb_generic_error_t *err = xcb_request_check(t->conn, nwp_ck);
	if (err) {
		free(err);
		return false;
	}

	xcb_get_geometry_reply_t *geom = xcb_get_geometry_reply(
		t->conn, xcb_get_geometry(t->conn, pm), NULL);
	if (!geom || geom->width == 0 || geom->height == 0) {
		free(geom);
		xcb_free_pixmap(t->conn, pm);
		return false;
	}

	int sw = geom->width;
	int sh = geom->height;
	uint8_t depth = geom->depth;
	free(geom);

	xcb_get_image_cookie_t img_ck = xcb_get_image(
		t->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pm, 0, 0,
		(uint16_t)sw, (uint16_t)sh, ~0u);
	xcb_get_image_reply_t *img = xcb_get_image_reply(t->conn, img_ck, NULL);
	xcb_free_pixmap(t->conn, pm);
	if (!img) return false;

	const xcb_setup_t *setup = xcb_get_setup(t->conn);
	uint8_t bpp = 32;
	uint8_t scanline_pad = 32;
	xcb_format_iterator_t fit = xcb_setup_pixmap_formats_iterator(setup);
	for (; fit.rem > 0; xcb_format_next(&fit)) {
		if (fit.data->depth == img->depth) {
			bpp = fit.data->bits_per_pixel;
			scanline_pad = fit.data->scanline_pad;
			break;
		}
	}
	if (scanline_pad == 0) scanline_pad = 32;

	size_t row_bits = (size_t)sw * (size_t)bpp;
	size_t pad_bits = (size_t)scanline_pad;
	size_t stride = ((row_bits + pad_bits - 1u) / pad_bits) * (pad_bits / 8u);
	int data_len = xcb_get_image_data_length(img);
	if (stride == 0 || data_len < 0 || (size_t)data_len < stride * (size_t)sh) {
		free(img);
		return false;
	}

	const xcb_visualtype_t *vt = find_visual_type(t->screen, img->visual);
	if (!vt) vt = find_visual_type(t->screen, icon->visual);
	uint32_t rmask = vt ? vt->red_mask : 0x00FF0000u;
	uint32_t gmask = vt ? vt->green_mask : 0x0000FF00u;
	uint32_t bmask = vt ? vt->blue_mask : 0x000000FFu;
	uint32_t amask = ~(rmask | gmask | bmask);

	const uint8_t *src = xcb_get_image_data(img);
	uint8_t byte_order = setup->image_byte_order;
	uint8_t eff_depth = img->depth ? img->depth : depth;

	/* First pass: sample into 18x18 ARGB and detect straight (non-premultiplied) alpha. */
	uint32_t tmp[XEMBED_TRAY_ICON_SIZE * XEMBED_TRAY_ICON_SIZE];
	bool needs_premul = false;

	for (int dy = 0; dy < XEMBED_TRAY_ICON_SIZE; dy++) {
		int sy = (sh == XEMBED_TRAY_ICON_SIZE) ? dy : (dy * sh) / XEMBED_TRAY_ICON_SIZE;
		const uint8_t *row = src + (size_t)sy * stride;
		for (int dx = 0; dx < XEMBED_TRAY_ICON_SIZE; dx++) {
			int sx = (sw == XEMBED_TRAY_ICON_SIZE) ? dx : (dx * sw) / XEMBED_TRAY_ICON_SIZE;
			uint32_t raw = read_raw_pixel(row, sx, bpp, byte_order);
			uint32_t r = extract_channel(raw, rmask);
			uint32_t g = extract_channel(raw, gmask);
			uint32_t b = extract_channel(raw, bmask);
			uint32_t a = (eff_depth == 32) ? extract_channel(raw, amask) : 0xFFu;
			if (eff_depth == 32 && (r > a || g > a || b > a)) {
				needs_premul = true;
			}
			tmp[dy * XEMBED_TRAY_ICON_SIZE + dx] =
				(a << 24) | (r << 16) | (g << 8) | b;
		}
	}
	free(img);

	if (eff_depth == 32 && needs_premul) {
		for (int i = 0; i < XEMBED_TRAY_ICON_SIZE * XEMBED_TRAY_ICON_SIZE; i++) {
			uint32_t p = tmp[i];
			uint32_t a = (p >> 24) & 0xFFu;
			uint32_t r = (((p >> 16) & 0xFFu) * a + 127u) / 255u;
			uint32_t g = (((p >> 8) & 0xFFu) * a + 127u) / 255u;
			uint32_t b = ((p & 0xFFu) * a + 127u) / 255u;
			tmp[i] = (a << 24) | (r << 16) | (g << 8) | b;
		}
	}

	memcpy(icon->pixels, tmp, sizeof(icon->pixels));
	icon->has_pixels = true;
	return true;
}

/* ---------- Icon lifecycle (dock / remove) ---------- */

/* Remove icon at internal index idx.
 * destroyed: true if the X window is already gone (skip window requests).
 * reparent_to_root: true if we should return the window to root unmapped. */
static void remove_icon(struct xembed_tray *t, int idx, bool destroyed,
		bool reparent_to_root) {
	if (!t || idx < 0 || idx >= t->n_icons) return;
	struct xembed_icon *ic = &t->icons[idx];
	bool was_active = ic->active;

	if (ic->damage != XCB_NONE) {
		if (!destroyed) {
			xcb_damage_destroy(t->conn, ic->damage);
		}
		ic->damage = XCB_NONE;
	}
	if (t->mode == XEMBED_MODE_CAPTURE) {
		free_container_slot(t, ic->slot);
	}
	if (!destroyed) {
		uint32_t zero_mask = 0;
		xcb_change_window_attributes(t->conn, ic->win,
			XCB_CW_EVENT_MASK, &zero_mask);
		if (reparent_to_root) {
			/* Only reparent back to root if the icon is still our child,
			 * so we never hijack a window already reparented away elsewhere. */
			xcb_query_tree_reply_t *qt = xcb_query_tree_reply(
				t->conn, xcb_query_tree(t->conn, ic->win), NULL);
			if (qt && qt->parent == ic->parent) {
				if (ic->mapped) {
					xcb_unmap_window(t->conn, ic->win);
				}
				xcb_reparent_window(t->conn, ic->win, t->screen->root, 0, 0);
			}
			free(qt);
		}
		xcb_change_save_set(t->conn, XCB_SET_MODE_DELETE, ic->win);
		xcb_flush(t->conn);
	}

	xcb_window_t old_win = ic->win;
	for (int i = idx; i + 1 < t->n_icons; i++) {
		t->icons[i] = t->icons[i + 1];
	}
	t->n_icons--;
	memset(&t->icons[t->n_icons], 0, sizeof(t->icons[t->n_icons]));

	notify_window(t, old_win, false);
	if (was_active) {
		notify_change(t);
	}
}

static void dock_icon(struct xembed_tray *t, xcb_window_t icon_win) {
	if (!t || !t->has_selection || icon_win == XCB_NONE) return;
	if (icon_win == t->sel_win || icon_win == t->container) return;
	if (find_icon_by_win(t, icon_win) >= 0) return;
	if (t->n_icons >= XEMBED_TRAY_MAX_ICONS) return;

	xcb_get_geometry_cookie_t gck = xcb_get_geometry(t->conn, icon_win);
	xcb_get_window_attributes_cookie_t ack =
		xcb_get_window_attributes(t->conn, icon_win);
	xcb_get_geometry_reply_t *geom = xcb_get_geometry_reply(t->conn, gck, NULL);
	xcb_get_window_attributes_reply_t *attr =
		xcb_get_window_attributes_reply(t->conn, ack, NULL);
	if (!geom || !attr) {
		free(geom);
		free(attr);
		return;
	}

	uint8_t depth = geom->depth;
	xcb_visualid_t visual = attr->visual;
	bool was_mapped = (attr->map_state != XCB_MAP_STATE_UNMAPPED);
	free(geom);
	free(attr);

	int slot = -1;
	xcb_window_t embedder = t->sel_win;
	int16_t slot_x = 0;
	int16_t slot_y = 0;

	if (t->mode == XEMBED_MODE_CAPTURE) {
		slot = alloc_container_slot(t);
		if (slot < 0) return;
		embedder = t->container;
		slot_x = (int16_t)(slot * XEMBED_TRAY_ICON_SIZE);
		slot_y = 0;
	}

	/* Subscribe to lifecycle and _XEMBED_INFO changes before reparenting. */
	uint32_t ev_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY |
		XCB_EVENT_MASK_PROPERTY_CHANGE;
	xcb_change_window_attributes(t->conn, icon_win, XCB_CW_EVENT_MASK, &ev_mask);

	/* Ensure the icon survives if we exit abruptly. */
	xcb_change_save_set(t->conn, XCB_SET_MODE_INSERT, icon_win);

	/* Replace any ParentRelative background on non-32-bit icons before reparenting
	 * into a potentially 32-bit container. */
	bool is_argb = (depth == 32);
	if (!is_argb) {
		uint32_t bg_px = rgb_to_pixel(t, visual, t->bg_rgb);
		xcb_change_window_attributes(t->conn, icon_win,
			XCB_CW_BACK_PIXEL, &bg_px);
	}

	bool want_mapped = read_xembed_mapped(t, icon_win);

	notify_window(t, icon_win, true);
	xcb_void_cookie_t rep_ck = xcb_reparent_window_checked(
		t->conn, icon_win, embedder, slot_x, slot_y);
	xcb_generic_error_t *rep_err = xcb_request_check(t->conn, rep_ck);
	if (rep_err) {
		free(rep_err);
		notify_window(t, icon_win, false);
		xcb_change_save_set(t->conn, XCB_SET_MODE_DELETE, icon_win);
		if (t->mode == XEMBED_MODE_CAPTURE) free_container_slot(t, slot);
		return;
	}

	/* Resize to the standard tray icon size with zero border. */
	uint32_t cfg_vals[5] = {
		(uint32_t)(int32_t)slot_x,
		(uint32_t)(int32_t)slot_y,
		XEMBED_TRAY_ICON_SIZE,
		XEMBED_TRAY_ICON_SIZE,
		0
	};
	xcb_configure_window(t->conn, icon_win,
		XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
		XCB_CONFIG_WINDOW_BORDER_WIDTH,
		cfg_vals);

	struct xembed_icon *ic = &t->icons[t->n_icons++];
	memset(ic, 0, sizeof(*ic));
	ic->win = icon_win;
	ic->parent = embedder;
	ic->visual = visual;
	ic->depth = depth;
	ic->is_argb = is_argb;
	ic->slot = slot;
	ic->damage = XCB_NONE;
	ic->active = want_mapped;
	ic->mapped = was_mapped;
	/* Reparenting a mapped window synthesizes an UnmapNotify; ignore it. */
	ic->ignore_unmap = was_mapped ? 1 : 0;

	if (t->mode == XEMBED_MODE_CAPTURE) {
		ic->damage = xcb_generate_id(t->conn);
		xcb_damage_create(t->conn, ic->damage, icon_win,
			XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
	}

	send_xembed_notify(t, icon_win, embedder);

	if (want_mapped) {
		xcb_map_window(t->conn, icon_win);
		ic->mapped = true;
	} else if (was_mapped) {
		ic->ignore_unmap++;
		xcb_unmap_window(t->conn, icon_win);
		ic->mapped = false;
	}
	xcb_flush(t->conn);

	if (want_mapped) {
		if (t->mode == XEMBED_MODE_CAPTURE) {
			/* Initial capture right after embedding/mapping; DamageNotify
			 * will re-capture as soon as the client paints on Expose. */
			capture_icon_pixels(t, ic);
		}
		notify_change(t);
	}
}

static void drop_all_icons(struct xembed_tray *t, bool reparent_to_root) {
	if (!t) return;
	bool had_active = false;
	for (int i = 0; i < t->n_icons; i++) {
		struct xembed_icon *ic = &t->icons[i];
		if (ic->active) had_active = true;
		if (ic->damage != XCB_NONE) {
			xcb_damage_destroy(t->conn, ic->damage);
			ic->damage = XCB_NONE;
		}
		uint32_t zero_mask = 0;
		xcb_change_window_attributes(t->conn, ic->win,
			XCB_CW_EVENT_MASK, &zero_mask);
		if (reparent_to_root) {
			if (ic->mapped) {
				xcb_unmap_window(t->conn, ic->win);
			}
			xcb_reparent_window(t->conn, ic->win, t->screen->root, 0, 0);
		}
		xcb_change_save_set(t->conn, XCB_SET_MODE_DELETE, ic->win);
		notify_window(t, ic->win, false);
	}
	t->n_icons = 0;
	t->used_slots = 0;
	memset(t->icons, 0, sizeof(t->icons));
	xcb_flush(t->conn);
	if (had_active) {
		notify_change(t);
	}
}

/* ---------- Public API ---------- */

struct xembed_tray *xembed_tray_create_with_hook(xcb_connection_t *conn,
		int screen_num, enum xembed_mode mode, uint32_t bg_rgb,
		void (*on_change)(void *data),
		void (*on_window)(void *data, xcb_window_t win, bool owned),
		void *data) {
	xcb_screen_t *screen = find_screen(conn, screen_num);
	if (!screen) return NULL;

	struct xembed_tray *t = calloc(1, sizeof(*t));
	if (!t) return NULL;

	t->conn = conn;
	t->screen = screen;
	t->screen_num = screen_num;
	t->mode = mode;
	t->bg_rgb = bg_rgb & 0x00FFFFFFu;
	t->on_change = on_change;
	t->on_window = on_window;
	t->cb_data = data;

	/* Verify Composite + Damage extensions before taking the selection. */
	if (mode == XEMBED_MODE_CAPTURE) {
		const xcb_query_extension_reply_t *comp_ext =
			xcb_get_extension_data(conn, &xcb_composite_id);
		const xcb_query_extension_reply_t *dmg_ext =
			xcb_get_extension_data(conn, &xcb_damage_id);
		if (!comp_ext || !comp_ext->present || !dmg_ext || !dmg_ext->present) {
			free(t);
			return NULL;
		}
		xcb_composite_query_version_reply_t *cv =
			xcb_composite_query_version_reply(conn,
				xcb_composite_query_version(conn, 0, 4), NULL);
		xcb_damage_query_version_reply_t *dv =
			xcb_damage_query_version_reply(conn,
				xcb_damage_query_version(conn, 1, 1), NULL);
		bool ext_ok = (cv && (cv->major_version > 0 || cv->minor_version >= 2) &&
			dv && dv->major_version >= 1);
		free(cv);
		free(dv);
		if (!ext_ok) {
			free(t);
			return NULL;
		}
		t->composite_event_base = comp_ext->first_event;
		t->damage_event_base = dmg_ext->first_event;
	}

	char sel_name[64];
	snprintf(sel_name, sizeof(sel_name), "_NET_SYSTEM_TRAY_S%d", screen_num);
	t->atom_selection   = intern_atom(conn, sel_name);
	t->atom_opcode      = intern_atom(conn, "_NET_SYSTEM_TRAY_OPCODE");
	t->atom_orientation = intern_atom(conn, "_NET_SYSTEM_TRAY_ORIENTATION");
	t->atom_visual      = intern_atom(conn, "_NET_SYSTEM_TRAY_VISUAL");
	t->atom_manager     = intern_atom(conn, "MANAGER");
	t->atom_xembed      = intern_atom(conn, "_XEMBED");
	t->atom_xembed_info = intern_atom(conn, "_XEMBED_INFO");

	if (t->atom_selection == XCB_ATOM_NONE || t->atom_opcode == XCB_ATOM_NONE ||
			t->atom_manager == XCB_ATOM_NONE || t->atom_xembed == XCB_ATOM_NONE ||
			t->atom_xembed_info == XCB_ATOM_NONE) {
		free(t);
		return NULL;
	}

	/* Refuse to steal a live _NET_SYSTEM_TRAY_S<screen> selection. */
	xcb_get_selection_owner_reply_t *cur = xcb_get_selection_owner_reply(
		conn, xcb_get_selection_owner(conn, t->atom_selection), NULL);
	if (!cur || cur->owner != XCB_NONE) {
		free(cur);
		free(t);
		return NULL;
	}
	free(cur);

	/* Choose advertised visual: 32-bit ARGB in CAPTURE mode if available,
	 * otherwise the screen's root visual. */
	xcb_visualid_t argb_vis =
		(mode == XEMBED_MODE_CAPTURE) ? find_argb_visual(screen) : 0;
	xcb_visualid_t tray_vis = argb_vis ? argb_vis : screen->root_visual;

	/* Create the 1x1 unmapped selection owner window. */
	t->sel_win = xcb_generate_id(conn);
	notify_window(t, t->sel_win, true);
	uint32_t sel_vals[2] = {
		1u,
		XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE
	};
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, t->sel_win, screen->root,
		-1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
		XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, sel_vals);

	/* Set tray properties before acquiring the selection so clients see them
	 * immediately upon receiving MANAGER. */
	uint32_t orient = SYSTEM_TRAY_ORIENTATION_HORZ;
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, t->sel_win,
		t->atom_orientation, XCB_ATOM_CARDINAL, 32, 1, &orient);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, t->sel_win,
		t->atom_visual, XCB_ATOM_VISUALID, 32, 1, &tray_vis);

	/* In CAPTURE mode, create and redirect the off-screen container window
	 * before advertising ourselves as tray manager. */
	if (mode == XEMBED_MODE_CAPTURE) {
		uint8_t cdepth = screen->root_depth;
		xcb_visualid_t cvis = screen->root_visual;
		xcb_colormap_t cmap = screen->default_colormap;
		uint32_t back_px = rgb_to_pixel(t, cvis, t->bg_rgb);

		if (argb_vis != 0) {
			cdepth = 32;
			cvis = argb_vis;
			cmap = xcb_generate_id(conn);
			xcb_create_colormap(conn, XCB_COLORMAP_ALLOC_NONE,
				cmap, screen->root, argb_vis);
			t->argb_colormap = cmap;
			back_px = 0;
		}
		t->container_depth = cdepth;

		t->container = xcb_generate_id(conn);
		notify_window(t, t->container, true);
		uint32_t cvals[4] = {
			back_px,
			0, /* border_pixel (required when depth != root_depth) */
			1, /* override_redirect */
			cmap
		};
		xcb_void_cookie_t cw_ck = xcb_create_window_checked(
			conn, cdepth, t->container, screen->root,
			CAPTURE_CONTAINER_X, CAPTURE_CONTAINER_Y,
			(uint16_t)(XEMBED_TRAY_MAX_ICONS * XEMBED_TRAY_ICON_SIZE),
			(uint16_t)XEMBED_TRAY_ICON_SIZE,
			0, XCB_WINDOW_CLASS_INPUT_OUTPUT, cvis,
			XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
			XCB_CW_OVERRIDE_REDIRECT | XCB_CW_COLORMAP,
			cvals);
		xcb_generic_error_t *cw_err = xcb_request_check(conn, cw_ck);
		if (cw_err) {
			free(cw_err);
			notify_window(t, t->container, false);
			t->container = XCB_NONE;
			xembed_tray_destroy(t);
			return NULL;
		}

		xcb_void_cookie_t redir_ck = xcb_composite_redirect_subwindows_checked(
			conn, t->container, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
		xcb_generic_error_t *redir_err = xcb_request_check(conn, redir_ck);
		if (redir_err) {
			free(redir_err);
			xembed_tray_destroy(t);
			return NULL;
		}
		xcb_map_window(conn, t->container);
	}

	/* Acquire the selection and confirm ownership. */
	xcb_set_selection_owner(conn, t->sel_win, t->atom_selection, XCB_CURRENT_TIME);
	xcb_get_selection_owner_reply_t *chk = xcb_get_selection_owner_reply(
		conn, xcb_get_selection_owner(conn, t->atom_selection), NULL);
	if (!chk || chk->owner != t->sel_win) {
		free(chk);
		xembed_tray_destroy(t);
		return NULL;
	}
	free(chk);
	t->has_selection = true;

	/* Broadcast MANAGER ClientMessage on root so waiting tray icons dock. */
	xcb_client_message_event_t mgr;
	memset(&mgr, 0, sizeof(mgr));
	mgr.response_type = XCB_CLIENT_MESSAGE;
	mgr.format = 32;
	mgr.window = screen->root;
	mgr.type = t->atom_manager;
	mgr.data.data32[0] = XCB_CURRENT_TIME;
	mgr.data.data32[1] = t->atom_selection;
	mgr.data.data32[2] = t->sel_win;
	xcb_send_event(conn, 0, screen->root, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
		(const char *)&mgr);
	xcb_flush(conn);

	return t;
}

struct xembed_tray *xembed_tray_create(xcb_connection_t *conn, int screen_num,
		enum xembed_mode mode, uint32_t bg_rgb,
		void (*on_change)(void *data), void *data) {
	return xembed_tray_create_with_hook(conn, screen_num, mode, bg_rgb,
		on_change, NULL, data);
}

void xembed_tray_destroy(struct xembed_tray *t) {
	if (!t) return;
	if (!t->conn || xcb_connection_has_error(t->conn)) {
		free(t);
		return;
	}

	if (t->has_selection && t->sel_win != XCB_NONE) {
		xcb_get_selection_owner_reply_t *cur = xcb_get_selection_owner_reply(
			t->conn, xcb_get_selection_owner(t->conn, t->atom_selection), NULL);
		if (cur && cur->owner == t->sel_win) {
			xcb_set_selection_owner(t->conn, XCB_NONE,
				t->atom_selection, XCB_CURRENT_TIME);
		}
		free(cur);
		t->has_selection = false;
	}

	/* Unembed every icon cleanly back to the root window without firing on_change. */
	t->on_change = NULL;
	drop_all_icons(t, true);

	if (t->container != XCB_NONE) {
		xcb_window_t cw = t->container;
		xcb_composite_unredirect_subwindows(t->conn, cw,
			XCB_COMPOSITE_REDIRECT_AUTOMATIC);
		xcb_destroy_window(t->conn, cw);
		t->container = XCB_NONE;
		notify_window(t, cw, false);
	}
	if (t->argb_colormap != XCB_NONE) {
		xcb_free_colormap(t->conn, t->argb_colormap);
		t->argb_colormap = XCB_NONE;
	}
	if (t->sel_win != XCB_NONE) {
		xcb_window_t sw = t->sel_win;
		xcb_destroy_window(t->conn, sw);
		t->sel_win = XCB_NONE;
		notify_window(t, sw, false);
	}
	xcb_flush(t->conn);
	free(t);
}

bool xembed_tray_handle_event(struct xembed_tray *t, xcb_generic_event_t *ev) {
	if (!t || !ev) return false;
	uint8_t type = ev->response_type & ~0x80u;

	if (t->mode == XEMBED_MODE_CAPTURE && t->damage_event_base != 0 &&
			type == (uint8_t)(t->damage_event_base + XCB_DAMAGE_NOTIFY)) {
		xcb_damage_notify_event_t *dn = (xcb_damage_notify_event_t *)ev;
		int idx = find_icon_by_damage(t, dn->damage, dn->drawable);
		if (idx < 0) return false;

		struct xembed_icon *ic = &t->icons[idx];
		xcb_damage_subtract(t->conn, ic->damage, XCB_NONE, XCB_NONE);
		if (ic->active && capture_icon_pixels(t, ic)) {
			notify_change(t);
		}
		return true;
	}

	switch (type) {
	case XCB_CLIENT_MESSAGE: {
		xcb_client_message_event_t *cm = (xcb_client_message_event_t *)ev;
		if (cm->type != t->atom_opcode) return false;
		if (cm->window != t->sel_win && cm->window != t->container) return false;

		uint32_t opcode = cm->data.data32[1];
		if (opcode == SYSTEM_TRAY_REQUEST_DOCK) {
			dock_icon(t, (xcb_window_t)cm->data.data32[2]);
		} else if (opcode == SYSTEM_TRAY_BEGIN_MESSAGE ||
				opcode == SYSTEM_TRAY_CANCEL_MESSAGE) {
			/* Balloon notifications are intentionally ignored. */
		}
		return true;
	}

	case XCB_SELECTION_CLEAR: {
		xcb_selection_clear_event_t *sc = (xcb_selection_clear_event_t *)ev;
		if (sc->owner == t->sel_win && sc->selection == t->atom_selection) {
			t->has_selection = false;
			drop_all_icons(t, true);
			return true;
		}
		return false;
	}

	case XCB_UNMAP_NOTIFY: {
		xcb_unmap_notify_event_t *u = (xcb_unmap_notify_event_t *)ev;
		if (u->window == t->sel_win ||
				(t->container != XCB_NONE && u->window == t->container)) {
			return true;
		}
		int idx = find_icon_by_win(t, u->window);
		if (idx < 0) return false;
		/* Ignore SubstructureNotify duplicates delivered to a parent window. */
		if (u->event != u->window) return true;

		struct xembed_icon *ic = &t->icons[idx];
		if (ic->ignore_unmap > 0) {
			ic->ignore_unmap--;
			return true;
		}
		ic->mapped = false;
		remove_icon(t, idx, false, true);
		return true;
	}

	case XCB_DESTROY_NOTIFY: {
		xcb_destroy_notify_event_t *d = (xcb_destroy_notify_event_t *)ev;
		if (d->window == t->sel_win ||
				(t->container != XCB_NONE && d->window == t->container)) {
			return true;
		}
		int idx = find_icon_by_win(t, d->window);
		if (idx < 0) return false;
		if (d->event != d->window) return true;

		remove_icon(t, idx, true, false);
		return true;
	}

	case XCB_REPARENT_NOTIFY: {
		xcb_reparent_notify_event_t *r = (xcb_reparent_notify_event_t *)ev;
		if (r->window == t->sel_win ||
				(t->container != XCB_NONE && r->window == t->container)) {
			return true;
		}
		int idx = find_icon_by_win(t, r->window);
		if (idx < 0) return false;
		if (r->event != r->window) return true;

		if (r->parent == t->icons[idx].parent || r->parent == t->sel_win) {
			return true;
		}
		/* Confirm against the live server tree so an older in-flight reparent
		 * event (e.g. dock_icon -> synchronous xembed_tray_place) never drops
		 * an icon that is already sitting under our current parent. */
		xcb_query_tree_cookie_t qck = xcb_query_tree(t->conn, r->window);
		xcb_query_tree_reply_t *qrep = xcb_query_tree_reply(t->conn, qck, NULL);
		if (qrep) {
			xcb_window_t live_parent = qrep->parent;
			free(qrep);
			if (live_parent == t->icons[idx].parent) {
				return true;
			}
		}
		/* Another client/WM reparented this icon away; drop it immediately. */
		remove_icon(t, idx, false, false);
		return true;
	}

	case XCB_PROPERTY_NOTIFY: {
		xcb_property_notify_event_t *p = (xcb_property_notify_event_t *)ev;
		if (p->window == t->sel_win ||
				(t->container != XCB_NONE && p->window == t->container)) {
			return true;
		}
		int idx = find_icon_by_win(t, p->window);
		if (idx < 0) return false;

		if (p->atom == t->atom_xembed_info) {
			struct xembed_icon *ic = &t->icons[idx];
			bool want_mapped = read_xembed_mapped(t, ic->win);
			if (!want_mapped) {
				remove_icon(t, idx, false, true);
			} else if (!ic->active) {
				ic->active = true;
				xcb_map_window(t->conn, ic->win);
				ic->mapped = true;
				xcb_flush(t->conn);
				if (t->mode == XEMBED_MODE_CAPTURE) {
					capture_icon_pixels(t, ic);
				}
				notify_change(t);
			}
		}
		return true;
	}

	case XCB_MAP_NOTIFY: {
		xcb_map_notify_event_t *m = (xcb_map_notify_event_t *)ev;
		if (!xembed_tray_owns_window(t, m->window)) return false;
		int idx = find_icon_by_win(t, m->window);
		if (idx >= 0 && m->event == m->window) {
			struct xembed_icon *ic = &t->icons[idx];
			ic->mapped = true;
			if (t->mode == XEMBED_MODE_CAPTURE && ic->active && !ic->has_pixels) {
				if (capture_icon_pixels(t, ic)) {
					notify_change(t);
				}
			}
		}
		return true;
	}

	case XCB_CONFIGURE_NOTIFY: {
		xcb_configure_notify_event_t *c = (xcb_configure_notify_event_t *)ev;
		return xembed_tray_owns_window(t, c->window);
	}

	case XCB_GRAVITY_NOTIFY: {
		xcb_gravity_notify_event_t *g = (xcb_gravity_notify_event_t *)ev;
		return xembed_tray_owns_window(t, g->window);
	}

	case XCB_CIRCULATE_NOTIFY: {
		xcb_circulate_notify_event_t *c = (xcb_circulate_notify_event_t *)ev;
		return xembed_tray_owns_window(t, c->window);
	}

	default:
		return false;
	}
}

bool xembed_tray_owns_window(const struct xembed_tray *t, xcb_window_t win) {
	if (!t || win == XCB_NONE) return false;
	if (win == t->sel_win) return true;
	if (t->container != XCB_NONE && win == t->container) return true;
	return find_icon_by_win(t, win) >= 0;
}

int xembed_tray_count(const struct xembed_tray *t) {
	if (!t) return 0;
	int count = 0;
	for (int i = 0; i < t->n_icons; i++) {
		if (t->icons[i].active) count++;
	}
	return count;
}

const uint32_t *xembed_tray_icon_pixels(const struct xembed_tray *t, int idx,
		int *w, int *h) {
	if (w) *w = 0;
	if (h) *h = 0;
	if (!t || t->mode != XEMBED_MODE_CAPTURE) return NULL;
	const struct xembed_icon *ic = get_active_icon_const(t, idx);
	if (!ic || !ic->has_pixels) return NULL;
	if (w) *w = XEMBED_TRAY_ICON_SIZE;
	if (h) *h = XEMBED_TRAY_ICON_SIZE;
	return ic->pixels;
}

void xembed_tray_place(struct xembed_tray *t, int idx, xcb_window_t parent,
		int x, int y, int size) {
	if (!t || t->mode != XEMBED_MODE_NATIVE || parent == XCB_NONE) return;
	struct xembed_icon *ic = get_active_icon(t, idx);
	if (!ic) return;
	if (size <= 0) size = XEMBED_TRAY_ICON_SIZE;

	if (ic->parent != parent) {
		if (ic->mapped) {
			/* ReparentWindow on a mapped window emits a synthetic UnmapNotify. */
			ic->ignore_unmap++;
		}
		ic->parent = parent;
		xcb_reparent_window(t->conn, ic->win, parent,
			(int16_t)x, (int16_t)y);
	}

	uint32_t cfg_vals[5] = {
		(uint32_t)(int32_t)x,
		(uint32_t)(int32_t)y,
		(uint32_t)size,
		(uint32_t)size,
		0
	};
	xcb_configure_window(t->conn, ic->win,
		XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
		XCB_CONFIG_WINDOW_BORDER_WIDTH,
		cfg_vals);

	if (!ic->is_argb) {
		uint32_t bg_px = rgb_to_pixel(t, ic->visual, t->bg_rgb);
		xcb_change_window_attributes(t->conn, ic->win,
			XCB_CW_BACK_PIXEL, &bg_px);
	}

	xcb_map_window(t->conn, ic->win);
	ic->mapped = true;
	xcb_flush(t->conn);
}

void xembed_tray_hide_all(struct xembed_tray *t) {
	if (!t || t->mode != XEMBED_MODE_NATIVE) return;
	bool changed = false;
	for (int i = 0; i < t->n_icons; i++) {
		struct xembed_icon *ic = &t->icons[i];
		if (!ic->active || !ic->mapped) continue;
		ic->ignore_unmap++;
		ic->mapped = false;
		xcb_unmap_window(t->conn, ic->win);
		changed = true;
	}
	if (changed) xcb_flush(t->conn);
}

static uint16_t button_state_mask(int button) {
	switch (button) {
	case 1: return XCB_BUTTON_MASK_1;
	case 2: return XCB_BUTTON_MASK_2;
	case 3: return XCB_BUTTON_MASK_3;
	case 4: return XCB_BUTTON_MASK_4;
	case 5: return XCB_BUTTON_MASK_5;
	default: return 0;
	}
}

void xembed_tray_click(struct xembed_tray *t, int idx, int button,
		int root_x, int root_y) {
	if (!t || t->mode != XEMBED_MODE_CAPTURE) return;
	if (button < 1 || button > 5) return;
	struct xembed_icon *ic = get_active_icon(t, idx);
	if (!ic) return;

	int16_t cx = (int16_t)(XEMBED_TRAY_ICON_SIZE / 2);
	int16_t cy = (int16_t)(XEMBED_TRAY_ICON_SIZE / 2);

	xcb_enter_notify_event_t enter;
	memset(&enter, 0, sizeof(enter));
	enter.response_type = XCB_ENTER_NOTIFY;
	enter.detail = XCB_NOTIFY_DETAIL_NONLINEAR;
	enter.time = XCB_CURRENT_TIME;
	enter.root = t->screen->root;
	enter.event = ic->win;
	enter.child = XCB_NONE;
	enter.root_x = (int16_t)root_x;
	enter.root_y = (int16_t)root_y;
	enter.event_x = cx;
	enter.event_y = cy;
	enter.state = 0;
	enter.mode = XCB_NOTIFY_MODE_NORMAL;
	enter.same_screen_focus = 1;
	xcb_send_event(t->conn, 0, ic->win, XCB_EVENT_MASK_ENTER_WINDOW,
		(const char *)&enter);

	xcb_button_press_event_t press;
	memset(&press, 0, sizeof(press));
	press.response_type = XCB_BUTTON_PRESS;
	press.detail = (xcb_button_t)button;
	press.time = XCB_CURRENT_TIME;
	press.root = t->screen->root;
	press.event = ic->win;
	press.child = XCB_NONE;
	press.root_x = (int16_t)root_x;
	press.root_y = (int16_t)root_y;
	press.event_x = cx;
	press.event_y = cy;
	press.state = 0;
	press.same_screen = 1;
	xcb_send_event(t->conn, 0, ic->win, XCB_EVENT_MASK_BUTTON_PRESS,
		(const char *)&press);

	xcb_button_release_event_t rel = press;
	rel.response_type = XCB_BUTTON_RELEASE;
	rel.state = button_state_mask(button);
	xcb_send_event(t->conn, 0, ic->win, XCB_EVENT_MASK_BUTTON_RELEASE,
		(const char *)&rel);

	xcb_flush(t->conn);
}

void xembed_tray_set_bg(struct xembed_tray *t, uint32_t bg_rgb) {
	if (!t) return;
	t->bg_rgb = bg_rgb & 0x00FFFFFFu;

	if (t->mode == XEMBED_MODE_CAPTURE && t->container != XCB_NONE &&
			t->container_depth != 32) {
		uint32_t cpx = rgb_to_pixel(t, t->screen->root_visual, t->bg_rgb);
		xcb_change_window_attributes(t->conn, t->container,
			XCB_CW_BACK_PIXEL, &cpx);
	}

	for (int i = 0; i < t->n_icons; i++) {
		struct xembed_icon *ic = &t->icons[i];
		if (ic->is_argb) continue;
		uint32_t bg_px = rgb_to_pixel(t, ic->visual, t->bg_rgb);
		xcb_change_window_attributes(t->conn, ic->win,
			XCB_CW_BACK_PIXEL, &bg_px);
		if (ic->mapped) {
			xcb_clear_area(t->conn, 1, ic->win, 0, 0, 0, 0);
		}
	}
	xcb_flush(t->conn);
}
