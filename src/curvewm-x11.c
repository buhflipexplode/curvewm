/* SPDX-License-Identifier: 0BSD */
/*
 * curvewm-x11 - XCB/X11 window manager for Curve Linux (yserver / X11)
 * with frameless 2px/1px/0px borders, multi-format picture wallpapers,
 * _XROOTPMAP_ID / ESETROOT_PMAP_ID root pixmap publishing, RandR multi-monitor
 * layout + CRTC gamma brightness, and UNIX IPC parity with curvewm.
 *
 * Built on libxcb, xcb-randr, xcb-keysyms, pixman-1, fcft, libpng, and stb_image.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "app_tray.h"
#include "bar_render.h"
#include "ipc_proto.h"
#include "layout.h"
#include "mpris_dbus.h"
#include "notif_state.h"
#include "sys_telemetry.h"
#include "tray_menu.h"
#include "ui_draw.h"
#include "x11_cursor.h"
#include "xembed_tray.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xcb_keysyms.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define BORDER_ACTIVE_W     2
#define BORDER_INACTIVE_W   1
#define MIN_WIN_WIDTH       160
#define MIN_WIN_HEIGHT      100
#define HOTKEY_BIN          "/usr/bin/curve-hotkey"
#define HOTKEY_BIN_FALLBACK "/usr/lib/curvewm/curve-hotkey"
#define MAX_IPC_SUBS        16
#define MAX_TILED_CLIENTS   64

enum drag_mode {
	DRAG_NONE = 0,
	DRAG_MOVE,
	DRAG_RESIZE,
};

struct x11_client {
	struct x11_client *next; /* stable tile order list */
	uint64_t id;
	xcb_window_t win;
	int workspace;           /* 1..10 */
	int output_idx;          /* 0..output_count-1 */
	bool mapped;             /* currently mapped on screen */
	int ignore_unmap;

	int x, y;                /* outer slot x,y (reserved for 2px active border) */
	int w, h;                /* client content w,h */
	int saved_x, saved_y;
	int saved_w, saved_h;
	int saved_fs_x, saved_fs_y, saved_fs_w, saved_fs_h;
	bool saved_fs_max;
	bool saved_fs_floating;

	bool maximized;
	bool fullscreen;
	bool minimized;
	bool floating;

	char app_id[128];
	char title[256];
};

struct x11_wm {
	xcb_connection_t *conn;
	xcb_screen_t *screen;
	xcb_key_symbols_t *keysyms;
	xcb_window_t root;
	xcb_cursor_t cursor;
	xcb_gcontext_t bar_gc;
	xcb_pixmap_t bg_pixmap;
	uint16_t screen_w;
	uint16_t screen_h;
	uint8_t depth;
	bool has_randr;
	uint8_t randr_ev_base;

	/* Multi-monitor outputs & per-output 38px top bars */
	struct curve_output_info outputs[CURVE_MAX_OUTPUTS];
	xcb_window_t bar_wins[CURVE_MAX_OUTPUTS];
	struct curve_bar_hitboxes bar_hits[CURVE_MAX_OUTPUTS];
	bool bar_hidden_by_fs[CURVE_MAX_OUTPUTS];
	int output_count;
	int active_output;

	xcb_atom_t atom_wm_protocols;
	xcb_atom_t atom_wm_delete;
	xcb_atom_t atom_wm_name;
	xcb_atom_t atom_wm_class;
	xcb_atom_t atom_net_wm_name;
	xcb_atom_t atom_utf8_string;
	xcb_atom_t atom_net_active;
	xcb_atom_t atom_net_supported;
	xcb_atom_t atom_xrootpmap;
	xcb_atom_t atom_esetroot;

	struct x11_client *clients;
	struct x11_client *focused;
	uint64_t next_id;
	int cascade_idx;

	/* Workspaces, layout, theme, wallpaper, brightness */
	int current_ws;
	int ws_scroll;
	enum curve_layout_mode layout_mode;
	float master_ratio;
	enum curve_theme_id theme;
	int scrim_pct;
	int brightness_pct;
	char wallpaper_path[1024];
	bool no_bar;

	/* Drag move/resize */
	enum drag_mode drag;
	struct x11_client *drag_client;
	int drag_start_x, drag_start_y;
	int drag_win_x, drag_win_y;
	int drag_win_w, drag_win_h;

	/* Fonts & telemetry */
	struct curve_fonts fonts;
	struct curve_telemetry telemetry;
	char last_clock_key[32];

	/* Native MPRIS, SNI/AppIndicator/XEmbed tray, notifications, and tray menu */
	struct mpris *mpris;
	struct app_tray *app_tray;
	struct xembed_tray *xembed;
	struct notif_watch notif;

	struct tray_menu *active_menu;
	xcb_window_t menu_win;
	int menu_anchor_x, menu_anchor_y;
	int menu_x, menu_y, menu_w, menu_h;

	/* UNIX IPC server */
	int ipc_fd;
	char ipc_sock_path[256];
	int ipc_subs[MAX_IPC_SUBS];
	int ipc_sub_eagain[MAX_IPC_SUBS];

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
	if (!g_chld) return;
	g_chld = 0;
	while (waitpid(-1, NULL, WNOHANG) > 0) {
	}
}

static uint64_t monotonic_ms(void) {
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static const char *resolve_hotkey_bin(void) {
	if (access(HOTKEY_BIN, X_OK) == 0) return HOTKEY_BIN;
	return HOTKEY_BIN_FALLBACK;
}

static void spawn_command(const char *cmd) {
	if (!cmd || !*cmd) return;
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		pid_t grand = fork();
		if (grand == 0) {
			execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		_exit(grand < 0 ? 127 : 0);
	} else if (pid > 0) {
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
		}
	}
}

static void spawn_hotkey(const char *arg) {
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "%s %s", resolve_hotkey_bin(), arg);
	spawn_command(cmd);
}

static const char *resolve_x11_terminal(void) {
	const char *term = getenv("CURVEWM_X11_TERMINAL");
	if (term && *term) return term;
	term = getenv("TERMINAL");
	if (term && *term && strcmp(term, "foot") != 0 && strcmp(term, "footclient") != 0) {
		return term;
	}
	return "st";
}

static const char *resolve_x11_menu(void) {
	const char *menu = getenv("CURVEWM_X11_MENU");
	if (menu && *menu) return menu;
	menu = getenv("MENU");
	if (menu && *menu &&
			strcmp(menu, "fuzzel") != 0 && strcmp(menu, "wofi") != 0 &&
			strcmp(menu, "tofi") != 0 && strcmp(menu, "bemenu-wayland") != 0) {
		return menu;
	}
	return "dmenu_run";
}

static void spawn_palette(void) {
	if (access("/usr/bin/curve-palette", X_OK) == 0) {
		spawn_command("/usr/bin/curve-palette");
		return;
	}
	spawn_command(resolve_x11_menu());
}

static const char *resolve_shell_bin(void) {
	const char *env = getenv("CURVE_SHELL_BIN");
	if (env && *env && access(env, X_OK) == 0) {
		return env;
	}
	if (access("/usr/bin/curve-shell", X_OK) == 0) {
		return "/usr/bin/curve-shell";
	}
	return NULL;
}

