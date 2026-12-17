/* SPDX-License-Identifier: 0BSD */
/*
 * bar_render.c - Shared 38px Kerno-style top bar and 36px matte SSD titlebar.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "bar_render.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static bool rect_contains(struct curve_rect r, int x, int y) {
	return r.w > 0 && r.h > 0 &&
		x >= r.x && x < r.x + r.w &&
		y >= r.y && y < r.y + r.h;
}

static bool ci_contains(const char *hay, const char *needle) {
	if (!hay || !needle || !*needle) return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
				tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nlen) return true;
	}
	return false;
}

const char *curve_app_pebble_icon(const char *app_id, const char *title) {
	const char *id = (app_id && *app_id) ? app_id : title;
	if (!id || !*id) return PEBBLE_WS_ACTIVE;
	if (ci_contains(id, "foot") || ci_contains(id, "term") ||
			strcmp(id, "st") == 0 || strcmp(id, "St") == 0 ||
			ci_contains(id, "st-256") || ci_contains(id, "alacritty") ||
			ci_contains(id, "kitty")) {
		return PEBBLE_TERMINAL;
	}
	if (ci_contains(id, "firefox") || ci_contains(id, "chrom") ||
			ci_contains(id, "browser") || ci_contains(id, "qutebrowser") ||
			ci_contains(id, "netsurf")) {
		return PEBBLE_APP_BROWSER;
	}
	if (ci_contains(id, "thunar") || ci_contains(id, "pcmanfm") ||
			ci_contains(id, "files") || ci_contains(id, "ranger")) {
		return PEBBLE_APP_FILES;
	}
	if (ci_contains(id, "code") || ci_contains(id, "vim") ||
			ci_contains(id, "nvim") || ci_contains(id, "emacs") ||
			ci_contains(id, "geany")) {
		return PEBBLE_APP_CODE;
	}
	if (ci_contains(id, "mousepad") || ci_contains(id, "leafpad") ||
			ci_contains(id, "text") || ci_contains(id, "note")) {
		return PEBBLE_APP_TEXT;
	}
	return PEBBLE_WS_ACTIVE;
}

static void format_local_date_time(char *date_buf, size_t dcap,
		char *time_buf, size_t tcap) {
	time_t now = time(NULL);
	struct tm lt;
	if (localtime_r(&now, &lt)) {
		if (strftime(date_buf, dcap, "%a %d %b", &lt) == 0) {
			snprintf(date_buf, dcap, "--- -- ---");
		}
		snprintf(time_buf, tcap, "%02d:%02d", lt.tm_hour, lt.tm_min);
	} else {
		snprintf(date_buf, dcap, "--- -- ---");
		snprintf(time_buf, tcap, "--:--");
	}
}

void bar_render(uint32_t *pixels, int w, int h,
		const struct curve_fonts *fonts,
		const struct curve_bar_state *st,
		struct curve_bar_hitboxes *hits) {
	if (!pixels || w <= 0 || h <= 0 || !st) {
		return;
	}
	if (hits) {
		memset(hits, 0, sizeof(*hits));
	}

	const struct curve_palette *pal = curve_palette_get(st->theme);
	uint32_t bar_bg = st->is_wayland ? pal->bg_shell_wl : pal->bg_shell_x11;
	ui_clear_premul(pixels, w, h, bar_bg);
	/* Crisp 1px neutral bottom border */
	ui_fill_rect(pixels, w, h, 0, h - 1, w, 1, pal->border);

	pixman_image_t *dst = pixman_image_create_bits(
		PIXMAN_a8r8g8b8, w, h, pixels, w * 4);
	if (!dst) {
		return;
	}

	struct fcft_font *f_ui = fonts ? fonts->ui : NULL;
	struct fcft_font *f_bold = (fonts && fonts->ui_bold) ? fonts->ui_bold : f_ui;
	struct fcft_font *f_mono = (fonts && fonts->mono) ? fonts->mono : f_ui;
	struct fcft_font *f_icon = (fonts && fonts->icon) ? fonts->icon : f_ui;

	const int py = CURVE_PILL_Y;
	const int ph = CURVE_PILL_HEIGHT;
	const float pr = CURVE_PILL_RADIUS;
	const int gap = 6;

	int base_ui = ui_baseline_for_box(f_ui, py, ph);
	int base_bold = ui_baseline_for_box(f_bold, py, ph);
	int base_mono = ui_baseline_for_box(f_mono, py, ph);
	int base_icon = ui_baseline_for_box(f_icon, py, ph);

	/* ================= LEFT ZONE ================= */
	int lx = 10;

	/* 1. Curve Logo Pill: [U+E15A] Curve */
	{
		int iw = ui_measure_text(f_icon, PEBBLE_CURVE);
		int tw = ui_measure_text(f_bold, "Curve");
		int igap = iw > 0 ? 6 : 0;
		int pw = 10 + iw + igap + (tw > 0 ? tw : 36) + 10;
		ui_draw_pill(pixels, w, h, lx, py, pw, ph, pr, pal->bg_surface, pal->border);
		int tx = lx + 10;
		if (iw > 0) {
			ui_draw_text(dst, f_icon, PEBBLE_CURVE, tx, base_icon, lx + pw - 6, pal->accent);
			tx += iw + igap;
		}
		ui_draw_text(dst, f_bold, "Curve", tx, base_bold, lx + pw - 6, pal->text_primary);
		if (hits) {
			hits->app_menu = (struct curve_rect){ lx, py, pw, ph };
		}
		lx += pw + gap;
	}

	/* 2. Workspace Switcher Strip (106px, 5 visible dots of 10 workspaces) */
	{
		int ws_start = st->ws_scroll;
		if (ws_start < 1) ws_start = 1;
		if (ws_start > 6) ws_start = 6;
		if (st->active_ws < ws_start) ws_start = st->active_ws;
		if (st->active_ws > ws_start + 4) ws_start = st->active_ws - 4;
		if (ws_start < 1) ws_start = 1;
		if (ws_start > 6) ws_start = 6;

		int pw = 106;
		ui_draw_pill(pixels, w, h, lx, py, pw, ph, pr, pal->bg_surface, pal->border);
		if (hits) {
			hits->ws_strip = (struct curve_rect){ lx, py, pw, ph };
		}
		float cy = (float)py + (float)ph * 0.5f;
		for (int i = 0; i < 5; i++) {
			int ws_num = ws_start + i;
			float cx = (float)(lx + 13 + i * 20);
			bool is_active = (ws_num == st->active_ws);
			bool is_occ = ((st->ws_occupied & (1u << (ws_num - 1))) != 0);
			if (is_active) {
				ui_fill_circle(pixels, w, h, cx, cy, 7.5f, pal->accent_soft);
				ui_fill_circle(pixels, w, h, cx, cy, 4.8f, pal->accent);
			} else if (is_occ) {
				ui_fill_circle(pixels, w, h, cx, cy, 3.8f, pal->text_secondary);
			} else {
				ui_stroke_circle(pixels, w, h, cx, cy, 3.8f, 1.4f, pal->text_muted);
			}
			if (hits) {
				hits->ws_dots[i] = (struct curve_rect){ lx + 3 + i * 20, py, 20, ph };
				hits->ws_dot_num[i] = ws_num;
			}
		}
		lx += pw + gap;
	}

	/* ================= CENTER ZONE MEASURE (DATE + CLOCK) ================= */
	char date_str[32];
	char time_str[16];
	format_local_date_time(date_str, sizeof(date_str), time_str, sizeof(time_str));

	int cal_iw = ui_measure_text(f_icon, PEBBLE_CALENDAR);
	int date_w = ui_measure_text(f_ui, date_str);
	int clk_iw = ui_measure_text(f_icon, PEBBLE_CLOCK);
	int time_w = ui_measure_text(f_mono, time_str);
	int cal_gap = cal_iw > 0 ? 5 : 0;
	int clk_gap = clk_iw > 0 ? 5 : 0;
	int dot_zone = 16; /* spacing + 4px coral middle dot */
	int clock_pw = 10 + cal_iw + cal_gap + date_w + dot_zone + clk_iw + clk_gap + time_w + 10;
	if (clock_pw < 120) clock_pw = 120;
	int clock_x = (w - clock_pw) / 2;

	/* ================= RIGHT ZONE (right-to-left) ================= */
	int rx = w - 10;

	/* 8. Layout Mode Cycle Button (26x26 square) */
	{
		int bw = ph;
		int bx = rx - bw;
		bool tiled = (st->layout != CURVE_LAYOUT_FLOATING);
		uint32_t bg = tiled ? pal->accent_soft : pal->bg_surface;
		uint32_t bd = tiled ? pal->accent_border : pal->border;
		uint32_t fg = tiled ? pal->accent : pal->text_secondary;
		const char *glyph = PEBBLE_LAYOUT_MASTER;
		if (st->layout == CURVE_LAYOUT_GAPLESS) glyph = PEBBLE_LAYOUT_GRID;
		else if (st->layout == CURVE_LAYOUT_FLOATING) glyph = PEBBLE_WIN_FLOATING;

		ui_draw_pill(pixels, w, h, bx, py, bw, ph, pr, bg, bd);
		int gw = ui_measure_text(f_icon, glyph);
		int gx = bx + (bw - gw) / 2;
		ui_draw_text(dst, f_icon, glyph, gx, base_icon, bx + bw - 2, fg);
		if (hits) {
			hits->layout_btn = (struct curve_rect){ bx, py, bw, ph };
		}
		rx = bx - gap;
	}

	/* 7. Quick Settings Pill (Network + Volume status icons) */
	{
		enum curve_net_kind nk = st->telemetry ? st->telemetry->net_kind : CURVE_NET_NONE;
		int vol = st->telemetry ? st->telemetry->vol_pct : 50;
		bool muted = st->telemetry ? st->telemetry->vol_muted : false;

		const char *net_ic = (nk == CURVE_NET_WIFI) ? PEBBLE_WIFI_4
			: (nk == CURVE_NET_ETH ? PEBBLE_ETHERNET : PEBBLE_WIFI_OFF);
		uint32_t net_col = (nk == CURVE_NET_NONE) ? pal->text_muted : pal->text_primary;

		const char *vol_ic = PEBBLE_VOL_HIGH;
		if (muted || vol == 0) vol_ic = PEBBLE_VOL_MUTE;
		else if (vol < 35) vol_ic = PEBBLE_VOL_LOW;
		else if (vol < 70) vol_ic = PEBBLE_VOL_MED;
		uint32_t vol_col = muted ? pal->accent : pal->text_primary;

		int niw = ui_measure_text(f_icon, net_ic);
		int viw = ui_measure_text(f_icon, vol_ic);
		if (niw < 12) niw = 12;
		if (viw < 12) viw = 12;
		int pw = 10 + niw + 8 + viw + 10;
		int bx = rx - pw;

		ui_draw_pill(pixels, w, h, bx, py, pw, ph, pr, pal->bg_surface, pal->border);
		int tx = bx + 10;
		ui_draw_text(dst, f_icon, net_ic, tx, base_icon, bx + pw - 4, net_col);
		tx += niw + 8;
		ui_draw_text(dst, f_icon, vol_ic, tx, base_icon, bx + pw - 4, vol_col);
		if (hits) {
			hits->quick_settings = (struct curve_rect){ bx, py, pw, ph };
		}
		rx = bx - gap;
	}

	/* 6. Hardware Telemetry Pill (CPU / RAM / Disk / GPU / Net with coral thresholds) */
	if (st->telemetry && rx > clock_x + clock_pw + 90) {
		const struct curve_telemetry_data *td = st->telemetry;
		char cpu_s[16], ram_s[16], disk_s[16], gpu_s[16], net_s[32];
		snprintf(cpu_s, sizeof(cpu_s), "%d%%", td->cpu_pct);
		snprintf(ram_s, sizeof(ram_s), "%d%%", td->ram_pct);
		snprintf(disk_s, sizeof(disk_s), "%d%%", td->disk_pct);
		snprintf(gpu_s, sizeof(gpu_s), "%d%%", td->gpu_pct);
		snprintf(net_s, sizeof(net_s), "%.1f/%.1f", td->net_rx_mbs, td->net_tx_mbs);

		int ic_cpu = ui_measure_text(f_icon, PEBBLE_CPU);
		int ic_ram = ui_measure_text(f_icon, PEBBLE_RAM);
		int ic_dsk = ui_measure_text(f_icon, PEBBLE_DISK);
		int ic_gpu = ui_measure_text(f_icon, PEBBLE_GPU);
		int ic_dn  = ui_measure_text(f_icon, PEBBLE_DOWNLOAD);

		int w_cpu = ic_cpu + 3 + ui_measure_text(f_mono, cpu_s);
		int w_ram = ic_ram + 3 + ui_measure_text(f_mono, ram_s);
		int w_dsk = ic_dsk + 3 + ui_measure_text(f_mono, disk_s);
		int w_gpu = td->gpu_avail ? (ic_gpu + 3 + ui_measure_text(f_mono, gpu_s)) : 0;
		int w_net = ic_dn + 3 + ui_measure_text(f_mono, net_s);

		int avail = rx - (clock_x + clock_pw + gap + 6);
		bool show_disk = false, show_gpu = false, show_net = false;
		int content_w = w_cpu + 8 + w_ram;
		if (content_w + 8 + w_dsk + 18 <= avail) {
			show_disk = true;
			content_w += 8 + w_dsk;
		}
		if (td->gpu_avail && content_w + 8 + w_gpu + 18 <= avail) {
			show_gpu = true;
			content_w += 8 + w_gpu;
		}
		if (content_w + 8 + w_net + 18 <= avail) {
			show_net = true;
			content_w += 8 + w_net;
		}

		int pw = content_w + 18;
		if (pw <= avail) {
			int bx = rx - pw;
			bool any_alert = (td->cpu_pct >= 60 || td->ram_pct >= 75 ||
				td->disk_pct >= 85 || (td->gpu_avail && td->gpu_pct >= 60));
			ui_draw_pill(pixels, w, h, bx, py, pw, ph, pr,
				pal->bg_surface, any_alert ? pal->accent_border : pal->border);

			int tx = bx + 9;
			int max_x = bx + pw - 6;
			uint32_t c_cpu = td->cpu_pct >= 60 ? pal->accent : pal->text_primary;
			uint32_t c_ram = td->ram_pct >= 75 ? pal->accent : pal->text_primary;
			uint32_t c_dsk = td->disk_pct >= 85 ? pal->accent : pal->text_primary;
			uint32_t c_gpu = td->gpu_pct >= 60 ? pal->accent : pal->text_primary;

			ui_draw_text(dst, f_icon, PEBBLE_CPU, tx, base_icon, max_x,
				td->cpu_pct >= 60 ? pal->accent : pal->text_secondary);
			tx += ic_cpu + 3;
			tx = ui_draw_text(dst, f_mono, cpu_s, tx, base_mono, max_x, c_cpu) + 8;

			ui_draw_text(dst, f_icon, PEBBLE_RAM, tx, base_icon, max_x,
				td->ram_pct >= 75 ? pal->accent : pal->text_secondary);
			tx += ic_ram + 3;
			tx = ui_draw_text(dst, f_mono, ram_s, tx, base_mono, max_x, c_ram);

			if (show_disk) {
				tx += 8;
				ui_draw_text(dst, f_icon, PEBBLE_DISK, tx, base_icon, max_x,
					td->disk_pct >= 85 ? pal->accent : pal->text_secondary);
				tx += ic_dsk + 3;
				tx = ui_draw_text(dst, f_mono, disk_s, tx, base_mono, max_x, c_dsk);
			}
			if (show_gpu) {
				tx += 8;
				ui_draw_text(dst, f_icon, PEBBLE_GPU, tx, base_icon, max_x,
					td->gpu_pct >= 60 ? pal->accent : pal->text_secondary);
				tx += ic_gpu + 3;
				tx = ui_draw_text(dst, f_mono, gpu_s, tx, base_mono, max_x, c_gpu);
			}
			if (show_net) {
				tx += 8;
				ui_draw_text(dst, f_icon, PEBBLE_DOWNLOAD, tx, base_icon, max_x, pal->text_secondary);
				tx += ic_dn + 3;
				ui_draw_text(dst, f_mono, net_s, tx, base_mono, max_x, pal->text_secondary);
			}

			if (hits) {
				hits->telemetry = (struct curve_rect){ bx, py, pw, ph };
			}
			rx = bx - gap;
		}
	}

	/* 5. Auto-hiding MPRIS Media Pill (only when Playing or Paused) */
	if (st->telemetry && st->telemetry->media_state != CURVE_MEDIA_NONE) {
		const struct curve_telemetry_data *td = st->telemetry;
		bool playing = (td->media_state == CURVE_MEDIA_PLAYING);
		char track[240];
		if (td->media_artist[0] && td->media_title[0]) {
			snprintf(track, sizeof(track), "%s - %s", td->media_artist, td->media_title);
		} else if (td->media_title[0]) {
			snprintf(track, sizeof(track), "%s", td->media_title);
		} else {
			snprintf(track, sizeof(track), "Media");
		}
		int avail = rx - (clock_x + clock_pw + gap + 6);
		if (avail >= 110) {
			int miw = ui_measure_text(f_icon, PEBBLE_MUSIC);
			int prev_w = ui_measure_text(f_icon, PEBBLE_PREV);
			int tog_w = ui_measure_text(f_icon, playing ? PEBBLE_PAUSE : PEBBLE_PLAY);
			int next_w = ui_measure_text(f_icon, PEBBLE_NEXT);
			if (prev_w < 10) prev_w = 10;
			if (tog_w < 10) tog_w = 10;
			if (next_w < 10) next_w = 10;

			int ctrl_w = prev_w + 6 + tog_w + 6 + next_w;
			int text_w = ui_measure_text(f_ui, track);
			int max_text = avail - (10 + miw + 5 + 8 + ctrl_w + 10);
			if (max_text > 140) max_text = 140;
			if (max_text < 24) max_text = 24;
			if (text_w > max_text) text_w = max_text;
			int pw = 10 + miw + 5 + text_w + 8 + ctrl_w + 10;
			if (pw <= avail) {
				int bx = rx - pw;
				ui_draw_pill(pixels, w, h, bx, py, pw, ph, pr,
					pal->bg_surface, playing ? pal->accent_border : pal->border);
				int tx = bx + 10;
				ui_draw_text(dst, f_icon, PEBBLE_MUSIC, tx, base_icon, bx + pw - 4,
					playing ? pal->accent : pal->text_secondary);
				tx += miw + 5;
				ui_draw_text_ellipsis(dst, f_ui, track, tx, base_ui, tx + text_w, pal->text_primary);
				tx += text_w + 8;

				int prev_x = tx;
				ui_draw_text(dst, f_icon, PEBBLE_PREV, prev_x, base_icon, bx + pw - 4, pal->text_secondary);
				int tog_x = prev_x + prev_w + 6;
				ui_draw_text(dst, f_icon, playing ? PEBBLE_PAUSE : PEBBLE_PLAY,
					tog_x, base_icon, bx + pw - 4, playing ? pal->accent : pal->text_primary);
				int next_x = tog_x + tog_w + 6;
				ui_draw_text(dst, f_icon, PEBBLE_NEXT, next_x, base_icon, bx + pw - 4, pal->text_secondary);

				if (hits) {
					hits->media_pill = (struct curve_rect){ bx, py, pw, ph };
					hits->media_prev = (struct curve_rect){ prev_x - 3, py, prev_w + 6, ph };
					hits->media_toggle = (struct curve_rect){ tog_x - 3, py, tog_w + 6, ph };
					hits->media_next = (struct curve_rect){ next_x - 3, py, next_w + 6, ph };
				}
				rx = bx - gap;
			}
		}
	}

	/* ================= CENTER ZONE RENDER (DATE + CLOCK) ================= */
	if (clock_x < lx + 4) {
		clock_x = lx + 4;
	}
	if (clock_x + clock_pw > rx - 4) {
		clock_x = rx - 4 - clock_pw;
	}
	if (clock_x >= lx && clock_x + clock_pw <= rx) {
		ui_draw_pill(pixels, w, h, clock_x, py, clock_pw, ph, pr, pal->bg_surface, pal->border);
		int tx = clock_x + 10;
		int max_x = clock_x + clock_pw - 8;
		if (cal_iw > 0) {
			ui_draw_text(dst, f_icon, PEBBLE_CALENDAR, tx, base_icon, max_x, pal->text_secondary);
			tx += cal_iw + cal_gap;
		}
		tx = ui_draw_text(dst, f_ui, date_str, tx, base_ui, max_x, pal->text_secondary);
		/* Coral separator dot */
		ui_fill_circle(pixels, w, h, (float)(tx + dot_zone / 2),
			(float)py + (float)ph * 0.5f, 2.1f, pal->accent);
		tx += dot_zone;
		if (clk_iw > 0) {
			ui_draw_text(dst, f_icon, PEBBLE_CLOCK, tx, base_icon, max_x, pal->accent);
			tx += clk_iw + clk_gap;
		}
		ui_draw_text(dst, f_mono, time_str, tx, base_mono, max_x, pal->text_primary);
		if (hits) {
			hits->clock = (struct curve_rect){ clock_x, py, clock_pw, ph };
		}
	}

	/* ================= LEFT ZONE #3: FOCUSED WINDOW PILL ================= */
	{
		int avail = clock_x - gap - lx;
		if (avail >= 56) {
			const char *label = (st->has_focused && st->focused_app && st->focused_app[0])
				? st->focused_app
				: (st->has_focused && st->focused_title && st->focused_title[0]
					? st->focused_title : "Desktop");
			const char *icon = st->has_focused
				? curve_app_pebble_icon(st->focused_app, st->focused_title)
				: PEBBLE_WS_INACTIVE;
			int iw = ui_measure_text(f_icon, icon);
			int igap = iw > 0 ? 6 : 0;
			int lw = ui_measure_text(f_bold, label);
			int max_pw = avail < 200 ? avail : 200;
			int pw = 10 + iw + igap + lw + 10;
			if (pw > max_pw) pw = max_pw;
			if (pw < 64 && avail >= 64) pw = 64;

			ui_draw_pill(pixels, w, h, lx, py, pw, ph, pr, pal->bg_surface, pal->border);
			int tx = lx + 10;
			int max_x = lx + pw - 8;
			if (iw > 0) {
				ui_draw_text(dst, f_icon, icon, tx, base_icon, max_x,
					st->has_focused ? pal->accent : pal->text_muted);
				tx += iw + igap;
			}
			ui_draw_text_ellipsis(dst, st->has_focused ? f_bold : f_ui, label,
				tx, st->has_focused ? base_bold : base_ui, max_x,
				st->has_focused ? pal->text_primary : pal->text_muted);
			if (hits) {
				hits->window_menu = (struct curve_rect){ lx, py, pw, ph };
			}
		}
	}

	pixman_image_unref(dst);
}

