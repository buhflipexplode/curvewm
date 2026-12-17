/* SPDX-License-Identifier: 0BSD */
/*
 * curvewm-x11 - Minimal XCB/X11 window manager for Curve Linux (yserver / X11).
 *
 * Built on libxcb, xcb-keysyms, pixman-1, and fcft.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcft/fcft.h>
#include <getopt.h>
#include <pixman.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xcb_keysyms.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define BAR_HEIGHT      28
#define BORDER_WIDTH    2
#define MIN_WIN_WIDTH   160
#define MIN_WIN_HEIGHT  100
#define HOTKEY_BIN      "/usr/lib/curvewm/curve-hotkey"

/* Pebble icon font glyphs (U+E000..U+E15A) */
#define PEBBLE_CURVE     "\xee\x85\x9a" /* U+E15A curve-linux */
#define PEBBLE_LOGOUT    "\xee\x80\x86" /* U+E006 logout */
#define PEBBLE_APP_GRID  "\xee\x80\x8c" /* U+E00C app-grid */
#define PEBBLE_WS_ACTIVE "\xee\x80\xa0" /* U+E020 ws-active */
#define PEBBLE_WIN_CLOSE "\xee\x80\xae" /* U+E02E win-close */
#define PEBBLE_CLOCK     "\xee\x83\x84" /* U+E0C4 clock */
#define PEBBLE_TERMINAL  "\xee\x84\xb0" /* U+E130 app-terminal */

/* Curve Linux warm charcoal + #EA8383 rose brand palette (0x00RRGGBB / 0xAARRGGBB) */
#define PIX_DESKTOP_BG      0x00181416u
#define PIX_BORDER_ACTIVE   0x00ea8383u
#define PIX_BORDER_INACTIVE 0x00382c2eu

enum drag_mode {
	DRAG_NONE = 0,
	DRAG_MOVE,
	DRAG_RESIZE,
};

struct x11_client {
	struct x11_client *next;
	xcb_window_t win;
	int16_t x, y;
	uint16_t w, h;
	int16_t saved_x, saved_y;
	uint16_t saved_w, saved_h;
	bool maximized;
	char title[256];
};

struct x11_wm {
	xcb_connection_t *conn;
	xcb_screen_t *screen;
	xcb_key_symbols_t *keysyms;
	xcb_window_t root;
	xcb_window_t bar_win;
	xcb_gcontext_t bar_gc;
	uint16_t screen_w;
	uint16_t screen_h;
	uint8_t depth;

	xcb_atom_t atom_wm_protocols;
	xcb_atom_t atom_wm_delete;
	xcb_atom_t atom_wm_name;
	xcb_atom_t atom_net_wm_name;
	xcb_atom_t atom_utf8_string;
	xcb_atom_t atom_net_active;
	xcb_atom_t atom_net_supported;

	struct x11_client *clients;
	struct x11_client *focused;
	int cascade_idx;

	enum drag_mode drag;
	struct x11_client *drag_client;
	int16_t drag_start_x, drag_start_y;
	int16_t drag_win_x, drag_win_y;
	uint16_t drag_win_w, drag_win_h;

	struct fcft_font *font;
	struct fcft_font *font_bold;
	int logout_btn_x;
	char last_clock[16];
	bool running;
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_chld = 0;

static void on_term_sig(int sig) {
	(void)sig;
	g_stop = 1;
}

static void on_chld_sig(int sig) {
	(void)sig;
	g_chld = 1;
}

static void reap_children(void) {
	if (!g_chld) {
		return;
	}
	g_chld = 0;
	while (waitpid(-1, NULL, WNOHANG) > 0) {
		/* reap exited child processes */
	}
}

static void spawn_command(const char *cmd) {
	if (!cmd || !*cmd) {
		return;
	}
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
}

static xcb_atom_t intern_atom(xcb_connection_t *conn, const char *name) {
	xcb_intern_atom_cookie_t c = xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name);
	xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(conn, c, NULL);
	xcb_atom_t atom = XCB_ATOM_NONE;
	if (r) {
		atom = r->atom;
		free(r);
	}
	return atom;
}

/* ---------- UTF-8 & fcft + pixman bar rendering ---------- */

static uint32_t utf8_next(const char **p) {
	const unsigned char *s = (const unsigned char *)*p;
	if (*s == 0) return 0;
	if (*s < 0x80) { *p += 1; return *s; }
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
	return 0xfffd;
}

static void fill_rect_argb(uint32_t *pixels, int bw, int bh,
		int x, int y, int w, int h, uint32_t argb) {
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w) > bw ? bw : (x + w);
	int y1 = (y + h) > bh ? bh : (y + h);
	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)bw + x0;
		for (int col = x0; col < x1; col++) {
			*dst++ = argb;
		}
	}
}

static pixman_color_t argb_to_pixman(uint32_t argb) {
	pixman_color_t c;
	uint16_t a = (uint16_t)(((argb >> 24) & 0xff) * 257);
	uint16_t r = (uint16_t)(((argb >> 16) & 0xff) * 257);
	uint16_t g = (uint16_t)(((argb >> 8) & 0xff) * 257);
	uint16_t b = (uint16_t)((argb & 0xff) * 257);
	c.alpha = a;
	c.red   = (uint16_t)(((uint32_t)r * a) / 65535);
	c.green = (uint16_t)(((uint32_t)g * a) / 65535);
	c.blue  = (uint16_t)(((uint32_t)b * a) / 65535);
	return c;
}

static int measure_text(struct fcft_font *font, const char *text) {
	if (!font || !text) return 0;
	int w = 0;
	const char *p = text;
	uint32_t cp;
	while ((cp = utf8_next(&p)) != 0) {
		const struct fcft_glyph *g = fcft_rasterize_char_utf32(font, cp, FCFT_SUBPIXEL_NONE);
		if (g) w += g->advance.x;
	}
	return w;
}

