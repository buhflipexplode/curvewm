/* SPDX-License-Identifier: 0BSD */
/*
 * ui_draw.c - Shared pixman/ARGB8888 drawing primitives, Curve palettes,
 * fcft typography, and libpng architectural wallpaper loader with scrim.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "ui_draw.h"

#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct curve_palette PALETTE_DARK = {
	.bg_backdrop      = 0xff100d0fu,
	.scrim_rgb        = 0x000d0a0cu,
	.bg_shell_wl      = 0xe6181416u, /* 90% matte dark */
	.bg_shell_x11     = 0xff181416u,
	.bg_window        = 0xff181416u,
	.bg_surface       = 0xff211b1eu,
	.bg_surface_hover = 0xff2b2327u,
	.border           = 0xff32282bu,
	.border_subtle    = 0x10fff0f2u,
	.border_active    = 0xffea8383u,
	.border_inactive  = 0xff32282bu,
	.text_primary     = 0xfff5eceeu,
	.text_secondary   = 0xffb0a0a5u,
	.text_muted       = 0xff7e6e73u,
	.accent           = 0xffea8383u,
	.accent_hover     = 0xfff29a9au,
	.accent_soft      = 0x29ea8383u, /* 16% coral tint */
	.accent_border    = 0x80ea8383u, /* 50% coral border */
	.text_on_accent   = 0xff181416u, /* WCAG AAA 7.02:1 */
	.ok               = 0xff86efacu,
	.warn             = 0xfffcd34du,
	.alert            = 0xffea8383u,
};

static const struct curve_palette PALETTE_LIGHT = {
	.bg_backdrop      = 0xffeae4e6u,
	.scrim_rgb        = 0x00f7f4f5u,
	.bg_shell_wl      = 0xebf7f4f5u, /* 92% daylight paper */
	.bg_shell_x11     = 0xfff7f4f5u,
	.bg_window        = 0xffffffffu,
	.bg_surface       = 0xfff2eceeu,
	.bg_surface_hover = 0xffe8dfe2u,
	.border           = 0xffd9cdd1u,
	.border_subtle    = 0x12181416u,
	.border_active    = 0xffc85656u,
	.border_inactive  = 0xffd9cdd1u,
	.text_primary     = 0xff181416u,
	.text_secondary   = 0xff54474bu,
	.text_muted       = 0xff7a6c70u,
	.accent           = 0xffc85656u,
	.accent_hover     = 0xffb44646u,
	.accent_soft      = 0x26c85656u,
	.accent_border    = 0x80c85656u,
	.text_on_accent   = 0xffffffffu,
	.ok               = 0xff16a34au,
	.warn             = 0xffca8a04u,
	.alert            = 0xffc85656u,
};

const struct curve_palette *curve_palette_get(enum curve_theme_id theme) {
	return theme == CURVE_THEME_LIGHT ? &PALETTE_LIGHT : &PALETTE_DARK;
}

void curve_argb_to_float4(uint32_t argb, float out[4]) {
	out[0] = (float)((argb >> 16) & 0xffu) / 255.0f;
	out[1] = (float)((argb >> 8) & 0xffu) / 255.0f;
	out[2] = (float)(argb & 0xffu) / 255.0f;
	out[3] = (float)((argb >> 24) & 0xffu) / 255.0f;
}

uint32_t ui_premul(uint32_t argb) {
	uint32_t a = (argb >> 24) & 0xffu;
	if (a == 0xffu) {
		return argb;
	}
	if (a == 0) {
		return 0;
	}
	uint32_t r = (((argb >> 16) & 0xffu) * a + 127u) / 255u;
	uint32_t g = (((argb >> 8) & 0xffu) * a + 127u) / 255u;
	uint32_t b = ((argb & 0xffu) * a + 127u) / 255u;
	return (a << 24) | (r << 16) | (g << 8) | b;
}

