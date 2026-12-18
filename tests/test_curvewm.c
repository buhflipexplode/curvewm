/* SPDX-License-Identifier: 0BSD */
/*
 * test_curvewm.c - Unit and integration tests for curvewm 0.2.6 shared modules
 * (ui_draw 4-color semantic palettes & picture wallpapers, sys_telemetry, layout,
 * bar_render 4-color icon rules + MPRIS/App-Tray/Notification pills, notif_state,
 * tray_menu, ipc_proto, xcursor_file Xcur loader, curve-brightness,
 * curve-power-ctl S3 wakeup sanitizer & elogind/nvidia-sleep.sh delegation,
 * and startcurve bounded session log rotation).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/bar_render.h"
#include "../src/ipc_proto.h"
#include "../src/layout.h"
#include "../src/notif_state.h"
#include "../src/sys_telemetry.h"
#include "../src/tray_menu.h"
#include "../src/ui_draw.h"
#include "../src/xcursor_file.h"

#include <assert.h>
#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(1); \
	} \
	g_pass++; \
} while (0)

static bool write_argb_png(const char *path, int w, int h, const uint32_t *pixels) {
	FILE *fp = fopen(path, "wb");
	if (!fp) return false;
	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png) { fclose(fp); return false; }
	png_infop info = png_create_info_struct(png);
	if (!info) { png_destroy_write_struct(&png, NULL); fclose(fp); return false; }
	if (setjmp(png_jmpbuf(png))) {
		png_destroy_write_struct(&png, &info);
		fclose(fp);
		return false;
	}
	png_init_io(png, fp);
	png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8,
		PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
		PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png, info);

	unsigned char *row = malloc((size_t)w * 4);
	for (int y = 0; y < h; y++) {
		const uint32_t *src = pixels + (size_t)y * (size_t)w;
		for (int x = 0; x < w; x++) {
			uint32_t px = src[x];
			uint32_t a = (px >> 24) & 0xffu;
			uint32_t r = (px >> 16) & 0xffu;
			uint32_t g = (px >> 8) & 0xffu;
			uint32_t b = px & 0xffu;
			if (a > 0 && a < 255) {
				r = (r * 255u) / a; if (r > 255) r = 255;
				g = (g * 255u) / a; if (g > 255) g = 255;
				b = (b * 255u) / a; if (b > 255) b = 255;
			}
			row[x * 4 + 0] = (unsigned char)r;
			row[x * 4 + 1] = (unsigned char)g;
			row[x * 4 + 2] = (unsigned char)b;
			row[x * 4 + 3] = (unsigned char)a;
		}
		png_write_row(png, row);
	}
	free(row);
	png_write_end(png, NULL);
	png_destroy_write_struct(&png, &info);
	fclose(fp);
	return true;
}

/* Write a tiny uncompressed 24-bit 4x4 BMP image with solid RGB */
static bool write_solid_bmp(const char *path, uint8_t r, uint8_t g, uint8_t b) {
	FILE *fp = fopen(path, "wb");
	if (!fp) return false;
	uint8_t hdr[54] = {0};
	uint32_t file_sz = 54 + 4 * 12;
	hdr[0] = 'B'; hdr[1] = 'M';
	hdr[2] = (uint8_t)(file_sz & 0xff);
	hdr[10] = 54;
	hdr[14] = 40;
	hdr[18] = 4; /* width = 4 */
	hdr[22] = 4; /* height = 4 */
	hdr[26] = 1; /* planes = 1 */
	hdr[28] = 24; /* 24 bpp */
	if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) { fclose(fp); return false; }
	uint8_t row[12] = { b, g, r, b, g, r, b, g, r, b, g, r };
	for (int y = 0; y < 4; y++) {
		if (fwrite(row, 1, sizeof(row), fp) != sizeof(row)) { fclose(fp); return false; }
	}
	fclose(fp);
	return true;
}

/* Write a tiny uncompressed 24-bit 4x4 TGA image with solid RGB */
static bool write_solid_tga(const char *path, uint8_t r, uint8_t g, uint8_t b) {
	FILE *fp = fopen(path, "wb");
	if (!fp) return false;
	uint8_t hdr[18] = {0};
	hdr[2] = 2; /* uncompressed true-color */
	hdr[12] = 4; /* width = 4 */
	hdr[14] = 4; /* height = 4 */
	hdr[16] = 24; /* 24 bpp */
	if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) { fclose(fp); return false; }
	uint8_t px[3] = { b, g, r };
	for (int i = 0; i < 16; i++) {
		if (fwrite(px, 1, 3, fp) != 3) { fclose(fp); return false; }
	}
	fclose(fp);
	return true;
}

static void test_palette_and_wallpapers(void) {
	CHECK(CURVE_TITLEBAR_HEIGHT == 0);

	const struct curve_palette *dk = curve_palette_get(CURVE_THEME_DARK);
	const struct curve_palette *lt = curve_palette_get(CURVE_THEME_LIGHT);
	CHECK(dk->bg_window == 0xff181416u);
	CHECK(dk->bg_surface == 0xff211b1eu);
	CHECK(dk->border == 0xff32282bu);
	CHECK(dk->text_primary == 0xfff5eceeu);
	CHECK(dk->text_secondary == 0xff9e8e93u);
	CHECK(dk->text_muted == 0xff6e5e63u);
	CHECK(dk->accent == 0xffea8383u);
	CHECK(dk->text_on_accent == 0xff181416u);
	CHECK(lt->bg_window == 0xffffffffu);
	CHECK(lt->text_primary == 0xff181416u);
	CHECK(lt->text_secondary == 0xff5e5055u);
	CHECK(lt->text_muted == 0xff8c7d82u);
	CHECK(lt->accent == 0xffc85656u);
	CHECK(lt->text_on_accent == 0xffffffffu);

	uint32_t buf[64 * 64];
	ui_clear_premul(buf, 64, 64, dk->bg_window);
	CHECK(buf[0] == 0xff181416u);

	ui_draw_pill(buf, 64, 64, 8, 8, 48, 26, 6.0f, dk->bg_surface, dk->border);
	CHECK(buf[20 * 64 + 32] == dk->bg_surface);
	CHECK(buf[0] == dk->bg_window);

	ui_fill_circle(buf, 64, 64, 32.0f, 48.0f, 5.0f, dk->accent);
	CHECK(buf[48 * 64 + 32] == dk->accent);

	/* Test bundled CC0 JPEG natural landscape wallpapers with 0% scrim */
	uint32_t wp[320 * 180];
	CHECK(ui_render_wallpaper("assets/twilight-ridge.jpg", 320, 180, 0, CURVE_THEME_DARK, wp));
	CHECK((wp[90 * 320 + 160] >> 24) == 0xffu);
	CHECK(ui_render_wallpaper("assets/ocean-horizon.jpg", 320, 180, 0, CURVE_THEME_DARK, wp));
	CHECK((wp[90 * 320 + 160] >> 24) == 0xffu);
	CHECK(ui_render_wallpaper("assets/misty-forest.jpg", 320, 180, 0, CURVE_THEME_DARK, wp));
	CHECK((wp[90 * 320 + 160] >> 24) == 0xffu);

	/* Test PNG, BMP, TGA decoding + recursive ~/Pictures/Wallpapers discovery + config save */
	char tmp_tmpl[] = "/tmp/curvewm-test-XXXXXX";
	char *tdir = mkdtemp(tmp_tmpl);
	CHECK(tdir != NULL);

	char p_png[256], p_bmp[256], p_tga[256];
	snprintf(p_png, sizeof(p_png), "%s/solid.png", tdir);
	snprintf(p_bmp, sizeof(p_bmp), "%s/solid.bmp", tdir);
	snprintf(p_tga, sizeof(p_tga), "%s/solid.tga", tdir);

	uint32_t solid_coral[16];
	for (int i = 0; i < 16; i++) solid_coral[i] = 0xffea8383u;
	CHECK(write_argb_png(p_png, 4, 4, solid_coral));
	CHECK(write_solid_bmp(p_bmp, 0x34, 0x78, 0xbc));
	CHECK(write_solid_tga(p_tga, 0x22, 0x99, 0x55));

	/* 0% scrim preserves exact source RGB */
	CHECK(ui_render_wallpaper(p_png, 16, 16, 0, CURVE_THEME_DARK, buf));
	CHECK(buf[8 * 16 + 8] == 0xffea8383u);
	CHECK(ui_render_wallpaper(p_bmp, 16, 16, 0, CURVE_THEME_DARK, buf));
	CHECK(buf[8 * 16 + 8] == 0xff3478bcu);
	CHECK(ui_render_wallpaper(p_tga, 16, 16, 0, CURVE_THEME_DARK, buf));
	CHECK(buf[8 * 16 + 8] == 0xff229955u);

	/* Recursive ~/Pictures/Wallpapers/Nature/sub.bmp discovery & ~/.config/curve/wallpaper */
	char old_home[512] = {0};
	const char *eh = getenv("HOME");
	if (eh) snprintf(old_home, sizeof(old_home), "%s", eh);
	setenv("HOME", tdir, 1);
	unsetenv("XDG_CONFIG_HOME");
	unsetenv("CURVEWM_WALLPAPER");

	char d1[256], d2[256], d3[256], sub_img[300];
	snprintf(d1, sizeof(d1), "%s/Pictures", tdir);
	snprintf(d2, sizeof(d2), "%s/Pictures/Wallpapers", tdir);
	snprintf(d3, sizeof(d3), "%s/Pictures/Wallpapers/Nature", tdir);
	mkdir(d1, 0755);
	mkdir(d2, 0755);
	mkdir(d3, 0755);
	snprintf(sub_img, sizeof(sub_img), "%s/alpine.bmp", d3);
	CHECK(write_solid_bmp(sub_img, 0x10, 0x40, 0x80));

	char resolved[1024];
	CHECK(ui_resolve_initial_wallpaper(resolved, sizeof(resolved)));
	CHECK(strstr(resolved, "Pictures/Wallpapers/Nature/alpine.bmp") != NULL);

	/* Persisted ~/.config/curve/wallpaper takes priority over ~/Pictures/Wallpapers */
	CHECK(ui_save_wallpaper_config(p_tga));
	CHECK(ui_resolve_initial_wallpaper(resolved, sizeof(resolved)));
	CHECK(strstr(resolved, "solid.tga") != NULL);

	/* Persisted ~/.config/curve/theme loading */
	CHECK(ui_load_initial_theme() == CURVE_THEME_DARK);
	char th_file[300];
	snprintf(th_file, sizeof(th_file), "%s/.config/curve/theme", tdir);
	FILE *tf = fopen(th_file, "w");
	CHECK(tf != NULL);
	fputs("light\n", tf);
	fclose(tf);
	CHECK(ui_load_initial_theme() == CURVE_THEME_LIGHT);

	if (old_home[0]) setenv("HOME", old_home, 1);

	/* Fallback path when missing file still produces valid opaque pixels */
	bool missing = ui_render_wallpaper("/nonexistent/missing.jpg", 64, 64, 0, CURVE_THEME_DARK, buf);
	CHECK(!missing);
	CHECK((buf[32 * 64 + 32] >> 24) == 0xffu);
	ui_wallpaper_cache_free();

	char rm_cmd[320];
	snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tdir);
	CHECK(system(rm_cmd) == 0);
}

