/* SPDX-License-Identifier: 0BSD */
/*
 * test_curvewm.c - Unit tests for curvewm 0.2.0 shared modules (ui_draw,
 * sys_telemetry, layout, bar_render, ipc_proto) plus optional PNG proof dump.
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
			/* Unpremultiply for straight RGBA PNG */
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

static void test_palette_and_draw(void) {
	const struct curve_palette *dk = curve_palette_get(CURVE_THEME_DARK);
	const struct curve_palette *lt = curve_palette_get(CURVE_THEME_LIGHT);
	CHECK(dk->bg_window == 0xff181416u);
	CHECK(dk->bg_surface == 0xff211b1eu);
	CHECK(dk->border == 0xff32282bu);
	CHECK(dk->accent == 0xffea8383u);
	CHECK(dk->text_on_accent == 0xff181416u); /* WCAG AAA dark on solid coral */
	CHECK(lt->bg_window == 0xffffffffu);
	CHECK(lt->text_primary == 0xff181416u);

	uint32_t buf[64 * 64];
	ui_clear_premul(buf, 64, 64, dk->bg_window);
	CHECK(buf[0] == 0xff181416u);

	ui_draw_pill(buf, 64, 64, 8, 8, 48, 26, 6.0f, dk->bg_surface, dk->border);
	/* Center pixel inside pill should be bg_surface */
	CHECK(buf[20 * 64 + 32] == dk->bg_surface);
	/* Top-left corner outside pill should still be bg_window */
	CHECK(buf[0] == dk->bg_window);

	ui_fill_circle(buf, 64, 64, 32.0f, 48.0f, 5.0f, dk->accent);
	CHECK(buf[48 * 64 + 32] == dk->accent);

	/* Test wallpaper loader with bundled assets/concrete.png */
	uint32_t wp[320 * 180];
	bool loaded = ui_render_wallpaper("assets/concrete.png", 320, 180, 28, CURVE_THEME_DARK, wp);
	CHECK(loaded);
	CHECK((wp[90 * 320 + 160] >> 24) == 0xffu);
	/* Fallback path when missing file still produces valid opaque pixels */
	bool missing = ui_render_wallpaper("/nonexistent/missing.png", 64, 64, 28, CURVE_THEME_DARK, buf);
	CHECK(!missing);
	CHECK((buf[32 * 64 + 32] >> 24) == 0xffu);
}