/* Blend straight ARGB color scaled by coverage [0..255] over premultiplied dst */
static inline uint32_t blend_over_cov(uint32_t dst, uint32_t straight_argb, uint32_t cov) {
	uint32_t sa = (((straight_argb >> 24) & 0xffu) * cov + 127u) / 255u;
	if (sa == 0) {
		return dst;
	}
	uint32_t sr = (((straight_argb >> 16) & 0xffu) * sa + 127u) / 255u;
	uint32_t sg = (((straight_argb >> 8) & 0xffu) * sa + 127u) / 255u;
	uint32_t sb = ((straight_argb & 0xffu) * sa + 127u) / 255u;
	if (sa == 0xffu) {
		return (0xffu << 24) | (sr << 16) | (sg << 8) | sb;
	}
	uint32_t inv = 255u - sa;
	uint32_t da = (dst >> 24) & 0xffu;
	uint32_t dr = (dst >> 16) & 0xffu;
	uint32_t dg = (dst >> 8) & 0xffu;
	uint32_t db = dst & 0xffu;

	uint32_t oa = sa + (da * inv + 127u) / 255u;
	uint32_t or_ = sr + (dr * inv + 127u) / 255u;
	uint32_t og = sg + (dg * inv + 127u) / 255u;
	uint32_t ob = sb + (db * inv + 127u) / 255u;
	if (oa > 255u) oa = 255u;
	if (or_ > 255u) or_ = 255u;
	if (og > 255u) og = 255u;
	if (ob > 255u) ob = 255u;
	return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

void ui_clear_premul(uint32_t *pixels, int bw, int bh, uint32_t straight_argb) {
	if (!pixels || bw <= 0 || bh <= 0) {
		return;
	}
	uint32_t pm = ui_premul(straight_argb);
	size_t count = (size_t)bw * (size_t)bh;
	for (size_t i = 0; i < count; i++) {
		pixels[i] = pm;
	}
}

void ui_fill_rect(uint32_t *pixels, int bw, int bh,
		int x, int y, int w, int h, uint32_t straight_argb) {
	if (!pixels || w <= 0 || h <= 0) {
		return;
	}
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w) > bw ? bw : (x + w);
	int y1 = (y + h) > bh ? bh : (y + h);
	if (x0 >= x1 || y0 >= y1) {
		return;
	}
	uint32_t a = (straight_argb >> 24) & 0xffu;
	if (a == 0) {
		return;
	}
	if (a == 0xffu) {
		for (int row = y0; row < y1; row++) {
			uint32_t *dst = pixels + (size_t)row * (size_t)bw + x0;
			for (int col = x0; col < x1; col++) {
				*dst++ = straight_argb;
			}
		}
		return;
	}
	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)bw + x0;
		for (int col = x0; col < x1; col++) {
			*dst = blend_over_cov(*dst, straight_argb, 255u);
			dst++;
		}
	}
}

static inline float rrect_sdf(float px, float py, float cx, float cy,
		float hw, float hh, float r) {
	float qx = fabsf(px - cx) - (hw - r);
	float qy = fabsf(py - cy) - (hh - r);
	float ax = qx > 0.0f ? qx : 0.0f;
	float ay = qy > 0.0f ? qy : 0.0f;
	float outside = sqrtf(ax * ax + ay * ay);
	float inside = qx > qy ? qx : qy;
	if (inside > 0.0f) inside = 0.0f;
	return outside + inside - r;
}

void ui_fill_rounded_rect(uint32_t *pixels, int bw, int bh,
		int x, int y, int w, int h, float radius, uint32_t straight_argb) {
	if (!pixels || w <= 0 || h <= 0) {
		return;
	}
	if (radius <= 0.5f) {
		ui_fill_rect(pixels, bw, bh, x, y, w, h, straight_argb);
		return;
	}
	float max_r = (float)(w < h ? w : h) * 0.5f;
	if (radius > max_r) radius = max_r;

	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w) > bw ? bw : (x + w);
	int y1 = (y + h) > bh ? bh : (y + h);
	if (x0 >= x1 || y0 >= y1) {
		return;
	}

	float cx = (float)x + (float)w * 0.5f;
	float cy = (float)y + (float)h * 0.5f;
	float hw = (float)w * 0.5f;
	float hh = (float)h * 0.5f;
	int ri = (int)ceilf(radius) + 1;

	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)bw;
		bool in_mid_y = (row >= y + ri && row < y + h - ri);
		for (int col = x0; col < x1; col++) {
			if (in_mid_y || (col >= x + ri && col < x + w - ri)) {
				dst[col] = blend_over_cov(dst[col], straight_argb, 255u);
				continue;
			}
			float d = rrect_sdf((float)col + 0.5f, (float)row + 0.5f, cx, cy, hw, hh, radius);
			if (d <= -0.5f) {
				dst[col] = blend_over_cov(dst[col], straight_argb, 255u);
			} else if (d < 0.5f) {
				uint32_t cov = (uint32_t)((0.5f - d) * 255.0f + 0.5f);
				if (cov > 255u) cov = 255u;
				dst[col] = blend_over_cov(dst[col], straight_argb, cov);
			}
		}
	}
}