static void test_layout_engine(void) {
	struct curve_rect usable = { 0, 38, 1280, 762 };
	struct curve_rect r[6];

	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 1, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].x == 10 && r[0].y == 48 && r[0].w == 1260 && r[0].h == 742);

	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 2, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].w + r[1].w + 10 == 1260);
	CHECK(r[1].x == r[0].x + r[0].w + 10);
	CHECK(abs(r[0].w - (int)lroundf(1250.0f * 0.575f)) <= 1);

	/* Multi-monitor second output at x=1280 */
	struct curve_rect usable_m2 = { 1280, 38, 1280, 762 };
	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable_m2, 2, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].x == 1290 && r[0].y == 48);
	CHECK(r[0].w + r[1].w + 10 == 1260);

	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 3, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].w + r[1].w + 10 == 1260);
	CHECK(r[1].h + r[2].h + 10 == 742);

	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 4, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].w + r[1].w + 10 == 1260);
	CHECK(r[0].h + r[2].h + 10 == 742);

	CHECK(curve_layout_compute(CURVE_LAYOUT_GAPLESS, usable, 2, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].x == 0 && r[0].y == 38);
	CHECK(r[0].w + r[1].w + 2 == 1280);
	CHECK(r[0].h == 762 && r[1].h == 762);

	CHECK(!curve_layout_compute(CURVE_LAYOUT_FLOATING, usable, 2, CURVE_MASTER_DEFAULT, r));
}

static void test_telemetry_parsers(void) {
	uint64_t tot = 0, idle = 0;
	CHECK(sys_parse_proc_stat("cpu  100 20 30 850 10 0 0 0\n", &tot, &idle));
	CHECK(tot == 1010 && idle == 860);

	int ram = sys_parse_proc_meminfo(
		"MemTotal:       16000000 kB\n"
		"MemFree:         2000000 kB\n"
		"MemAvailable:    4000000 kB\n");
	CHECK(ram == 75);

	uint64_t rx = 0, tx = 0;
	CHECK(sys_parse_proc_net_dev(
		"Inter-|   Receive | Transmit\n"
		"    lo: 999999 0 0 0 0 0 0 0 999999 0 0 0 0 0 0 0\n"
		"  eth0: 1048576 10 0 0 0 0 0 0 524288 5 0 0 0 0 0 0\n", &rx, &tx));
	CHECK(rx == 1048576ull && tx == 524288ull);

	int vol = 0;
	bool muted = false;
	CHECK(sys_parse_vol_line("72 muted\n", &vol, &muted));
	CHECK(vol == 72 && muted == true);
}

static bool rect_has_pink_accent(const uint32_t *pixels, int w, int h,
		struct curve_rect r, bool is_light) {
	int x0 = r.x < 0 ? 0 : r.x;
	int y0 = r.y < 0 ? 0 : r.y;
	int x1 = (r.x + r.w) > w ? w : (r.x + r.w);
	int y1 = (r.y + r.h) > h ? h : (r.y + r.h);
	for (int y = y0; y < y1; y++) {
		for (int x = x0; x < x1; x++) {
			uint32_t px = pixels[(size_t)y * (size_t)w + (size_t)x];
			uint32_t a = (px >> 24) & 0xffu;
			uint32_t cr = (px >> 16) & 0xffu;
			uint32_t cg = (px >> 8) & 0xffu;
			uint32_t cb = px & 0xffu;
			if (a > 0 && a < 255) {
				cr = (cr * 255u) / a;
				cg = (cg * 255u) / a;
				cb = (cb * 255u) / a;
			}
			/* Pink #EA8383 (234,131,131) in Dark or #C85656 (200,86,86) in Light has R - G >= 45 */
			if (!is_light && cr >= 170 && cr > cg + 45 && cr > cb + 45) return true;
			if (is_light && cr >= 150 && cg <= 140 && cr > cg + 45 && cr > cb + 45) return true;
		}
	}
	return false;
}

static bool rect_has_bright_white(const uint32_t *pixels, int w, int h, struct curve_rect r) {
	int x0 = r.x < 0 ? 0 : r.x;
	int y0 = r.y < 0 ? 0 : r.y;
	int x1 = (r.x + r.w) > w ? w : (r.x + r.w);
	int y1 = (r.y + r.h) > h ? h : (r.y + r.h);
	for (int y = y0; y < y1; y++) {
		for (int x = x0; x < x1; x++) {
			uint32_t px = pixels[(size_t)y * (size_t)w + (size_t)x];
			uint32_t a = (px >> 24) & 0xffu;
			uint32_t cr = (px >> 16) & 0xffu;
			uint32_t cg = (px >> 8) & 0xffu;
			uint32_t cb = px & 0xffu;
			if (a > 0 && a < 255) {
				cr = (cr * 255u) / a;
				cg = (cg * 255u) / a;
				cb = (cb * 255u) / a;
			}
			/* #F5ECEE (245,236,238) vs #9E8E93 (158,142,147) / #6E5E63 (110,94,99) */
			if (cr >= 210 && cg >= 200 && cb >= 200) return true;
		}
	}
	return false;
}

