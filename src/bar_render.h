/* SPDX-License-Identifier: 0BSD */
/*
 * bar_render.h - Shared 38px Kerno-style top bar renderer, clickable hitboxes,
 * and 36px matte SSD titlebar renderer for curvewm and curvewm-x11.
 */
#ifndef CURVE_BAR_RENDER_H
#define CURVE_BAR_RENDER_H

#include "layout.h"
#include "sys_telemetry.h"
#include "ui_draw.h"

#include <stdbool.h>
#include <stdint.h>

#define CURVE_BAR_HEIGHT       38
#define CURVE_TITLEBAR_HEIGHT  36
#define CURVE_PILL_HEIGHT      26
#define CURVE_PILL_Y           6
#define CURVE_PILL_RADIUS      6.0f

enum curve_bar_hit {
	BAR_HIT_NONE = 0,
	BAR_HIT_APP_MENU,
	BAR_HIT_WS_DOT,
	BAR_HIT_WS_STRIP,
	BAR_HIT_WINDOW_MENU,
	BAR_HIT_CLOCK,
	BAR_HIT_MEDIA_PREV,
	BAR_HIT_MEDIA_TOGGLE,
	BAR_HIT_MEDIA_NEXT,
	BAR_HIT_TELEMETRY,
	BAR_HIT_QUICK_SETTINGS,
	BAR_HIT_LAYOUT,
};

enum curve_title_btn {
	TITLE_BTN_NONE = 0,
	TITLE_BTN_MAXIMIZE,
	TITLE_BTN_CLOSE,
};

struct curve_bar_hitboxes {
	struct curve_rect app_menu;
	struct curve_rect ws_strip;
	struct curve_rect ws_dots[5];
	int ws_dot_num[5]; /* 1..10 */
	struct curve_rect window_menu;
	struct curve_rect clock;
	struct curve_rect media_pill;
	struct curve_rect media_prev;
	struct curve_rect media_toggle;
	struct curve_rect media_next;
	struct curve_rect telemetry;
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
};

/* Choose a Pebble icon string for an application id / class. */
const char *curve_app_pebble_icon(const char *app_id, const char *title);

/* Render the 38px top bar into ARGB8888 buffer (w x CURVE_BAR_HEIGHT) and fill hitboxes. */
void bar_render(uint32_t *pixels, int w, int h,
	const struct curve_fonts *fonts,
	const struct curve_bar_state *state,
	struct curve_bar_hitboxes *out_hits);

/* Hit-test (x, y) against the rendered bar layout; sets *out_ws (1..10) on BAR_HIT_WS_DOT. */
enum curve_bar_hit bar_hit_test(const struct curve_bar_hitboxes *hits,
	int x, int y, int *out_ws);

/* Render the 36px matte SSD titlebar into ARGB8888 buffer (w x CURVE_TITLEBAR_HEIGHT). */
void bar_draw_titlebar(uint32_t *pixels, int w, int h,
	const struct curve_fonts *fonts,
	enum curve_theme_id theme,
	bool focused, bool maximized,
	enum curve_title_btn hover_btn,
	const char *app_id, const char *title);

/* Hit-test (x, y) in titlebar-local coordinates (0..w, 0..36). */
enum curve_title_btn titlebar_hit_test(int w, int h, int x, int y);

#endif /* CURVE_BAR_RENDER_H */