enum curve_bar_hit bar_hit_test(const struct curve_bar_hitboxes *hits,
		int x, int y, int *out_ws) {
	if (out_ws) *out_ws = 0;
	if (!hits) return BAR_HIT_NONE;

	if (rect_contains(hits->app_menu, x, y)) return BAR_HIT_APP_MENU;
	if (rect_contains(hits->ws_strip, x, y)) {
		for (int i = 0; i < 5; i++) {
			if (rect_contains(hits->ws_dots[i], x, y)) {
				if (out_ws) *out_ws = hits->ws_dot_num[i];
				return BAR_HIT_WS_DOT;
			}
		}
		return BAR_HIT_WS_STRIP;
	}
	if (rect_contains(hits->window_menu, x, y)) return BAR_HIT_WINDOW_MENU;
	if (rect_contains(hits->clock, x, y)) return BAR_HIT_CLOCK;
	if (rect_contains(hits->media_prev, x, y)) return BAR_HIT_MEDIA_PREV;
	if (rect_contains(hits->media_toggle, x, y)) return BAR_HIT_MEDIA_TOGGLE;
	if (rect_contains(hits->media_next, x, y)) return BAR_HIT_MEDIA_NEXT;
	if (rect_contains(hits->telemetry, x, y)) return BAR_HIT_TELEMETRY;
	if (rect_contains(hits->quick_settings, x, y)) return BAR_HIT_QUICK_SETTINGS;
	if (rect_contains(hits->layout_btn, x, y)) return BAR_HIT_LAYOUT;
	return BAR_HIT_NONE;
}