void ui_stroke_rounded_rect(uint32_t *pixels, int bw, int bh,
		int x, int y, int w, int h, float radius, float thickness, uint32_t straight_argb) {
	if (!pixels || w <= 0 || h <= 0 || thickness <= 0.0f) {
		return;
	}
	float max_r = (float)(w < h ? w : h) * 0.5f;
	if (radius > max_r) radius = max_r;
	if (radius < 0.0f) radius = 0.0f;

	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w) > bw ? bw : (x + w);
	int y1 = (y + h) > bh ? bh : (y + h);
	if (x0 >= x1 || y0 >= y1) {
		return;
	}

	float cx = (float)x + (float)w * 0.5f;
	float cy = (float)y + (float)h * 0.5f;
	float hw = (float)w * 0.5f;
	float hh = (float)h * 0.5f;
	int margin = (int)ceilf(thickness) + 2;

	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)bw;
		bool near_y = (row < y + margin || row >= y + h - margin ||
			row < y + (int)ceilf(radius) + 1 || row >= y + h - (int)ceilf(radius) - 1);
		for (int col = x0; col < x1; col++) {
			if (!near_y && col >= x + margin && col < x + w - margin) {
				continue;
			}
			float d = rrect_sdf((float)col + 0.5f, (float)row + 0.5f, cx, cy, hw, hh, radius);
			/* Stroke band lies in [-thickness, 0] */
			float outer = 0.5f - d;
			float inner = d + thickness + 0.5f;
			float covf = outer < inner ? outer : inner;
			if (covf > 0.0f) {
				if (covf > 1.0f) covf = 1.0f;
				uint32_t cov = (uint32_t)(covf * 255.0f + 0.5f);
				dst[col] = blend_over_cov(dst[col], straight_argb, cov);
			}
		}
	}
}

void ui_draw_pill(uint32_t *pixels, int bw, int bh,
		int x, int y, int w, int h, float radius,
		uint32_t fill_argb, uint32_t border_argb) {
	if ((fill_argb >> 24) != 0) {
		ui_fill_rounded_rect(pixels, bw, bh, x, y, w, h, radius, fill_argb);
	}
	if ((border_argb >> 24) != 0) {
		ui_stroke_rounded_rect(pixels, bw, bh, x, y, w, h, radius, 1.0f, border_argb);
	}
}

void ui_fill_circle(uint32_t *pixels, int bw, int bh,
		float cx, float cy, float radius, uint32_t straight_argb) {
	if (!pixels || radius <= 0.0f) {
		return;
	}
	int x0 = (int)floorf(cx - radius - 1.0f);
	int y0 = (int)floorf(cy - radius - 1.0f);
	int x1 = (int)ceilf(cx + radius + 1.0f);
	int y1 = (int)ceilf(cy + radius + 1.0f);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > bw) x1 = bw;
	if (y1 > bh) y1 = bh;

	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)bw;
		float dy = ((float)row + 0.5f) - cy;
		for (int col = x0; col < x1; col++) {
			float dx = ((float)col + 0.5f) - cx;
			float d = sqrtf(dx * dx + dy * dy) - radius;
			if (d <= -0.5f) {
				dst[col] = blend_over_cov(dst[col], straight_argb, 255u);
			} else if (d < 0.5f) {
				uint32_t cov = (uint32_t)((0.5f - d) * 255.0f + 0.5f);
				if (cov > 255u) cov = 255u;
				dst[col] = blend_over_cov(dst[col], straight_argb, cov);
			}
		}
	}
}