static void spawn_shell_view(const char *flag) {
	const char *bin = resolve_shell_bin();
	if (bin) {
		char cmd[256];
		snprintf(cmd, sizeof(cmd), "%s %s", bin, flag);
		spawn_command(cmd);
		return;
	}
	if (strcmp(flag, "--app-menu") == 0) {
		spawn_palette();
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

static bool bar_is_visible_on(const struct x11_wm *wm, int out_idx) {
	if (wm->no_bar) return false;
	if (out_idx >= 0 && out_idx < wm->output_count && wm->bar_hidden_by_fs[out_idx]) {
		return false;
	}
	return true;
}

static int active_bar_height_on(const struct x11_wm *wm, int out_idx) {
	return bar_is_visible_on(wm, out_idx) ? CURVE_BAR_HEIGHT : 0;
}

/* Reserved outer margin for layout slots: 0px in fullscreen/tiled-gapless, 2px otherwise */
static int client_slot_margin(const struct x11_wm *wm, const struct x11_client *c) {
	if (!c || c->fullscreen) return 0;
	if (!c->floating && !c->maximized && wm->layout_mode == CURVE_LAYOUT_GAPLESS) {
		return 0;
	}
	return BORDER_ACTIVE_W;
}

/* Actual X11 border thickness: 2px active, 1px inactive, 0px in fullscreen/gapless */
static int client_drawn_border_w(const struct x11_wm *wm, const struct x11_client *c) {
	int margin = client_slot_margin(wm, c);
	if (margin == 0) return 0;
	return (wm->focused == c) ? BORDER_ACTIVE_W : BORDER_INACTIVE_W;
}

static bool client_is_visible(const struct x11_wm *wm, const struct x11_client *c) {
	return c && !c->minimized && c->workspace == wm->current_ws;
}

static int output_index_at(const struct x11_wm *wm, int rx, int ry) {
	for (int i = 0; i < wm->output_count; i++) {
		const struct curve_output_info *o = &wm->outputs[i];
		if (rx >= o->x && rx < o->x + o->w &&
				ry >= o->y && ry < o->y + o->h) {
			return i;
		}
	}
	return (wm->active_output >= 0 && wm->active_output < wm->output_count)
		? wm->active_output : 0;
}

static int find_bar_win_output(const struct x11_wm *wm, xcb_window_t win) {
	if (win == XCB_NONE) return -1;
	for (int i = 0; i < wm->output_count; i++) {
		if (wm->bar_wins[i] == win) return i;
	}
	return -1;
}

/* Forward declarations */
static void arrange_workspace(struct x11_wm *wm);
static void focus_client(struct x11_wm *wm, struct x11_client *c);
static void draw_bar(struct x11_wm *wm);
static void ipc_notify_subscribers(struct x11_wm *wm);
static void switch_workspace(struct x11_wm *wm, int ws);
static void move_focused_to_workspace(struct x11_wm *wm, int ws);
static void set_layout_mode(struct x11_wm *wm, enum curve_layout_mode mode);
static void toggle_maximize(struct x11_wm *wm, struct x11_client *c);
static void set_fullscreen(struct x11_wm *wm, struct x11_client *c, bool fs);
static void set_minimized(struct x11_wm *wm, struct x11_client *c, bool min);
static void setup_key_grabs(struct x11_wm *wm);

/* ---------- Pixel upload helper ---------- */

static void upload_argb_strips(xcb_connection_t *conn, xcb_drawable_t dst,
		xcb_gcontext_t gc, uint8_t depth, int w, int h, const uint32_t *pixels) {
	if (w <= 0 || h <= 0 || !pixels) return;
	size_t stride = (size_t)w * 4;
	int strip_h = 16;
	if (stride > 0 && (size_t)strip_h * stride > 65536) {
		strip_h = (int)(65536 / stride);
		if (strip_h < 1) strip_h = 1;
	}
	for (int y = 0; y < h; y += strip_h) {
		int rows = (y + strip_h > h) ? (h - y) : strip_h;
		xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, dst, gc,
			(uint16_t)w, (uint16_t)rows, 0, (int16_t)y, 0, depth,
			(uint32_t)((size_t)rows * stride),
			(const uint8_t *)(pixels + (size_t)y * (size_t)w));
	}
}

/* ---------- RandR Multi-Monitor Discovery & CRTC Gamma Brightness ---------- */

static void ensure_bar_windows(struct x11_wm *wm) {
	const struct curve_palette *pal = curve_palette_get(wm->theme);
	for (int i = 0; i < wm->output_count; i++) {
		const struct curve_output_info *o = &wm->outputs[i];
		if (wm->bar_wins[i] == XCB_NONE) {
			wm->bar_wins[i] = xcb_generate_id(wm->conn);
			uint32_t bar_vals[3] = {
				pal->bg_shell_x11 & 0x00ffffffu,
				1,
				XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS
			};
			xcb_create_window(wm->conn, wm->depth, wm->bar_wins[i], wm->root,
				(int16_t)o->x, (int16_t)o->y,
				(uint16_t)(o->w > 0 ? o->w : 640), CURVE_BAR_HEIGHT, 0,
				XCB_WINDOW_CLASS_INPUT_OUTPUT, wm->screen->root_visual,
				XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
				bar_vals);
			curve_x11_apply_window_cursor(wm->conn, wm->bar_wins[i], wm->cursor);
		} else {
			uint32_t vals[4] = {
				(uint32_t)(int32_t)o->x,
				(uint32_t)(int32_t)o->y,
				(uint32_t)(o->w > 0 ? o->w : 640),
				CURVE_BAR_HEIGHT
			};
			xcb_configure_window(wm->conn, wm->bar_wins[i],
				XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
				XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
		}
	}
	for (int i = wm->output_count; i < CURVE_MAX_OUTPUTS; i++) {
		if (wm->bar_wins[i] != XCB_NONE) {
			xcb_destroy_window(wm->conn, wm->bar_wins[i]);
			wm->bar_wins[i] = XCB_NONE;
			memset(&wm->bar_hits[i], 0, sizeof(wm->bar_hits[i]));
		}
	}
}

static void refresh_x11_outputs(struct x11_wm *wm) {
	xcb_get_geometry_cookie_t rck = xcb_get_geometry(wm->conn, wm->root);
	xcb_get_geometry_reply_t *rrep = xcb_get_geometry_reply(wm->conn, rck, NULL);
	if (rrep) {
		if (rrep->width > 0) wm->screen_w = rrep->width;
		if (rrep->height > 0) wm->screen_h = rrep->height;
		free(rrep);
	}

	int count = 0;
	if (wm->has_randr) {
		xcb_randr_get_screen_resources_current_cookie_t sck =
			xcb_randr_get_screen_resources_current(wm->conn, wm->root);
		xcb_randr_get_screen_resources_current_reply_t *srep =
			xcb_randr_get_screen_resources_current_reply(wm->conn, sck, NULL);
		if (srep) {
			int nout = xcb_randr_get_screen_resources_current_outputs_length(srep);
			xcb_randr_output_t *outs = xcb_randr_get_screen_resources_current_outputs(srep);
			for (int i = 0; i < nout && count < CURVE_MAX_OUTPUTS; i++) {
				xcb_randr_get_output_info_cookie_t ock =
					xcb_randr_get_output_info(wm->conn, outs[i], srep->config_timestamp);
				xcb_randr_get_output_info_reply_t *orep =
					xcb_randr_get_output_info_reply(wm->conn, ock, NULL);
				if (!orep) continue;
				if (orep->connection == XCB_RANDR_CONNECTION_CONNECTED &&
						orep->crtc != XCB_NONE) {
					xcb_randr_get_crtc_info_cookie_t cck =
						xcb_randr_get_crtc_info(wm->conn, orep->crtc, srep->config_timestamp);
					xcb_randr_get_crtc_info_reply_t *crep =
						xcb_randr_get_crtc_info_reply(wm->conn, cck, NULL);
					if (crep) {
						if (crep->width > 0 && crep->height > 0) {
							bool dup = false;
							for (int k = 0; k < count; k++) {
								if (wm->outputs[k].x == crep->x &&
										wm->outputs[k].y == crep->y &&
										wm->outputs[k].w == crep->width &&
										wm->outputs[k].h == crep->height) {
									dup = true;
									break;
								}
							}
							if (!dup) {
								struct curve_output_info *dst = &wm->outputs[count];
								memset(dst, 0, sizeof(*dst));
								int nlen = xcb_randr_get_output_info_name_length(orep);
								const uint8_t *nbuf = xcb_randr_get_output_info_name(orep);
								if (nlen > 0 && nbuf) {
									if (nlen >= (int)sizeof(dst->name)) {
										nlen = (int)sizeof(dst->name) - 1;
									}
									memcpy(dst->name, nbuf, (size_t)nlen);
									dst->name[nlen] = '\0';
								} else {
									snprintf(dst->name, sizeof(dst->name), "X11-%d", count);
								}
								dst->x = crep->x;
								dst->y = crep->y;
								dst->w = crep->width;
								dst->h = crep->height;
								count++;
							}
						}
						free(crep);
					}
				}
				free(orep);
			}
			free(srep);
		}
	}

	if (count == 0) {
		memset(&wm->outputs[0], 0, sizeof(wm->outputs[0]));
		snprintf(wm->outputs[0].name, sizeof(wm->outputs[0].name), "X11-0");
		wm->outputs[0].x = 0;
		wm->outputs[0].y = 0;
		wm->outputs[0].w = wm->screen_w > 0 ? wm->screen_w : 1024;
		wm->outputs[0].h = wm->screen_h > 0 ? wm->screen_h : 768;
		count = 1;
	}
	wm->output_count = count;
	if (wm->active_output < 0 || wm->active_output >= wm->output_count) {
		wm->active_output = 0;
	}
	for (int i = 0; i < wm->output_count; i++) {
		wm->outputs[i].focused = (i == wm->active_output) ? 1 : 0;
	}
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (c->output_idx < 0 || c->output_idx >= wm->output_count) {
			c->output_idx = wm->active_output;
		}
	}
	ensure_bar_windows(wm);
}

static void apply_x11_brightness(struct x11_wm *wm) {
	if (!wm->has_randr) return;
	int pct = wm->brightness_pct;
	if (pct < 5) pct = 5;
	if (pct > 100) pct = 100;

	xcb_randr_get_screen_resources_current_cookie_t sck =
		xcb_randr_get_screen_resources_current(wm->conn, wm->root);
	xcb_randr_get_screen_resources_current_reply_t *srep =
		xcb_randr_get_screen_resources_current_reply(wm->conn, sck, NULL);
	if (!srep) return;

	int ncrtc = xcb_randr_get_screen_resources_current_crtcs_length(srep);
	xcb_randr_crtc_t *crtcs = xcb_randr_get_screen_resources_current_crtcs(srep);
	for (int i = 0; i < ncrtc; i++) {
		xcb_randr_get_crtc_gamma_size_cookie_t gck =
			xcb_randr_get_crtc_gamma_size(wm->conn, crtcs[i]);
		xcb_randr_get_crtc_gamma_size_reply_t *grep =
			xcb_randr_get_crtc_gamma_size_reply(wm->conn, gck, NULL);
		if (!grep) continue;
		uint16_t sz = grep->size;
		free(grep);
		if (sz == 0 || sz > 4096) continue;

		uint16_t *r = malloc((size_t)sz * 3 * sizeof(uint16_t));
		if (!r) continue;
		uint16_t *g = r + sz;
		uint16_t *b = g + sz;
		uint32_t denom = (sz > 1) ? (uint32_t)(sz - 1) : 1u;
		for (uint16_t k = 0; k < sz; k++) {
			uint32_t base = ((uint32_t)k * 65535u) / denom;
			uint16_t val = (uint16_t)((base * (uint32_t)pct + 50u) / 100u);
			r[k] = val;
			g[k] = val;
			b[k] = val;
		}
		xcb_randr_set_crtc_gamma(wm->conn, crtcs[i], sz, r, g, b);
		free(r);
	}
	free(srep);
	xcb_flush(wm->conn);
}

/* ---------- Wallpaper Root Pixmap (_XROOTPMAP_ID & ESETROOT_PMAP_ID) ---------- */

static void update_wallpaper(struct x11_wm *wm) {
	int w = wm->screen_w;
	int h = wm->screen_h;
	if (w <= 0 || h <= 0) return;

	uint32_t *pixels = malloc((size_t)w * (size_t)h * 4);
	if (!pixels) return;

	const struct curve_palette *pal = curve_palette_get(wm->theme);
	ui_clear_premul(pixels, w, h, pal->bg_backdrop);

	const char *wp_path = wm->wallpaper_path[0] ? wm->wallpaper_path : CURVE_WALLPAPER_DEFAULT;
	if (wm->output_count <= 1) {
		ui_render_wallpaper(wp_path, w, h, wm->scrim_pct, wm->theme, pixels);
	} else {
		for (int m = 0; m < wm->output_count; m++) {
			const struct curve_output_info *o = &wm->outputs[m];
			if (o->w <= 0 || o->h <= 0) continue;
			uint32_t *sub = malloc((size_t)o->w * (size_t)o->h * 4);
			if (!sub) continue;
			ui_render_wallpaper(wp_path, o->w, o->h, wm->scrim_pct, wm->theme, sub);
			for (int row = 0; row < o->h; row++) {
				int dy = o->y + row;
				if (dy < 0 || dy >= h) continue;
				int sx0 = 0;
				int dx0 = o->x;
				int copy_w = o->w;
				if (dx0 < 0) {
					sx0 = -dx0;
					copy_w += dx0;
					dx0 = 0;
				}
				if (dx0 + copy_w > w) copy_w = w - dx0;
				if (copy_w > 0) {
					memcpy(pixels + (size_t)dy * (size_t)w + (size_t)dx0,
						sub + (size_t)row * (size_t)o->w + (size_t)sx0,
						(size_t)copy_w * 4);
				}
			}
			free(sub);
		}
	}

	xcb_pixmap_t old_pmap = wm->bg_pixmap;
	xcb_pixmap_t new_pmap = xcb_generate_id(wm->conn);
	xcb_create_pixmap(wm->conn, wm->depth, new_pmap, wm->root, (uint16_t)w, (uint16_t)h);
	upload_argb_strips(wm->conn, new_pmap, wm->bar_gc, wm->depth, w, h, pixels);
	free(pixels);

	wm->bg_pixmap = new_pmap;
	uint32_t pval[1] = { wm->bg_pixmap };
	xcb_change_window_attributes(wm->conn, wm->root, XCB_CW_BACK_PIXMAP, pval);
	if (wm->atom_xrootpmap != XCB_ATOM_NONE) {
		xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, wm->root,
			wm->atom_xrootpmap, XCB_ATOM_PIXMAP, 32, 1, &wm->bg_pixmap);
	}
	if (wm->atom_esetroot != XCB_ATOM_NONE) {
		xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, wm->root,
			wm->atom_esetroot, XCB_ATOM_PIXMAP, 32, 1, &wm->bg_pixmap);
	}
	xcb_clear_area(wm->conn, 0, wm->root, 0, 0, (uint16_t)w, (uint16_t)h);
	xcb_flush(wm->conn);

	if (old_pmap != XCB_NONE) {
		xcb_free_pixmap(wm->conn, old_pmap);
		xcb_flush(wm->conn);
	}
}

/* ---------- Post-Wake Cursor Reload ---------- */

static void reload_x11_cursor(struct x11_wm *wm) {
	if (!wm || !wm->conn) return;
	xcb_cursor_t fresh = curve_x11_load_left_ptr_cursor(wm->conn, wm->root);
	if (fresh != XCB_NONE) {
		if (wm->cursor != XCB_NONE) {
			xcb_free_cursor(wm->conn, wm->cursor);
		}
		wm->cursor = fresh;
	}
	if (wm->cursor != XCB_NONE) {
		curve_x11_apply_window_cursor(wm->conn, wm->root, wm->cursor);
		for (int i = 0; i < wm->output_count; i++) {
			if (wm->bar_wins[i] != XCB_NONE) {
				curve_x11_apply_window_cursor(wm->conn, wm->bar_wins[i], wm->cursor);
			}
		}
	}
	curve_x11_publish_cursor_resources(wm->conn, wm->root);
	xcb_flush(wm->conn);
}

/* ---------- Native Tray Context Menu Popup (X11) ---------- */

static void tray_badge_from_strings(const char *title, const char *id, char out[8]) {
	const char *src = (title && *title) ? title : ((id && *id) ? id : "?");
	for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
		if (isalnum(*p)) {
			out[0] = (char)toupper(*p);
			out[1] = '\0';
			return;
		}
	}
	out[0] = '?';
	out[1] = '\0';
}

static void close_tray_menu(struct x11_wm *wm) {
	if (!wm) return;
	if (wm->menu_win != XCB_NONE) {
		xcb_ungrab_pointer(wm->conn, XCB_CURRENT_TIME);
		xcb_ungrab_keyboard(wm->conn, XCB_CURRENT_TIME);
		xcb_destroy_window(wm->conn, wm->menu_win);
		wm->menu_win = XCB_NONE;
		xcb_flush(wm->conn);
	}
	if (wm->active_menu) {
		struct tray_menu *m = wm->active_menu;
		wm->active_menu = NULL;
		if (wm->app_tray) app_tray_menu_close(wm->app_tray, m);
	}
	wm->menu_w = 0;
	wm->menu_h = 0;
}