static void test_layout_engine(void) {
	struct curve_rect usable = { 0, 38, 1280, 762 };
	struct curve_rect r[6];

	/* Master-Stack: 1 window = 100% minus 10px outer gaps */
	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 1, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].x == 10 && r[0].y == 48 && r[0].w == 1260 && r[0].h == 742);

	/* Master-Stack: 2 windows = 57.5% / 42.5% with 10px inner gap */
	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 2, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].w + r[1].w + 10 == 1260);
	CHECK(r[1].x == r[0].x + r[0].w + 10);
	CHECK(abs(r[0].w - (int)lroundf(1250.0f * 0.575f)) <= 1);

	/* Master-Stack: 3 windows = 59% master + right stack 52.5% / 47.5% */
	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 3, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].w + r[1].w + 10 == 1260);
	CHECK(r[1].h + r[2].h + 10 == 742);
	CHECK(abs(r[0].w - (int)lroundf(1250.0f * 0.59f)) <= 1);

	/* Master-Stack: 4 windows = 2x2 grid */
	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 4, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].w + r[1].w + 10 == 1260);
	CHECK(r[0].h + r[2].h + 10 == 742);
	CHECK(r[2].x == r[0].x && r[3].x == r[1].x);

	/* Master-Stack: 5 windows = master + 4 stack */
	CHECK(curve_layout_compute(CURVE_LAYOUT_MASTER_STACK, usable, 5, CURVE_MASTER_DEFAULT, r));
	CHECK(r[1].h + r[2].h + r[3].h + r[4].h + 30 == 742);

	/* Gapless: 0px outer, 2px inner dividers */
	CHECK(curve_layout_compute(CURVE_LAYOUT_GAPLESS, usable, 2, CURVE_MASTER_DEFAULT, r));
	CHECK(r[0].x == 0 && r[0].y == 38);
	CHECK(r[0].w + r[1].w + 2 == 1280);
	CHECK(r[0].h == 762 && r[1].h == 762);

	/* Floating returns false */
	CHECK(!curve_layout_compute(CURVE_LAYOUT_FLOATING, usable, 2, CURVE_MASTER_DEFAULT, r));

	/* Layout names & cycling */
	enum curve_layout_mode m;
	CHECK(curve_layout_parse("master-stack", &m) && m == CURVE_LAYOUT_MASTER_STACK);
	CHECK(curve_layout_parse("gapless", &m) && m == CURVE_LAYOUT_GAPLESS);
	CHECK(curve_layout_parse("floating", &m) && m == CURVE_LAYOUT_FLOATING);
	CHECK(curve_layout_next(CURVE_LAYOUT_MASTER_STACK) == CURVE_LAYOUT_GAPLESS);
	CHECK(curve_layout_next(CURVE_LAYOUT_GAPLESS) == CURVE_LAYOUT_FLOATING);
	CHECK(curve_layout_next(CURVE_LAYOUT_FLOATING) == CURVE_LAYOUT_MASTER_STACK);

	/* Frameless terminal rule */
	CHECK(curve_is_frameless_terminal("foot", "foot"));
	CHECK(curve_is_frameless_terminal("footclient", ""));
	CHECK(curve_is_frameless_terminal("st", "st"));
	CHECK(curve_is_frameless_terminal("st-256color", ""));
	CHECK(curve_is_frameless_terminal("St", ""));
	CHECK(!curve_is_frameless_terminal("firefox", "Firefox"));
	CHECK(!curve_is_frameless_terminal("thunar", "Files"));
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

	enum curve_media_state ms = CURVE_MEDIA_NONE;
	char artist[64], title[64];
	sys_parse_media_line("Playing\tBoards of Canada\tRoygbiv\n",
		&ms, artist, sizeof(artist), title, sizeof(title));
	CHECK(ms == CURVE_MEDIA_PLAYING);
	CHECK(strcmp(artist, "Boards of Canada") == 0);
	CHECK(strcmp(title, "Roygbiv") == 0);

	sys_parse_media_line("None\t\t\n", &ms, artist, sizeof(artist), title, sizeof(title));
	CHECK(ms == CURVE_MEDIA_NONE);

	int vol = 0;
	bool muted = false;
	CHECK(sys_parse_vol_line("72 muted\n", &vol, &muted));
	CHECK(vol == 72 && muted == true);
	CHECK(sys_parse_vol_line("45 unmuted\n", &vol, &muted));
	CHECK(vol == 45 && muted == false);
}

