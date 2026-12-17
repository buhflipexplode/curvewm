/* SPDX-License-Identifier: 0BSD */
/*
 * layout.h - Hybrid 3-mode layout geometry engine and frameless terminal rules
 * shared by curvewm (Wayland) and curvewm-x11 (X11).
 */
#ifndef CURVE_LAYOUT_H
#define CURVE_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>

#define CURVE_NUM_WORKSPACES  10
#define CURVE_GAP_MASTER      10
#define CURVE_GAP_GAPLESS     2
#define CURVE_MASTER_DEFAULT  0.575f
#define CURVE_MASTER_MIN      0.25f
#define CURVE_MASTER_MAX      0.80f

enum curve_layout_mode {
	CURVE_LAYOUT_MASTER_STACK = 0,
	CURVE_LAYOUT_GAPLESS      = 1,
	CURVE_LAYOUT_FLOATING     = 2,
};

struct curve_rect {
	int x;
	int y;
	int w;
	int h;
};

const char *curve_layout_name(enum curve_layout_mode mode);
bool curve_layout_parse(const char *str, enum curve_layout_mode *out);
enum curve_layout_mode curve_layout_next(enum curve_layout_mode mode);

/*
 * Compute outer window frames (including borders/titlebars) for n tiled windows
 * inside usable_area. Returns true if mode is tiled and rects[0..n-1] were filled,
 * or false for CURVE_LAYOUT_FLOATING / n == 0.
 */
bool curve_layout_compute(enum curve_layout_mode mode,
	struct curve_rect usable, int n, float master_ratio,
	struct curve_rect *out_rects);

/* True for frameless terminal emulators (foot, footclient, st, st-256color). */
bool curve_is_frameless_terminal(const char *app_id, const char *title);

#endif /* CURVE_LAYOUT_H */