static int draw_text(pixman_image_t *dst, struct fcft_font *font,
		const char *text, int x, int baseline_y, int max_x, uint32_t argb) {
	if (!dst || !font || !text || !*text || x >= max_x) return x;
	pixman_color_t pcol = argb_to_pixman(argb);
	pixman_image_t *src = pixman_image_create_solid_fill(&pcol);
	if (!src) return x;

	int pen_x = x;
	const char *p = text;
	uint32_t cp;
	while ((cp = utf8_next(&p)) != 0) {
		const struct fcft_glyph *g = fcft_rasterize_char_utf32(font, cp, FCFT_SUBPIXEL_NONE);
		if (!g) continue;
		if (pen_x + g->advance.x > max_x) break;
		if (g->pix && g->width > 0 && g->height > 0) {
			int gx = pen_x + g->x;
			int gy = baseline_y - g->y;
			if (g->is_color_glyph) {
				pixman_image_composite32(PIXMAN_OP_OVER, g->pix, NULL, dst,
					0, 0, 0, 0, gx, gy, g->width, g->height);
			} else {
				pixman_image_composite32(PIXMAN_OP_OVER, src, g->pix, dst,
					0, 0, 0, 0, gx, gy, g->width, g->height);
			}
		}
		pen_x += g->advance.x;
	}

	pixman_image_unref(src);
	return pen_x;
}

static void format_utc_clock(char *buf, size_t len) {
	time_t now = time(NULL);
	struct tm tm_utc;
	if (gmtime_r(&now, &tm_utc)) {
		snprintf(buf, len, "%02d:%02d UTC", tm_utc.tm_hour, tm_utc.tm_min);
	} else {
		snprintf(buf, len, "--:-- UTC");
	}
}

static void draw_bar(struct x11_wm *wm) {
	int w = wm->screen_w;
	int h = BAR_HEIGHT;
	if (w <= 0) return;

	size_t stride = (size_t)w * 4;
	uint32_t *pixels = calloc((size_t)h, stride);
	if (!pixels) return;

	fill_rect_argb(pixels, w, h, 0, 0, w, h - 1, 0xff161214);
	fill_rect_argb(pixels, w, h, 0, h - 1, w, 1, 0xffea8383);

	pixman_image_t *dst = pixman_image_create_bits(
		PIXMAN_a8r8g8b8, w, h, pixels, (int)stride);
	if (dst) {
		struct fcft_font *f_main = wm->font;
		struct fcft_font *f_bold = wm->font_bold ? wm->font_bold : wm->font;
		int baseline = h / 2 + 4;
		if (f_main) {
			baseline = (h - 1 + f_main->ascent - f_main->descent) / 2;
		}

		const char *logo_icon = PEBBLE_CURVE;
		const char *brand = "Curve Linux (X11)";
		int logo_w = measure_text(f_main, logo_icon);
		int brand_w = measure_text(f_bold, brand);
		int logo_gap = (logo_w > 0) ? 5 : 0;
		int badge_x = 8;
		int badge_w = logo_w + logo_gap + (brand_w > 0 ? brand_w : 128) + 20;
		fill_rect_argb(pixels, w, h, badge_x, 4, badge_w, h - 9, 0xff2e2022);
		fill_rect_argb(pixels, w, h, badge_x, 4, 3, h - 9, 0xffea8383);
		int badge_tx = badge_x + 10;
		if (logo_w > 0) {
			draw_text(dst, f_main, logo_icon, badge_tx, baseline, badge_x + badge_w - 4, 0xffea8383);
			badge_tx += logo_w + logo_gap;
		}
		draw_text(dst, f_bold, brand, badge_tx, baseline, badge_x + badge_w - 4, 0xfffdf2f2);

		const char *logout_icon = PEBBLE_LOGOUT;
		const char *logout_lbl = "Logout";
		int logout_iw = measure_text(f_main, logout_icon);
		int logout_tw = measure_text(f_bold, logout_lbl);
		int logout_gap = (logout_iw > 0) ? 5 : 0;
		int logout_total = logout_iw + logout_gap + (logout_tw > 0 ? logout_tw : 50);
		int btn_w = logout_total + 18;
		int btn_h = h - 9;
		int btn_y = 4;
		int btn_x = w - btn_w - 8;
		if (btn_x < 0) btn_x = 0;
		fill_rect_argb(pixels, w, h, btn_x, btn_y, btn_w, btn_h, 0xffea8383);
		if (btn_w > 2 && btn_h > 2) {
			fill_rect_argb(pixels, w, h, btn_x + 1, btn_y + 1, btn_w - 2, btn_h - 2, 0xff181416);
		}
		int btn_tx = btn_x + (btn_w - logout_total) / 2;
		if (logout_iw > 0) {
			draw_text(dst, f_main, logout_icon, btn_tx, baseline, btn_x + btn_w - 3, 0xffea8383);
			btn_tx += logout_iw + logout_gap;
		}
		draw_text(dst, f_bold, logout_lbl, btn_tx, baseline, btn_x + btn_w - 3, 0xffea8383);
		wm->logout_btn_x = btn_x;

		char clock_str[16];
		format_utc_clock(clock_str, sizeof(clock_str));
		snprintf(wm->last_clock, sizeof(wm->last_clock), "%s", clock_str);

		const char *hints_str =
			PEBBLE_TERMINAL " Alt+Enter  "
			PEBBLE_APP_GRID " Alt+D  "
			PEBBLE_WIN_CLOSE " Alt+Q  |  ";
		const char *clk_icon = PEBBLE_CLOCK;
		int hints_w = measure_text(f_main, hints_str);
		int clk_iw = measure_text(f_main, clk_icon);
		int clk_tw = measure_text(f_main, clock_str);
		int clk_gap = (clk_iw > 0) ? 5 : 0;
		int clk_total = clk_iw + clk_gap + clk_tw;
		int right_limit = btn_x - 12;
		bool show_hints = true;
		int right_w = hints_w + clk_total;
		int right_x = right_limit - right_w;
		if (right_x < badge_x + badge_w + 16) {
			show_hints = false;
			right_w = clk_total;
			right_x = right_limit - right_w;
		}
		if (right_x > badge_x + badge_w + 8 && right_limit > right_x) {
			int rx = right_x;
			if (show_hints) {
				draw_text(dst, f_main, hints_str, rx, baseline, right_limit, 0xffd4bfc1);
				rx += hints_w;
			}
			if (clk_iw > 0) {
				draw_text(dst, f_main, clk_icon, rx, baseline, right_limit, 0xffea8383);
				rx += clk_iw + clk_gap;
			}
			draw_text(dst, f_main, clock_str, rx, baseline, right_limit, 0xfff5eaea);
		}

		const char *title = (wm->focused && wm->focused->title[0])
			? wm->focused->title : "Curve X11 Desktop";
		int left_bound = badge_x + badge_w + 16;
		int right_bound = (right_x > badge_x + badge_w + 8 ? right_x : btn_x) - 16;
		if (right_bound > left_bound + 40) {
			const char *win_icon = wm->focused ? PEBBLE_WS_ACTIVE : NULL;
			int win_iw = win_icon ? measure_text(f_main, win_icon) : 0;
			int win_gap = (win_iw > 0) ? 5 : 0;
			int title_w = win_iw + win_gap + measure_text(f_main, title);
			int avail = right_bound - left_bound;
			int tx = left_bound + (title_w < avail ? (avail - title_w) / 2 : 0);
			if (win_iw > 0) {
				draw_text(dst, f_main, win_icon, tx, baseline, right_bound, 0xffea8383);
				tx += win_iw + win_gap;
			}
			draw_text(dst, f_main, title, tx, baseline, right_bound,
				wm->focused ? 0xfff5eaea : 0xff9a8588);
		}

		pixman_image_unref(dst);
	}

	/* Upload bar in horizontal strips to stay well below X11 max request size */
	const int strip_h = 14;
	for (int y = 0; y < h; y += strip_h) {
		int rows = (y + strip_h > h) ? (h - y) : strip_h;
		xcb_put_image(wm->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, wm->bar_win, wm->bar_gc,
			(uint16_t)w, (uint16_t)rows, 0, (int16_t)y, 0, wm->depth,
			(uint32_t)((size_t)rows * stride),
			(const uint8_t *)(pixels + (size_t)y * (size_t)w));
	}
	free(pixels);
	xcb_flush(wm->conn);
}