static void render_tray_menu(struct x11_wm *wm) {
	if (!wm || !wm->active_menu) return;
	int w = 0, h = 0;
	tray_menu_measure(wm->active_menu, &wm->fonts, &w, &h);
	if (w <= 0 || h <= 0) return;

	int out_idx = output_index_at(wm, wm->menu_anchor_x, wm->menu_anchor_y);
	const struct curve_output_info *o = &wm->outputs[out_idx];
	int x = wm->menu_anchor_x;
	int y = wm->menu_anchor_y;
	int min_y = o->y + CURVE_BAR_HEIGHT + 4;
	if (y < min_y) y = min_y;
	if (x + w > o->x + o->w - 8) x = o->x + o->w - 8 - w;
	if (x < o->x + 8) x = o->x + 8;
	if (y + h > o->y + o->h - 8) y = o->y + o->h - 8 - h;
	if (y < o->y + 4) y = o->y + 4;

	wm->menu_x = x;
	wm->menu_y = y;
	wm->menu_w = w;
	wm->menu_h = h;

	if (wm->menu_win == XCB_NONE) {
		wm->menu_win = xcb_generate_id(wm->conn);
		const struct curve_palette *pal = curve_palette_get(wm->theme);
		uint32_t vals[3] = {
			pal->bg_window & 0x00ffffffu,
			1,
			XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS |
			XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_LEAVE_WINDOW |
			XCB_EVENT_MASK_KEY_PRESS
		};
		xcb_create_window(wm->conn, wm->depth, wm->menu_win, wm->root,
			(int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, 0,
			XCB_WINDOW_CLASS_INPUT_OUTPUT, wm->screen->root_visual,
			XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, vals);
		curve_x11_apply_window_cursor(wm->conn, wm->menu_win, wm->cursor);
		xcb_map_window(wm->conn, wm->menu_win);
		uint32_t raise_val = XCB_STACK_MODE_ABOVE;
		xcb_configure_window(wm->conn, wm->menu_win, XCB_CONFIG_WINDOW_STACK_MODE, &raise_val);
		xcb_grab_pointer(wm->conn, 1, wm->menu_win,
			XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_POINTER_MOTION,
			XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
			XCB_NONE, wm->cursor, XCB_CURRENT_TIME);
		xcb_grab_keyboard(wm->conn, 1, wm->menu_win, XCB_CURRENT_TIME,
			XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
	} else {
		uint32_t cfg[5] = {
			(uint32_t)(int32_t)x, (uint32_t)(int32_t)y,
			(uint32_t)w, (uint32_t)h, XCB_STACK_MODE_ABOVE
		};
		xcb_configure_window(wm->conn, wm->menu_win,
			XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
			XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
			XCB_CONFIG_WINDOW_STACK_MODE, cfg);
	}

	uint32_t *pixels = calloc((size_t)w * (size_t)h, 4);
	if (pixels) {
		tray_menu_render(wm->active_menu, &wm->fonts, wm->theme, pixels, w, h);
		upload_argb_strips(wm->conn, wm->menu_win, wm->bar_gc, wm->depth, w, h, pixels);
		free(pixels);
	}
	xcb_flush(wm->conn);
}

static void on_tray_menu_open(void *data, struct tray_menu *menu, int x, int y) {
	struct x11_wm *wm = data;
	if (!wm || !menu) return;
	curve_shell_notify_hide();
	if (wm->menu_win != XCB_NONE) {
		xcb_ungrab_pointer(wm->conn, XCB_CURRENT_TIME);
		xcb_ungrab_keyboard(wm->conn, XCB_CURRENT_TIME);
		xcb_destroy_window(wm->conn, wm->menu_win);
		wm->menu_win = XCB_NONE;
	}
	wm->active_menu = menu;
	wm->menu_anchor_x = x;
	wm->menu_anchor_y = y;
	render_tray_menu(wm);
}

static void on_mpris_change(void *data) {
	struct x11_wm *wm = data;
	if (wm && wm->running) draw_bar(wm);
}

static void on_tray_change(void *data) {
	struct x11_wm *wm = data;
	if (wm && wm->running) draw_bar(wm);
}

static void on_xembed_change(void *data) {
	struct x11_wm *wm = data;
	if (wm && wm->running) draw_bar(wm);
}

/* ---------- Top Status Bar Rendering ---------- */

static uint32_t compute_ws_occupied(const struct x11_wm *wm) {
	uint32_t mask = 0;
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (c->workspace >= 1 && c->workspace <= CURVE_NUM_WORKSPACES) {
			mask |= (1u << (c->workspace - 1));
		}
	}
	return mask;
}

static void format_clock_key(char *buf, size_t len) {
	time_t now = time(NULL);
	struct tm lt;
	if (localtime_r(&now, &lt)) {
		snprintf(buf, len, "%04d%02d%02d%02d%02d",
			lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
	} else {
		snprintf(buf, len, "none");
	}
}

static void draw_bar(struct x11_wm *wm) {
	format_clock_key(wm->last_clock_key, sizeof(wm->last_clock_key));

	struct mpris_now_playing np;
	memset(&np, 0, sizeof(np));
	bool has_media = wm->mpris && mpris_get_now_playing(wm->mpris, &np);

	struct curve_tray_slot slots[CURVE_BAR_MAX_TRAY];
	int n_slots = 0;
	int n_sni = wm->app_tray ? app_tray_count(wm->app_tray) : 0;
	for (int i = 0; i < n_sni && n_slots < CURVE_BAR_MAX_TRAY; i++) {
		struct app_tray_item_view v;
		if (!app_tray_item(wm->app_tray, i, &v)) continue;
		struct curve_tray_slot *s = &slots[n_slots++];
		memset(s, 0, sizeof(*s));
		s->argb = v.icon;
		s->w = v.icon_w;
		s->h = v.icon_h;
		s->native = false;
		s->attention = (v.status == APP_TRAY_ATTENTION);
		tray_badge_from_strings(v.title, v.id, s->badge);
	}
	int n_xembed = wm->xembed ? xembed_tray_count(wm->xembed) : 0;
	for (int i = 0; i < n_xembed && n_slots < CURVE_BAR_MAX_TRAY; i++) {
		struct curve_tray_slot *s = &slots[n_slots++];
		memset(s, 0, sizeof(*s));
		s->native = true;
	}

	struct curve_bar_state st;
	memset(&st, 0, sizeof(st));
	st.is_wayland = false;
	st.theme = wm->theme;
	st.active_ws = wm->current_ws;
	st.ws_scroll = wm->ws_scroll;
	st.ws_occupied = compute_ws_occupied(wm);
	st.layout = wm->layout_mode;
	st.has_focused = (wm->focused != NULL && client_is_visible(wm, wm->focused));
	st.focused_app = st.has_focused ? wm->focused->app_id : NULL;
	st.focused_title = st.has_focused ? wm->focused->title : NULL;
	st.telemetry = &wm->telemetry.data;
	st.media_visible = has_media;
	st.media_artist = has_media ? np.artist : NULL;
	st.media_title = has_media ? np.title : NULL;
	st.notif_enabled = true;
	st.notif_unread = wm->notif.cur.unread;
	st.notif_dnd = wm->notif.cur.dnd;
	st.tray = slots;
	st.tray_count = n_slots;

	int xembed_out = -1;
	if (wm->active_output >= 0 && wm->active_output < wm->output_count &&
			wm->bar_wins[wm->active_output] != XCB_NONE &&
			bar_is_visible_on(wm, wm->active_output)) {
		xembed_out = wm->active_output;
	}
	for (int m = 0; m < wm->output_count; m++) {
		xcb_window_t bwin = wm->bar_wins[m];
		if (bwin == XCB_NONE) continue;
		if (!bar_is_visible_on(wm, m)) {
			xcb_unmap_window(wm->conn, bwin);
			memset(&wm->bar_hits[m], 0, sizeof(wm->bar_hits[m]));
			continue;
		}
		if (xembed_out < 0) xembed_out = m;
		xcb_map_window(wm->conn, bwin);
		int w = wm->outputs[m].w;
		int h = CURVE_BAR_HEIGHT;
		if (w <= 0) continue;

		uint32_t *pixels = calloc((size_t)w * (size_t)h, 4);
		if (!pixels) continue;
		bar_render(pixels, w, h, &wm->fonts, &st, &wm->bar_hits[m]);
		upload_argb_strips(wm->conn, bwin, wm->bar_gc, wm->depth, w, h, pixels);
		free(pixels);
	}
	if (wm->xembed && n_xembed > 0) {
		if (xembed_out >= 0) {
			xcb_window_t bwin = wm->bar_wins[xembed_out];
			const struct curve_bar_hitboxes *hb = &wm->bar_hits[xembed_out];
			for (int j = 0; j < n_xembed; j++) {
				int slot = n_sni + j;
				if (slot < hb->tray_slot_count && slot < CURVE_BAR_MAX_TRAY) {
					struct curve_rect r = hb->tray_slots[slot];
					int ix = r.x + (r.w - CURVE_TRAY_ICON) / 2;
					int iy = r.y + (r.h - CURVE_TRAY_ICON) / 2;
					xembed_tray_place(wm->xembed, j, bwin, ix, iy, CURVE_TRAY_ICON);
				}
			}
		} else {
			xembed_tray_hide_all(wm->xembed);
		}
	}
	xcb_flush(wm->conn);
}

/* ---------- Client Management (Frameless: 2px active / 1px inactive / 0px gapless) ---------- */

static struct x11_client *find_client_by_win(struct x11_wm *wm, xcb_window_t win) {
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (c->win == win) return c;
	}
	return NULL;
}

static void fetch_client_props(struct x11_wm *wm, struct x11_client *c) {
	/* Fetch title */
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
				break;
			}
			free(rep);
		}
	}

	/* Fetch WM_CLASS (instance\0class\0) */
	c->app_id[0] = '\0';
	if (wm->atom_wm_class != XCB_ATOM_NONE) {
		xcb_get_property_cookie_t ck = xcb_get_property(
			wm->conn, 0, c->win, wm->atom_wm_class, XCB_ATOM_STRING, 0, 64);
		xcb_get_property_reply_t *rep = xcb_get_property_reply(wm->conn, ck, NULL);
		if (rep) {
			int len = xcb_get_property_value_length(rep);
			if (len > 0) {
				const char *val = xcb_get_property_value(rep);
				int n = 0;
				while (n < len && val[n] != '\0' && n < (int)sizeof(c->app_id) - 1) {
					c->app_id[n] = val[n];
					n++;
				}
				c->app_id[n] = '\0';
				if (c->app_id[0] == '\0' && n + 1 < len) {
					snprintf(c->app_id, sizeof(c->app_id), "%.*s", len - n - 1, val + n + 1);
				}
			}
			free(rep);
		}
	}

	if (!c->title[0]) {
		snprintf(c->title, sizeof(c->title), "%s", c->app_id[0] ? c->app_id : "Window");
	}
	if (!c->app_id[0]) {
		snprintf(c->app_id, sizeof(c->app_id), "%s", c->title);
	}
}

static void configure_client_geom(struct x11_wm *wm, struct x11_client *c) {
	int margin = client_slot_margin(wm, c);
	int bw = client_drawn_border_w(wm, c);
	int inset = margin - bw;
	if (c->w < MIN_WIN_WIDTH) c->w = MIN_WIN_WIDTH;
	if (c->h < MIN_WIN_HEIGHT) c->h = MIN_WIN_HEIGHT;

	uint32_t vals[5] = {
		(uint32_t)(int32_t)(c->x + inset),
		(uint32_t)(int32_t)(c->y + inset),
		(uint32_t)c->w,
		(uint32_t)c->h,
		(uint32_t)bw
	};
	xcb_configure_window(wm->conn, c->win,
		XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
		XCB_CONFIG_WINDOW_BORDER_WIDTH, vals);
}

static void apply_client_border(struct x11_wm *wm, struct x11_client *c) {
	if (!c) return;
	const struct curve_palette *pal = curve_palette_get(wm->theme);
	uint32_t col = ((wm->focused == c) ? pal->border_active : pal->border_inactive) & 0x00ffffffu;
	xcb_change_window_attributes(wm->conn, c->win, XCB_CW_BORDER_PIXEL, &col);
	configure_client_geom(wm, c);
}

static void set_active_output_idx(struct x11_wm *wm, int idx) {
	if (idx < 0 || idx >= wm->output_count) return;
	wm->active_output = idx;
	for (int i = 0; i < wm->output_count; i++) {
		wm->outputs[i].focused = (i == idx) ? 1 : 0;
	}
}

static void arrange_workspace(struct x11_wm *wm) {
	for (int m = 0; m < wm->output_count; m++) {
		wm->bar_hidden_by_fs[m] = false;
	}
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (c->output_idx < 0 || c->output_idx >= wm->output_count) {
			c->output_idx = wm->active_output;
		}
		bool vis = client_is_visible(wm, c);
		if (vis && c->fullscreen) {
			wm->bar_hidden_by_fs[c->output_idx] = true;
		}
		if (vis && !c->mapped) {
			xcb_map_window(wm->conn, c->win);
			c->mapped = true;
		} else if (!vis && c->mapped) {
			c->ignore_unmap++;
			xcb_unmap_window(wm->conn, c->win);
			c->mapped = false;
		}
	}

	for (int m = 0; m < wm->output_count; m++) {
		const struct curve_output_info *out = &wm->outputs[m];
		int bar_h = active_bar_height_on(wm, m);
		struct x11_client *tiled[MAX_TILED_CLIENTS];
		int ntiled = 0;

		for (struct x11_client *c = wm->clients; c; c = c->next) {
			if (!client_is_visible(wm, c) || c->output_idx != m) continue;
			if (c->fullscreen) {
				c->x = out->x;
				c->y = out->y;
				c->w = out->w;
				c->h = out->h;
				apply_client_border(wm, c);
				uint32_t stack[1] = { XCB_STACK_MODE_ABOVE };
				xcb_configure_window(wm->conn, c->win, XCB_CONFIG_WINDOW_STACK_MODE, stack);
				continue;
			}
			if (c->maximized) {
				int margin = client_slot_margin(wm, c);
				c->x = out->x;
				c->y = out->y + bar_h;
				c->w = out->w - 2 * margin;
				c->h = out->h - bar_h - 2 * margin;
				apply_client_border(wm, c);
				continue;
			}
			if (!c->floating && wm->layout_mode != CURVE_LAYOUT_FLOATING) {
				if (ntiled < MAX_TILED_CLIENTS) tiled[ntiled++] = c;
			} else {
				if (c->y < out->y + bar_h) c->y = out->y + bar_h;
				apply_client_border(wm, c);
			}
		}

		if (ntiled > 0 && wm->layout_mode != CURVE_LAYOUT_FLOATING) {
			struct curve_rect usable = {
				out->x, out->y + bar_h, out->w,
				out->h > bar_h ? out->h - bar_h : out->h
			};
			struct curve_rect rects[MAX_TILED_CLIENTS];
			if (curve_layout_compute(wm->layout_mode, usable, ntiled,
					wm->master_ratio, rects)) {
				for (int i = 0; i < ntiled; i++) {
					struct x11_client *tc = tiled[i];
					int margin = client_slot_margin(wm, tc);
					tc->x = rects[i].x;
					tc->y = rects[i].y;
					tc->w = rects[i].w - 2 * margin;
					tc->h = rects[i].h - 2 * margin;
					apply_client_border(wm, tc);
				}
			}
		}

		if (bar_is_visible_on(wm, m) && wm->bar_wins[m] != XCB_NONE) {
			uint32_t bar_stack[1] = { XCB_STACK_MODE_ABOVE };
			xcb_configure_window(wm->conn, wm->bar_wins[m],
				XCB_CONFIG_WINDOW_STACK_MODE, bar_stack);
		}
	}

	draw_bar(wm);
	ipc_notify_subscribers(wm);
}

static void focus_client(struct x11_wm *wm, struct x11_client *c) {
	if (c && !client_is_visible(wm, c)) c = NULL;
	struct x11_client *prev = wm->focused;
	wm->focused = c;
	if (prev && prev != c) {
		apply_client_border(wm, prev);
	}
	if (c) {
		set_active_output_idx(wm, c->output_idx);
		apply_client_border(wm, c);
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
	for (int m = 0; m < wm->output_count; m++) {
		if (bar_is_visible_on(wm, m) && wm->bar_wins[m] != XCB_NONE) {
			uint32_t bar_stack[1] = { XCB_STACK_MODE_ABOVE };
			xcb_configure_window(wm->conn, wm->bar_wins[m],
				XCB_CONFIG_WINDOW_STACK_MODE, bar_stack);
		}
	}
	draw_bar(wm);
	ipc_notify_subscribers(wm);
}

static void focus_first_visible(struct x11_wm *wm) {
	/* Prefer a visible client on active_output first */
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (client_is_visible(wm, c) && c->output_idx == wm->active_output) {
			focus_client(wm, c);
			return;
		}
	}
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (client_is_visible(wm, c)) {
			focus_client(wm, c);
			return;
		}
	}
	focus_client(wm, NULL);
}

static void focus_cycle(struct x11_wm *wm, int dir) {
	struct x11_client *vis[MAX_TILED_CLIENTS];
	int n = 0, cur = -1;
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		if (!client_is_visible(wm, c)) continue;
		if (c == wm->focused) cur = n;
		if (n < MAX_TILED_CLIENTS) vis[n++] = c;
	}
	if (n == 0) return;
	if (n == 1) { focus_client(wm, vis[0]); return; }
	int next = (cur < 0) ? 0 : ((cur + dir + n) % n);
	focus_client(wm, vis[next]);
}

