/* SPDX-License-Identifier: 0BSD */
/*
 * bar_render.h - Shared 38px Kerno-style top bar renderer and clickable
 * pill hitboxes for curvewm and curvewm-x11 (frameless windows, no SSD titlebar).
 */
#ifndef CURVE_BAR_RENDER_H
#define CURVE_BAR_RENDER_H

#include "layout.h"
#include "sys_telemetry.h"
#include "ui_draw.h"

#include <stdbool.h>
#include <stdint.h>

#define CURVE_BAR_HEIGHT       38
#define CURVE_TITLEBAR_HEIGHT  0
#define CURVE_PILL_HEIGHT      26
#define CURVE_PILL_Y           6
#define CURVE_PILL_RADIUS      6.0f

/* App Tray Pill (SNI / AppIndicator / XEmbed) geometry */
#define CURVE_BAR_MAX_TRAY     16
#define CURVE_TRAY_ICON        18   /* icon size inside a slot */
#define CURVE_TRAY_SLOT_W      24   /* slot pitch (and hitbox width) */
#define CURVE_TRAY_PAD         4    /* pill padding left/right of slots */

enum curve_bar_hit {
	BAR_HIT_NONE = 0,
	BAR_HIT_APP_MENU,
	BAR_HIT_WS_DOT,
	BAR_HIT_WS_STRIP,
	BAR_HIT_WINDOW_MENU,
	BAR_HIT_NOTIFICATIONS,
	BAR_HIT_CLOCK,
	BAR_HIT_MEDIA_PREV,
	BAR_HIT_MEDIA_TOGGLE,
	BAR_HIT_MEDIA_NEXT,
	BAR_HIT_TELEMETRY,
	BAR_HIT_APP_TRAY,       /* *out_idx = tray slot index */
	BAR_HIT_QUICK_SETTINGS,
	BAR_HIT_LAYOUT,
};

/*
 * One icon in the App Tray Pill. Exactly one of these applies:
 *   - argb != NULL : premultiplied ARGB pixels (w x h, normally 18x18) to blit
 *   - native       : an X11 window (curvewm-x11 XEmbed) will be placed on the
 *                    slot after rendering; the bar leaves the slot empty
 *   - otherwise    : a rounded letter badge with badge[] (UTF-8, e.g. "T")
 */
struct curve_tray_slot {
	const uint32_t *argb;
	int w, h;
	bool native;
	bool attention;          /* SNI NeedsAttention: coral pill border */
	char badge[8];
};

struct curve_bar_hitboxes {
	struct curve_rect app_menu;
	struct curve_rect ws_strip;
	struct curve_rect ws_dots[5];
	int ws_dot_num[5]; /* 1..10 */
	struct curve_rect window_menu;
	struct curve_rect notif;
	struct curve_rect clock;
	struct curve_rect media_pill;
	struct curve_rect media_prev;
	struct curve_rect media_toggle;
	struct curve_rect media_next;
	struct curve_rect telemetry;
	struct curve_rect app_tray;
	struct curve_rect tray_slots[CURVE_BAR_MAX_TRAY];
	int tray_slot_count;    /* slots actually drawn (may be < tray_count) */
	struct curve_rect quick_settings;
	struct curve_rect layout_btn;
};

struct curve_bar_state {
	bool is_wayland;
	enum curve_theme_id theme;
	int active_ws;           /* 1..10 */
	int ws_scroll;           /* first visible ws 1..6 */
	uint32_t ws_occupied;    /* bitmask bit (ws-1) */
	enum curve_layout_mode layout;
	const char *focused_app;
	const char *focused_title;
	bool has_focused;
	const struct curve_telemetry_data *telemetry;

	/* Now Playing (MPRIS) pill: drawn only while media_visible, i.e. while
	 * at least one player reports PlaybackStatus == Playing. */
	bool media_visible;
	const char *media_artist;
	const char *media_title;

	/* Notification pill next to the Focused Window pill. */
	bool notif_enabled;
	int notif_unread;
	bool notif_dnd;

	/* App Tray pill left of the Systray pill; hidden when tray_count == 0. */
	const struct curve_tray_slot *tray;
	int tray_count;
};

/* Choose a Pebble icon string for an application id / class. */
const char *curve_app_pebble_icon(const char *app_id, const char *title);

/* Render the 38px top bar into ARGB8888 buffer (w x CURVE_BAR_HEIGHT) and fill hitboxes. */
void bar_render(uint32_t *pixels, int w, int h,
	const struct curve_fonts *fonts,
	const struct curve_bar_state *state,
	struct curve_bar_hitboxes *out_hits);

/* Hit-test (x, y) against the rendered bar layout; sets *out_idx to the
 * workspace (1..10) on BAR_HIT_WS_DOT or the tray slot on BAR_HIT_APP_TRAY. */
enum curve_bar_hit bar_hit_test(const struct curve_bar_hitboxes *hits,
	int x, int y, int *out_idx);

#endif /* CURVE_BAR_RENDER_H */