static void test_bar_rendering(const char *proof_dir) {
	struct curve_fonts fonts;
	ui_fonts_init(&fonts);

	struct curve_telemetry_data td;
	memset(&td, 0, sizeof(td));
	td.cpu_pct = 24;
	td.ram_pct = 62; /* < 80% must NOT trigger pink alert! */
	td.disk_pct = 38;
	td.gpu_avail = true;
	td.gpu_pct = 18;
	td.net_rx_mbs = 1.4;
	td.net_tx_mbs = 0.3;
	td.net_kind = CURVE_NET_WIFI;
	td.vol_pct = 68;
	td.vol_muted = false;
	td.media_state = CURVE_MEDIA_PLAYING;
	snprintf(td.media_artist, sizeof(td.media_artist), "Nils Frahm");
	snprintf(td.media_title, sizeof(td.media_title), "Says");

	struct curve_bar_state st;
	memset(&st, 0, sizeof(st));
	st.is_wayland = false; /* opaque X11/Wayland bar background for crisp pixel checks */
	st.theme = CURVE_THEME_DARK;
	st.active_ws = 2;
	st.ws_scroll = 1;
	st.ws_occupied = 0x07u;
	st.layout = CURVE_LAYOUT_MASTER_STACK;
	st.has_focused = true;
	st.focused_app = "foot";
	st.focused_title = "lesserfield@curve:~";
	st.telemetry = &td;
	st.media_visible = true;
	st.media_artist = "Nils Frahm";
	st.media_title = "Says";
	st.notif_enabled = true;
	st.notif_unread = 3;
	st.notif_dnd = false;

	/* Synthetic 18x18 cyan icon + letter-badge fallback icon for App Tray Pill */
	uint32_t tray_icon_pix[CURVE_TRAY_ICON * CURVE_TRAY_ICON];
	for (int i = 0; i < CURVE_TRAY_ICON * CURVE_TRAY_ICON; i++) {
		tray_icon_pix[i] = 0xff22cc88u;
	}
	struct curve_tray_slot tray_slots[2];
	memset(tray_slots, 0, sizeof(tray_slots));
	tray_slots[0].argb = tray_icon_pix;
	tray_slots[0].w = CURVE_TRAY_ICON;
	tray_slots[0].h = CURVE_TRAY_ICON;
	tray_slots[1].badge[0] = 'T';
	tray_slots[1].badge[1] = '\0';
	st.tray = tray_slots;
	st.tray_count = 2;

	int w = 1280, h = CURVE_BAR_HEIGHT;
	uint32_t *pix_dk_act = calloc((size_t)w * (size_t)h, 4);
	uint32_t *pix_dk_mut = calloc((size_t)w * (size_t)h, 4);
	uint32_t *pix_lt_act = calloc((size_t)w * (size_t)h, 4);
	uint32_t *pix_lt_mut = calloc((size_t)w * (size_t)h, 4);
	struct curve_bar_hitboxes hits;
	bar_render(pix_dk_act, w, h, &fonts, &st, &hits);

	int ws = 0;
	CHECK(hits.app_menu.w > 40);
	CHECK(bar_hit_test(&hits, hits.app_menu.x + 10, 19, &ws) == BAR_HIT_APP_MENU);
	CHECK(bar_hit_test(&hits, hits.ws_dots[2].x + 10, 19, &ws) == BAR_HIT_WS_DOT && ws == 3);
	CHECK(bar_hit_test(&hits, hits.window_menu.x + 10, 19, &ws) == BAR_HIT_WINDOW_MENU);
	CHECK(hits.notif.w > 20);
	CHECK(bar_hit_test(&hits, hits.notif.x + 10, 19, &ws) == BAR_HIT_NOTIFICATIONS);
	CHECK(bar_hit_test(&hits, hits.clock.x + 10, 19, &ws) == BAR_HIT_CLOCK);
	CHECK(bar_hit_test(&hits, hits.media_prev.x + 4, 19, &ws) == BAR_HIT_MEDIA_PREV);
	CHECK(bar_hit_test(&hits, hits.media_toggle.x + 4, 19, &ws) == BAR_HIT_MEDIA_TOGGLE);
	CHECK(bar_hit_test(&hits, hits.media_next.x + 4, 19, &ws) == BAR_HIT_MEDIA_NEXT);
	CHECK(bar_hit_test(&hits, hits.telemetry.x + 10, 19, &ws) == BAR_HIT_TELEMETRY);
	CHECK(hits.app_tray.w > 40 && hits.tray_slot_count == 2);
	CHECK(bar_hit_test(&hits, hits.tray_slots[0].x + 10, 19, &ws) == BAR_HIT_APP_TRAY && ws == 0);
	CHECK(bar_hit_test(&hits, hits.tray_slots[1].x + 10, 19, &ws) == BAR_HIT_APP_TRAY && ws == 1);
	CHECK(bar_hit_test(&hits, hits.quick_settings.x + 10, 19, &ws) == BAR_HIT_QUICK_SETTINGS);
	CHECK(bar_hit_test(&hits, hits.layout_btn.x + 10, 19, &ws) == BAR_HIT_LAYOUT);

	/* Verify icon pixel blitted into App Tray slot 0 */
	int s0cx = hits.tray_slots[0].x + hits.tray_slots[0].w / 2;
	int s0cy = hits.tray_slots[0].y + hits.tray_slots[0].h / 2;
	CHECK(pix_dk_act[(size_t)s0cy * (size_t)w + (size_t)s0cx] == 0xff22cc88u);

	/* Strict left-to-right ordering:
	 * Logo -> WS -> Focused Window -> Notification -> Clock -> MPRIS -> Telemetry -> App Tray -> Systray -> Layout */
	CHECK(hits.app_menu.x + hits.app_menu.w < hits.ws_strip.x);
	CHECK(hits.ws_strip.x + hits.ws_strip.w < hits.window_menu.x);
	CHECK(hits.window_menu.x + hits.window_menu.w < hits.notif.x);
	CHECK(hits.notif.x + hits.notif.w < hits.clock.x);
	CHECK(hits.clock.x + hits.clock.w < hits.media_pill.x);
	CHECK(hits.media_pill.x + hits.media_pill.w < hits.telemetry.x);
	CHECK(hits.telemetry.x + hits.telemetry.w < hits.app_tray.x);
	CHECK(hits.app_tray.x + hits.app_tray.w < hits.quick_settings.x);
	CHECK(hits.quick_settings.x + hits.quick_settings.w < hits.layout_btn.x);

	/* Strict 4-Color Semantic Icon Accent assertions (Dark Active):
	 * PINK only on Curve logo, active workspace dot, unread notification bell, playing media, and active tiled layout button!
	 * ZERO pink on focused window pill, date/clock pill, normal telemetry (<80%), app tray (no attention), or system tray! */
	if (fonts.icon && fonts.ui) {
		CHECK(rect_has_pink_accent(pix_dk_act, w, h, hits.app_menu, false));
		CHECK(rect_has_pink_accent(pix_dk_act, w, h, hits.ws_dots[1], false));
		CHECK(!rect_has_pink_accent(pix_dk_act, w, h, hits.ws_dots[0], false));
		CHECK(!rect_has_pink_accent(pix_dk_act, w, h, hits.ws_dots[3], false));
		CHECK(!rect_has_pink_accent(pix_dk_act, w, h, hits.window_menu, false));
		CHECK(rect_has_bright_white(pix_dk_act, w, h, hits.window_menu));
		CHECK(rect_has_pink_accent(pix_dk_act, w, h, hits.notif, false));
		CHECK(rect_has_bright_white(pix_dk_act, w, h, hits.notif));
		CHECK(!rect_has_pink_accent(pix_dk_act, w, h, hits.clock, false));
		CHECK(rect_has_bright_white(pix_dk_act, w, h, hits.clock));
		CHECK(rect_has_pink_accent(pix_dk_act, w, h, hits.media_pill, false));
		CHECK(!rect_has_pink_accent(pix_dk_act, w, h, hits.telemetry, false));
		CHECK(rect_has_bright_white(pix_dk_act, w, h, hits.telemetry));
		CHECK(!rect_has_pink_accent(pix_dk_act, w, h, hits.quick_settings, false));
		CHECK(rect_has_bright_white(pix_dk_act, w, h, hits.quick_settings));
		CHECK(rect_has_pink_accent(pix_dk_act, w, h, hits.layout_btn, false));
	}

	/* Light Active state */
	st.theme = CURVE_THEME_LIGHT;
	struct curve_bar_hitboxes hits_lt_act;
	bar_render(pix_lt_act, w, h, &fonts, &st, &hits_lt_act);
	if (fonts.icon && fonts.ui) {
		CHECK(rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.app_menu, true));
		CHECK(rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.ws_dots[1], true));
		CHECK(!rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.window_menu, true));
		CHECK(rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.notif, true));
		CHECK(!rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.clock, true));
		CHECK(!rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.telemetry, true));
		CHECK(!rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.quick_settings, true));
		CHECK(rect_has_pink_accent(pix_lt_act, w, h, hits_lt_act.layout_btn, true));
	}

	/* Dark Muted + Disconnected + Desktop + Floating + >=80% Telemetry Alert + Hidden Media + Hidden App Tray + DND Notif */
	st.theme = CURVE_THEME_DARK;
	st.has_focused = false;
	st.focused_app = NULL;
	st.focused_title = NULL;
	st.layout = CURVE_LAYOUT_FLOATING;
	td.net_kind = CURVE_NET_NONE;
	td.vol_muted = true;
	st.media_visible = false; /* Paused/Stopped/None -> completely hidden */
	st.tray = NULL;
	st.tray_count = 0;        /* 0 tray apps -> completely hidden */
	st.notif_unread = 0;
	st.notif_dnd = true;
	td.cpu_pct = 86; /* >= 80% high-load alert -> PINK */
	struct curve_bar_hitboxes hits_dk_mut;
	bar_render(pix_dk_mut, w, h, &fonts, &st, &hits_dk_mut);
	CHECK(hits_dk_mut.media_pill.w == 0);
	CHECK(hits_dk_mut.app_tray.w == 0 && hits_dk_mut.tray_slot_count == 0);
	CHECK(hits_dk_mut.notif.w > 20);
	if (fonts.icon && fonts.ui) {
		/* Desktop pill, DND notif pill, muted/disconnected tray, and floating layout = GREY */
		CHECK(!rect_has_pink_accent(pix_dk_mut, w, h, hits_dk_mut.window_menu, false));
		CHECK(!rect_has_bright_white(pix_dk_mut, w, h, hits_dk_mut.window_menu));
		CHECK(!rect_has_pink_accent(pix_dk_mut, w, h, hits_dk_mut.notif, false));
		CHECK(!rect_has_bright_white(pix_dk_mut, w, h, hits_dk_mut.notif));
		CHECK(!rect_has_pink_accent(pix_dk_mut, w, h, hits_dk_mut.quick_settings, false));
		CHECK(!rect_has_bright_white(pix_dk_mut, w, h, hits_dk_mut.quick_settings));
		CHECK(!rect_has_pink_accent(pix_dk_mut, w, h, hits_dk_mut.layout_btn, false));
		CHECK(!rect_has_bright_white(pix_dk_mut, w, h, hits_dk_mut.layout_btn));
		/* CPU >= 80% triggers pink telemetry alert */
		CHECK(rect_has_pink_accent(pix_dk_mut, w, h, hits_dk_mut.telemetry, false));
	}

	/* Light Muted + Disconnected + Desktop + Floating + >=80% Telemetry Alert state */
	st.theme = CURVE_THEME_LIGHT;
	struct curve_bar_hitboxes hits_lt_mut;
	bar_render(pix_lt_mut, w, h, &fonts, &st, &hits_lt_mut);
	if (fonts.icon && fonts.ui) {
		CHECK(!rect_has_pink_accent(pix_lt_mut, w, h, hits_lt_mut.window_menu, true));
		CHECK(!rect_has_pink_accent(pix_lt_mut, w, h, hits_lt_mut.quick_settings, true));
		CHECK(!rect_has_pink_accent(pix_lt_mut, w, h, hits_lt_mut.layout_btn, true));
		CHECK(rect_has_pink_accent(pix_lt_mut, w, h, hits_lt_mut.telemetry, true));
	}

	if (proof_dir) {
		mkdir(proof_dir, 0755);
		char p[256];
		snprintf(p, sizeof(p), "%s/bar-dark.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pix_dk_act));
		snprintf(p, sizeof(p), "%s/bar-dark-muted.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pix_dk_mut));
		snprintf(p, sizeof(p), "%s/bar-light.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pix_lt_act));
		snprintf(p, sizeof(p), "%s/bar-light-muted.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pix_lt_mut));

		/* Composite 4-row showcase sheet (1280 x 260) */
		int sh_h = 260;
		uint32_t *sheet = calloc((size_t)w * (size_t)sh_h, 4);
		ui_clear_premul(sheet, w, sh_h, 0xff120f11u);
		pixman_image_t *sdst = pixman_image_create_bits(PIXMAN_a8r8g8b8, w, sh_h, sheet, w * 4);
		const char *labels[4] = {
			"1. Matte Dark (Connected Wi-Fi + Unmuted Vol + Focused foot + Tiled Master-Stack + Playing Media)",
			"2. Matte Dark (Disconnected + Muted Vol + Desktop Unfocused + Floating Off + 86% CPU High-Load Alert)",
			"3. Daylight Paper Light (Connected Wi-Fi + Unmuted Vol + Focused foot + Tiled Master-Stack + Playing Media)",
			"4. Daylight Paper Light (Disconnected + Muted Vol + Desktop Unfocused + Floating Off + 86% CPU High-Load Alert)"
		};
		const uint32_t *rows_px[4] = { pix_dk_act, pix_dk_mut, pix_lt_act, pix_lt_mut };
		for (int r = 0; r < 4; r++) {
			int y_lbl = 16 + r * 62;
			int y_bar = 22 + r * 62;
			if (sdst && fonts.ui_bold) {
				ui_draw_text(sdst, fonts.ui_bold, labels[r], 12, y_lbl, w - 12, 0xfff5eceeu);
			}
			memcpy(sheet + (size_t)y_bar * (size_t)w, rows_px[r], (size_t)w * (size_t)h * 4);
		}
		if (sdst) pixman_image_unref(sdst);
		snprintf(p, sizeof(p), "%s/bar-4color-showcase.png", proof_dir);
		CHECK(write_argb_png(p, w, sh_h, sheet));
		free(sheet);
	}

	free(pix_dk_act);
	free(pix_dk_mut);
	free(pix_lt_act);
	free(pix_lt_mut);
	ui_fonts_fini(&fonts);
}

static void test_ipc_formatting(void) {
	const char *apps[2] = { "foot", "firefox" };
	struct curve_output_info outs[2] = {
		{ .name = "Virtual-1", .x = 0,    .y = 0, .w = 1280, .h = 800, .focused = 0 },
		{ .name = "Virtual-2", .x = 1280, .y = 0, .w = 1280, .h = 800, .focused = 1 },
	};
	struct curve_status_snapshot st = {
		.backend = "wayland",
		.ws = 3,
		.ws_occupied = 5,
		.layout = "master-stack",
		.theme = "dark",
		.scrim = 0,
		.brightness = 80,
		.wallpaper = "/usr/share/backgrounds/curve/default.jpg",
		.bar_height = 38,
		.bar_visible = 1,
		.focused_id = 42,
		.focused_app = "foot",
		.focused_title = "shell \"test\"",
		.window_count = 2,
		.outputs = outs,
		.output_count = 2,
		.active_output = "Virtual-2",
		.active_output_x = 1280,
		.active_output_y = 0,
		.active_output_w = 1280,
		.active_output_h = 800,
		.apps_running = apps,
		.apps_count = 2,
	};
	char buf[4096];
	curve_format_status_kv(buf, sizeof(buf), &st);
	CHECK(strstr(buf, "backend=wayland\n") != NULL);
	CHECK(strstr(buf, "scrim=0\n") != NULL);
	CHECK(strstr(buf, "brightness=80\n") != NULL);
	CHECK(strstr(buf, "wallpaper=/usr/share/backgrounds/curve/default.jpg\n") != NULL);
	CHECK(strstr(buf, "output_count=2\n") != NULL);
	CHECK(strstr(buf, "active_output=Virtual-2\n") != NULL);
	CHECK(strstr(buf, "active_output_geom=1280,0,1280,800\n") != NULL);
	CHECK(strstr(buf, "outputs=Virtual-1:0,0,1280,800:0;Virtual-2:1280,0,1280,800:1\n") != NULL);
	CHECK(strstr(buf, "apps_running=foot,firefox\nEND\n") != NULL);

	curve_format_status_json(buf, sizeof(buf), &st);
	CHECK(strstr(buf, "\"brightness\":80") != NULL);
	CHECK(strstr(buf, "\"wallpaper\":\"/usr/share/backgrounds/curve/default.jpg\"") != NULL);
	CHECK(strstr(buf, "\"active_output\":\"Virtual-2\"") != NULL);
	CHECK(strstr(buf, "\"active_output_x\":1280") != NULL);
	CHECK(strstr(buf, "\"outputs\":[{\"name\":\"Virtual-1\"") != NULL);
	CHECK(strstr(buf, "\"apps_running\":[\"foot\",\"firefox\"]") != NULL);
}

static void test_brightness_and_power_helpers(void) {
	if (access("./curve-brightness", X_OK) != 0 || access("./curve-power-ctl", X_OK) != 0) {
		return;
	}
	char tmp_tmpl[] = "/tmp/curvewm-bl-XXXXXX";
	char *tdir = mkdtemp(tmp_tmpl);
	CHECK(tdir != NULL);

	char bl_root[256], bl_dev[256], p_cur[300], p_max[300], xdg[256];
	snprintf(bl_root, sizeof(bl_root), "%s/backlight", tdir);
	snprintf(bl_dev, sizeof(bl_dev), "%s/backlight/mock_bl", tdir);
	snprintf(xdg, sizeof(xdg), "%s/run", tdir);
	mkdir(bl_root, 0755);
	mkdir(bl_dev, 0755);
	mkdir(xdg, 0700);
	snprintf(p_cur, sizeof(p_cur), "%s/brightness", bl_dev);
	snprintf(p_max, sizeof(p_max), "%s/max_brightness", bl_dev);

	FILE *f = fopen(p_max, "w"); CHECK(f != NULL); fputs("1000\n", f); fclose(f);
	f = fopen(p_cur, "w"); CHECK(f != NULL); fputs("650\n", f); fclose(f);

	char cmd[1024], out[128];
	/* Tier 1: sysfs get & set */
	snprintf(cmd, sizeof(cmd),
		"CURVE_BACKLIGHT_SYSFS='%s' XDG_RUNTIME_DIR='%s' ./curve-brightness get",
		bl_root, xdg);
	FILE *pp = popen(cmd, "r");
	CHECK(pp != NULL);
	CHECK(fgets(out, sizeof(out), pp) != NULL);
	CHECK(pclose(pp) == 0);
	CHECK(strcmp(out, "65 sysfs\n") == 0);

	snprintf(cmd, sizeof(cmd),
		"CURVE_BACKLIGHT_SYSFS='%s' XDG_RUNTIME_DIR='%s' ./curve-brightness set 40",
		bl_root, xdg);
	CHECK(system(cmd) == 0);
	f = fopen(p_cur, "r"); CHECK(f != NULL);
	CHECK(fgets(out, sizeof(out), f) != NULL);
	fclose(f);
	CHECK(atoi(out) == 400);

	/* curve-power-ctl backlight */
	snprintf(cmd, sizeof(cmd),
		"CURVE_BACKLIGHT_SYSFS='%s' ./curve-power-ctl backlight 75", bl_root);
	CHECK(system(cmd) == 0);
	f = fopen(p_cur, "r"); CHECK(f != NULL);
	CHECK(fgets(out, sizeof(out), f) != NULL);
	fclose(f);
	CHECK(atoi(out) == 750);

	/* Tier 3: gamma fallback when no sysfs and DDC/CI disabled */
	snprintf(cmd, sizeof(cmd),
		"CURVE_BACKLIGHT_SYSFS='%s/empty' CURVE_DISABLE_DDCCI=1 XDG_RUNTIME_DIR='%s' WAYLAND_DISPLAY= DISPLAY= ./curve-brightness set 55",
		tdir, xdg);
	CHECK(system(cmd) == 0);
	snprintf(cmd, sizeof(cmd),
		"CURVE_BACKLIGHT_SYSFS='%s/empty' CURVE_DISABLE_DDCCI=1 XDG_RUNTIME_DIR='%s' WAYLAND_DISPLAY= DISPLAY= ./curve-brightness get",
		tdir, xdg);
	pp = popen(cmd, "r");
	CHECK(pp != NULL);
	CHECK(fgets(out, sizeof(out), pp) != NULL);
	CHECK(pclose(pp) == 0);
	CHECK(strcmp(out, "55 gamma\n") == 0);

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tdir);
	CHECK(system(cmd) == 0);
}

static void write_mock_file(const char *path, const char *text) {
	FILE *f = fopen(path, "w");
	CHECK(f != NULL);
	CHECK(fputs(text, f) >= 0);
	CHECK(fclose(f) == 0);
}

static void assert_mock_line(const char *path, const char *expected) {
	FILE *f = fopen(path, "r");
	CHECK(f != NULL);
	char buf[128] = {0};
	CHECK(fgets(buf, sizeof(buf), f) != NULL);
	fclose(f);
	char *nl = strpbrk(buf, "\r\n");
	if (nl) *nl = '\0';
	CHECK(strcmp(buf, expected) == 0);
}

/* Replicate exact AMD Ryzen 7 5700X + B550 + RTX 3080 Ti + 2.4G Wireless Receiver + USB Keyboard S3 topology */
static void test_suspend_wakeup_sanitizer(void) {
	if (access("./curve-power-ctl", X_OK) != 0) {
		return;
	}
	char tmp_tmpl[] = "/tmp/curvewm-s3-XXXXXX";
	char *tdir = mkdtemp(tmp_tmpl);
	CHECK(tdir != NULL);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
		"mkdir -p "
		"'%s/devices/0000:00:01.1/power' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/power' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/power' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-1/power' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-1/1-1:1.0' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-1/1-1:1.1' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-7/power' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-7/1-7:1.0' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-7/1-7:1.1' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-9/power' "
		"'%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-9/1-9:1.0' "
		"'%s/devices/0000:00:03.1/power' "
		"'%s/devices/0000:00:07.1/power' "
		"'%s/devices/0000:00:08.1/0000:09:00.3/power' "
		"'%s/devices/0000:00:08.1/0000:09:00.3/usb3/power' "
		"'%s/devices/0000:03:04.0/power' "
		"'%s/devices/0000:03:08.0/power' "
		"'%s/devices/0000:03:09.0/power' "
		"'%s/pci' '%s/usb'",
		tdir, tdir, tdir, tdir, tdir, tdir, tdir, tdir, tdir, tdir,
		tdir, tdir, tdir, tdir, tdir, tdir, tdir, tdir, tdir, tdir);
	CHECK(system(cmd) == 0);

	/* Populate PCI classes + initial enabled wakeup states */
	const struct { const char *rel; const char *bdf; const char *cls; } pcis[] = {
		{ "0000:00:01.1", "0000:00:01.1", "0x060400\n" },
		{ "0000:00:01.2/0000:02:00.0", "0000:02:00.0", "0x0c0330\n" },
		{ "0000:00:03.1", "0000:00:03.1", "0x060400\n" },
		{ "0000:00:07.1", "0000:00:07.1", "0x060400\n" },
		{ "0000:00:08.1", "0000:00:08.1", "0x060400\n" },
		{ "0000:00:08.1/0000:09:00.3", "0000:09:00.3", "0x0c0330\n" },
		{ "0000:03:04.0", "0000:03:04.0", "0x060400\n" },
		{ "0000:03:08.0", "0000:03:08.0", "0x060400\n" },
		{ "0000:03:09.0", "0000:03:09.0", "0x060400\n" },
	};
	char p1[512], p2[512];
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:08.1/power", tdir);
	mkdir(p1, 0755);
	for (size_t i = 0; i < sizeof(pcis) / sizeof(pcis[0]); i++) {
		snprintf(p1, sizeof(p1), "%s/devices/%s/class", tdir, pcis[i].rel);
		write_mock_file(p1, pcis[i].cls);
		snprintf(p1, sizeof(p1), "%s/devices/%s/power/wakeup", tdir, pcis[i].rel);
		write_mock_file(p1, "enabled\n");
		snprintf(p1, sizeof(p1), "%s/devices/%s", tdir, pcis[i].rel);
		snprintf(p2, sizeof(p2), "%s/pci/%s", tdir, pcis[i].bdf);
		CHECK(symlink(p1, p2) == 0);
	}

	/* 1-1: Pure wired USB Keyboard (03/01/01 + 03/00/00, NO mouse interface) */
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-1", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-1", tdir);
	CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bDeviceClass", p1); write_mock_file(p2, "00\n");
	snprintf(p2, sizeof(p2), "%s/product", p1); write_mock_file(p2, "USB Keyboard\n");
	snprintf(p2, sizeof(p2), "%s/power/wakeup", p1); write_mock_file(p2, "enabled\n");
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-1/1-1:1.0", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-1:1.0", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bInterfaceClass", p1); write_mock_file(p2, "03\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceSubClass", p1); write_mock_file(p2, "01\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceProtocol", p1); write_mock_file(p2, "01\n");
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-1/1-1:1.1", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-1:1.1", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bInterfaceClass", p1); write_mock_file(p2, "03\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceSubClass", p1); write_mock_file(p2, "00\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceProtocol", p1); write_mock_file(p2, "00\n");

	/* 1-7: 2.4G Wireless Receiver (combo kbd 03/01/01 + mouse 03/01/02 -> MUST disable!) */
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-7", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-7", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bDeviceClass", p1); write_mock_file(p2, "00\n");
	snprintf(p2, sizeof(p2), "%s/product", p1); write_mock_file(p2, "2.4G Wireless Receiver\n");
	snprintf(p2, sizeof(p2), "%s/power/wakeup", p1); write_mock_file(p2, "enabled\n");
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-7/1-7:1.0", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-7:1.0", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bInterfaceClass", p1); write_mock_file(p2, "03\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceSubClass", p1); write_mock_file(p2, "01\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceProtocol", p1); write_mock_file(p2, "01\n");
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-7/1-7:1.1", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-7:1.1", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bInterfaceClass", p1); write_mock_file(p2, "03\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceSubClass", p1); write_mock_file(p2, "01\n");
	snprintf(p2, sizeof(p2), "%s/bInterfaceProtocol", p1); write_mock_file(p2, "02\n");

	/* 1-9: Bluetooth Radio (class e0 -> MUST disable!) & usb1/usb3 hubs (class 09 -> MUST disable!) */
	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1/1-9", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/1-9", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bDeviceClass", p1); write_mock_file(p2, "e0\n");
	snprintf(p2, sizeof(p2), "%s/product", p1); write_mock_file(p2, "Bluetooth Radio\n");
	snprintf(p2, sizeof(p2), "%s/power/wakeup", p1); write_mock_file(p2, "enabled\n");

	snprintf(p1, sizeof(p1), "%s/devices/0000:00:01.2/0000:02:00.0/usb1", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/usb1", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bDeviceClass", p1); write_mock_file(p2, "09\n");
	snprintf(p2, sizeof(p2), "%s/power/wakeup", p1); write_mock_file(p2, "enabled\n");

	snprintf(p1, sizeof(p1), "%s/devices/0000:00:08.1/0000:09:00.3/usb3", tdir);
	snprintf(p2, sizeof(p2), "%s/usb/usb3", tdir); CHECK(symlink(p1, p2) == 0);
	snprintf(p2, sizeof(p2), "%s/bDeviceClass", p1); write_mock_file(p2, "09\n");
	snprintf(p2, sizeof(p2), "%s/power/wakeup", p1); write_mock_file(p2, "enabled\n");

	char acpi_file[512], log_file[512];
	snprintf(acpi_file, sizeof(acpi_file), "%s/acpi_wakeup", tdir);
	snprintf(log_file, sizeof(log_file), "%s/toggled.log", tdir);
	write_mock_file(acpi_file,
		"Device\tS-state\t  Status   Sysfs node\n"
		"PWRB\t  S4\t*enabled\n"
		"SLPB\t  S3\t*enabled\n"
		"GP12\t  S4\t*enabled   pci:0000:00:07.1\n"
		"GP13\t  S4\t*enabled   pci:0000:00:08.1\n"
		"XHC0\t  S4\t*enabled   pci:0000:09:00.3\n"
		"GPP0\t  S4\t*enabled   pci:0000:00:01.1\n"
		"GPP8\t  S4\t*enabled   pci:0000:00:03.1\n"
		"PTXH\t  S4\t*enabled   pci:0000:02:00.0\n"
		"PT24\t  S4\t*enabled   pci:0000:03:04.0\n"
		"PT28\t  S4\t*enabled   pci:0000:03:08.0\n"
		"PT29\t  S4\t*enabled   pci:0000:03:09.0\n");

	snprintf(cmd, sizeof(cmd),
		"CURVE_PM_DRYRUN=1 CURVE_USB_SYSFS='%s/usb' CURVE_PCI_SYSFS='%s/pci' "
		"CURVE_ACPI_WAKEUP='%s' CURVE_ACPI_TOGGLE_LOG='%s' ./curve-power-ctl suspend",
		tdir, tdir, acpi_file, log_file);
	CHECK(system(cmd) == 0);

	/* Only pure USB keyboard 1-1 stays enabled; 1-7 receiver, 1-9 BT, usb1/usb3 hubs disabled */
	snprintf(p1, sizeof(p1), "%s/usb/1-1/power/wakeup", tdir); assert_mock_line(p1, "enabled");
	snprintf(p1, sizeof(p1), "%s/usb/1-7/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/usb/1-9/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/usb/usb1/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/usb/usb3/power/wakeup", tdir); assert_mock_line(p1, "disabled");

	/* Only PTXH (0000:02:00.0, XHCI with enabled keyboard 1-1) stays enabled */
	snprintf(p1, sizeof(p1), "%s/pci/0000:02:00.0/power/wakeup", tdir); assert_mock_line(p1, "enabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:00:01.1/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:00:03.1/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:00:07.1/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:00:08.1/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:09:00.3/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:03:04.0/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:03:08.0/power/wakeup", tdir); assert_mock_line(p1, "disabled");
	snprintf(p1, sizeof(p1), "%s/pci/0000:03:09.0/power/wakeup", tdir); assert_mock_line(p1, "disabled");

	/* Verify /proc/acpi/wakeup toggles: all non-keyboard PCI bridges/devices toggled; PTXH, PWRB, SLPB preserved */
	FILE *lf = fopen(log_file, "r");
	CHECK(lf != NULL);
	char log_buf[512] = {0};
	size_t nrd = fread(log_buf, 1, sizeof(log_buf) - 1, lf);
	log_buf[nrd] = '\0';
	fclose(lf);

	CHECK(strstr(log_buf, "GP12\n") != NULL);
	CHECK(strstr(log_buf, "GP13\n") != NULL);
	CHECK(strstr(log_buf, "XHC0\n") != NULL);
	CHECK(strstr(log_buf, "GPP0\n") != NULL);
	CHECK(strstr(log_buf, "GPP8\n") != NULL);
	CHECK(strstr(log_buf, "PT24\n") != NULL);
	CHECK(strstr(log_buf, "PT28\n") != NULL);
	CHECK(strstr(log_buf, "PT29\n") != NULL);
	CHECK(strstr(log_buf, "PTXH") == NULL);
	CHECK(strstr(log_buf, "PWRB") == NULL);
	CHECK(strstr(log_buf, "SLPB") == NULL);

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tdir);
	CHECK(system(cmd) == 0);
}