static void focus_output_cycle(struct x11_wm *wm, int dir, bool move_win) {
	if (wm->output_count <= 1) return;
	int next = (wm->active_output + dir + wm->output_count) % wm->output_count;
	if (move_win && wm->focused) {
		wm->focused->output_idx = next;
		set_active_output_idx(wm, next);
		arrange_workspace(wm);
		focus_client(wm, wm->focused);
		return;
	}
	set_active_output_idx(wm, next);
	focus_first_visible(wm);
}

static void promote_focused_to_master(struct x11_wm *wm) {
	if (!wm->focused || wm->clients == wm->focused) return;
	struct x11_client **pp = &wm->clients;
	while (*pp) {
		if (*pp == wm->focused) {
			*pp = wm->focused->next;
			wm->focused->next = wm->clients;
			wm->clients = wm->focused;
			wm->focused->floating = false;
			arrange_workspace(wm);
			return;
		}
		pp = &(*pp)->next;
	}
}

static void switch_workspace(struct x11_wm *wm, int ws) {
	if (ws < 1) ws = 1;
	if (ws > CURVE_NUM_WORKSPACES) ws = CURVE_NUM_WORKSPACES;
	curve_shell_notify_hide();
	if (ws == wm->current_ws) return;
	wm->current_ws = ws;
	if (ws < wm->ws_scroll) wm->ws_scroll = ws;
	if (ws > wm->ws_scroll + 4) wm->ws_scroll = ws - 4;
	if (wm->ws_scroll < 1) wm->ws_scroll = 1;
	if (wm->ws_scroll > 6) wm->ws_scroll = 6;
	arrange_workspace(wm);
	focus_first_visible(wm);
}

static void move_focused_to_workspace(struct x11_wm *wm, int ws) {
	if (ws < 1) ws = 1;
	if (ws > CURVE_NUM_WORKSPACES) ws = CURVE_NUM_WORKSPACES;
	curve_shell_notify_hide();
	if (!wm->focused || wm->focused->workspace == ws) return;
	wm->focused->workspace = ws;
	wm->focused = NULL;
	arrange_workspace(wm);
	focus_first_visible(wm);
}

static void set_layout_mode(struct x11_wm *wm, enum curve_layout_mode mode) {
	wm->layout_mode = mode;
	if (mode != CURVE_LAYOUT_FLOATING) {
		for (struct x11_client *c = wm->clients; c; c = c->next) {
			if (client_is_visible(wm, c)) c->floating = false;
		}
	}
	arrange_workspace(wm);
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
	if (c->fullscreen) set_fullscreen(wm, c, false);
	if (!c->maximized) {
		c->saved_x = c->x; c->saved_y = c->y;
		c->saved_w = c->w; c->saved_h = c->h;
		c->maximized = true;
	} else {
		const struct curve_output_info *out = &wm->outputs[c->output_idx];
		int min_y = out->y + active_bar_height_on(wm, c->output_idx);
		c->maximized = false;
		c->x = c->saved_x;
		c->y = c->saved_y < min_y ? min_y : c->saved_y;
		c->w = c->saved_w > 0 ? c->saved_w : 720;
		c->h = c->saved_h > 0 ? c->saved_h : 440;
	}
	arrange_workspace(wm);
}

static void set_fullscreen(struct x11_wm *wm, struct x11_client *c, bool fs) {
	if (!c || c->fullscreen == fs) return;
	if (fs) {
		c->saved_fs_x = c->x; c->saved_fs_y = c->y;
		c->saved_fs_w = c->w; c->saved_fs_h = c->h;
		c->saved_fs_max = c->maximized;
		c->saved_fs_floating = c->floating;
		c->fullscreen = true;
		c->maximized = false;
	} else {
		c->fullscreen = false;
		c->maximized = c->saved_fs_max;
		c->floating = c->saved_fs_floating;
		c->x = c->saved_fs_x;
		c->y = c->saved_fs_y;
		c->w = c->saved_fs_w > 0 ? c->saved_fs_w : 720;
		c->h = c->saved_fs_h > 0 ? c->saved_fs_h : 440;
	}
	arrange_workspace(wm);
}

static void set_minimized(struct x11_wm *wm, struct x11_client *c, bool min) {
	if (!c || c->minimized == min) return;
	c->minimized = min;
	if (min && wm->focused == c) wm->focused = NULL;
	arrange_workspace(wm);
	if (min) focus_first_visible(wm);
	else if (c->workspace == wm->current_ws) focus_client(wm, c);
}

static void manage_window(struct x11_wm *wm, xcb_window_t win) {
	if (win == wm->menu_win || find_bar_win_output(wm, win) >= 0 || find_client_by_win(wm, win)) return;
	if (wm->xembed && xembed_tray_owns_window(wm->xembed, win)) return;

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
	c->id = ++wm->next_id;
	c->win = win;
	c->workspace = wm->current_ws;
	c->output_idx = wm->active_output;

	fetch_client_props(wm, c);

	const struct curve_output_info *out = &wm->outputs[c->output_idx];
	xcb_get_geometry_cookie_t gc = xcb_get_geometry(wm->conn, win);
	xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(wm->conn, gc, NULL);
	int win_w = 800, win_h = 500;
	if (gr) {
		if (gr->width >= MIN_WIN_WIDTH) win_w = gr->width;
		if (gr->height >= MIN_WIN_HEIGHT) win_h = gr->height;
		free(gr);
	}
	int bar_h = active_bar_height_on(wm, c->output_idx);
	if (win_w > out->w - 64) win_w = out->w - 64;
	if (win_h > out->h - bar_h - 64) win_h = out->h - bar_h - 64;
	if (win_w < MIN_WIN_WIDTH) win_w = MIN_WIN_WIDTH;
	if (win_h < MIN_WIN_HEIGHT) win_h = MIN_WIN_HEIGHT;

	int step = (wm->cascade_idx++ % 6) * 28;
	int x = out->x + (out->w - win_w) / 2 + step - 40;
	int y = out->y + bar_h + 24 + step;
	if (x < out->x + 16) x = out->x + 16;
	if (y < out->y + bar_h + 8) y = out->y + bar_h + 8;

	c->x = x; c->y = y;
	c->w = win_w; c->h = win_h;

	uint32_t evmask[1] = { XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_ENTER_WINDOW };
	xcb_change_window_attributes(wm->conn, win, XCB_CW_EVENT_MASK, evmask);

	xcb_grab_button(wm->conn, 0, win, XCB_EVENT_MASK_BUTTON_PRESS,
		XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_1, XCB_MOD_MASK_ANY);
	xcb_grab_button(wm->conn, 0, win, XCB_EVENT_MASK_BUTTON_PRESS,
		XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_2, XCB_MOD_MASK_ANY);
	xcb_grab_button(wm->conn, 0, win, XCB_EVENT_MASK_BUTTON_PRESS,
		XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_3, XCB_MOD_MASK_ANY);
	xcb_grab_button(wm->conn, 0, win,
		XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
		XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_1, XCB_MOD_MASK_1);
	xcb_grab_button(wm->conn, 0, win,
		XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
		XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
		XCB_BUTTON_INDEX_3, XCB_MOD_MASK_1);

	/* Append to tail of wm->clients so master slot stays stable */
	struct x11_client **tail = &wm->clients;
	while (*tail) tail = &(*tail)->next;
	*tail = c;

	c->mapped = false;
	arrange_workspace(wm);
	focus_client(wm, c);
}

static void unmanage_window(struct x11_wm *wm, xcb_window_t win, bool is_unmap) {
	struct x11_client **pp = &wm->clients;
	while (*pp) {
		struct x11_client *c = *pp;
		if (c->win == win) {
			if (is_unmap && c->ignore_unmap > 0) {
				c->ignore_unmap--;
				return;
			}
			*pp = c->next;
			if (wm->drag_client == c) {
				wm->drag = DRAG_NONE;
				wm->drag_client = NULL;
			}
			bool was_focused = (wm->focused == c);
			free(c);
			if (was_focused) wm->focused = NULL;
			arrange_workspace(wm);
			if (was_focused) focus_first_visible(wm);
			return;
		}
		pp = &(*pp)->next;
	}
}

/* ---------- UNIX IPC Server ($XDG_RUNTIME_DIR/curvewm-x11.sock) ---------- */

static void build_status_snapshot(struct x11_wm *wm,
		struct curve_status_snapshot *st,
		const char *apps_ptrs[64], char apps_buf[64][64]) {
	memset(st, 0, sizeof(*st));
	st->backend = "x11";
	st->ws = wm->current_ws;
	st->ws_occupied = compute_ws_occupied(wm);
	st->layout = curve_layout_name(wm->layout_mode);
	st->theme = (wm->theme == CURVE_THEME_LIGHT) ? "light" : "dark";
	st->scrim = wm->scrim_pct;
	st->brightness = wm->brightness_pct;
	st->wallpaper = wm->wallpaper_path;
	st->bar_height = CURVE_BAR_HEIGHT;
	st->bar_visible = bar_is_visible_on(wm, wm->active_output) ? 1 : 0;

	st->outputs = wm->outputs;
	st->output_count = wm->output_count;
	const struct curve_output_info *act = &wm->outputs[wm->active_output];
	st->active_output = act->name;
	st->active_output_x = act->x;
	st->active_output_y = act->y;
	st->active_output_w = act->w;
	st->active_output_h = act->h;

	if (wm->focused && client_is_visible(wm, wm->focused)) {
		st->focused_id = wm->focused->id;
		st->focused_app = wm->focused->app_id[0] ? wm->focused->app_id : wm->focused->title;
		st->focused_title = wm->focused->title;
		st->focused_maximized = wm->focused->maximized ? 1 : 0;
		st->focused_fullscreen = wm->focused->fullscreen ? 1 : 0;
		st->focused_floating = (wm->focused->floating || wm->layout_mode == CURVE_LAYOUT_FLOATING) ? 1 : 0;
		st->focused_minimized = wm->focused->minimized ? 1 : 0;
	} else {
		st->focused_app = "Desktop";
		st->focused_title = "";
	}

	int count = 0, napps = 0;
	for (struct x11_client *c = wm->clients; c; c = c->next) {
		count++;
		const char *aid = c->app_id[0] ? c->app_id : c->title;
		if (aid && *aid && napps < 64) {
			bool dup = false;
			for (int i = 0; i < napps; i++) {
				if (strcmp(apps_buf[i], aid) == 0) { dup = true; break; }
			}
			if (!dup) {
				snprintf(apps_buf[napps], 64, "%s", aid);
				apps_ptrs[napps] = apps_buf[napps];
				napps++;
			}
		}
	}
	st->window_count = count;
	st->apps_running = apps_ptrs;
	st->apps_count = napps;
}

static void ipc_notify_subscribers(struct x11_wm *wm) {
	bool any = false;
	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		if (wm->ipc_subs[i] >= 0) { any = true; break; }
	}
	if (!any) return;

	struct curve_status_snapshot st;
	const char *apps_ptrs[64];
	char apps_buf[64][64];
	build_status_snapshot(wm, &st, apps_ptrs, apps_buf);

	char json[8192];
	int len = curve_format_status_json(json, sizeof(json), &st);
	if (len <= 0) return;

	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		int fd = wm->ipc_subs[i];
		if (fd < 0) continue;
		ssize_t n = send(fd, json, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n == (ssize_t)len) {
			wm->ipc_sub_eagain[i] = 0;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (++wm->ipc_sub_eagain[i] >= 8) {
				close(fd);
				wm->ipc_subs[i] = -1;
				wm->ipc_sub_eagain[i] = 0;
			}
		} else {
			close(fd);
			wm->ipc_subs[i] = -1;
			wm->ipc_sub_eagain[i] = 0;
		}
	}
}

static void ipc_send_str(int fd, const char *s) {
	if (!s || !*s) return;
	(void)curve_ipc_send_nonblock(fd, s, strlen(s), 25);
}

static int parse_ws_arg(int cur, const char *arg) {
	if (!arg || !*arg) return -1;
	if (strcmp(arg, "next") == 0) return (cur % CURVE_NUM_WORKSPACES) + 1;
	if (strcmp(arg, "prev") == 0) return ((cur + CURVE_NUM_WORKSPACES - 2) % CURVE_NUM_WORKSPACES) + 1;
	int v = atoi(arg);
	return (v >= 1 && v <= CURVE_NUM_WORKSPACES) ? v : -1;
}

static int parse_brightness_arg(int cur, const char *arg) {
	if (!arg || !*arg) return cur;
	int v = cur;
	if (arg[0] == '+' || arg[0] == '-') {
		v = cur + atoi(arg);
	} else {
		v = atoi(arg);
	}
	if (v < 5) v = 5;
	if (v > 100) v = 100;
	return v;
}