/* ---------- Refined 36px Matte SSD Titlebar ---------- */

enum curve_title_btn titlebar_hit_test(int w, int h, int x, int y) {
	if (w < 80 || h < 20 || y < 4 || y >= h - 4) {
		return TITLE_BTN_NONE;
	}
	int close_x0 = w - 30;
	int close_x1 = w - 6;
	int max_x0 = w - 58;
	int max_x1 = w - 34;
	if (x >= close_x0 && x < close_x1) return TITLE_BTN_CLOSE;
	if (x >= max_x0 && x < max_x1) return TITLE_BTN_MAXIMIZE;
	return TITLE_BTN_NONE;
}

void bar_draw_titlebar(uint32_t *pixels, int w, int h,
		const struct curve_fonts *fonts,
		enum curve_theme_id theme,
		bool focused, bool maximized,
		enum curve_title_btn hover_btn,
		const char *app_id, const char *title) {
	if (!pixels || w <= 0 || h <= 0) {
		return;
	}
	const struct curve_palette *pal = curve_palette_get(theme);
	uint32_t bg = focused ? pal->bg_surface : pal->bg_window;
	ui_clear_premul(pixels, w, h, bg);
	/* Crisp 1px separator line below titlebar */
	ui_fill_rect(pixels, w, h, 0, h - 1, w, 1, pal->border);
	/* 3px vertical #EA8383 coral focus accent bar on left */
	ui_fill_rect(pixels, w, h, 0, 0, 3, h - 1,
		focused ? pal->accent : pal->border);

	pixman_image_t *dst = pixman_image_create_bits(
		PIXMAN_a8r8g8b8, w, h, pixels, w * 4);
	if (!dst) {
		return;
	}

	struct fcft_font *f_ui = fonts ? fonts->ui : NULL;
	struct fcft_font *f_bold = (fonts && fonts->ui_bold) ? fonts->ui_bold : f_ui;
	struct fcft_font *f_icon = (fonts && fonts->icon) ? fonts->icon : f_ui;

	int base_bold = ui_baseline_for_box(f_bold, 0, h - 1);
	int base_icon = ui_baseline_for_box(f_icon, 0, h - 1);

	/* Pebble app icon + bold title */
	int tx = 12;
	int title_max = w > 76 ? (w - 66) : (w - 8);
	const char *ic = curve_app_pebble_icon(app_id, title);
	int iw = ui_measure_text(f_icon, ic);
	if (iw > 0 && tx + iw < title_max) {
		ui_draw_text(dst, f_icon, ic, tx, base_icon, title_max,
			focused ? pal->accent : pal->text_muted);
		tx += iw + 8;
	}
	const char *tstr = (title && *title) ? title : ((app_id && *app_id) ? app_id : "Window");
	ui_draw_text_ellipsis(dst, f_bold, tstr, tx, base_bold, title_max,
		focused ? pal->text_primary : pal->text_secondary);

	/* Right window control buttons: Maximize/Restore + Close (coral hover) */
	if (w >= 80 && h >= 24) {
		int by = (h - 24) / 2;
		/* Maximize / Restore button */
		int mx = w - 58;
		if (hover_btn == TITLE_BTN_MAXIMIZE) {
			ui_fill_rounded_rect(pixels, w, h, mx, by, 24, 24, 5.0f, pal->bg_surface_hover);
		}
		const char *m_ic = maximized ? PEBBLE_WIN_RESTORE : PEBBLE_WIN_MAXIMIZE;
		int mw = ui_measure_text(f_icon, m_ic);
		ui_draw_text(dst, f_icon, m_ic, mx + (24 - mw) / 2,
			ui_baseline_for_box(f_icon, by, 24), mx + 22,
			focused ? pal->text_secondary : pal->text_muted);

		/* Close button (coral danger hover with dark WCAG AAA icon) */
		int cx = w - 30;
		bool close_hot = (hover_btn == TITLE_BTN_CLOSE);
		if (close_hot) {
			ui_fill_rounded_rect(pixels, w, h, cx, by, 24, 24, 5.0f, pal->accent);
		}
		int cw = ui_measure_text(f_icon, PEBBLE_WIN_CLOSE);
		ui_draw_text(dst, f_icon, PEBBLE_WIN_CLOSE, cx + (24 - cw) / 2,
			ui_baseline_for_box(f_icon, by, 24), cx + 22,
			close_hot ? pal->text_on_accent
				: (focused ? pal->text_secondary : pal->text_muted));
	}

	pixman_image_unref(dst);
}