/* ---------- Client Management ---------- */

static struct x11_client *find_client(struct x11_wm *wm, xcb_window_t win) {
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (c->win == win) return c;
	}
	return NULL;
}

static void fetch_client_title(struct x11_wm *wm, struct x11_client *c) {
	xcb_atom_t atoms[2] = { wm->atom_net_wm_name, wm->atom_wm_name };
	c->title[0] = '\0';

	for (int i = 0; i < 2; i++) {
		if (atoms[i] == XCB_ATOM_NONE) continue;
		xcb_get_property_cookie_t ck = xcb_get_property(
			wm->conn, 0, c->win, atoms[i], XCB_GET_PROPERTY_TYPE_ANY, 0, 64);
		xcb_get_property_reply_t *rep = xcb_get_property_reply(wm->conn, ck, NULL);
		if (rep) {
			int len = xcb_get_property_value_length(rep);
			if (len > 0) {
				if (len >= (int)sizeof(c->title)) len = (int)sizeof(c->title) - 1;
				memcpy(c->title, xcb_get_property_value(rep), (size_t)len);
				c->title[len] = '\0';
				free(rep);
				return;
			}
			free(rep);
		}
	}
	snprintf(c->title, sizeof(c->title), "Window");
}

static void set_border_color(struct x11_wm *wm, struct x11_client *c, uint32_t pixel) {
	xcb_change_window_attributes(wm->conn, c->win, XCB_CW_BORDER_PIXEL, &pixel);
}

static void focus_client(struct x11_wm *wm, struct x11_client *c) {
	if (wm->focused && wm->focused != c) {
		set_border_color(wm, wm->focused, PIX_BORDER_INACTIVE);
	}
	wm->focused = c;
	if (c) {
		set_border_color(wm, c, PIX_BORDER_ACTIVE);
		uint32_t stack[1] = { XCB_STACK_MODE_ABOVE };
		xcb_configure_window(wm->conn, c->win, XCB_CONFIG_WINDOW_STACK_MODE, stack);
		xcb_set_input_focus(wm->conn, XCB_INPUT_FOCUS_POINTER_ROOT, c->win, XCB_CURRENT_TIME);
		if (wm->atom_net_active != XCB_ATOM_NONE) {
			xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, wm->root,
				wm->atom_net_active, XCB_ATOM_WINDOW, 32, 1, &c->win);
		}
	} else {
		xcb_set_input_focus(wm->conn, XCB_INPUT_FOCUS_POINTER_ROOT, wm->root, XCB_CURRENT_TIME);
	}
	/* Keep top bar above windows */
	uint32_t bar_stack[1] = { XCB_STACK_MODE_ABOVE };
	xcb_configure_window(wm->conn, wm->bar_win, XCB_CONFIG_WINDOW_STACK_MODE, bar_stack);
	draw_bar(wm);
}