static void ipc_handle_client(struct x11_wm *wm, int cfd) {
	struct pollfd pfd = { .fd = cfd, .events = POLLIN };
	if (poll(&pfd, 1, 25) <= 0) {
		close(cfd);
		return;
	}
	char line[2048];
	ssize_t n = read(cfd, line, sizeof(line) - 1);
	if (n <= 0) {
		close(cfd);
		return;
	}
	line[n] = '\0';
	char *nl = strpbrk(line, "\r\n");
	if (nl) *nl = '\0';

	/* Preserve full argument for wallpaper <path> when path contains spaces */
	char *raw = line;
	while (*raw && isspace((unsigned char)*raw)) raw++;
	if (strncmp(raw, "wallpaper", 9) == 0 && isspace((unsigned char)raw[9])) {
		const char *arg = raw + 9;
		while (*arg && isspace((unsigned char)*arg)) arg++;
		char resolved[1024];
		if (!ui_expand_wallpaper_path(arg, resolved, sizeof(resolved))) {
			ipc_send_str(cfd, "ERR invalid_wallpaper\n");
			close(cfd);
			return;
		}
		snprintf(wm->wallpaper_path, sizeof(wm->wallpaper_path), "%s", resolved);
		ui_save_wallpaper_config(wm->wallpaper_path);
		update_wallpaper(wm);
		ipc_notify_subscribers(wm);
		ipc_send_str(cfd, "OK\n");
		close(cfd);
		return;
	}

	char *tok[4] = { NULL, NULL, NULL, NULL };
	int ntok = 0;
	char *p = line;
	while (*p && ntok < 4) {
		while (*p && isspace((unsigned char)*p)) p++;
		if (!*p) break;
		tok[ntok++] = p;
		while (*p && !isspace((unsigned char)*p)) p++;
		if (*p) *p++ = '\0';
	}
	if (ntok == 0) {
		ipc_send_str(cfd, "ERR empty\n");
		close(cfd);
		return;
	}

	if (strcmp(tok[0], "cursor-pos") == 0) {
		int cx = 0, cy = 0;
		int ox = 0, oy = 0, ow = wm->screen_w, oh = wm->screen_h;
		xcb_query_pointer_reply_t *qr = xcb_query_pointer_reply(
			wm->conn, xcb_query_pointer(wm->conn, wm->root), NULL);
		if (qr) {
			cx = qr->root_x;
			cy = qr->root_y;
			free(qr);
		}
		int oi = output_index_at(wm, cx, cy);
		if (oi >= 0 && oi < wm->output_count &&
		    wm->outputs[oi].w > 0 && wm->outputs[oi].h > 0) {
			ox = wm->outputs[oi].x;
			oy = wm->outputs[oi].y;
			ow = wm->outputs[oi].w;
			oh = wm->outputs[oi].h;
		}
		char out_buf[128];
		snprintf(out_buf, sizeof(out_buf), "OK x=%d y=%d ox=%d oy=%d ow=%d oh=%d\n",
			cx, cy, ox, oy, ow, oh);
		ipc_send_str(cfd, out_buf);
		close(cfd);
		return;
	}

	if (strcmp(tok[0], "list-windows") == 0) {
		char out[16384];
		size_t off = 0;
		for (struct x11_client *c = wm->clients; c; c = c->next) {
			struct curve_window_info wi;
			memset(&wi, 0, sizeof(wi));
			wi.id = c->id;
			wi.ws = c->workspace;
			wi.focused = (wm->focused == c) ? 1 : 0;
			wi.minimized = c->minimized ? 1 : 0;
			wi.maximized = c->maximized ? 1 : 0;
			wi.fullscreen = c->fullscreen ? 1 : 0;
			wi.floating = c->floating ? 1 : 0;
			wi.x = c->x;
			wi.y = c->y;
			wi.w = c->w;
			wi.h = c->h;
			wi.app_id = c->app_id;
			wi.title = c->title;
			char wline[512];
			int wn = curve_format_window_line(wline, sizeof(wline), &wi);
			if (wn > 0 && off + (size_t)wn + 8 < sizeof(out)) {
				memcpy(out + off, wline, (size_t)wn);
				off += (size_t)wn;
			}
		}
		memcpy(out + off, "END\n", 5);
		ipc_send_str(cfd, out);
		close(cfd);
		return;
	}

	if (strcmp(tok[0], "status") == 0) {
		struct curve_status_snapshot st;
		const char *apps_ptrs[64];
		char apps_buf[64][64];
		build_status_snapshot(wm, &st, apps_ptrs, apps_buf);
		char out[8192];
		if (ntok >= 2 && (strcmp(tok[1], "json") == 0 || strcmp(tok[1], "--json") == 0)) {
			curve_format_status_json(out, sizeof(out), &st);
		} else {
			curve_format_status_kv(out, sizeof(out), &st);
		}
		ipc_send_str(cfd, out);
		close(cfd);
		return;
	}

	if (strcmp(tok[0], "subscribe") == 0) {
		int slot = -1;
		for (int i = 0; i < MAX_IPC_SUBS; i++) {
			if (wm->ipc_subs[i] < 0) { slot = i; break; }
		}
		if (slot < 0) {
			ipc_send_str(cfd, "ERR too_many_subscribers\n");
			close(cfd);
			return;
		}
		int flags = fcntl(cfd, F_GETFL, 0);
		if (flags >= 0) fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
		struct curve_status_snapshot st;
		const char *apps_ptrs[64];
		char apps_buf[64][64];
		build_status_snapshot(wm, &st, apps_ptrs, apps_buf);
		char json[8192];
		int jlen = curve_format_status_json(json, sizeof(json), &st);
		if (jlen <= 0 || !curve_ipc_send_nonblock(cfd, json, (size_t)jlen, 25)) {
			close(cfd);
			return;
		}
		wm->ipc_subs[slot] = cfd;
		wm->ipc_sub_eagain[slot] = 0;
		return;
	}

	if (strcmp(tok[0], "ws") == 0 && ntok >= 2) {
		int ws = parse_ws_arg(wm->current_ws, tok[1]);
		if (ws < 1) ipc_send_str(cfd, "ERR invalid_ws\n");
		else { switch_workspace(wm, ws); ipc_send_str(cfd, "OK\n"); }
	} else if (strcmp(tok[0], "move-ws") == 0 && ntok >= 2) {
		int ws = parse_ws_arg(wm->current_ws, tok[1]);
		if (ws < 1) ipc_send_str(cfd, "ERR invalid_ws\n");
		else { move_focused_to_workspace(wm, ws); ipc_send_str(cfd, "OK\n"); }
	} else if (strcmp(tok[0], "layout") == 0 && ntok >= 2) {
		enum curve_layout_mode m;
		if (strcmp(tok[1], "cycle") == 0) {
			set_layout_mode(wm, curve_layout_next(wm->layout_mode));
			ipc_send_str(cfd, "OK\n");
		} else if (curve_layout_parse(tok[1], &m)) {
			set_layout_mode(wm, m);
			ipc_send_str(cfd, "OK\n");
		} else {
			ipc_send_str(cfd, "ERR invalid_layout\n");
		}
	} else if (strcmp(tok[0], "focus") == 0 && ntok >= 2) {
		if (strcmp(tok[1], "next") == 0) { focus_cycle(wm, +1); ipc_send_str(cfd, "OK\n"); }
		else if (strcmp(tok[1], "prev") == 0) { focus_cycle(wm, -1); ipc_send_str(cfd, "OK\n"); }
		else if (strcmp(tok[1], "master") == 0) { promote_focused_to_master(wm); ipc_send_str(cfd, "OK\n"); }
		else if (strcmp(tok[1], "id") == 0 && ntok >= 3) {
			uint64_t want = strtoull(tok[2], NULL, 0);
			struct x11_client *found = NULL;
			for (struct x11_client *c = wm->clients; c; c = c->next) {
				if (c->id == want) { found = c; break; }
			}
			if (found) {
				if (found->minimized) set_minimized(wm, found, false);
				if (found->workspace != wm->current_ws) switch_workspace(wm, found->workspace);
				else arrange_workspace(wm);
				focus_client(wm, found);
				ipc_send_str(cfd, "OK\n");
			} else ipc_send_str(cfd, "ERR not_found\n");
		} else if (strcmp(tok[1], "app") == 0 && ntok >= 3) {
			struct x11_client *found = NULL;
			for (struct x11_client *c = wm->clients; c; c = c->next) {
				if (strcasecmp(c->app_id, tok[2]) == 0 || strcasecmp(c->title, tok[2]) == 0) {
					found = c; break;
				}
			}
			if (found) {
				if (found->minimized) set_minimized(wm, found, false);
				if (found->workspace != wm->current_ws) switch_workspace(wm, found->workspace);
				else arrange_workspace(wm);
				focus_client(wm, found);
				ipc_send_str(cfd, "OK\n");
			} else ipc_send_str(cfd, "ERR not_found\n");
		} else ipc_send_str(cfd, "ERR invalid_focus\n");
	} else if (strcmp(tok[0], "focus-window") == 0 && ntok >= 2) {
		uint64_t want = strtoull(tok[1], NULL, 0);
		struct x11_client *found = NULL;
		for (struct x11_client *c = wm->clients; c; c = c->next) {
			if (c->id == want) { found = c; break; }
		}
		if (found) {
			if (found->minimized) set_minimized(wm, found, false);
			if (found->workspace != wm->current_ws) switch_workspace(wm, found->workspace);
			else arrange_workspace(wm);
			focus_client(wm, found);
			ipc_send_str(cfd, "OK\n");
		} else ipc_send_str(cfd, "ERR not_found\n");
	} else if (strcmp(tok[0], "minimize-window") == 0 && ntok >= 2) {
		uint64_t want = strtoull(tok[1], NULL, 0);
		struct x11_client *found = NULL;
		for (struct x11_client *c = wm->clients; c; c = c->next) {
			if (c->id == want) { found = c; break; }
		}
		if (found) {
			bool want_min = !found->minimized;
			if (ntok >= 3 && strcmp(tok[2], "on") == 0) want_min = true;
			else if (ntok >= 3 && strcmp(tok[2], "off") == 0) want_min = false;
			set_minimized(wm, found, want_min);
			ipc_notify_subscribers(wm);
			ipc_send_str(cfd, "OK\n");
		} else ipc_send_str(cfd, "ERR not_found\n");
	} else if (strcmp(tok[0], "close-window") == 0 && ntok >= 2) {
		uint64_t want = strtoull(tok[1], NULL, 0);
		struct x11_client *found = NULL;
		for (struct x11_client *c = wm->clients; c; c = c->next) {
			if (c->id == want) { found = c; break; }
		}
		if (found) {
			close_client(wm, found);
			ipc_send_str(cfd, "OK\n");
		} else ipc_send_str(cfd, "ERR not_found\n");
	} else if (strcmp(tok[0], "maximize") == 0) {
		if (wm->focused) {
			bool want = !wm->focused->maximized;
			if (ntok >= 2 && strcmp(tok[1], "on") == 0) want = true;
			else if (ntok >= 2 && strcmp(tok[1], "off") == 0) want = false;
			if (want != wm->focused->maximized) toggle_maximize(wm, wm->focused);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "minimize") == 0) {
		if (ntok >= 2 && strcmp(tok[1], "off") == 0) {
			for (struct x11_client *c = wm->clients; c; c = c->next) {
				if (c->minimized && c->workspace == wm->current_ws) {
					set_minimized(wm, c, false);
					break;
				}
			}
		} else if (wm->focused) {
			set_minimized(wm, wm->focused, true);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "fullscreen") == 0) {
		if (wm->focused) {
			bool want = !wm->focused->fullscreen;
			if (ntok >= 2 && strcmp(tok[1], "on") == 0) want = true;
			else if (ntok >= 2 && strcmp(tok[1], "off") == 0) want = false;
			set_fullscreen(wm, wm->focused, want);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "close") == 0) {
		if (wm->focused) close_client(wm, wm->focused);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "float-resize") == 0) {
		if (wm->focused) {
			if (wm->focused->maximized) toggle_maximize(wm, wm->focused);
			if (wm->focused->fullscreen) set_fullscreen(wm, wm->focused, false);
			wm->focused->floating = !wm->focused->floating;
			arrange_workspace(wm);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "brightness") == 0 && ntok >= 2) {
		wm->brightness_pct = parse_brightness_arg(wm->brightness_pct, tok[1]);
		apply_x11_brightness(wm);
		ipc_notify_subscribers(wm);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "wake-outputs") == 0) {
		refresh_x11_outputs(wm);
		if (wm->keysyms) xcb_key_symbols_free(wm->keysyms);
		wm->keysyms = xcb_key_symbols_alloc(wm->conn);
		setup_key_grabs(wm);
		reload_x11_cursor(wm);
		apply_x11_brightness(wm);
		update_wallpaper(wm);
		arrange_workspace(wm);
		draw_bar(wm);
		if (wm->focused && client_is_visible(wm, wm->focused)) {
			focus_client(wm, wm->focused);
		} else {
			focus_first_visible(wm);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "notif-changed") == 0) {
		if (notif_watch_refresh(&wm->notif)) {
			draw_bar(wm);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "bar-info") == 0) {
		struct mpris_now_playing np;
		memset(&np, 0, sizeof(np));
		bool has_media = wm->mpris && mpris_get_now_playing(wm->mpris, &np);
		int n_sni = wm->app_tray ? app_tray_count(wm->app_tray) : 0;
		int n_xembed = wm->xembed ? xembed_tray_count(wm->xembed) : 0;
		int ao = (wm->active_output >= 0 && wm->active_output < wm->output_count)
			? wm->active_output : 0;
		struct curve_bar_hitboxes hb = wm->bar_hits[ao];
		char resp[1536];
		snprintf(resp, sizeof(resp),
			"mpris_visible=%d\n"
			"mpris_bus=%s\n"
			"mpris_artist=%s\n"
			"mpris_title=%s\n"
			"sni_count=%d\n"
			"xembed_count=%d\n"
			"tray_count=%d\n"
			"notif_unread=%d\n"
			"notif_dnd=%d\n"
			"notif_total=%d\n"
			"menu_open=%d\n"
			"rect_window=%d,%d,%d,%d\n"
			"rect_notif=%d,%d,%d,%d\n"
			"rect_media=%d,%d,%d,%d\n"
			"rect_tray=%d,%d,%d,%d\n"
			"rect_systray=%d,%d,%d,%d\n"
			"END\n",
			has_media ? 1 : 0, np.bus_name, np.artist, np.title,
			n_sni, n_xembed, n_sni + n_xembed,
			wm->notif.cur.unread, wm->notif.cur.dnd ? 1 : 0, wm->notif.cur.total,
			wm->active_menu ? 1 : 0,
			hb.window_menu.x, hb.window_menu.y, hb.window_menu.w, hb.window_menu.h,
			hb.notif.x, hb.notif.y, hb.notif.w, hb.notif.h,
			hb.media_pill.x, hb.media_pill.y, hb.media_pill.w, hb.media_pill.h,
			hb.app_tray.x, hb.app_tray.y, hb.app_tray.w, hb.app_tray.h,
			hb.quick_settings.x, hb.quick_settings.y, hb.quick_settings.w, hb.quick_settings.h);
		ipc_send_str(cfd, resp);
	} else if (strcmp(tok[0], "scrim") == 0 && ntok >= 2) {
		int v = atoi(tok[1]);
		if (v < 0) v = 0;
		if (v > 100) v = 100;
		wm->scrim_pct = v;
		update_wallpaper(wm);
		ipc_notify_subscribers(wm);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "theme") == 0 && ntok >= 2) {
		if (strcmp(tok[1], "dark") == 0) wm->theme = CURVE_THEME_DARK;
		else if (strcmp(tok[1], "light") == 0) wm->theme = CURVE_THEME_LIGHT;
		else if (strcmp(tok[1], "toggle") == 0) {
			wm->theme = (wm->theme == CURVE_THEME_DARK) ? CURVE_THEME_LIGHT : CURVE_THEME_DARK;
		} else {
			ipc_send_str(cfd, "ERR invalid_theme\n");
			close(cfd);
			return;
		}
		if (wm->xembed) {
			xembed_tray_set_bg(wm->xembed,
				curve_palette_get(wm->theme)->bg_surface & 0x00ffffffu);
		}
		update_wallpaper(wm);
		for (struct x11_client *c = wm->clients; c; c = c->next) {
			apply_client_border(wm, c);
		}
		draw_bar(wm);
		if (wm->active_menu) render_tray_menu(wm);
		ipc_notify_subscribers(wm);
		ipc_send_str(cfd, "OK\n");
	} else {
		ipc_send_str(cfd, "ERR unknown_command\n");
	}
	close(cfd);
}

