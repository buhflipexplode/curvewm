/* SPDX-License-Identifier: 0BSD */
/*
 * test_curvewm.c - Unit and integration tests for curvewm 0.2.1 shared modules
 * (ui_draw multi-format picture wallpapers, sys_telemetry, layout, bar_render,
 * ipc_proto multi-monitor/brightness/wallpaper status, curve-brightness, and
 * curve-power-ctl).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/bar_render.h"
#include "../src/ipc_proto.h"
#include "../src/layout.h"
#include "../src/sys_telemetry.h"
#include "../src/ui_draw.h"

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
	CHECK(dk->accent == 0xffea8383u);
	CHECK(dk->text_on_accent == 0xff181416u);
	CHECK(lt->bg_window == 0xffffffffu);
	CHECK(lt->text_primary == 0xff181416u);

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

static void test_bar_rendering(const char *proof_dir) {
	struct curve_fonts fonts;
	ui_fonts_init(&fonts);

	struct curve_telemetry_data td;
	memset(&td, 0, sizeof(td));
	td.cpu_pct = 24;
	td.ram_pct = 42;
	td.disk_pct = 38;
	td.net_rx_mbs = 1.4;
	td.net_tx_mbs = 0.3;
	td.net_kind = CURVE_NET_WIFI;
	td.vol_pct = 68;
	td.media_state = CURVE_MEDIA_PLAYING;
	snprintf(td.media_artist, sizeof(td.media_artist), "Nils Frahm");
	snprintf(td.media_title, sizeof(td.media_title), "Says");

	struct curve_bar_state st;
	memset(&st, 0, sizeof(st));
	st.is_wayland = true;
	st.theme = CURVE_THEME_DARK;
	st.active_ws = 2;
	st.ws_scroll = 1;
	st.ws_occupied = 0x07u;
	st.layout = CURVE_LAYOUT_MASTER_STACK;
	st.has_focused = true;
	st.focused_app = "foot";
	st.focused_title = "lesserfield@curve:~";
	st.telemetry = &td;

	int w = 1280, h = CURVE_BAR_HEIGHT;
	uint32_t *pixels = calloc((size_t)w * (size_t)h, 4);
	struct curve_bar_hitboxes hits;
	bar_render(pixels, w, h, &fonts, &st, &hits);

	int ws = 0;
	CHECK(hits.app_menu.w > 40);
	CHECK(bar_hit_test(&hits, hits.app_menu.x + 10, 19, &ws) == BAR_HIT_APP_MENU);
	CHECK(bar_hit_test(&hits, hits.ws_dots[2].x + 10, 19, &ws) == BAR_HIT_WS_DOT && ws == 3);
	CHECK(bar_hit_test(&hits, hits.window_menu.x + 10, 19, &ws) == BAR_HIT_WINDOW_MENU);
	CHECK(bar_hit_test(&hits, hits.clock.x + 10, 19, &ws) == BAR_HIT_CLOCK);
	CHECK(bar_hit_test(&hits, hits.media_prev.x + 4, 19, &ws) == BAR_HIT_MEDIA_PREV);
	CHECK(bar_hit_test(&hits, hits.media_toggle.x + 4, 19, &ws) == BAR_HIT_MEDIA_TOGGLE);
	CHECK(bar_hit_test(&hits, hits.media_next.x + 4, 19, &ws) == BAR_HIT_MEDIA_NEXT);
	CHECK(bar_hit_test(&hits, hits.telemetry.x + 10, 19, &ws) == BAR_HIT_TELEMETRY);
	CHECK(bar_hit_test(&hits, hits.quick_settings.x + 10, 19, &ws) == BAR_HIT_QUICK_SETTINGS);
	CHECK(bar_hit_test(&hits, hits.layout_btn.x + 10, 19, &ws) == BAR_HIT_LAYOUT);

	CHECK(hits.app_menu.x + hits.app_menu.w < hits.ws_strip.x);
	CHECK(hits.ws_strip.x + hits.ws_strip.w < hits.window_menu.x);
	CHECK(hits.window_menu.x + hits.window_menu.w < hits.clock.x);
	CHECK(hits.clock.x + hits.clock.w < hits.media_pill.x);
	CHECK(hits.media_pill.x + hits.media_pill.w < hits.telemetry.x);
	CHECK(hits.telemetry.x + hits.telemetry.w < hits.quick_settings.x);
	CHECK(hits.quick_settings.x + hits.quick_settings.w < hits.layout_btn.x);

	if (proof_dir) {
		mkdir(proof_dir, 0755);
		char p[256];
		snprintf(p, sizeof(p), "%s/bar-dark.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pixels));
	}

	free(pixels);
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

int main(int argc, char *argv[]) {
	const char *proof_dir = NULL;
	if (argc >= 3 && strcmp(argv[1], "--dump-proof") == 0) {
		proof_dir = argv[2];
	}
	test_palette_and_wallpapers();
	test_layout_engine();
	test_telemetry_parsers();
	test_bar_rendering(proof_dir);
	test_ipc_formatting();
	test_brightness_and_power_helpers();
	printf("test_curvewm: %d assertions passed\n", g_pass);
	return 0;
}