void ui_stroke_circle(uint32_t *pixels, int bw, int bh,
		float cx, float cy, float radius, float thickness, uint32_t straight_argb) {
	if (!pixels || radius <= 0.0f || thickness <= 0.0f) {
		return;
	}
	int x0 = (int)floorf(cx - radius - 1.0f);
	int y0 = (int)floorf(cy - radius - 1.0f);
	int x1 = (int)ceilf(cx + radius + 1.0f);
	int y1 = (int)ceilf(cy + radius + 1.0f);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > bw) x1 = bw;
	if (y1 > bh) y1 = bh;

	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)bw;
		float dy = ((float)row + 0.5f) - cy;
		for (int col = x0; col < x1; col++) {
			float dx = ((float)col + 0.5f) - cx;
			float d = sqrtf(dx * dx + dy * dy) - radius;
			float outer = 0.5f - d;
			float inner = d + thickness + 0.5f;
			float covf = outer < inner ? outer : inner;
			if (covf > 0.0f) {
				if (covf > 1.0f) covf = 1.0f;
				uint32_t cov = (uint32_t)(covf * 255.0f + 0.5f);
				dst[col] = blend_over_cov(dst[col], straight_argb, cov);
			}
		}
	}
}

/* ---------- UTF-8 & fcft text rendering ---------- */

uint32_t ui_utf8_next(const char **p) {
	const unsigned char *s = (const unsigned char *)*p;
	if (*s == 0) {
		return 0;
	}
	if (*s < 0x80) {
		*p += 1;
		return *s;
	}
	if ((*s & 0xe0) == 0xc0 && (s[1] & 0xc0) == 0x80) {
		uint32_t cp = ((uint32_t)(s[0] & 0x1f) << 6) | (uint32_t)(s[1] & 0x3f);
		*p += 2;
		return cp;
	}
	if ((*s & 0xf0) == 0xe0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80) {
		uint32_t cp = ((uint32_t)(s[0] & 0x0f) << 12) |
			((uint32_t)(s[1] & 0x3f) << 6) | (uint32_t)(s[2] & 0x3f);
		*p += 3;
		return cp;
	}
	if ((*s & 0xf8) == 0xf0 && (s[1] & 0xc0) == 0x80 &&
			(s[2] & 0xc0) == 0x80 && (s[3] & 0xc0) == 0x80) {
		uint32_t cp = ((uint32_t)(s[0] & 0x07) << 18) |
			((uint32_t)(s[1] & 0x3f) << 12) |
			((uint32_t)(s[2] & 0x3f) << 6) | (uint32_t)(s[3] & 0x3f);
		*p += 4;
		return cp;
	}
	*p += 1;
	return 0xfffdu;
}

static pixman_color_t argb_to_pixman(uint32_t argb) {
	pixman_color_t c;
	uint16_t a = (uint16_t)(((argb >> 24) & 0xffu) * 257u);
	uint16_t r = (uint16_t)(((argb >> 16) & 0xffu) * 257u);
	uint16_t g = (uint16_t)(((argb >> 8) & 0xffu) * 257u);
	uint16_t b = (uint16_t)((argb & 0xffu) * 257u);
	c.alpha = a;
	c.red   = (uint16_t)(((uint32_t)r * a) / 65535u);
	c.green = (uint16_t)(((uint32_t)g * a) / 65535u);
	c.blue  = (uint16_t)(((uint32_t)b * a) / 65535u);
	return c;
}

int ui_measure_text(struct fcft_font *font, const char *text) {
	if (!font || !text) {
		return 0;
	}
	int width = 0;
	const char *p = text;
	uint32_t cp;
	while ((cp = ui_utf8_next(&p)) != 0) {
		const struct fcft_glyph *glyph = fcft_rasterize_char_utf32(
			font, cp, FCFT_SUBPIXEL_NONE);
		if (glyph) {
			width += glyph->advance.x;
		}
	}
	return width;
}