static void ipc_server_init(struct x11_wm *wm) {
	for (int i = 0; i < MAX_IPC_SUBS; i++) wm->ipc_subs[i] = -1;
	wm->ipc_fd = -1;
	curve_ipc_socket_path(wm->ipc_sock_path, sizeof(wm->ipc_sock_path), true);
	unlink(wm->ipc_sock_path);

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return;
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (strlen(wm->ipc_sock_path) >= sizeof(sa.sun_path)) {
		close(fd);
		return;
	}
	memcpy(sa.sun_path, wm->ipc_sock_path, strlen(wm->ipc_sock_path) + 1);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 16) != 0) {
		close(fd);
		return;
	}
	chmod(wm->ipc_sock_path, 0600);
	wm->ipc_fd = fd;
}

static void ipc_server_fini(struct x11_wm *wm) {
	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		if (wm->ipc_subs[i] >= 0) {
			close(wm->ipc_subs[i]);
			wm->ipc_subs[i] = -1;
		}
	}
	if (wm->ipc_fd >= 0) {
		close(wm->ipc_fd);
		wm->ipc_fd = -1;
	}
	if (wm->ipc_sock_path[0]) unlink(wm->ipc_sock_path);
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
	uint16_t alt = XCB_MOD_MASK_1;
	uint16_t alt_s = XCB_MOD_MASK_1 | XCB_MOD_MASK_SHIFT;

	static const xcb_keysym_t ws_syms[10] = {
		XKB_KEY_1, XKB_KEY_2, XKB_KEY_3, XKB_KEY_4, XKB_KEY_5,
		XKB_KEY_6, XKB_KEY_7, XKB_KEY_8, XKB_KEY_9, XKB_KEY_0
	};
	static const xcb_keycode_t ws_codes[10] = { 10, 11, 12, 13, 14, 15, 16, 17, 18, 19 };
	for (int i = 0; i < 10; i++) {
		grab_key_variants(wm, ws_syms[i], ws_codes[i], alt);
		grab_key_variants(wm, ws_syms[i], ws_codes[i], alt_s);
	}

	grab_key_variants(wm, XKB_KEY_Return,               36,  alt);
	grab_key_variants(wm, XKB_KEY_Return,               36,  alt_s);
	grab_key_variants(wm, XKB_KEY_KP_Enter,             104, alt);
	grab_key_variants(wm, XKB_KEY_KP_Enter,             104, alt_s);
	grab_key_variants(wm, XKB_KEY_space,                65,  alt);
	grab_key_variants(wm, XKB_KEY_d,                    40,  alt);
	grab_key_variants(wm, XKB_KEY_k,                    45,  XCB_MOD_MASK_CONTROL);
	grab_key_variants(wm, XKB_KEY_m,                    58,  alt);
	grab_key_variants(wm, XKB_KEY_s,                    39,  alt);
	grab_key_variants(wm, XKB_KEY_t,                    28,  alt);
	grab_key_variants(wm, XKB_KEY_h,                    43,  alt);
	grab_key_variants(wm, XKB_KEY_l,                    46,  alt);
	grab_key_variants(wm, XKB_KEY_j,                    44,  alt);
	grab_key_variants(wm, XKB_KEY_k,                    45,  alt);
	grab_key_variants(wm, XKB_KEY_q,                    24,  alt);
	grab_key_variants(wm, XKB_KEY_f,                    41,  alt);
	grab_key_variants(wm, XKB_KEY_f,                    41,  alt_s);
	grab_key_variants(wm, XKB_KEY_Tab,                  23,  alt);
	grab_key_variants(wm, XKB_KEY_ISO_Left_Tab,         23,  alt_s);
	grab_key_variants(wm, XKB_KEY_e,                    26,  alt_s);
	grab_key_variants(wm, XKB_KEY_l,                    46,  alt_s);
	grab_key_variants(wm, XKB_KEY_comma,                59,  alt);
	grab_key_variants(wm, XKB_KEY_period,               60,  alt);
	grab_key_variants(wm, XKB_KEY_comma,                59,  alt_s);
	grab_key_variants(wm, XKB_KEY_period,               60,  alt_s);
	grab_key_variants(wm, XKB_KEY_XF86AudioMute,        121, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioLowerVolume, 122, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioRaiseVolume, 123, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioMicMute,     198, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioPlay,        172, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioNext,        171, 0);
	grab_key_variants(wm, XKB_KEY_XF86AudioPrev,        173, 0);
	grab_key_variants(wm, XKB_KEY_XF86MonBrightnessDown,232, 0);
	grab_key_variants(wm, XKB_KEY_XF86MonBrightnessUp,  233, 0);
	grab_key_variants(wm, XKB_KEY_Print,                107, 0);
	grab_key_variants(wm, XKB_KEY_Print,                107, XCB_MOD_MASK_SHIFT);
	grab_key_variants(wm, XKB_KEY_Sys_Req,              107, XCB_MOD_MASK_SHIFT);
	xcb_flush(wm->conn);
}

static xcb_keysym_t fallback_evdev_keysym(xcb_keycode_t code) {
	switch (code) {
	case 10: return XKB_KEY_1; case 11: return XKB_KEY_2; case 12: return XKB_KEY_3;
	case 13: return XKB_KEY_4; case 14: return XKB_KEY_5; case 15: return XKB_KEY_6;
	case 16: return XKB_KEY_7; case 17: return XKB_KEY_8; case 18: return XKB_KEY_9;
	case 19: return XKB_KEY_0;
	case 36:  return XKB_KEY_Return;
	case 104: return XKB_KEY_KP_Enter;
	case 65:  return XKB_KEY_space;
	case 40:  return XKB_KEY_d;
	case 58:  return XKB_KEY_m;
	case 39:  return XKB_KEY_s;
	case 28:  return XKB_KEY_t;
	case 43:  return XKB_KEY_h;
	case 44:  return XKB_KEY_j;
	case 45:  return XKB_KEY_k;
	case 46:  return XKB_KEY_l;
	case 24:  return XKB_KEY_q;
	case 41:  return XKB_KEY_f;
	case 23:  return XKB_KEY_Tab;
	case 26:  return XKB_KEY_e;
	case 59:  return XKB_KEY_comma;
	case 60:  return XKB_KEY_period;
	case 107: return XKB_KEY_Print;
	case 121: return XKB_KEY_XF86AudioMute;
	case 122: return XKB_KEY_XF86AudioLowerVolume;
	case 123: return XKB_KEY_XF86AudioRaiseVolume;
	case 171: return XKB_KEY_XF86AudioNext;
	case 172: return XKB_KEY_XF86AudioPlay;
	case 173: return XKB_KEY_XF86AudioPrev;
	case 198: return XKB_KEY_XF86AudioMicMute;
	case 232: return XKB_KEY_XF86MonBrightnessDown;
	case 233: return XKB_KEY_XF86MonBrightnessUp;
	default:  return XCB_NO_SYMBOL;
	}
}

static void handle_key_press(struct x11_wm *wm, xcb_key_press_event_t *ev) {
	uint16_t mods = (ev->state & 0x00ffu) & ~LOCK_IGNORE_MASK;
	xcb_keysym_t sym = wm->keysyms
		? xcb_key_symbols_get_keysym(wm->keysyms, ev->detail, 0)
		: XCB_NO_SYMBOL;
	if (sym == XCB_NO_SYMBOL) sym = fallback_evdev_keysym(ev->detail);

	if (wm->active_menu) {
		if (sym == XKB_KEY_Escape) {
			close_tray_menu(wm);
			return;
		} else if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) {
			int n = tray_menu_row_count(wm->active_menu);
			if (n > 0) {
				int cur = wm->active_menu->hover;
				if (cur < 0 || cur >= n) cur = (sym == XKB_KEY_Down) ? 0 : (n - 1);
				else cur = (cur + (sym == XKB_KEY_Down ? 1 : n - 1)) % n;
				wm->active_menu->hover = cur;
				render_tray_menu(wm);
			}
			return;
		} else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			int res = tray_menu_activate_row(wm->active_menu, wm->active_menu->hover);
			if (res >= 0) {
				if (wm->app_tray) app_tray_menu_clicked(wm->app_tray, wm->active_menu, res);
				close_tray_menu(wm);
			} else if (res == -1) {
				render_tray_menu(wm);
			}
			return;
		}
	}

	switch (sym) {
	case XKB_KEY_XF86AudioRaiseVolume: spawn_hotkey("vol-up"); return;
	case XKB_KEY_XF86AudioLowerVolume: spawn_hotkey("vol-down"); return;
	case XKB_KEY_XF86AudioMute:        spawn_hotkey("vol-mute"); return;
	case XKB_KEY_XF86AudioMicMute:     spawn_hotkey("mic-mute"); return;
	case XKB_KEY_XF86AudioPlay:
	case XKB_KEY_XF86AudioPause:
		if (!wm->mpris || !mpris_play_pause(wm->mpris)) spawn_hotkey("media-play-pause");
		return;
	case XKB_KEY_XF86AudioNext:
		if (!wm->mpris || !mpris_next(wm->mpris)) spawn_hotkey("media-next");
		return;
	case XKB_KEY_XF86AudioPrev:
		if (!wm->mpris || !mpris_previous(wm->mpris)) spawn_hotkey("media-prev");
		return;
	case XKB_KEY_XF86MonBrightnessUp:  spawn_hotkey("bright-up"); return;
	case XKB_KEY_XF86MonBrightnessDown:spawn_hotkey("bright-down"); return;
	case XKB_KEY_Print:
	case XKB_KEY_Sys_Req:
		spawn_hotkey((mods & XCB_MOD_MASK_SHIFT) ? "screenshot-region" : "screenshot");
		return;
	default:
		break;
	}

	/* Ctrl+K command palette */
	if ((mods & XCB_MOD_MASK_CONTROL) && !(mods & (XCB_MOD_MASK_1 | XCB_MOD_MASK_SHIFT)) &&
			(sym == XKB_KEY_k || sym == XKB_KEY_K)) {
		xcb_ungrab_keyboard(wm->conn, XCB_CURRENT_TIME);
		xcb_flush(wm->conn);
		curve_shell_notify_hide();
		spawn_palette();
		return;
	}

	if (!(mods & XCB_MOD_MASK_1)) return;
	bool shift = (mods & XCB_MOD_MASK_SHIFT) != 0;

	/* Alt+1..0 / Alt+Shift+1..0 */
	int ws_num = 0;
	if (ev->detail >= 10 && ev->detail <= 18) ws_num = (int)(ev->detail - 9);
	else if (ev->detail == 19) ws_num = 10;
	else if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) ws_num = (int)(sym - XKB_KEY_1 + 1);
	else if (sym == XKB_KEY_0) ws_num = 10;
	if (ws_num >= 1 && ws_num <= CURVE_NUM_WORKSPACES) {
		if (shift) move_focused_to_workspace(wm, ws_num);
		else switch_workspace(wm, ws_num);
		return;
	}

	if (shift) {
		if (sym == XKB_KEY_e || sym == XKB_KEY_E) { curve_shell_notify_hide(); wm->running = false; return; }
		if (sym == XKB_KEY_l || sym == XKB_KEY_L) { curve_shell_notify_hide(); spawn_hotkey("lock"); return; }
		if (sym == XKB_KEY_f || sym == XKB_KEY_F) {
			curve_shell_notify_hide();
			if (wm->focused) set_fullscreen(wm, wm->focused, !wm->focused->fullscreen);
			return;
		}
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			curve_shell_notify_hide();
			promote_focused_to_master(wm);
			return;
		}
		if (sym == XKB_KEY_comma || sym == XKB_KEY_less) {
			curve_shell_notify_hide();
			focus_output_cycle(wm, -1, true);
			return;
		}
		if (sym == XKB_KEY_period || sym == XKB_KEY_greater) {
			curve_shell_notify_hide();
			focus_output_cycle(wm, +1, true);
			return;
		}
		return;
	}

	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		curve_shell_notify_hide();
		spawn_command(resolve_x11_terminal());
		break;
	case XKB_KEY_space:
	case XKB_KEY_d:
	case XKB_KEY_D:
		xcb_ungrab_keyboard(wm->conn, XCB_CURRENT_TIME);
		xcb_flush(wm->conn);
		curve_shell_notify_hide();
		spawn_palette();
		break;
	case XKB_KEY_m:
	case XKB_KEY_M:
		xcb_ungrab_keyboard(wm->conn, XCB_CURRENT_TIME);
		xcb_flush(wm->conn);
		spawn_shell_view("--app-menu");
		break;
	case XKB_KEY_s:
	case XKB_KEY_S:
		xcb_ungrab_keyboard(wm->conn, XCB_CURRENT_TIME);
		xcb_flush(wm->conn);
		spawn_shell_view("--quick-settings");
		break;
	case XKB_KEY_t:
	case XKB_KEY_T:
		curve_shell_notify_hide();
		set_layout_mode(wm, curve_layout_next(wm->layout_mode));
		break;
	case XKB_KEY_h:
	case XKB_KEY_H:
		curve_shell_notify_hide();
		wm->master_ratio -= 0.05f;
		if (wm->master_ratio < CURVE_MASTER_MIN) wm->master_ratio = CURVE_MASTER_MIN;
		arrange_workspace(wm);
		break;
	case XKB_KEY_l:
	case XKB_KEY_L:
		curve_shell_notify_hide();
		wm->master_ratio += 0.05f;
		if (wm->master_ratio > CURVE_MASTER_MAX) wm->master_ratio = CURVE_MASTER_MAX;
		arrange_workspace(wm);
		break;
	case XKB_KEY_j:
	case XKB_KEY_J:
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab:
		curve_shell_notify_hide();
		focus_cycle(wm, +1);
		break;
	case XKB_KEY_k:
	case XKB_KEY_K:
		curve_shell_notify_hide();
		focus_cycle(wm, -1);
		break;
	case XKB_KEY_comma:
		curve_shell_notify_hide();
		focus_output_cycle(wm, -1, false);
		break;
	case XKB_KEY_period:
		curve_shell_notify_hide();
		focus_output_cycle(wm, +1, false);
		break;
	case XKB_KEY_q:
	case XKB_KEY_Q:
		curve_shell_notify_hide();
		close_client(wm, wm->focused);
		break;
	case XKB_KEY_f:
	case XKB_KEY_F:
		curve_shell_notify_hide();
		toggle_maximize(wm, wm->focused);
		break;
	default:
		break;
	}
}

