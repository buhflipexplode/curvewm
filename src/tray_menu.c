/* SPDX-License-Identifier: 0BSD */
/*
 * tray_menu.c - Matte-Dark popup renderer and hit-testing for tray context
 * menus (see tray_menu.h). The menu tree itself is filled by dbusmenu.c.
 *
 * Layout of one level (all sizes in pixels):
 *
 *   +--------------------------------------+  <- 1px border, radius 8
 *   |  < Back                              |  <- only inside a submenu
 *   |  [x] Checkable item                  |  <- ROW_H tall
 *   |  ----------------------------------  |  <- SEP_H tall separator
 *   |      Item with submenu            >  |
 *   +--------------------------------------+
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "tray_menu.h"
#include "ui_draw.h"

#include <stdio.h>
#include <string.h>

#define MENU_PAD      6    /* inner padding top/bottom/left/right */
#define ROW_H         28
#define SEP_H         9
#define GUTTER_W      22   /* left column for check / radio marks */
#define TEXT_PAD      10
#define ARROW_W       18
#define MIN_W         180
#define MAX_W         380

/* ---------- Level / row helpers ---------- */

/* Items of the level currently shown. */
static void current_level(const struct tray_menu *menu,
		const struct tray_menu_item **items, int *count) {
	if (menu->depth > 0 && menu->stack[menu->depth - 1]) {
		const struct tray_menu_item *parent = menu->stack[menu->depth - 1];
		*items = parent->children;
		*count = parent->n_children;
	} else {
		*items = menu->items;
		*count = menu->n_items;
	}
}

/*
 * Map visible row -> item. Returns NULL for the Back row (and sets *is_back)
 * or when row is out of range.
 */
static const struct tray_menu_item *row_item(const struct tray_menu *menu, int row,
		bool *is_back) {
	*is_back = false;
	if (row < 0) return NULL;
	if (menu->depth > 0) {
		if (row == 0) {
			*is_back = true;
			return NULL;
		}
		row--;
	}
	const struct tray_menu_item *items;
	int count;
	current_level(menu, &items, &count);
	for (int i = 0; i < count; i++) {
		if (!items[i].visible) continue;
		if (row == 0) return &items[i];
		row--;
	}
	return NULL;
}

static int row_height(const struct tray_menu_item *it) {
	return (it && it->separator) ? SEP_H : ROW_H;
}

int tray_menu_row_count(const struct tray_menu *menu) {
	if (!menu) return 0;
	const struct tray_menu_item *items;
	int count;
	current_level(menu, &items, &count);
	int rows = menu->depth > 0 ? 1 : 0;
	for (int i = 0; i < count; i++) {
		if (items[i].visible) rows++;
	}
	return rows;
}

static bool level_has_toggles(const struct tray_menu *menu) {
	const struct tray_menu_item *items;
	int count;
	current_level(menu, &items, &count);
	for (int i = 0; i < count; i++) {
		if (items[i].visible && items[i].toggle != TRAY_TOGGLE_NONE) return true;
	}
	return false;
}

static int text_width(const struct curve_fonts *fonts, const char *s) {
	int w = (fonts && fonts->ui) ? ui_measure_text(fonts->ui, s) : 0;
	if (w <= 0) w = 7 * (int)strlen(s); /* no fonts (unit tests) */
	return w;
}

/* ---------- Public API ---------- */

void tray_menu_measure(const struct tray_menu *menu, const struct curve_fonts *fonts,
		int *out_w, int *out_h) {
	int w = MIN_W, h = 2 * MENU_PAD;
	if (menu) {
		int rows = tray_menu_row_count(menu);
		int text_x = MENU_PAD + (level_has_toggles(menu) ? GUTTER_W : TEXT_PAD);
		for (int r = 0; r < rows; r++) {
			bool back;
			const struct tray_menu_item *it = row_item(menu, r, &back);
			h += back ? ROW_H : row_height(it);
			const char *label = back ? "Back" : (it ? it->label : "");
			int need = text_x + text_width(fonts, label) + ARROW_W + TEXT_PAD + MENU_PAD;
			if (back) need += GUTTER_W;
			if (need > w) w = need;
		}
		if (rows == 0) h += ROW_H; /* "(empty)" row */
	}
	if (w > MAX_W) w = MAX_W;
	*out_w = w;
	*out_h = h;
}

int tray_menu_hit(const struct tray_menu *menu, const struct curve_fonts *fonts, int x, int y) {
	(void)fonts;
	if (!menu || x < 0 || y < MENU_PAD) return -1;
	int rows = tray_menu_row_count(menu);
	int ry = MENU_PAD;
	for (int r = 0; r < rows; r++) {
		bool back;
		const struct tray_menu_item *it = row_item(menu, r, &back);
		int rh = back ? ROW_H : row_height(it);
		if (y >= ry && y < ry + rh) return r;
		ry += rh;
	}
	return -1;
}