int ui_draw_text(pixman_image_t *dst, struct fcft_font *font,
		const char *text, int x, int baseline_y, int max_x, uint32_t straight_argb) {
	if (!dst || !font || !text || !*text || x >= max_x) {
		return x;
	}
	pixman_color_t pcol = argb_to_pixman(straight_argb);
	pixman_image_t *src = pixman_image_create_solid_fill(&pcol);
	if (!src) {
		return x;
	}

	int pen_x = x;
	const char *p = text;
	uint32_t cp;
	while ((cp = ui_utf8_next(&p)) != 0) {
		const struct fcft_glyph *glyph = fcft_rasterize_char_utf32(
			font, cp, FCFT_SUBPIXEL_NONE);
		if (!glyph) {
			continue;
		}
		if (pen_x + glyph->advance.x > max_x) {
			break;
		}
		if (glyph->pix && glyph->width > 0 && glyph->height > 0) {
			int gx = pen_x + glyph->x;
			int gy = baseline_y - glyph->y;
			if (glyph->is_color_glyph) {
				pixman_image_composite32(PIXMAN_OP_OVER,
					glyph->pix, NULL, dst,
					0, 0, 0, 0, gx, gy, glyph->width, glyph->height);
			} else {
				pixman_image_composite32(PIXMAN_OP_OVER,
					src, glyph->pix, dst,
					0, 0, 0, 0, gx, gy, glyph->width, glyph->height);
			}
		}
		pen_x += glyph->advance.x;
	}

	pixman_image_unref(src);
	return pen_x;
}

int ui_draw_text_ellipsis(pixman_image_t *dst, struct fcft_font *font,
		const char *text, int x, int baseline_y, int max_x, uint32_t straight_argb) {
	if (!dst || !font || !text || !*text || x >= max_x) {
		return x;
	}
	int full_w = ui_measure_text(font, text);
	if (x + full_w <= max_x) {
		return ui_draw_text(dst, font, text, x, baseline_y, max_x, straight_argb);
	}
	int ell_w = ui_measure_text(font, "...");
	int avail = max_x - x - ell_w;
	if (avail <= 0) {
		return x;
	}
	int pen_x = ui_draw_text(dst, font, text, x, baseline_y, x + avail, straight_argb);
	return ui_draw_text(dst, font, "...", pen_x, baseline_y, max_x, straight_argb);
}

int ui_baseline_for_box(struct fcft_font *font, int box_y, int box_h) {
	if (!font) {
		return box_y + box_h / 2 + 4;
	}
	return box_y + (box_h + font->ascent - font->descent) / 2;
}

bool ui_fonts_init(struct curve_fonts *fonts) {
	memset(fonts, 0, sizeof(*fonts));
	if (!fcft_init(FCFT_LOG_COLORIZE_NEVER, false, FCFT_LOG_CLASS_ERROR)) {
		return false;
	}
	const char *env_font = getenv("CURVEWM_FONT");
	if (env_font && *env_font) {
		const char *names[3] = { env_font, "Pebble:size=11", "sans-serif:size=10" };
		fonts->ui = fcft_from_name(3, names, NULL);
		fonts->ui_bold = fcft_from_name(3, names, "weight=bold");
		fonts->mono = fcft_from_name(3, names, NULL);
	} else {
		const char *ui_names[4] = {
			"Inter:size=9.5",
			"DejaVu Sans:size=9.5",
			"Pebble:size=11",
			"sans-serif:size=9.5",
		};
		const char *mono_names[4] = {
			"JetBrains Mono:size=9",
			"DejaVu Sans Mono:size=9",
			"Pebble:size=10.5",
			"monospace:size=9",
		};
		fonts->ui = fcft_from_name(4, ui_names, NULL);
		fonts->ui_bold = fcft_from_name(4, ui_names, "weight=semibold");
		if (!fonts->ui_bold) {
			fonts->ui_bold = fcft_from_name(4, ui_names, "weight=bold");
		}
		fonts->mono = fcft_from_name(4, mono_names, NULL);
	}
	const char *icon_names[2] = { "Pebble:size=11", "sans-serif:size=10" };
	fonts->icon = fcft_from_name(2, icon_names, NULL);
	if (!fonts->ui_bold) fonts->ui_bold = fonts->ui;
	if (!fonts->mono) fonts->mono = fonts->ui;
	if (!fonts->icon) fonts->icon = fonts->ui;
	return fonts->ui != NULL;
}