static void handle_bar_button(struct x11_wm *wm, int out_idx, xcb_button_press_event_t *ev) {
	set_active_output_idx(wm, out_idx);
	ipc_notify_subscribers(wm);

	int idx = 0;
	enum curve_bar_hit hit = bar_hit_test(&wm->bar_hits[out_idx], ev->event_x, ev->event_y, &idx);
	/* Scroll wheel on workspace strip (buttons 4/5) */
	if ((ev->detail == 4 || ev->detail == 5) &&
			(hit == BAR_HIT_WS_DOT || hit == BAR_HIT_WS_STRIP)) {
		if (ev->detail == 5) {
			switch_workspace(wm, (wm->current_ws % CURVE_NUM_WORKSPACES) + 1);
		} else {
			switch_workspace(wm, ((wm->current_ws + CURVE_NUM_WORKSPACES - 2) % CURVE_NUM_WORKSPACES) + 1);
		}
		return;
	}
	if (hit == BAR_HIT_NOTIFICATIONS) {
		if (ev->detail == 1) {
			char args[96];
			snprintf(args, sizeof(args), "--toggle notifications --anchor-x %d",
				wm->bar_hits[out_idx].notif.x);
			spawn_shell_view(args);
		} else if (ev->detail == 3) {
			if (resolve_shell_bin()) {
				spawn_shell_view("--notif-dnd-toggle");
			} else if (notif_state_toggle_dnd_file(wm->notif.path) &&
					notif_watch_refresh(&wm->notif)) {
				draw_bar(wm);
			}
		}
		return;
	}
	if (hit == BAR_HIT_APP_TRAY) {
		close_tray_menu(wm);
		int n_sni = wm->app_tray ? app_tray_count(wm->app_tray) : 0;
		if (idx >= 0 && idx < n_sni) {
			if (ev->detail == 1) app_tray_activate(wm->app_tray, idx, ev->root_x, ev->root_y);
			else if (ev->detail == 2) app_tray_secondary_activate(wm->app_tray, idx, ev->root_x, ev->root_y);
			else if (ev->detail == 3) app_tray_context_menu(wm->app_tray, idx, ev->root_x, ev->root_y);
			else if (ev->detail == 4) app_tray_scroll(wm->app_tray, idx, 1, true);
			else if (ev->detail == 5) app_tray_scroll(wm->app_tray, idx, -1, true);
			else if (ev->detail == 6) app_tray_scroll(wm->app_tray, idx, -1, false);
			else if (ev->detail == 7) app_tray_scroll(wm->app_tray, idx, 1, false);
		}
		return;
	}
	if (ev->detail != 1) return;

	switch (hit) {
	case BAR_HIT_APP_MENU:      spawn_shell_view("--app-menu"); break;
	case BAR_HIT_WS_DOT:        if (idx >= 1) switch_workspace(wm, idx); break;
	case BAR_HIT_WINDOW_MENU:   spawn_shell_view("--window-menu"); break;
	case BAR_HIT_CLOCK:         spawn_shell_view("--calendar"); break;
	case BAR_HIT_MEDIA_PREV:
		curve_shell_notify_hide();
		if (!wm->mpris || !mpris_previous(wm->mpris)) spawn_hotkey("media-prev");
		break;
	case BAR_HIT_MEDIA_TOGGLE:
		curve_shell_notify_hide();
		if (!wm->mpris || !mpris_play_pause(wm->mpris)) spawn_hotkey("media-play-pause");
		break;
	case BAR_HIT_MEDIA_NEXT:
		curve_shell_notify_hide();
		if (!wm->mpris || !mpris_next(wm->mpris)) spawn_hotkey("media-next");
		break;
	case BAR_HIT_TELEMETRY:
		curve_shell_notify_hide();
		spawn_command("if command -v btop >/dev/null 2>&1; then st -e btop; else st -e htop; fi");
		break;
	case BAR_HIT_QUICK_SETTINGS:spawn_shell_view("--quick-settings"); break;
	case BAR_HIT_LAYOUT:
		curve_shell_notify_hide();
		set_layout_mode(wm, curve_layout_next(wm->layout_mode));
		break;
	default:
		break;
	}
}

static void begin_x11_drag(struct x11_wm *wm, struct x11_client *c,
		enum drag_mode mode, int root_x, int root_y, xcb_timestamp_t ts) {
	if (c->fullscreen) set_fullscreen(wm, c, false);
	if (c->maximized) toggle_maximize(wm, c);
	if (!c->floating && wm->layout_mode != CURVE_LAYOUT_FLOATING) {
		c->floating = true;
		arrange_workspace(wm);
	}
	wm->drag = mode;
	wm->drag_client = c;
	wm->drag_start_x = root_x;
	wm->drag_start_y = root_y;
	wm->drag_win_x = c->x;
	wm->drag_win_y = c->y;
	wm->drag_win_w = c->w;
	wm->drag_win_h = c->h;
	xcb_grab_pointer(wm->conn, 0, wm->root,
		XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
		XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
		XCB_NONE, wm->cursor, XCB_CURRENT_TIME);
	xcb_allow_events(wm->conn, XCB_ALLOW_ASYNC_POINTER, ts);
	xcb_flush(wm->conn);
}

static void handle_button_press(struct x11_wm *wm, xcb_button_press_event_t *ev) {
	if (wm->active_menu && wm->menu_win != XCB_NONE) {
		int rx = ev->root_x - wm->menu_x;
		int ry = ev->root_y - wm->menu_y;
		if (rx >= 0 && rx < wm->menu_w && ry >= 0 && ry < wm->menu_h) {
			if (ev->detail == 1) {
				int row = tray_menu_hit(wm->active_menu, &wm->fonts, rx, ry);
				int res = tray_menu_activate_row(wm->active_menu, row);
				if (res >= 0) {
					if (wm->app_tray) app_tray_menu_clicked(wm->app_tray, wm->active_menu, res);
					close_tray_menu(wm);
				} else if (res == -1) {
					render_tray_menu(wm);
				}
			}
		} else {
			close_tray_menu(wm);
		}
		return;
	}

	/* Any click on top bar, client window, or root desktop collapses curve-shell's radial dock */
	curve_shell_notify_collapse_dock();

	int bar_out = find_bar_win_output(wm, ev->event);
	if (bar_out >= 0) {
		handle_bar_button(wm, bar_out, ev);
		return;
	}

	set_active_output_idx(wm, output_index_at(wm, ev->root_x, ev->root_y));

	struct x11_client *c = find_client_by_win(wm, ev->event);
	if (!c && ev->child != XCB_NONE) c = find_client_by_win(wm, ev->child);
	if (c) {
		focus_client(wm, c);
		uint16_t mods = ev->state & ~LOCK_IGNORE_MASK;
		if ((mods & XCB_MOD_MASK_1) && (ev->detail == 1 || ev->detail == 3)) {
			begin_x11_drag(wm, c, (ev->detail == 1) ? DRAG_MOVE : DRAG_RESIZE,
				ev->root_x, ev->root_y, ev->time);
			return;
		}
	}
	xcb_allow_events(wm->conn, XCB_ALLOW_REPLAY_POINTER, XCB_CURRENT_TIME);
	xcb_flush(wm->conn);
}

static void handle_motion(struct x11_wm *wm, xcb_motion_notify_event_t *ev) {
	if (wm->active_menu && wm->menu_win != XCB_NONE) {
		int rx = ev->root_x - wm->menu_x;
		int ry = ev->root_y - wm->menu_y;
		int row = -1;
		if (rx >= 0 && rx < wm->menu_w && ry >= 0 && ry < wm->menu_h) {
			row = tray_menu_hit(wm->active_menu, &wm->fonts, rx, ry);
		}
		if (row != wm->active_menu->hover) {
			wm->active_menu->hover = row;
			render_tray_menu(wm);
		}
		return;
	}
	if (wm->drag != DRAG_NONE && wm->drag_client) {
		struct x11_client *c = wm->drag_client;
		int dx = ev->root_x - wm->drag_start_x;
		int dy = ev->root_y - wm->drag_start_y;

		if (wm->drag == DRAG_MOVE) {
			int nx = wm->drag_win_x + dx;
			int ny = wm->drag_win_y + dy;
			int new_out = output_index_at(wm, ev->root_x, ev->root_y);
			c->output_idx = new_out;
			set_active_output_idx(wm, new_out);
			int min_y = wm->outputs[new_out].y + active_bar_height_on(wm, new_out);
			if (ny < min_y) ny = min_y;
			c->x = nx;
			c->y = ny;
			configure_client_geom(wm, c);
		} else if (wm->drag == DRAG_RESIZE) {
			int nw = wm->drag_win_w + dx;
			int nh = wm->drag_win_h + dy;
			if (nw < MIN_WIN_WIDTH) nw = MIN_WIN_WIDTH;
			if (nh < MIN_WIN_HEIGHT) nh = MIN_WIN_HEIGHT;
			c->w = nw;
			c->h = nh;
			configure_client_geom(wm, c);
		}
		xcb_flush(wm->conn);
	}
}

