/* SPDX-License-Identifier: 0BSD */
/*
 * ui_draw.h - Shared pixman/ARGB8888 drawing primitives, Curve Matte Dark /
 * Daylight Paper palettes, fcft typography, and multi-format picture wallpaper
 * loader (.jpg/.jpeg, .png, .bmp, .tga, and optional .webp).
 */
#ifndef CURVE_UI_DRAW_H
#define CURVE_UI_DRAW_H

#include <fcft/fcft.h>
#include <pixman.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Pebble 1.1.0 UTF-8 glyph constants (U+E000..U+E15A) */
#define PEBBLE_POWER           "\xee\x80\x80" /* U+E000 */
#define PEBBLE_REBOOT          "\xee\x80\x81" /* U+E001 */
#define PEBBLE_SUSPEND         "\xee\x80\x82" /* U+E002 */
#define PEBBLE_LOCK            "\xee\x80\x84" /* U+E004 */
#define PEBBLE_LOGOUT          "\xee\x80\x86" /* U+E006 */
#define PEBBLE_SEARCH          "\xee\x80\x8b" /* U+E00B */
#define PEBBLE_APP_GRID        "\xee\x80\x8c" /* U+E00C */
#define PEBBLE_WS_ACTIVE       "\xee\x80\xa0" /* U+E020 */
#define PEBBLE_WS_INACTIVE     "\xee\x80\xa1" /* U+E021 */
#define PEBBLE_WS_DOT          "\xee\x80\xa3" /* U+E023 */
#define PEBBLE_WIN_CLOSE       "\xee\x80\xae" /* U+E02E */
#define PEBBLE_WIN_MINIMIZE    "\xee\x80\xaf" /* U+E02F */
#define PEBBLE_WIN_MAXIMIZE    "\xee\x80\xb0" /* U+E030 */
#define PEBBLE_WIN_RESTORE     "\xee\x80\xb1" /* U+E031 */
#define PEBBLE_WIN_FULLSCREEN  "\xee\x80\xb2" /* U+E032 */
#define PEBBLE_WIN_FLOATING    "\xee\x80\xb4" /* U+E034 */
#define PEBBLE_LAYOUT_GRID     "\xee\x80\xb8" /* U+E038 */
#define PEBBLE_LAYOUT_MASTER   "\xee\x80\xba" /* U+E03A */
#define PEBBLE_VOL_MUTE        "\xee\x81\x80" /* U+E040 */
#define PEBBLE_VOL_LOW         "\xee\x81\x81" /* U+E041 */
#define PEBBLE_VOL_MED         "\xee\x81\x82" /* U+E042 */
#define PEBBLE_VOL_HIGH        "\xee\x81\x83" /* U+E043 */
#define PEBBLE_PLAY            "\xee\x81\x8a" /* U+E04A */
#define PEBBLE_PAUSE           "\xee\x81\x8b" /* U+E04B */
#define PEBBLE_PREV            "\xee\x81\x8d" /* U+E04D */
#define PEBBLE_NEXT            "\xee\x81\x8e" /* U+E04E */
#define PEBBLE_MUSIC           "\xee\x81\x94" /* U+E054 */
#define PEBBLE_WIFI_OFF        "\xee\x81\xa0" /* U+E060 */
#define PEBBLE_WIFI_4          "\xee\x81\xa5" /* U+E065 */
#define PEBBLE_ETHERNET        "\xee\x81\xa7" /* U+E067 */
#define PEBBLE_UPLOAD          "\xee\x81\xb3" /* U+E073 */
#define PEBBLE_DOWNLOAD        "\xee\x81\xb4" /* U+E074 */
#define PEBBLE_CPU             "\xee\x82\xa0" /* U+E0A0 */
#define PEBBLE_RAM             "\xee\x82\xa1" /* U+E0A1 */
#define PEBBLE_GPU             "\xee\x82\xa2" /* U+E0A2 */
#define PEBBLE_DISK            "\xee\x82\xa3" /* U+E0A3 */
#define PEBBLE_CLOCK           "\xee\x83\x84" /* U+E0C4 */
#define PEBBLE_BELL            "\xee\x83\x80" /* U+E0C0 */
#define PEBBLE_BELL_OFF        "\xee\x83\x82" /* U+E0C2 */
#define PEBBLE_CHEVRON_LEFT    "\xee\x84\x82" /* U+E102 */
#define PEBBLE_CHEVRON_RIGHT   "\xee\x84\x83" /* U+E103 */
#define PEBBLE_CHECK           "\xee\x84\x8d" /* U+E10D */
#define PEBBLE_CALENDAR        "\xee\x83\x87" /* U+E0C7 */
#define PEBBLE_TERMINAL        "\xee\x84\xb0" /* U+E130 */
#define PEBBLE_APP_BROWSER     "\xee\x84\xb1" /* U+E131 */
#define PEBBLE_APP_FILES       "\xee\x84\xb2" /* U+E132 */
#define PEBBLE_APP_CODE        "\xee\x84\xb3" /* U+E133 */
#define PEBBLE_APP_TEXT        "\xee\x84\xb4" /* U+E134 */
#define PEBBLE_CURVE           "\xee\x85\x9a" /* U+E15A */