void ui_fonts_fini(struct curve_fonts *fonts) {
	if (!fonts) {
		return;
	}
	if (fonts->icon && fonts->icon != fonts->ui) fcft_destroy(fonts->icon);
	if (fonts->mono && fonts->mono != fonts->ui) fcft_destroy(fonts->mono);
	if (fonts->ui_bold && fonts->ui_bold != fonts->ui) fcft_destroy(fonts->ui_bold);
	if (fonts->ui) fcft_destroy(fonts->ui);
	memset(fonts, 0, sizeof(*fonts));
	fcft_fini();
}

/* ---------- Wallpaper PNG loader + cover scaler + scrim ---------- */

static void render_fallback_wallpaper(int w, int h, int scrim_pct,
		enum curve_theme_id theme, uint32_t *out) {
	const struct curve_palette *pal = curve_palette_get(theme);
	uint32_t sr = (pal->scrim_rgb >> 16) & 0xffu;
	uint32_t sg = (pal->scrim_rgb >> 8) & 0xffu;
	uint32_t sb = pal->scrim_rgb & 0xffu;
	if (scrim_pct < 0) scrim_pct = 0;
	if (scrim_pct > 100) scrim_pct = 100;
	uint32_t sa = (uint32_t)(scrim_pct * 255 / 100);
	uint32_t inv = 255u - sa;

	for (int y = 0; y < h; y++) {
		float ny = (float)y / (float)(h > 1 ? h - 1 : 1);
		for (int x = 0; x < w; x++) {
			float nx = (float)x / (float)(w > 1 ? w - 1 : 1);
			float d = sqrtf((nx - 0.5f) * (nx - 0.5f) + (ny - 0.45f) * (ny - 0.45f));
			float luma = 36.0f + (1.0f - ny) * 24.0f - d * 20.0f;
			if (luma < 14.0f) luma = 14.0f;
			if (luma > 88.0f) luma = 88.0f;
			uint32_t r = (uint32_t)luma;
			uint32_t g = (uint32_t)(luma * 0.96f);
			uint32_t b = (uint32_t)(luma * 0.98f);
			r = (r * inv + sr * sa + 127u) / 255u;
			g = (g * inv + sg * sa + 127u) / 255u;
			b = (b * inv + sb * sa + 127u) / 255u;
			out[(size_t)y * (size_t)w + (size_t)x] = 0xff000000u | (r << 16) | (g << 8) | b;
		}
	}
}