static void put_le32(uint8_t *dst, uint32_t v) {
	dst[0] = (uint8_t)(v & 0xffu);
	dst[1] = (uint8_t)((v >> 8) & 0xffu);
	dst[2] = (uint8_t)((v >> 16) & 0xffu);
	dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void test_xcursor_parser_and_shell_hide_ipc(void) {
	/* 1. Built-in 16x16 1-bit pointy arrow invariant: fill bits subset of mask bits */
	for (int y = 0; y < 16; y++) {
		CHECK((CURVE_ARROW16_FILL[y] & CURVE_ARROW16_MASK[y]) == CURVE_ARROW16_FILL[y]);
	}
	CHECK(CURVE_ARROW16_FILL[1] != 0 && CURVE_ARROW16_MASK[0] != 0);
	CHECK(curve_xcur_theme_name_safe("Adwaita"));
	CHECK(!curve_xcur_theme_name_safe("../evil"));
	CHECK(!curve_xcur_theme_name_safe("foo/bar"));

	/* 2. Synthetic two-entry Xcur binary (subtype 24 -> 2x2, subtype 48 -> 3x3) */
	uint8_t xcur[256];
	memset(xcur, 0, sizeof(xcur));
	uint32_t pos24 = 16 + 2 * 12;
	uint32_t pos48 = pos24 + 36 + 4 * 4;
	size_t total_len = (size_t)pos48 + 36u + 9u * 4u;
	put_le32(xcur + 0,  CURVE_XCUR_MAGIC);
	put_le32(xcur + 4,  16);
	put_le32(xcur + 8,  0x00010000u);
	put_le32(xcur + 12, 2);
	/* TOC[0]: size 24 */
	put_le32(xcur + 16, CURVE_XCUR_IMAGE_TYPE);
	put_le32(xcur + 20, 24);
	put_le32(xcur + 24, pos24);
	/* TOC[1]: size 48 */
	put_le32(xcur + 28, CURVE_XCUR_IMAGE_TYPE);
	put_le32(xcur + 32, 48);
	put_le32(xcur + 36, pos48);
	/* Image 24 (2x2, hot 1,0) */
	put_le32(xcur + pos24 + 0,  36);
	put_le32(xcur + pos24 + 4,  CURVE_XCUR_IMAGE_TYPE);
	put_le32(xcur + pos24 + 8,  24);
	put_le32(xcur + pos24 + 12, 1);
	put_le32(xcur + pos24 + 16, 2);
	put_le32(xcur + pos24 + 20, 2);
	put_le32(xcur + pos24 + 24, 1);
	put_le32(xcur + pos24 + 28, 0);
	put_le32(xcur + pos24 + 32, 50);
	put_le32(xcur + pos24 + 36, 0xffffffffu);
	put_le32(xcur + pos24 + 40, 0xff112233u);
	put_le32(xcur + pos24 + 44, 0x00000000u);
	put_le32(xcur + pos24 + 48, 0xffea8383u);
	/* Image 48 (3x3, hot 2,1) */
	put_le32(xcur + pos48 + 0,  36);
	put_le32(xcur + pos48 + 4,  CURVE_XCUR_IMAGE_TYPE);
	put_le32(xcur + pos48 + 8,  48);
	put_le32(xcur + pos48 + 12, 1);
	put_le32(xcur + pos48 + 16, 3);
	put_le32(xcur + pos48 + 20, 3);
	put_le32(xcur + pos48 + 24, 2);
	put_le32(xcur + pos48 + 28, 1);
	put_le32(xcur + pos48 + 32, 50);
	for (int i = 0; i < 9; i++) {
		put_le32(xcur + pos48 + 36 + (uint32_t)i * 4u, 0xff445566u);
	}

	struct curve_xcur_image img = {0};
	CHECK(curve_xcur_parse_bytes(xcur, total_len, 24, &img));
	CHECK(img.width == 2 && img.height == 2 && img.xhot == 1 && img.yhot == 0);
	CHECK(img.pixels[0] == 0xffffffffu && img.pixels[3] == 0xffea8383u);
	curve_xcur_image_free(&img);

	CHECK(curve_xcur_parse_bytes(xcur, total_len, 44, &img));
	CHECK(img.width == 3 && img.height == 3 && img.xhot == 2 && img.yhot == 1);
	CHECK(img.pixels[4] == 0xff445566u);
	curve_xcur_image_free(&img);

	/* 3. Verify curve_xcur_load_left_ptr via XDG_DATA_HOME & curve_shell_notify_hide IPC */
	char tmp_tmpl[] = "/tmp/curvewm-xcur-XXXXXX";
	char *tdir = mkdtemp(tmp_tmpl);
	CHECK(tdir != NULL);

	char cdir[320], cfile[360];
	snprintf(cdir, sizeof(cdir), "mkdir -p '%s/icons/TestCur/cursors'", tdir);
	CHECK(system(cdir) == 0);
	snprintf(cfile, sizeof(cfile), "%s/icons/TestCur/cursors/left_ptr", tdir);
	FILE *cf = fopen(cfile, "wb");
	CHECK(cf != NULL);
	CHECK(fwrite(xcur, 1, total_len, cf) == total_len);
	fclose(cf);

	setenv("XDG_DATA_HOME", tdir, 1);
	setenv("XCURSOR_THEME", "TestCur", 1);
	setenv("XCURSOR_SIZE", "24", 1);
	CHECK(curve_xcur_load_left_ptr(&img));
	CHECK(img.width == 2 && img.pixels[1] == 0xff112233u);
	curve_xcur_image_free(&img);
	unsetenv("XDG_DATA_HOME");
	unsetenv("XCURSOR_THEME");
	unsetenv("XCURSOR_SIZE");

	/* Mock curve-shell UNIX socket receiving hide\n */
	char old_xdg[256] = {0};
	const char *ex = getenv("XDG_RUNTIME_DIR");
	if (ex) snprintf(old_xdg, sizeof(old_xdg), "%s", ex);
	setenv("XDG_RUNTIME_DIR", tdir, 1);

	char spath[256];
	curve_shell_socket_path(spath, sizeof(spath));
	int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
	CHECK(lfd >= 0);
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", spath);
	CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	CHECK(listen(lfd, 4) == 0);

	curve_shell_notify_hide();
	int afd = accept(lfd, NULL, NULL);
	CHECK(afd >= 0);
	char rbuf[32] = {0};
	ssize_t rn = read(afd, rbuf, sizeof(rbuf) - 1);
	CHECK(rn == 5 && strcmp(rbuf, "hide\n") == 0);
	close(afd);
	close(lfd);
	unlink(spath);

	if (old_xdg[0]) setenv("XDG_RUNTIME_DIR", old_xdg, 1);
	else unsetenv("XDG_RUNTIME_DIR");

	snprintf(cdir, sizeof(cdir), "rm -rf '%s'", tdir);
	CHECK(system(cdir) == 0);
}

static void test_power_ctl_nvidia_and_elogind_delegation(void) {
	if (access("./curve-power-ctl", X_OK) != 0) {
		return;
	}
	char tmp_tmpl[] = "/tmp/curvewm-p31pm-XXXXXX";
	char *tdir = mkdtemp(tmp_tmpl);
	CHECK(tdir != NULL);

	char usb_d[300], pci_d[300], acpi_f[300], pstate_f[300], fb_f[300];
	char nv_proc_f[300], nv_sh_f[300], loginctl_f[300], seats_d[300], trace_f[300];
	snprintf(usb_d, sizeof(usb_d), "%s/usb", tdir);
	snprintf(pci_d, sizeof(pci_d), "%s/pci", tdir);
	snprintf(acpi_f, sizeof(acpi_f), "%s/acpi", tdir);
	snprintf(pstate_f, sizeof(pstate_f), "%s/power_state", tdir);
	snprintf(fb_f, sizeof(fb_f), "%s/fb_blank", tdir);
	snprintf(nv_proc_f, sizeof(nv_proc_f), "%s/nv_suspend_proc", tdir);
	snprintf(nv_sh_f, sizeof(nv_sh_f), "%s/nvidia-sleep.sh", tdir);
	snprintf(loginctl_f, sizeof(loginctl_f), "%s/loginctl", tdir);
	snprintf(seats_d, sizeof(seats_d), "%s/seats", tdir);
	snprintf(trace_f, sizeof(trace_f), "%s/trace.log", tdir);

	mkdir(usb_d, 0755);
	mkdir(pci_d, 0755);
	write_mock_file(acpi_f, "Device\tS-state\t  Status   Sysfs node\n");

	/* 1. elogind running: delegates exclusively to loginctl suspend without touching nv_proc or power_state */
	mkdir(seats_d, 0755);
	write_mock_file(pstate_f, "freeze mem\n");
	write_mock_file(nv_proc_f, "initial\n");
	char script[1024];
	snprintf(script, sizeof(script),
		"#!/bin/sh\nprintf 'loginctl %%s\\n' \"$1\" >> '%s'\nexit 0\n", trace_f);
	write_mock_file(loginctl_f, script);
	CHECK(chmod(loginctl_f, 0755) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
		"CURVE_PM_TEST_MODE=1 CURVE_USB_SYSFS='%s' CURVE_PCI_SYSFS='%s' CURVE_ACPI_WAKEUP='%s' "
		"CURVE_ELOGIND_PID_PATH='%s/no.pid' CURVE_ELOGIND_SEATS_PATH='%s' CURVE_LOGINCTL_BIN='%s' "
		"CURVE_NVIDIA_SUSPEND_PROC='%s' CURVE_NVIDIA_SLEEP_SH='%s' CURVE_POWER_STATE_PATH='%s' "
		"CURVE_FB0_BLANK_PATH='%s' ./curve-power-ctl suspend",
		usb_d, pci_d, acpi_f, tdir, seats_d, loginctl_f, nv_proc_f, nv_sh_f, pstate_f, fb_f);
	CHECK(system(cmd) == 0);
	assert_mock_line(trace_f, "loginctl suspend");
	assert_mock_line(nv_proc_f, "initial");
	assert_mock_line(pstate_f, "freeze mem");

	/* 2. Non-elogind fallback with NVIDIA present: delegates to nvidia-sleep.sh suspend -> power_state -> resume */
	rmdir(seats_d);
	unlink(trace_f);
	write_mock_file(pstate_f, "freeze mem\n");
	snprintf(script, sizeof(script),
		"#!/bin/sh\nprintf 'nv-sleep %%s\\n' \"$1\" >> '%s'\nexit 0\n", trace_f);
	write_mock_file(nv_sh_f, script);
	CHECK(chmod(nv_sh_f, 0755) == 0);
	CHECK(system(cmd) == 0);
	assert_mock_line(nv_proc_f, "initial");
	assert_mock_line(pstate_f, "mem");
	FILE *tf = fopen(trace_f, "r");
	CHECK(tf != NULL);
	char tbuf[256] = {0};
	size_t n = fread(tbuf, 1, sizeof(tbuf) - 1, tf);
	tbuf[n] = '\0';
	fclose(tf);
	CHECK(strcmp(tbuf, "nv-sleep suspend\nnv-sleep resume\n") == 0);

	/* 3. Non-elogind fallback when nvidia-sleep.sh suspend fails: aborts S3 entry before writing power_state */
	unlink(trace_f);
	write_mock_file(pstate_f, "freeze mem\n");
	snprintf(script, sizeof(script),
		"#!/bin/sh\nprintf 'nv-fail %%s\\n' \"$1\" >> '%s'\nexit 1\n", trace_f);
	write_mock_file(nv_sh_f, script);
	CHECK(chmod(nv_sh_f, 0755) == 0);
	CHECK(system(cmd) != 0);
	assert_mock_line(pstate_f, "freeze mem");
	assert_mock_line(nv_proc_f, "initial");

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tdir);
	CHECK(system(cmd) == 0);
}