int tray_menu_activate_row(struct tray_menu *menu, int row) {
	if (!menu) return -2;
	bool back;
	const struct tray_menu_item *it = row_item(menu, row, &back);
	if (back) {
		if (menu->depth > 0) menu->depth--;
		menu->hover = -1;
		return -1;
	}
	if (!it || it->separator || !it->enabled) return -2;
	if (it->n_children > 0 && it->children) {
		if (menu->depth < (int)(sizeof(menu->stack) / sizeof(menu->stack[0]))) {
			menu->stack[menu->depth++] = it;
		}
		menu->hover = -1;
		return -1;
	}
	return it->id;
}

void tray_menu_render(const struct tray_menu *menu, const struct curve_fonts *fonts,
		int theme, uint32_t *pixels, int w, int h) {
	if (!pixels || w <= 0 || h <= 0) return;
	const struct curve_palette *pal = curve_palette_get(
		theme == CURVE_THEME_LIGHT ? CURVE_THEME_LIGHT : CURVE_THEME_DARK);

	/* Transparent corners, solid rounded card with a 1px border */
	memset(pixels, 0, (size_t)w * (size_t)h * 4);
	ui_draw_pill(pixels, w, h, 0, 0, w, h, 8.0f, pal->bg_window, pal->border);
	if (!menu) return;

	pixman_image_t *dst = pixman_image_create_bits(PIXMAN_a8r8g8b8, w, h, pixels, w * 4);
	if (!dst) return;

	struct fcft_font *f_ui = fonts ? fonts->ui : NULL;
	struct fcft_font *f_icon = (fonts && fonts->icon) ? fonts->icon : f_ui;
	bool toggles = level_has_toggles(menu);
	int rows = tray_menu_row_count(menu);
	int ry = MENU_PAD;

	if (rows == 0) {
		int base = ui_baseline_for_box(f_ui, ry, ROW_H);
		ui_draw_text(dst, f_ui, "(empty)", MENU_PAD + TEXT_PAD, base, w - MENU_PAD, pal->text_muted);
	}

	for (int r = 0; r < rows; r++) {
		bool back;
		const struct tray_menu_item *it = row_item(menu, r, &back);
		int rh = back ? ROW_H : row_height(it);

		if (!back && it && it->separator) {
			ui_fill_rect(pixels, w, h, MENU_PAD + 4, ry + rh / 2, w - 2 * MENU_PAD - 8, 1, pal->border);
			ry += rh;
			continue;
		}

		bool enabled = back || (it && it->enabled);
		if (r == menu->hover && enabled) {
			ui_fill_rounded_rect(pixels, w, h, MENU_PAD, ry + 1, w - 2 * MENU_PAD, rh - 2,
				6.0f, pal->bg_surface_hover);
		}

		int base_ui = ui_baseline_for_box(f_ui, ry, rh);
		int base_icon = ui_baseline_for_box(f_icon, ry, rh);
		int text_x = MENU_PAD + (toggles ? GUTTER_W : TEXT_PAD);
		uint32_t fg = enabled ? pal->text_primary : pal->text_muted;

		if (back) {
			ui_draw_text(dst, f_icon, PEBBLE_CHEVRON_LEFT, MENU_PAD + 6, base_icon,
				MENU_PAD + GUTTER_W, pal->text_secondary);
			ui_draw_text(dst, f_ui, "Back", MENU_PAD + GUTTER_W + 2, base_ui,
				w - MENU_PAD - TEXT_PAD, pal->text_secondary);
			ry += rh;
			continue;
		}

		/* Check / radio marks in the left gutter (coral when on) */
		if (it->toggle == TRAY_TOGGLE_CHECKMARK && it->toggle_state == 1) {
			ui_draw_text(dst, f_icon, PEBBLE_CHECK, MENU_PAD + 5, base_icon,
				MENU_PAD + GUTTER_W, pal->accent);
		} else if (it->toggle == TRAY_TOGGLE_RADIO) {
			float cx = (float)(MENU_PAD + 11);
			float cy = (float)ry + (float)rh * 0.5f;
			ui_stroke_circle(pixels, w, h, cx, cy, 5.0f, 1.3f, pal->text_secondary);
			if (it->toggle_state == 1) ui_fill_circle(pixels, w, h, cx, cy, 2.8f, pal->accent);
		}

		int label_max = w - MENU_PAD - TEXT_PAD - (it->n_children > 0 ? ARROW_W : 0);
		ui_draw_text_ellipsis(dst, f_ui, it->label, text_x, base_ui, label_max, fg);

		if (it->n_children > 0) {
			ui_draw_text(dst, f_icon, PEBBLE_CHEVRON_RIGHT, w - MENU_PAD - ARROW_W + 2,
				base_icon, w - MENU_PAD, pal->text_secondary);
		}
		ry += rh;
	}
	pixman_image_unref(dst);
}