static void test_bar_and_titlebar(const char *proof_dir) {
	struct curve_fonts fonts;
	ui_fonts_init(&fonts);

	struct curve_telemetry_data td;
	memset(&td, 0, sizeof(td));
	td.cpu_pct = 24;
	td.ram_pct = 42;
	td.disk_pct = 38;
	td.gpu_avail = false;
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
	st.is_wayland = true;
	st.theme = CURVE_THEME_DARK;
	st.active_ws = 2;
	st.ws_scroll = 1;
	st.ws_occupied = 0x07u; /* ws 1, 2, 3 occupied */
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

	/* Ensure zero horizontal overlap between adjacent zones */
	CHECK(hits.app_menu.x + hits.app_menu.w < hits.ws_strip.x);
	CHECK(hits.ws_strip.x + hits.ws_strip.w < hits.window_menu.x);
	CHECK(hits.window_menu.x + hits.window_menu.w < hits.clock.x);
	CHECK(hits.clock.x + hits.clock.w < hits.media_pill.x);
	CHECK(hits.media_pill.x + hits.media_pill.w < hits.telemetry.x);
	CHECK(hits.telemetry.x + hits.telemetry.w < hits.quick_settings.x);
	CHECK(hits.quick_settings.x + hits.quick_settings.w < hits.layout_btn.x);

	/* Test SSD titlebar hit-testing */
	CHECK(titlebar_hit_test(600, CURVE_TITLEBAR_HEIGHT, 582, 18) == TITLE_BTN_CLOSE);
	CHECK(titlebar_hit_test(600, CURVE_TITLEBAR_HEIGHT, 554, 18) == TITLE_BTN_MAXIMIZE);
	CHECK(titlebar_hit_test(600, CURVE_TITLEBAR_HEIGHT, 200, 18) == TITLE_BTN_NONE);

	if (proof_dir) {
		mkdir(proof_dir, 0755);
		char p[256];
		snprintf(p, sizeof(p), "%s/bar-dark.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pixels));

		/* Light mode + alert threshold proof */
		td.cpu_pct = 82;
		td.ram_pct = 80;
		st.theme = CURVE_THEME_LIGHT;
		st.layout = CURVE_LAYOUT_GAPLESS;
		bar_render(pixels, w, h, &fonts, &st, &hits);
		snprintf(p, sizeof(p), "%s/bar-light.png", proof_dir);
		CHECK(write_argb_png(p, w, h, pixels));

		/* 36px SSD titlebar proof (focused with coral Close hover) */
		uint32_t *tb = calloc((size_t)640 * CURVE_TITLEBAR_HEIGHT, 4);
		bar_draw_titlebar(tb, 640, CURVE_TITLEBAR_HEIGHT, &fonts, CURVE_THEME_DARK,
			true, false, TITLE_BTN_CLOSE, "firefox", "Curve Linux - Documentation");
		snprintf(p, sizeof(p), "%s/titlebar-dark.png", proof_dir);
		CHECK(write_argb_png(p, 640, CURVE_TITLEBAR_HEIGHT, tb));
		free(tb);
	}

	free(pixels);
	ui_fonts_fini(&fonts);
}

static void test_ipc_formatting(void) {
	const char *apps[2] = { "foot", "firefox" };
	struct curve_status_snapshot st = {
		.backend = "wayland",
		.ws = 3,
		.ws_occupied = 5,
		.layout = "master-stack",
		.theme = "dark",
		.scrim = 28,
		.bar_height = 38,
		.bar_visible = 1,
		.focused_id = 42,
		.focused_app = "foot",
		.focused_title = "shell \"test\"",
		.focused_maximized = 0,
		.focused_fullscreen = 0,
		.focused_floating = 0,
		.focused_minimized = 0,
		.window_count = 2,
		.apps_running = apps,
		.apps_count = 2,
	};
	char buf[1024];
	curve_format_status_kv(buf, sizeof(buf), &st);
	CHECK(strstr(buf, "backend=wayland\n") != NULL);
	CHECK(strstr(buf, "ws=3\n") != NULL);
	CHECK(strstr(buf, "apps_running=foot,firefox\nEND\n") != NULL);

	curve_format_status_json(buf, sizeof(buf), &st);
	CHECK(strstr(buf, "\"backend\":\"wayland\"") != NULL);
	CHECK(strstr(buf, "\"focused_title\":\"shell \\\"test\\\"\"") != NULL);
	CHECK(strstr(buf, "\"apps_running\":[\"foot\",\"firefox\"]") != NULL);
}

int main(int argc, char *argv[]) {
	const char *proof_dir = NULL;
	if (argc >= 3 && strcmp(argv[1], "--dump-proof") == 0) {
		proof_dir = argv[2];
	}
	test_palette_and_draw();
	test_layout_engine();
	test_telemetry_parsers();
	test_bar_and_titlebar(proof_dir);
	test_ipc_formatting();
	printf("test_curvewm: %d assertions passed\n", g_pass);
	return 0;
}