static void test_notif_state_and_tray_menu(void) {
	/* 1. Notification state parser & atomic inotify watcher */
	struct notif_state ns;
	CHECK(notif_state_parse("unread=7\ndnd=1\ntotal=23\n", &ns));
	CHECK(ns.unread == 7 && ns.dnd == true && ns.total == 23);
	CHECK(!notif_state_parse("unrelated=1\n", &ns));
	CHECK(ns.unread == 0 && !ns.dnd && ns.total == 0);

	char tdir[128];
	snprintf(tdir, sizeof(tdir), "/tmp/test-curvewm-notif-%d", (int)getpid());
	CHECK(mkdir(tdir, 0700) == 0);
	const char *old_xdg = getenv("XDG_RUNTIME_DIR");
	char saved_xdg[256] = {0};
	if (old_xdg) snprintf(saved_xdg, sizeof(saved_xdg), "%s", old_xdg);
	setenv("XDG_RUNTIME_DIR", tdir, 1);

	struct notif_watch nw;
	notif_watch_init(&nw);
	CHECK(nw.cur.unread == 0 && !nw.cur.dnd && nw.cur.total == 0);

	char tmpf[256];
	snprintf(tmpf, sizeof(tmpf), "%s/curve-notifications.state.tmp", tdir);
	FILE *fp = fopen(tmpf, "w");
	CHECK(fp != NULL);
	fprintf(fp, "unread=4\ndnd=0\ntotal=9\n");
	fclose(fp);
	CHECK(rename(tmpf, nw.path) == 0);
	CHECK(notif_watch_dispatch(&nw) == true);
	CHECK(nw.cur.unread == 4 && !nw.cur.dnd && nw.cur.total == 9);

	CHECK(notif_state_toggle_dnd_file(nw.path) == true);
	CHECK(notif_watch_dispatch(&nw) == true);
	CHECK(nw.cur.unread == 4 && nw.cur.dnd == true && nw.cur.total == 9);

	notif_watch_fini(&nw);
	unlink(nw.path);
	rmdir(tdir);
	if (saved_xdg[0]) setenv("XDG_RUNTIME_DIR", saved_xdg, 1);
	else unsetenv("XDG_RUNTIME_DIR");

	/* 2. Native Matte-Dark tray_menu layout, hit-testing, and submenu nav */
	struct tray_menu_item sub[1];
	memset(sub, 0, sizeof(sub));
	sub[0].id = 42;
	snprintf(sub[0].label, sizeof(sub[0].label), "Quit App");
	sub[0].enabled = true;
	sub[0].visible = true;

	struct tray_menu_item items[4];
	memset(items, 0, sizeof(items));
	items[0].id = 10;
	snprintf(items[0].label, sizeof(items[0].label), "Show Window");
	items[0].enabled = true;
	items[0].visible = true;
	items[0].toggle = TRAY_TOGGLE_CHECKMARK;
	items[0].toggle_state = 1;

	items[1].id = 11;
	items[1].visible = true;
	items[1].separator = true;

	items[2].id = 12;
	snprintf(items[2].label, sizeof(items[2].label), "Disabled");
	items[2].enabled = false;
	items[2].visible = true;

	items[3].id = 13;
	snprintf(items[3].label, sizeof(items[3].label), "More");
	items[3].enabled = true;
	items[3].visible = true;
	items[3].children = sub;
	items[3].n_children = 1;

	struct tray_menu menu;
	memset(&menu, 0, sizeof(menu));
	menu.items = items;
	menu.n_items = 4;
	menu.hover = 0;

	CHECK(tray_menu_row_count(&menu) == 4);
	int mw = 0, mh = 0;
	tray_menu_measure(&menu, NULL, &mw, &mh);
	CHECK(mw >= 180 && mh > 90);
	uint32_t *mpix = calloc((size_t)mw * (size_t)mh, 4);
	CHECK(mpix != NULL);
	tray_menu_render(&menu, NULL, CURVE_THEME_DARK, mpix, mw, mh);
	CHECK((mpix[(size_t)(mh / 2) * (size_t)mw + (size_t)(mw / 2)] >> 24) == 0xff);
	free(mpix);

	CHECK(tray_menu_hit(&menu, NULL, 20, 12) == 0);
	CHECK(tray_menu_activate_row(&menu, 0) == 10);
	CHECK(tray_menu_activate_row(&menu, 1) == -2); /* separator */
	CHECK(tray_menu_activate_row(&menu, 2) == -2); /* disabled */
	CHECK(tray_menu_activate_row(&menu, 3) == -1); /* enter submenu */
	CHECK(menu.depth == 1 && tray_menu_row_count(&menu) == 2); /* Back + Quit App */
	CHECK(tray_menu_activate_row(&menu, 1) == 42);
	CHECK(tray_menu_activate_row(&menu, 0) == -1); /* Back */
	CHECK(menu.depth == 0);
}

