/* SPDX-License-Identifier: 0BSD */
/*
 * layout.c - Hybrid 3-mode Master-Stack / Gapless / Floating geometry engine.
 */
#include "layout.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

const char *curve_layout_name(enum curve_layout_mode mode) {
	switch (mode) {
	case CURVE_LAYOUT_MASTER_STACK: return "master-stack";
	case CURVE_LAYOUT_GAPLESS:      return "gapless";
	case CURVE_LAYOUT_FLOATING:     return "floating";
	default:                        return "master-stack";
	}
}

bool curve_layout_parse(const char *str, enum curve_layout_mode *out) {
	if (!str || !out) {
		return false;
	}
	if (strcmp(str, "master-stack") == 0 || strcmp(str, "tiled") == 0 ||
			strcmp(str, "master") == 0) {
		*out = CURVE_LAYOUT_MASTER_STACK;
		return true;
	}
	if (strcmp(str, "gapless") == 0) {
		*out = CURVE_LAYOUT_GAPLESS;
		return true;
	}
	if (strcmp(str, "floating") == 0 || strcmp(str, "float") == 0) {
		*out = CURVE_LAYOUT_FLOATING;
		return true;
	}
	return false;
}

enum curve_layout_mode curve_layout_next(enum curve_layout_mode mode) {
	return (enum curve_layout_mode)(((int)mode + 1) % 3);
}

bool curve_layout_compute(enum curve_layout_mode mode,
		struct curve_rect usable, int n, float master_ratio,
		struct curve_rect *out_rects) {
	if (mode == CURVE_LAYOUT_FLOATING || n <= 0 || !out_rects) {
		return false;
	}

	int outer_gap = (mode == CURVE_LAYOUT_MASTER_STACK) ? CURVE_GAP_MASTER : 0;
	int inner_gap = (mode == CURVE_LAYOUT_MASTER_STACK) ? CURVE_GAP_MASTER : CURVE_GAP_GAPLESS;

	int ax = usable.x + outer_gap;
	int ay = usable.y + outer_gap;
	int aw = usable.w - 2 * outer_gap;
	int ah = usable.h - 2 * outer_gap;
	if (aw < 160) aw = 160;
	if (ah < 120) ah = 120;

	if (master_ratio < CURVE_MASTER_MIN) master_ratio = CURVE_MASTER_MIN;
	if (master_ratio > CURVE_MASTER_MAX) master_ratio = CURVE_MASTER_MAX;

	if (n == 1) {
		out_rects[0] = (struct curve_rect){ ax, ay, aw, ah };
		return true;
	}

	if (n == 2) {
		int avail_w = aw - inner_gap;
		int mw = (int)lroundf((float)avail_w * master_ratio);
		int sw = avail_w - mw;
		out_rects[0] = (struct curve_rect){ ax, ay, mw, ah };
		out_rects[1] = (struct curve_rect){ ax + mw + inner_gap, ay, sw, ah };
		return true;
	}

	if (n == 3) {
		/* Default 59% master when master_ratio is at default 0.575, otherwise honor user ratio */
		float mr = (fabsf(master_ratio - CURVE_MASTER_DEFAULT) < 0.002f) ? 0.59f : master_ratio;
		int avail_w = aw - inner_gap;
		int mw = (int)lroundf((float)avail_w * mr);
		int sw = avail_w - mw;
		int avail_h = ah - inner_gap;
		int h1 = (int)lroundf((float)avail_h * 0.525f);
		int h2 = avail_h - h1;

		out_rects[0] = (struct curve_rect){ ax, ay, mw, ah };
		out_rects[1] = (struct curve_rect){ ax + mw + inner_gap, ay, sw, h1 };
		out_rects[2] = (struct curve_rect){ ax + mw + inner_gap, ay + h1 + inner_gap, sw, h2 };
		return true;
	}

	if (n == 4) {
		/* 2x2 grid */
		int avail_w = aw - inner_gap;
		int avail_h = ah - inner_gap;
		int w1 = avail_w / 2;
		int w2 = avail_w - w1;
		int h1 = avail_h / 2;
		int h2 = avail_h - h1;

		out_rects[0] = (struct curve_rect){ ax, ay, w1, h1 };
		out_rects[1] = (struct curve_rect){ ax + w1 + inner_gap, ay, w2, h1 };
		out_rects[2] = (struct curve_rect){ ax, ay + h1 + inner_gap, w1, h2 };
		out_rects[3] = (struct curve_rect){ ax + w1 + inner_gap, ay + h1 + inner_gap, w2, h2 };
		return true;
	}

	/* n >= 5: left master + right vertical stack of (n - 1) windows */
	float mr = (fabsf(master_ratio - CURVE_MASTER_DEFAULT) < 0.002f) ? 0.59f : master_ratio;
	int avail_w = aw - inner_gap;
	int mw = (int)lroundf((float)avail_w * mr);
	int sw = avail_w - mw;
	out_rects[0] = (struct curve_rect){ ax, ay, mw, ah };

	int stack_n = n - 1;
	int avail_h = ah - inner_gap * (stack_n - 1);
	if (avail_h < stack_n * 60) avail_h = stack_n * 60;
	int base_h = avail_h / stack_n;
	int rem = avail_h % stack_n;
	int cy = ay;
	for (int i = 0; i < stack_n; i++) {
		int ch = base_h + (i < rem ? 1 : 0);
		out_rects[i + 1] = (struct curve_rect){ ax + mw + inner_gap, cy, sw, ch };
		cy += ch + inner_gap;
	}
	return true;
}

static bool ci_eq(const char *a, const char *b) {
	if (!a || !b) return false;
	while (*a && *b) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

bool curve_is_frameless_terminal(const char *app_id, const char *title) {
	(void)title;
	if (!app_id || !*app_id) {
		return false;
	}
	return ci_eq(app_id, "foot") ||
		ci_eq(app_id, "footclient") ||
		ci_eq(app_id, "st") ||
		ci_eq(app_id, "st-256color");
}