static void close_client(struct x11_wm *wm, struct x11_client *c) {
	if (!c) return;
	bool supports_delete = false;

	xcb_get_property_cookie_t ck = xcb_get_property(
		wm->conn, 0, c->win, wm->atom_wm_protocols, XCB_ATOM_ATOM, 0, 32);
	xcb_get_property_reply_t *rep = xcb_get_property_reply(wm->conn, ck, NULL);
	if (rep) {
		int n = xcb_get_property_value_length(rep) / (int)sizeof(xcb_atom_t);
		xcb_atom_t *atoms = xcb_get_property_value(rep);
		for (int i = 0; i < n; i++) {
			if (atoms[i] == wm->atom_wm_delete) {
				supports_delete = true;
				break;
			}
		}
		free(rep);
	}

	if (supports_delete && wm->atom_wm_delete != XCB_ATOM_NONE) {
		xcb_client_message_event_t ev;
		memset(&ev, 0, sizeof(ev));
		ev.response_type = XCB_CLIENT_MESSAGE;
		ev.format = 32;
		ev.window = c->win;
		ev.type = wm->atom_wm_protocols;
		ev.data.data32[0] = wm->atom_wm_delete;
		ev.data.data32[1] = XCB_CURRENT_TIME;
		xcb_send_event(wm->conn, 0, c->win, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
	} else {
		xcb_kill_client(wm->conn, c->win);
	}
	xcb_flush(wm->conn);
}

static void toggle_maximize(struct x11_wm *wm, struct x11_client *c) {
	if (!c) return;
	if (!c->maximized) {
		c->saved_x = c->x;
		c->saved_y = c->y;
		c->saved_w = c->w;
		c->saved_h = c->h;
		c->maximized = true;
		c->x = 0;
		c->y = BAR_HEIGHT;
		c->w = wm->screen_w > 2 * BORDER_WIDTH ? (uint16_t)(wm->screen_w - 2 * BORDER_WIDTH) : MIN_WIN_WIDTH;
		c->h = wm->screen_h > BAR_HEIGHT + 2 * BORDER_WIDTH
			? (uint16_t)(wm->screen_h - BAR_HEIGHT - 2 * BORDER_WIDTH) : MIN_WIN_HEIGHT;
	} else {
		c->maximized = false;
		c->x = c->saved_x;
		c->y = c->saved_y < BAR_HEIGHT ? BAR_HEIGHT : c->saved_y;
		c->w = c->saved_w ? c->saved_w : 720;
		c->h = c->saved_h ? c->saved_h : 440;
	}
	uint32_t vals[4] = {
		(uint32_t)(int32_t)c->x, (uint32_t)(int32_t)c->y, c->w, c->h
	};
	xcb_configure_window(wm->conn, c->win,
		XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
	xcb_flush(wm->conn);
}

static void manage_window(struct x11_wm *wm, xcb_window_t win) {
	if (win == wm->bar_win || find_client(wm, win)) {
		return;
	}
	xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(wm->conn, win);
	xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(wm->conn, ac, NULL);
	if (ar) {
		bool ovr = ar->override_redirect != 0;
		free(ar);
		if (ovr) {
			xcb_map_window(wm->conn, win);
			xcb_flush(wm->conn);
			return;
		}
	}

	struct x11_client *c = calloc(1, sizeof(*c));
	if (!c) return;
	c->win = win;

	xcb_get_geometry_cookie_t gc = xcb_get_geometry(wm->conn, win);
	xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(wm->conn, gc, NULL);
	int win_w = 800, win_h = 500;
	if (gr) {
		if (gr->width >= MIN_WIN_WIDTH) win_w = gr->width;
		if (gr->height >= MIN_WIN_HEIGHT) win_h = gr->height;
		free(gr);
	}
	if (win_w > wm->screen_w - 64) win_w = wm->screen_w - 64;
	if (win_h > wm->screen_h - BAR_HEIGHT - 64) win_h = wm->screen_h - BAR_HEIGHT - 64;
	if (win_w < MIN_WIN_WIDTH) win_w = MIN_WIN_WIDTH;
	if (win_h < MIN_WIN_HEIGHT) win_h = MIN_WIN_HEIGHT;

	int step = (wm->cascade_idx++ % 6) * 28;
	int x = (wm->screen_w - win_w) / 2 + step - 40;
	int y = BAR_HEIGHT + 24 + step;
	if (x < 16) x = 16;
	if (y < BAR_HEIGHT + 8) y = BAR_HEIGHT + 8;

	c->x = (int16_t)x;
	c->y = (int16_t)y;
	c->w = (uint16_t)win_w;
	c->h = (uint16_t)win_h;

	uint32_t cfg[5] = {
		(uint32_t)(int32_t)c->x, (uint32_t)(int32_t)c->y,
		c->w, c->h, BORDER_WIDTH
	};
	xcb_configure_window(wm->conn, win,
		XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
		XCB_CONFIG_WINDOW_BORDER_WIDTH, cfg);

	uint32_t evmask[1] = { XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_ENTER_WINDOW };
	xcb_change_window_attributes(wm->conn, win, XCB_CW_EVENT_MASK, evmask);

	/* Grab clicks for click-to-focus and Alt+drag move/resize */
	xcb_grab_button(wm->conn, 0, win, XCB_EVENT_MASK_BUTTON_PRESS,
		XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_1, XCB_MOD_MASK_ANY);
	xcb_grab_button(wm->conn, 0, win,
		XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
		XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_1, XCB_MOD_MASK_1);
	xcb_grab_button(wm->conn, 0, win,
		XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
		XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_3, XCB_MOD_MASK_1);

	fetch_client_title(wm, c);
	c->next = wm->clients;
	wm->clients = c;

	xcb_map_window(wm->conn, win);
	focus_client(wm, c);
}

static void unmanage_window(struct x11_wm *wm, xcb_window_t win) {
	struct x11_client **pp = &wm->clients;
	while (*pp) {
		if ((*pp)->win == win) {
			struct x11_client *c = *pp;
			*pp = c->next;
			if (wm->drag_client == c) {
				wm->drag = DRAG_NONE;
				wm->drag_client = NULL;
			}
			bool was_focused = (wm->focused == c);
			free(c);
			if (was_focused) {
				wm->focused = NULL;
				focus_client(wm, wm->clients);
			}
			return;
		}
		pp = &(*pp)->next;
	}
}

/* ---------- Key Grabs & Event Handling ---------- */

#define LOCK_IGNORE_MASK (XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 | XCB_MOD_MASK_3 | XCB_MOD_MASK_5)

static void grab_keycode_locks(struct x11_wm *wm, xcb_keycode_t code, uint16_t mod) {
	static const uint16_t locks[16] = {
		0,
		XCB_MOD_MASK_LOCK,
		XCB_MOD_MASK_2,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2,
		XCB_MOD_MASK_3,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_3,
		XCB_MOD_MASK_2 | XCB_MOD_MASK_3,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 | XCB_MOD_MASK_3,
		XCB_MOD_MASK_5,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_5,
		XCB_MOD_MASK_2 | XCB_MOD_MASK_5,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 | XCB_MOD_MASK_5,
		XCB_MOD_MASK_3 | XCB_MOD_MASK_5,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_3 | XCB_MOD_MASK_5,
		XCB_MOD_MASK_2 | XCB_MOD_MASK_3 | XCB_MOD_MASK_5,
		XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 | XCB_MOD_MASK_3 | XCB_MOD_MASK_5,
	};
	if (code < 8) return;
	for (int l = 0; l < 16; l++) {
		xcb_grab_key(wm->conn, 0, wm->root, mod | locks[l], code,
			XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
	}
}

static void grab_key_variants(struct x11_wm *wm, xcb_keysym_t sym,
		xcb_keycode_t fallback_evdev_code, uint16_t mod) {
	bool grabbed = false;
	if (wm->keysyms) {
		xcb_keycode_t *codes = xcb_key_symbols_get_keycode(wm->keysyms, sym);
		if (codes) {
			for (int i = 0; codes[i] != XCB_NO_SYMBOL; i++) {
				grab_keycode_locks(wm, codes[i], mod);
				grabbed = true;
			}
			free(codes);
		}
	}
	if (!grabbed && fallback_evdev_code >= 8) {
		grab_keycode_locks(wm, fallback_evdev_code, mod);
	}
}

static void setup_key_grabs(struct x11_wm *wm) {
	xcb_ungrab_key(wm->conn, XCB_GRAB_ANY, wm->root, XCB_MOD_MASK_ANY);
	grab_key_variants(wm, XKB_KEY_Return,               36,  XCB_MOD_MASK_1);
	grab_key_variants(wm, XKB_KEY_KP_Enter,             104, XCB_MOD_MASK_1);
	grab_key_variants(wm, XKB_KEY_d,                    40,  XCB_MOD_MASK_1);
	grab_key_variants(wm, XKB_KEY_q,                    24,  XCB_MOD_MASK_1);
	grab_key_variants(wm, XKB_KEY_f,                    41,  XCB_MOD_MASK_1);
	grab_key_variants(wm, XKB_KEY_Tab,                  23,  XCB_MOD_MASK_1);
	grab_key_variants(wm, XKB_KEY_ISO_Left_Tab,         23,  XCB_MOD_MASK_1 | XCB_MOD_MASK_SHIFT);
	grab_key_variants(wm, XKB_KEY_e,                    26,  XCB_MOD_MASK_1 | XCB_MOD_MASK_SHIFT);
	grab_key_variants(wm, XKB_KEY_l,                    46,  XCB_MOD_MASK_1 | XCB_MOD_MASK_SHIFT);
	grab_key_variants(wm, XKB_KEY_XF86AudioMute,        121, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioLowerVolume, 122, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioRaiseVolume, 123, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioMicMute,     198, 0);
	grab_key_variants(wm, XKB_KEY_XF86MonBrightnessDown,232, 0);
	grab_key_variants(wm, XKB_KEY_XF86MonBrightnessUp,  233, 0);
	grab_key_variants(wm, XKB_KEY_Print,                107, 0);
	grab_key_variants(wm, XKB_KEY_Print,                107, XCB_MOD_MASK_SHIFT);
	grab_key_variants(wm, XKB_KEY_Sys_Req,              107, XCB_MOD_MASK_SHIFT);
	xcb_flush(wm->conn);
}

static xcb_keysym_t fallback_evdev_keysym(xcb_keycode_t code) {
	switch (code) {
	case 36:  return XKB_KEY_Return;
	case 104: return XKB_KEY_KP_Enter;
	case 40:  return XKB_KEY_d;
	case 24:  return XKB_KEY_q;
	case 41:  return XKB_KEY_f;
	case 23:  return XKB_KEY_Tab;
	case 26:  return XKB_KEY_e;
	case 46:  return XKB_KEY_l;
	case 107: return XKB_KEY_Print;
	case 121: return XKB_KEY_XF86AudioMute;
	case 122: return XKB_KEY_XF86AudioLowerVolume;
	case 123: return XKB_KEY_XF86AudioRaiseVolume;
	case 198: return XKB_KEY_XF86AudioMicMute;
	case 232: return XKB_KEY_XF86MonBrightnessDown;
	case 233: return XKB_KEY_XF86MonBrightnessUp;
	default:  return XCB_NO_SYMBOL;
	}
}

static const char *resolve_x11_terminal(void) {
	const char *term = getenv("CURVEWM_X11_TERMINAL");
	if (term && *term) {
		return term;
	}
	term = getenv("TERMINAL");
	if (term && *term &&
			strcmp(term, "foot") != 0 &&
			strcmp(term, "footclient") != 0) {
		return term;
	}
	return "st";
}

static const char *resolve_x11_menu(void) {
	const char *menu = getenv("CURVEWM_X11_MENU");
	if (menu && *menu) {
		return menu;
	}
	menu = getenv("MENU");
	if (menu && *menu &&
			strcmp(menu, "fuzzel") != 0 &&
			strcmp(menu, "wofi") != 0 &&
			strcmp(menu, "tofi") != 0 &&
			strcmp(menu, "bemenu-wayland") != 0) {
		return menu;
	}
	return "dmenu_run";
}

static void handle_key_press(struct x11_wm *wm, xcb_key_press_event_t *ev) {
	uint16_t mods = (ev->state & 0x00ffu) & ~LOCK_IGNORE_MASK;
	xcb_keysym_t sym = wm->keysyms
		? xcb_key_symbols_get_keysym(wm->keysyms, ev->detail, 0)
		: XCB_NO_SYMBOL;
	if (sym == XCB_NO_SYMBOL) {
		sym = fallback_evdev_keysym(ev->detail);
	}

	switch (sym) {
	case XKB_KEY_XF86AudioRaiseVolume:
		spawn_command(HOTKEY_BIN " vol-up");
		return;
	case XKB_KEY_XF86AudioLowerVolume:
		spawn_command(HOTKEY_BIN " vol-down");
		return;
	case XKB_KEY_XF86AudioMute:
		spawn_command(HOTKEY_BIN " vol-mute");
		return;
	case XKB_KEY_XF86AudioMicMute:
		spawn_command(HOTKEY_BIN " mic-mute");
		return;
	case XKB_KEY_XF86MonBrightnessUp:
		spawn_command(HOTKEY_BIN " bright-up");
		return;
	case XKB_KEY_XF86MonBrightnessDown:
		spawn_command(HOTKEY_BIN " bright-down");
		return;
	case XKB_KEY_Print:
	case XKB_KEY_Sys_Req:
		spawn_command((mods & XCB_MOD_MASK_SHIFT)
			? HOTKEY_BIN " screenshot-region"
			: HOTKEY_BIN " screenshot");
		return;
	default:
		break;
	}

	if (!(mods & XCB_MOD_MASK_1)) {
		return;
	}
	if ((mods & XCB_MOD_MASK_SHIFT) && (sym == XKB_KEY_e || sym == XKB_KEY_E)) {
		wm->running = false;
		return;
	}
	if ((mods & XCB_MOD_MASK_SHIFT) && (sym == XKB_KEY_l || sym == XKB_KEY_L)) {
		spawn_command(HOTKEY_BIN " lock");
		return;
	}
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		spawn_command(resolve_x11_terminal());
		break;
	case XKB_KEY_d:
	case XKB_KEY_D:
		spawn_command(resolve_x11_menu());
		break;
	case XKB_KEY_q:
	case XKB_KEY_Q:
		close_client(wm, wm->focused);
		break;
	case XKB_KEY_f:
	case XKB_KEY_F:
		toggle_maximize(wm, wm->focused);
		break;
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab:
		if (wm->clients && wm->clients->next) {
			struct x11_client *next = (wm->focused && wm->focused->next)
				? wm->focused->next : wm->clients;
			focus_client(wm, next);
		}
		break;
	default:
		break;
	}
}

static void handle_button_press(struct x11_wm *wm, xcb_button_press_event_t *ev) {
	if (ev->event == wm->bar_win) {
		if (ev->detail == 1 && wm->logout_btn_x > 0 && ev->event_x >= wm->logout_btn_x) {
			spawn_command("/usr/bin/curve-logout");
		}
		return;
	}
	struct x11_client *c = find_client(wm, ev->event);
	if (!c && ev->child != XCB_NONE) {
		c = find_client(wm, ev->child);
	}
	if (c) {
		focus_client(wm, c);
		uint16_t mods = ev->state & ~(XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2);
		if ((mods & XCB_MOD_MASK_1) && (ev->detail == 1 || ev->detail == 3)) {
			if (c->maximized) toggle_maximize(wm, c);
			wm->drag = (ev->detail == 1) ? DRAG_MOVE : DRAG_RESIZE;
			wm->drag_client = c;
			wm->drag_start_x = ev->root_x;
			wm->drag_start_y = ev->root_y;
			wm->drag_win_x = c->x;
			wm->drag_win_y = c->y;
			wm->drag_win_w = c->w;
			wm->drag_win_h = c->h;
			xcb_grab_pointer(wm->conn, 0, wm->root,
				XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
				XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
				XCB_NONE, XCB_NONE, XCB_CURRENT_TIME);
			xcb_allow_events(wm->conn, XCB_ALLOW_ASYNC_POINTER, ev->time);
			xcb_flush(wm->conn);
			return;
		}
	}
	xcb_allow_events(wm->conn, XCB_ALLOW_REPLAY_POINTER, ev->time);
	xcb_flush(wm->conn);
}

static void handle_motion(struct x11_wm *wm, xcb_motion_notify_event_t *ev) {
	if (wm->drag == DRAG_NONE || !wm->drag_client) return;
	struct x11_client *c = wm->drag_client;
	int dx = ev->root_x - wm->drag_start_x;
	int dy = ev->root_y - wm->drag_start_y;

	if (wm->drag == DRAG_MOVE) {
		int nx = wm->drag_win_x + dx;
		int ny = wm->drag_win_y + dy;
		if (ny < BAR_HEIGHT) ny = BAR_HEIGHT;
		c->x = (int16_t)nx;
		c->y = (int16_t)ny;
		uint32_t vals[2] = { (uint32_t)(int32_t)c->x, (uint32_t)(int32_t)c->y };
		xcb_configure_window(wm->conn, c->win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, vals);
	} else if (wm->drag == DRAG_RESIZE) {
		int nw = wm->drag_win_w + dx;
		int nh = wm->drag_win_h + dy;
		if (nw < MIN_WIN_WIDTH) nw = MIN_WIN_WIDTH;
		if (nh < MIN_WIN_HEIGHT) nh = MIN_WIN_HEIGHT;
		c->w = (uint16_t)nw;
		c->h = (uint16_t)nh;
		uint32_t vals[2] = { c->w, c->h };
		xcb_configure_window(wm->conn, c->win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
	}
	xcb_flush(wm->conn);
}

static void handle_configure_request(struct x11_wm *wm, xcb_configure_request_event_t *ev) {
	uint32_t vals[7];
	uint16_t mask = 0;
	int i = 0;
	if (ev->value_mask & XCB_CONFIG_WINDOW_X) {
		mask |= XCB_CONFIG_WINDOW_X;
		vals[i++] = (uint32_t)(int32_t)ev->x;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_Y) {
		int16_t y = ev->y < BAR_HEIGHT ? BAR_HEIGHT : ev->y;
		mask |= XCB_CONFIG_WINDOW_Y;
		vals[i++] = (uint32_t)(int32_t)y;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_WIDTH) {
		mask |= XCB_CONFIG_WINDOW_WIDTH;
		vals[i++] = ev->width;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
		mask |= XCB_CONFIG_WINDOW_HEIGHT;
		vals[i++] = ev->height;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) {
		mask |= XCB_CONFIG_WINDOW_BORDER_WIDTH;
		vals[i++] = BORDER_WIDTH;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_SIBLING) {
		mask |= XCB_CONFIG_WINDOW_SIBLING;
		vals[i++] = ev->sibling;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) {
		mask |= XCB_CONFIG_WINDOW_STACK_MODE;
		vals[i++] = ev->stack_mode;
	}
	xcb_configure_window(wm->conn, ev->window, mask, vals);
	xcb_flush(wm->conn);
}

static void usage(const char *prog) {
	fprintf(stderr, "Usage: %s [-s startup-command] [-h]\n", prog);
}

int main(int argc, char *argv[]) {
	const char *startup_cmd = NULL;
	int opt;
	while ((opt = getopt(argc, argv, "s:h")) != -1) {
		switch (opt) {
		case 's':
			startup_cmd = optarg;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	setenv("TERMINAL", resolve_x11_terminal(), 1);
	setenv("MENU", resolve_x11_menu(), 1);

	struct sigaction sa_term;
	memset(&sa_term, 0, sizeof(sa_term));
	sa_term.sa_handler = on_term_sig;
	sigaction(SIGINT, &sa_term, NULL);
	sigaction(SIGTERM, &sa_term, NULL);
	struct sigaction sa_chld;
	memset(&sa_chld, 0, sizeof(sa_chld));
	sa_chld.sa_handler = on_chld_sig;
	sa_chld.sa_flags = SA_RESTART;
	sigaction(SIGCHLD, &sa_chld, NULL);

	struct x11_wm wm = {0};
	wm.running = true;

	if (fcft_init(FCFT_LOG_COLORIZE_NEVER, false, FCFT_LOG_CLASS_ERROR)) {
		const char *font_pat = getenv("CURVEWM_FONT");
		if (!font_pat || !*font_pat) font_pat = "monospace:size=10";
		const char *names[3] = { font_pat, "Pebble:size=11", "sans-serif:size=10" };
		wm.font = fcft_from_name(3, names, NULL);
		wm.font_bold = fcft_from_name(3, names, "weight=bold");
	}

	int screen_num = 0;
	wm.conn = xcb_connect(NULL, &screen_num);
	if (xcb_connection_has_error(wm.conn)) {
		fprintf(stderr, "curvewm-x11: cannot open X11 display\n");
		return 1;
	}

	const xcb_setup_t *setup = xcb_get_setup(wm.conn);
	xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
	for (int i = 0; i < screen_num; i++) {
		xcb_screen_next(&iter);
	}
	wm.screen = iter.data;
	wm.root = wm.screen->root;
	wm.screen_w = wm.screen->width_in_pixels;
	wm.screen_h = wm.screen->height_in_pixels;
	wm.depth = wm.screen->root_depth;

	/* Claim window manager SubstructureRedirect and KeyPress on root window */
	uint32_t root_vals[2] = {
		PIX_DESKTOP_BG,
		XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
		XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
		XCB_EVENT_MASK_STRUCTURE_NOTIFY |
		XCB_EVENT_MASK_KEY_PRESS |
		XCB_EVENT_MASK_BUTTON_PRESS
	};
	xcb_void_cookie_t ck = xcb_change_window_attributes_checked(
		wm.conn, wm.root, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, root_vals);
	xcb_generic_error_t *err = xcb_request_check(wm.conn, ck);
	if (err) {
		fprintf(stderr, "curvewm-x11: another window manager is already running\n");
		free(err);
		xcb_disconnect(wm.conn);
		return 1;
	}
	xcb_clear_area(wm.conn, 0, wm.root, 0, 0, wm.screen_w, wm.screen_h);

	wm.atom_wm_protocols = intern_atom(wm.conn, "WM_PROTOCOLS");
	wm.atom_wm_delete    = intern_atom(wm.conn, "WM_DELETE_WINDOW");
	wm.atom_wm_name      = intern_atom(wm.conn, "WM_NAME");
	wm.atom_net_wm_name  = intern_atom(wm.conn, "_NET_WM_NAME");
	wm.atom_utf8_string  = intern_atom(wm.conn, "UTF8_STRING");
	wm.atom_net_active   = intern_atom(wm.conn, "_NET_ACTIVE_WINDOW");
	wm.atom_net_supported = intern_atom(wm.conn, "_NET_SUPPORTED");

	if (wm.atom_net_supported != XCB_ATOM_NONE) {
		xcb_atom_t supported[2] = { wm.atom_net_active, wm.atom_net_wm_name };
		xcb_change_property(wm.conn, XCB_PROP_MODE_REPLACE, wm.root,
			wm.atom_net_supported, XCB_ATOM_ATOM, 32, 2, supported);
	}

	/* Create 28px top status bar window */
	wm.bar_win = xcb_generate_id(wm.conn);
	uint32_t bar_vals[3] = {
		0x00161214u,
		1,
		XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS
	};
	xcb_create_window(wm.conn, wm.depth, wm.bar_win, wm.root,
		0, 0, wm.screen_w, BAR_HEIGHT, 0,
		XCB_WINDOW_CLASS_INPUT_OUTPUT, wm.screen->root_visual,
		XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
		bar_vals);
	wm.bar_gc = xcb_generate_id(wm.conn);
	xcb_create_gc(wm.conn, wm.bar_gc, wm.bar_win, 0, NULL);
	xcb_map_window(wm.conn, wm.bar_win);

	wm.keysyms = xcb_key_symbols_alloc(wm.conn);
	setup_key_grabs(&wm);

	draw_bar(&wm);
	xcb_flush(wm.conn);

	if (startup_cmd) {
		spawn_command(startup_cmd);
	}

	int xfd = xcb_get_file_descriptor(wm.conn);
	while (wm.running && !g_stop && !xcb_connection_has_error(wm.conn)) {
		reap_children();

		xcb_generic_event_t *ev;
		while ((ev = xcb_poll_for_event(wm.conn)) != NULL) {
			uint8_t type = ev->response_type & ~0x80;
			switch (type) {
			case XCB_MAP_REQUEST:
				manage_window(&wm, ((xcb_map_request_event_t *)ev)->window);
				break;
			case XCB_CONFIGURE_REQUEST:
				handle_configure_request(&wm, (xcb_configure_request_event_t *)ev);
				break;
			case XCB_UNMAP_NOTIFY:
				unmanage_window(&wm, ((xcb_unmap_notify_event_t *)ev)->window);
				break;
			case XCB_DESTROY_NOTIFY:
				unmanage_window(&wm, ((xcb_destroy_notify_event_t *)ev)->window);
				break;
			case XCB_KEY_PRESS:
				handle_key_press(&wm, (xcb_key_press_event_t *)ev);
				break;
			case XCB_MAPPING_NOTIFY: {
				xcb_mapping_notify_event_t *me = (xcb_mapping_notify_event_t *)ev;
				if (wm.keysyms) {
					xcb_refresh_keyboard_mapping(wm.keysyms, me);
				}
				if (me->request == XCB_MAPPING_KEYBOARD ||
						me->request == XCB_MAPPING_MODIFIER) {
					setup_key_grabs(&wm);
				}
				break;
			}
			case XCB_BUTTON_PRESS:
				handle_button_press(&wm, (xcb_button_press_event_t *)ev);
				break;
			case XCB_BUTTON_RELEASE:
				if (wm.drag != DRAG_NONE) {
					wm.drag = DRAG_NONE;
					wm.drag_client = NULL;
					xcb_ungrab_pointer(wm.conn, XCB_CURRENT_TIME);
					xcb_flush(wm.conn);
				}
				break;
			case XCB_MOTION_NOTIFY:
				handle_motion(&wm, (xcb_motion_notify_event_t *)ev);
				break;
			case XCB_PROPERTY_NOTIFY: {
				xcb_property_notify_event_t *pe = (xcb_property_notify_event_t *)ev;
				struct x11_client *c = find_client(&wm, pe->window);
				if (c && (pe->atom == wm.atom_wm_name || pe->atom == wm.atom_net_wm_name)) {
					fetch_client_title(&wm, c);
					if (c == wm.focused) draw_bar(&wm);
				}
				break;
			}
			case XCB_EXPOSE:
				if (((xcb_expose_event_t *)ev)->window == wm.bar_win) {
					draw_bar(&wm);
				}
				break;
			default:
				break;
			}
			free(ev);
		}

		struct pollfd pfd = { .fd = xfd, .events = POLLIN };
		int pr = poll(&pfd, 1, 5000);
		if (pr == 0) {
			char now_clock[16];
			format_utc_clock(now_clock, sizeof(now_clock));
			if (strcmp(now_clock, wm.last_clock) != 0) {
				draw_bar(&wm);
			}
		}
	}

	while (wm.clients) {
		struct x11_client *next = wm.clients->next;
		free(wm.clients);
		wm.clients = next;
	}
	if (wm.keysyms) xcb_key_symbols_free(wm.keysyms);
	xcb_free_gc(wm.conn, wm.bar_gc);
	xcb_destroy_window(wm.conn, wm.bar_win);
	xcb_disconnect(wm.conn);

	if (wm.font_bold) fcft_destroy(wm.font_bold);
	if (wm.font) fcft_destroy(wm.font);
	fcft_fini();
	return 0;
}