static void test_window_list_ipc_format(void) {
	struct curve_window_info wi;
	memset(&wi, 0, sizeof(wi));
	wi.id = 42;
	wi.ws = 2;
	wi.focused = 1;
	wi.minimized = 0;
	wi.maximized = 1;
	wi.fullscreen = 0;
	wi.floating = 0;
	wi.x = 12;
	wi.y = 46;
	wi.w = 1256;
	wi.h = 662;
	wi.app_id = "org.mozilla firefox\t";
	wi.title = "Curve Linux\nHome\tTab";

	char line[512];
	int n = curve_format_window_line(line, sizeof(line), &wi);
	CHECK(n > 0);
	CHECK(strstr(line, "id=42 ") != NULL);
	CHECK(strstr(line, "ws=2 ") != NULL);
	CHECK(strstr(line, "focused=1 ") != NULL);
	CHECK(strstr(line, "minimized=0 ") != NULL);
	CHECK(strstr(line, "maximized=1 ") != NULL);
	CHECK(strstr(line, "x=12 y=46 w=1256 h=662 ") != NULL);
	CHECK(strstr(line, "app=org.mozilla_firefox_ ") != NULL);
	CHECK(strstr(line, "title=Curve Linux Home Tab\n") != NULL);
	/* Ensure no embedded newline before trailing LF */
	char *nl = strchr(line, '\n');
	CHECK(nl != NULL && nl[1] == '\0');
}