bool ui_render_wallpaper(const char *png_path, int dst_w, int dst_h,
		int scrim_pct, enum curve_theme_id theme, uint32_t *out_pixels) {
	if (!out_pixels || dst_w <= 0 || dst_h <= 0) {
		return false;
	}
	if (scrim_pct < 0) scrim_pct = 0;
	if (scrim_pct > 100) scrim_pct = 100;

	const char *path = (png_path && *png_path) ? png_path : CURVE_WALLPAPER_DEFAULT;
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		render_fallback_wallpaper(dst_w, dst_h, scrim_pct, theme, out_pixels);
		return false;
	}

	unsigned char sig[8];
	if (fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
		fclose(fp);
		render_fallback_wallpaper(dst_w, dst_h, scrim_pct, theme, out_pixels);
		return false;
	}

	png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png) {
		fclose(fp);
		render_fallback_wallpaper(dst_w, dst_h, scrim_pct, theme, out_pixels);
		return false;
	}
	png_infop info = png_create_info_struct(png);
	if (!info) {
		png_destroy_read_struct(&png, NULL, NULL);
		fclose(fp);
		render_fallback_wallpaper(dst_w, dst_h, scrim_pct, theme, out_pixels);
		return false;
	}

	unsigned char *src_data = NULL;
	png_bytep *rows = NULL;
	if (setjmp(png_jmpbuf(png))) {
		free(rows);
		free(src_data);
		png_destroy_read_struct(&png, &info, NULL);
		fclose(fp);
		render_fallback_wallpaper(dst_w, dst_h, scrim_pct, theme, out_pixels);
		return false;
	}

	png_init_io(png, fp);
	png_set_sig_bytes(png, 8);
	png_read_info(png, info);

	png_uint_32 src_w = png_get_image_width(png, info);
	png_uint_32 src_h = png_get_image_height(png, info);
	int color_type = png_get_color_type(png, info);
	int bit_depth = png_get_bit_depth(png, info);

	if (src_w == 0 || src_h == 0 || src_w > 8192 || src_h > 8192) {
		longjmp(png_jmpbuf(png), 1);
	}
	if (bit_depth == 16) png_set_strip_16(png);
	if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
	if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
		png_set_gray_to_rgb(png);
	}
	if (!(color_type & PNG_COLOR_MASK_ALPHA)) {
		png_set_filler(png, 0xff, PNG_FILLER_AFTER);
	}
	png_read_update_info(png, info);

	size_t rowbytes = png_get_rowbytes(png, info);
	src_data = malloc(rowbytes * (size_t)src_h);
	rows = malloc(sizeof(png_bytep) * (size_t)src_h);
	if (!src_data || !rows) {
		longjmp(png_jmpbuf(png), 1);
	}
	for (png_uint_32 y = 0; y < src_h; y++) {
		rows[y] = src_data + (size_t)y * rowbytes;
	}
	png_read_image(png, rows);
	png_read_end(png, NULL);
	png_destroy_read_struct(&png, &info, NULL);
	fclose(fp);
	free(rows);
	rows = NULL;

	/* Cover-scale (preserve aspect ratio, center crop) with bilinear filter + scrim */
	double scale_x = (double)dst_w / (double)src_w;
	double scale_y = (double)dst_h / (double)src_h;
	double scale = scale_x > scale_y ? scale_x : scale_y;
	double vis_w = (double)dst_w / scale;
	double vis_h = (double)dst_h / scale;
	double off_x = ((double)src_w - vis_w) * 0.5;
	double off_y = ((double)src_h - vis_h) * 0.5;

	const struct curve_palette *pal = curve_palette_get(theme);
	uint32_t sr = (pal->scrim_rgb >> 16) & 0xffu;
	uint32_t sg = (pal->scrim_rgb >> 8) & 0xffu;
	uint32_t sb = pal->scrim_rgb & 0xffu;
	uint32_t sa = (uint32_t)(scrim_pct * 255 / 100);
	uint32_t inv = 255u - sa;

	for (int y = 0; y < dst_h; y++) {
		double sy = off_y + ((double)y + 0.5) / scale - 0.5;
		if (sy < 0.0) sy = 0.0;
		if (sy > (double)(src_h - 1)) sy = (double)(src_h - 1);
		int y0 = (int)sy;
		int y1 = (y0 + 1 < (int)src_h) ? y0 + 1 : y0;
		uint32_t fy = (uint32_t)((sy - (double)y0) * 256.0 + 0.5);
		uint32_t ify = 256u - fy;
		const unsigned char *r0 = src_data + (size_t)y0 * rowbytes;
		const unsigned char *r1 = src_data + (size_t)y1 * rowbytes;
		uint32_t *dst_row = out_pixels + (size_t)y * (size_t)dst_w;

		for (int x = 0; x < dst_w; x++) {
			double sx = off_x + ((double)x + 0.5) / scale - 0.5;
			if (sx < 0.0) sx = 0.0;
			if (sx > (double)(src_w - 1)) sx = (double)(src_w - 1);
			int x0 = (int)sx;
			int x1 = (x0 + 1 < (int)src_w) ? x0 + 1 : x0;
			uint32_t fx = (uint32_t)((sx - (double)x0) * 256.0 + 0.5);
			uint32_t ifx = 256u - fx;

			const unsigned char *p00 = r0 + (size_t)x0 * 4;
			const unsigned char *p10 = r0 + (size_t)x1 * 4;
			const unsigned char *p01 = r1 + (size_t)x0 * 4;
			const unsigned char *p11 = r1 + (size_t)x1 * 4;

			uint32_t w00 = ifx * ify;
			uint32_t w10 = fx * ify;
			uint32_t w01 = ifx * fy;
			uint32_t w11 = fx * fy;

			uint32_t rr = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16;
			uint32_t gg = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16;
			uint32_t bb = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16;

			rr = (rr * inv + sr * sa + 127u) / 255u;
			gg = (gg * inv + sg * sa + 127u) / 255u;
			bb = (bb * inv + sb * sa + 127u) / 255u;

			dst_row[x] = 0xff000000u | (rr << 16) | (gg << 8) | bb;
		}
	}

	free(src_data);
	return true;
}