static void handle_configure_request(struct x11_wm *wm, xcb_configure_request_event_t *ev) {
	struct x11_client *c = find_client_by_win(wm, ev->window);
	if (c && !c->floating && wm->layout_mode != CURVE_LAYOUT_FLOATING) {
		configure_client_geom(wm, c);
		xcb_flush(wm->conn);
		return;
	}
	uint32_t vals[7];
	uint16_t mask = 0;
	int i = 0;
	int out_idx = c ? c->output_idx : wm->active_output;
	int min_y = wm->outputs[out_idx].y + active_bar_height_on(wm, out_idx);
	if (ev->value_mask & XCB_CONFIG_WINDOW_X) {
		mask |= XCB_CONFIG_WINDOW_X;
		vals[i++] = (uint32_t)(int32_t)ev->x;
		if (c) c->x = ev->x;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_Y) {
		int16_t y = ev->y < min_y ? (int16_t)min_y : ev->y;
		mask |= XCB_CONFIG_WINDOW_Y;
		vals[i++] = (uint32_t)(int32_t)y;
		if (c) c->y = y;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_WIDTH) {
		mask |= XCB_CONFIG_WINDOW_WIDTH;
		vals[i++] = ev->width;
		if (c && ev->width >= MIN_WIN_WIDTH) c->w = ev->width;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
		mask |= XCB_CONFIG_WINDOW_HEIGHT;
		vals[i++] = ev->height;
		if (c && ev->height >= MIN_WIN_HEIGHT) c->h = ev->height;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) {
		mask |= XCB_CONFIG_WINDOW_BORDER_WIDTH;
		vals[i++] = c ? (uint32_t)client_drawn_border_w(wm, c) : BORDER_ACTIVE_W;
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
	fprintf(stderr, "Usage: %s [-s startup-command] [--no-bar] [-h]\n", prog);
}

int main(int argc, char *argv[]) {
	signal(SIGPIPE, SIG_IGN);
	const char *startup_cmd = NULL;
	bool no_bar = false;
	enum { OPT_NO_BAR = 256 };
	static const struct option long_opts[] = {
		{ "startup", required_argument, NULL, 's' },
		{ "no-bar",  no_argument,       NULL, OPT_NO_BAR },
		{ "help",    no_argument,       NULL, 'h' },
		{ NULL,      0,                 NULL, 0   },
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "s:h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's': startup_cmd = optarg; break;
		case OPT_NO_BAR: no_bar = true; break;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 1;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	setenv("XCURSOR_THEME", "Adwaita", 0);
	setenv("XCURSOR_SIZE", "24", 0);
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
	wm.current_ws = 1;
	wm.ws_scroll = 1;
	wm.layout_mode = CURVE_LAYOUT_MASTER_STACK;
	wm.master_ratio = CURVE_MASTER_DEFAULT;
	wm.theme = ui_load_initial_theme();
	wm.scrim_pct = 0;
	wm.brightness_pct = 100;
	wm.no_bar = no_bar;
	wm.bg_pixmap = XCB_NONE;
	wm.ipc_fd = -1;
	ui_resolve_initial_wallpaper(wm.wallpaper_path, sizeof(wm.wallpaper_path));

	ui_fonts_init(&wm.fonts);
	sys_telemetry_init(&wm.telemetry);

	int screen_num = 0;
	wm.conn = xcb_connect(NULL, &screen_num);
	if (xcb_connection_has_error(wm.conn)) {
		fprintf(stderr, "curvewm-x11: cannot open X11 display\n");
		return 1;
	}

	const xcb_setup_t *setup = xcb_get_setup(wm.conn);
	xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
	for (int i = 0; i < screen_num; i++) xcb_screen_next(&iter);
	wm.screen = iter.data;
	wm.root = wm.screen->root;
	wm.screen_w = wm.screen->width_in_pixels;
	wm.screen_h = wm.screen->height_in_pixels;
	wm.depth = wm.screen->root_depth;

	const struct curve_palette *pal = curve_palette_get(wm.theme);
	uint32_t root_vals[2] = {
		pal->bg_backdrop & 0x00ffffffu,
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

	/* Set pointy left_ptr cursor on root window (replacing X11's default XC_X_cursor)
	 * and publish Xcursor.theme / Xcursor.size on RESOURCE_MANAGER. */
	wm.cursor = curve_x11_load_left_ptr_cursor(wm.conn, wm.root);
	curve_x11_apply_window_cursor(wm.conn, wm.root, wm.cursor);
	curve_x11_publish_cursor_resources(wm.conn, wm.root);

	const xcb_query_extension_reply_t *rr_ext = xcb_get_extension_data(wm.conn, &xcb_randr_id);
	if (rr_ext && rr_ext->present) {
		wm.has_randr = true;
		wm.randr_ev_base = rr_ext->first_event;
		xcb_randr_select_input(wm.conn, wm.root,
			XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE |
			XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE |
			XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
	}

	wm.atom_wm_protocols = intern_atom(wm.conn, "WM_PROTOCOLS");
	wm.atom_wm_delete    = intern_atom(wm.conn, "WM_DELETE_WINDOW");
	wm.atom_wm_name      = intern_atom(wm.conn, "WM_NAME");
	wm.atom_wm_class     = intern_atom(wm.conn, "WM_CLASS");
	wm.atom_net_wm_name  = intern_atom(wm.conn, "_NET_WM_NAME");
	wm.atom_utf8_string  = intern_atom(wm.conn, "UTF8_STRING");
	wm.atom_net_active   = intern_atom(wm.conn, "_NET_ACTIVE_WINDOW");
	wm.atom_net_supported = intern_atom(wm.conn, "_NET_SUPPORTED");
	wm.atom_xrootpmap    = intern_atom(wm.conn, "_XROOTPMAP_ID");
	wm.atom_esetroot     = intern_atom(wm.conn, "ESETROOT_PMAP_ID");

	if (wm.atom_net_supported != XCB_ATOM_NONE) {
		xcb_atom_t supported[2] = { wm.atom_net_active, wm.atom_net_wm_name };
		xcb_change_property(wm.conn, XCB_PROP_MODE_REPLACE, wm.root,
			wm.atom_net_supported, XCB_ATOM_ATOM, 32, 2, supported);
	}

	wm.bar_gc = xcb_generate_id(wm.conn);
	xcb_create_gc(wm.conn, wm.bar_gc, wm.root, 0, NULL);

	refresh_x11_outputs(&wm);

	wm.keysyms = xcb_key_symbols_alloc(wm.conn);
	setup_key_grabs(&wm);

	notif_watch_init(&wm.notif);
	wm.mpris = mpris_create(on_mpris_change, &wm);
	struct app_tray_callbacks tray_cb = {
		.on_change = on_tray_change,
		.on_menu = on_tray_menu_open,
		.data = &wm,
	};
	wm.app_tray = app_tray_create(&tray_cb);
	wm.xembed = xembed_tray_create(wm.conn, screen_num, XEMBED_MODE_NATIVE,
		pal->bg_surface & 0x00ffffffu, on_xembed_change, &wm);

	ipc_server_init(&wm);
	update_wallpaper(&wm);
	draw_bar(&wm);
	xcb_flush(wm.conn);

	if (startup_cmd) {
		spawn_command(startup_cmd);
	}

	int xfd = xcb_get_file_descriptor(wm.conn);
	uint64_t next_poll_ms = monotonic_ms() + 2000;

	while (wm.running && !g_stop && !xcb_connection_has_error(wm.conn)) {
		reap_children();

		xcb_generic_event_t *ev;
		while ((ev = xcb_poll_for_event(wm.conn)) != NULL) {
			if (wm.xembed && xembed_tray_handle_event(wm.xembed, ev)) {
				free(ev);
				continue;
			}
			uint8_t type = ev->response_type & ~0x80;
			if (wm.has_randr && (type == wm.randr_ev_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY ||
					type == wm.randr_ev_base + XCB_RANDR_NOTIFY)) {
				refresh_x11_outputs(&wm);
				reload_x11_cursor(&wm);
				apply_x11_brightness(&wm);
				update_wallpaper(&wm);
				arrange_workspace(&wm);
				draw_bar(&wm);
				free(ev);
				continue;
			}

			switch (type) {
			case XCB_MAP_REQUEST:
				manage_window(&wm, ((xcb_map_request_event_t *)ev)->window);
				break;
			case XCB_CONFIGURE_REQUEST:
				handle_configure_request(&wm, (xcb_configure_request_event_t *)ev);
				break;
			case XCB_CONFIGURE_NOTIFY: {
				xcb_configure_notify_event_t *ce = (xcb_configure_notify_event_t *)ev;
				if (ce->window == wm.root &&
						(ce->width != wm.screen_w || ce->height != wm.screen_h)) {
					wm.screen_w = ce->width;
					wm.screen_h = ce->height;
					refresh_x11_outputs(&wm);
					reload_x11_cursor(&wm);
					update_wallpaper(&wm);
					arrange_workspace(&wm);
					draw_bar(&wm);
				}
				break;
			}
			case XCB_UNMAP_NOTIFY:
				unmanage_window(&wm, ((xcb_unmap_notify_event_t *)ev)->window, true);
				break;
			case XCB_DESTROY_NOTIFY:
				unmanage_window(&wm, ((xcb_destroy_notify_event_t *)ev)->window, false);
				break;
			case XCB_KEY_PRESS:
				handle_key_press(&wm, (xcb_key_press_event_t *)ev);
				break;
			case XCB_MAPPING_NOTIFY: {
				xcb_mapping_notify_event_t *me = (xcb_mapping_notify_event_t *)ev;
				if (wm.keysyms) xcb_refresh_keyboard_mapping(wm.keysyms, me);
				if (me->request == XCB_MAPPING_KEYBOARD || me->request == XCB_MAPPING_MODIFIER) {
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
			case XCB_ENTER_NOTIFY: {
				xcb_enter_notify_event_t *ee = (xcb_enter_notify_event_t *)ev;
				set_active_output_idx(&wm, output_index_at(&wm, ee->root_x, ee->root_y));
				break;
			}
			case XCB_PROPERTY_NOTIFY: {
				xcb_property_notify_event_t *pe = (xcb_property_notify_event_t *)ev;
				struct x11_client *c = find_client_by_win(&wm, pe->window);
				if (c && (pe->atom == wm.atom_wm_name || pe->atom == wm.atom_net_wm_name ||
						pe->atom == wm.atom_wm_class)) {
					fetch_client_props(&wm, c);
					if (c == wm.focused) {
						draw_bar(&wm);
						ipc_notify_subscribers(&wm);
					}
				}
				break;
			}
			case XCB_EXPOSE: {
				xcb_expose_event_t *ee = (xcb_expose_event_t *)ev;
				if (wm.active_menu && ee->window == wm.menu_win) {
					render_tray_menu(&wm);
				} else if (find_bar_win_output(&wm, ee->window) >= 0) {
					draw_bar(&wm);
				}
				break;
			}
			case XCB_LEAVE_NOTIFY: {
				xcb_leave_notify_event_t *le = (xcb_leave_notify_event_t *)ev;
				if (wm.active_menu && le->event == wm.menu_win && wm.active_menu->hover != -1) {
					wm.active_menu->hover = -1;
					render_tray_menu(&wm);
				}
				break;
			}
			default:
				break;
			}
			free(ev);
		}

		struct pollfd pfds[6 + MAX_IPC_SUBS];
		int nfds = 0;
		pfds[nfds++] = (struct pollfd){ .fd = xfd, .events = POLLIN };
		int ipc_idx = -1;
		if (wm.ipc_fd >= 0) {
			ipc_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = wm.ipc_fd, .events = POLLIN };
		}
		int helper_idx = -1;
		if (wm.telemetry.helper_fd >= 0) {
			helper_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = wm.telemetry.helper_fd, .events = POLLIN };
		}
		int mpris_idx = -1;
		int mpris_fd = wm.mpris ? mpris_get_fd(wm.mpris) : -1;
		if (mpris_fd >= 0) {
			mpris_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = mpris_fd, .events = POLLIN };
		}
		int tray_idx = -1;
		int tray_fd = wm.app_tray ? app_tray_get_fd(wm.app_tray) : -1;
		if (tray_fd >= 0) {
			tray_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = tray_fd, .events = POLLIN };
		}
		int notif_idx = -1;
		int notif_fd = notif_watch_fd(&wm.notif);
		if (notif_fd >= 0) {
			notif_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = notif_fd, .events = POLLIN };
		}
		int sub_map[MAX_IPC_SUBS];
		int nsub_poll = 0;
		for (int i = 0; i < MAX_IPC_SUBS; i++) {
			if (wm.ipc_subs[i] >= 0) {
				sub_map[nsub_poll++] = i;
				pfds[nfds++] = (struct pollfd){ .fd = wm.ipc_subs[i], .events = POLLIN };
			}
		}

		uint64_t now = monotonic_ms();
		int timeout = (now >= next_poll_ms) ? 0 : (int)(next_poll_ms - now);
		if (timeout > 2000) timeout = 2000;

		int pr = poll(pfds, (nfds_t)nfds, timeout);
		if (pr > 0) {
			if (ipc_idx >= 0 && (pfds[ipc_idx].revents & POLLIN)) {
				for (;;) {
					int cfd = accept(wm.ipc_fd, NULL, NULL);
					if (cfd < 0) break;
					fcntl(cfd, F_SETFD, FD_CLOEXEC);
					int cfl = fcntl(cfd, F_GETFL, 0);
					if (cfl >= 0) fcntl(cfd, F_SETFL, cfl | O_NONBLOCK);
					ipc_handle_client(&wm, cfd);
				}
			}
			if (helper_idx >= 0 && (pfds[helper_idx].revents & (POLLIN | POLLHUP))) {
				if (sys_telemetry_drain_async(&wm.telemetry)) {
					draw_bar(&wm);
				}
			}
			if (mpris_idx >= 0 && (pfds[mpris_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
				mpris_dispatch(wm.mpris);
			}
			if (tray_idx >= 0 && (pfds[tray_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
				app_tray_dispatch(wm.app_tray);
			}
			if (notif_idx >= 0 && (pfds[notif_idx].revents & POLLIN)) {
				if (notif_watch_dispatch(&wm.notif)) {
					draw_bar(&wm);
				}
			}
			int sub_base = nfds - nsub_poll;
			for (int k = 0; k < nsub_poll; k++) {
				short re = pfds[sub_base + k].revents;
				if (re & (POLLIN | POLLHUP | POLLERR)) {
					int slot = sub_map[k];
					char tmp[64];
					ssize_t rn = read(wm.ipc_subs[slot], tmp, sizeof(tmp));
					if (rn == 0 || (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) ||
							(re & (POLLHUP | POLLERR))) {
						close(wm.ipc_subs[slot]);
						wm.ipc_subs[slot] = -1;
					}
				}
			}
		}

		now = monotonic_ms();
		if (now >= next_poll_ms) {
			next_poll_ms = now + 2000;
			bool changed = sys_telemetry_poll(&wm.telemetry);
			if (wm.mpris) mpris_tick(wm.mpris);
			if (wm.app_tray) app_tray_tick(wm.app_tray);
			if (notif_watch_refresh(&wm.notif)) changed = true;
			char ck_now[32];
			format_clock_key(ck_now, sizeof(ck_now));
			if (changed || strcmp(ck_now, wm.last_clock_key) != 0) {
				draw_bar(&wm);
			}
		}
	}

	close_tray_menu(&wm);
	if (wm.xembed) {
		xembed_tray_destroy(wm.xembed);
		wm.xembed = NULL;
	}
	if (wm.app_tray) app_tray_destroy(wm.app_tray);
	if (wm.mpris) mpris_destroy(wm.mpris);
	notif_watch_fini(&wm.notif);
	ipc_server_fini(&wm);

	while (wm.clients) {
		struct x11_client *c = wm.clients;
		wm.clients = c->next;
		if (!c->mapped) xcb_map_window(wm.conn, c->win);
		free(c);
	}
	for (int i = 0; i < CURVE_MAX_OUTPUTS; i++) {
		if (wm.bar_wins[i] != XCB_NONE) {
			xcb_destroy_window(wm.conn, wm.bar_wins[i]);
		}
	}
	if (wm.bg_pixmap != XCB_NONE) xcb_free_pixmap(wm.conn, wm.bg_pixmap);
	if (wm.cursor != XCB_NONE) xcb_free_cursor(wm.conn, wm.cursor);
	if (wm.keysyms) xcb_key_symbols_free(wm.keysyms);
	xcb_free_gc(wm.conn, wm.bar_gc);
	xcb_flush(wm.conn);
	xcb_disconnect(wm.conn);

	sys_telemetry_fini(&wm.telemetry);
	ui_wallpaper_cache_free();
	ui_fonts_fini(&wm.fonts);
	return 0;
}