static void test_ipc_nonblock_and_stalled_peer(void) {
	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);

	/* Small send succeeds immediately */
	const char *msg = "OK status\n";
	CHECK(curve_ipc_send_nonblock(sv[0], msg, strlen(msg), 25) == true);
	char rbuf[64];
	ssize_t rn = read(sv[1], rbuf, sizeof(rbuf) - 1);
	CHECK(rn == (ssize_t)strlen(msg));
	rbuf[rn] = '\0';
	CHECK(strcmp(rbuf, msg) == 0);

	/* Fill kernel buffer without peer reading; must time out cleanly <= 100ms */
	char chunk[4096];
	memset(chunk, 'A', sizeof(chunk));
	while (send(sv[0], chunk, sizeof(chunk), MSG_NOSIGNAL | MSG_DONTWAIT) > 0) {
	}
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	bool sent = curve_ipc_send_nonblock(sv[0], chunk, sizeof(chunk), 25);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000L +
		(t1.tv_nsec - t0.tv_nsec) / 1000000L;
	CHECK(sent == false);
	CHECK(elapsed_ms < 250);

	close(sv[0]);
	close(sv[1]);
}

int main(int argc, char *argv[]) {
	const char *proof_dir = NULL;
	if (argc >= 3 && strcmp(argv[1], "--dump-proof") == 0) {
		proof_dir = argv[2];
	}
	test_palette_and_wallpapers();
	test_layout_engine();
	test_telemetry_parsers();
	test_bar_rendering(proof_dir);
	test_notif_state_and_tray_menu();
	test_ipc_formatting();
	test_window_list_ipc_format();
	test_ipc_nonblock_and_stalled_peer();
	test_brightness_and_power_helpers();
	test_suspend_wakeup_sanitizer();
	test_power_ctl_nvidia_and_elogind_delegation();
	test_xcursor_parser_and_shell_hide_ipc();
	printf("test_curvewm: %d assertions passed\n", g_pass);
	return 0;
}