#define CURVE_WALLPAPER_DEFAULT "/usr/share/backgrounds/curve/default.jpg"

enum curve_theme_id {
	CURVE_THEME_DARK = 0,
	CURVE_THEME_LIGHT = 1,
};

struct curve_palette {
	uint32_t bg_backdrop;
	uint32_t scrim_rgb;       /* 0x00RRGGBB */
	uint32_t bg_shell_wl;     /* translucent ARGB on Wayland */
	uint32_t bg_shell_x11;    /* opaque ARGB on X11 */
	uint32_t bg_window;
	uint32_t bg_surface;
	uint32_t bg_surface_hover;
	uint32_t border;
	uint32_t border_subtle;
	uint32_t border_active;
	uint32_t border_inactive;
	uint32_t text_primary;
	uint32_t text_secondary;
	uint32_t text_muted;
	uint32_t accent;
	uint32_t accent_hover;
	uint32_t accent_soft;
	uint32_t accent_border;
	uint32_t text_on_accent;
	uint32_t ok;
	uint32_t warn;
	uint32_t alert;
};

struct curve_fonts {
	struct fcft_font *ui;
	struct fcft_font *ui_bold;
	struct fcft_font *mono;
	struct fcft_font *icon;
};

const struct curve_palette *curve_palette_get(enum curve_theme_id theme);
void curve_argb_to_float4(uint32_t argb, float out[4]);

/* Premultiplied ARGB8888 pixel primitives (safe clipping, smooth AA) */
uint32_t ui_premul(uint32_t straight_argb);
void ui_clear_premul(uint32_t *pixels, int bw, int bh, uint32_t straight_argb);
void ui_fill_rect(uint32_t *pixels, int bw, int bh,
	int x, int y, int w, int h, uint32_t straight_argb);
void ui_fill_rounded_rect(uint32_t *pixels, int bw, int bh,
	int x, int y, int w, int h, float radius, uint32_t straight_argb);
void ui_stroke_rounded_rect(uint32_t *pixels, int bw, int bh,
	int x, int y, int w, int h, float radius, float thickness, uint32_t straight_argb);
void ui_draw_pill(uint32_t *pixels, int bw, int bh,
	int x, int y, int w, int h, float radius,
	uint32_t fill_argb, uint32_t border_argb);
void ui_fill_circle(uint32_t *pixels, int bw, int bh,
	float cx, float cy, float radius, uint32_t straight_argb);
void ui_stroke_circle(uint32_t *pixels, int bw, int bh,
	float cx, float cy, float radius, float thickness, uint32_t straight_argb);

/* UTF-8 + fcft text helpers */
uint32_t ui_utf8_next(const char **p);
int ui_measure_text(struct fcft_font *font, const char *text);
int ui_draw_text(pixman_image_t *dst, struct fcft_font *font,
	const char *text, int x, int baseline_y, int max_x, uint32_t straight_argb);
int ui_draw_text_ellipsis(pixman_image_t *dst, struct fcft_font *font,
	const char *text, int x, int baseline_y, int max_x, uint32_t straight_argb);
int ui_baseline_for_box(struct fcft_font *font, int box_y, int box_h);

bool ui_fonts_init(struct curve_fonts *fonts);
void ui_fonts_fini(struct curve_fonts *fonts);

/* Multi-format picture wallpaper loader with bilinear cover scaling and scrim */
bool ui_is_supported_wallpaper_ext(const char *path);
bool ui_resolve_initial_wallpaper(char *out_path, size_t cap);
bool ui_expand_wallpaper_path(const char *raw_path, char *out_path, size_t cap);
bool ui_save_wallpaper_config(const char *path);
enum curve_theme_id ui_load_initial_theme(void);
bool ui_render_wallpaper(const char *img_path, int dst_w, int dst_h,
	int scrim_pct, enum curve_theme_id theme, uint32_t *out_pixels);
void ui_wallpaper_cache_free(void);

#endif /* CURVE_UI_DRAW_H */
