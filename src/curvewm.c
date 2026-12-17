/* SPDX-License-Identifier: 0BSD */
/*
 * curvewm - Minimal Wayland desktop compositor and window manager for Curve Linux.
 *
 * Built on wlroots-0.18, wayland-server, pixman-1, fcft, and libxkbcommon.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE 1
#endif

#include <drm_fourcc.h>
#include <errno.h>
#include <fcft/fcft.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/input-event-codes.h>
#include <pixman.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/xcursor.h>
#include <wlr/xwayland.h>
#include <xkbcommon/xkbcommon.h>

#define BAR_HEIGHT          28
#define TITLEBAR_HEIGHT     26
#define BORDER_WIDTH        2
#define MIN_WIN_WIDTH       200
#define MIN_WIN_HEIGHT      120
#define CLOCK_TIMER_MS      5000
#define HOTKEY_BIN          "/usr/lib/curvewm/curve-hotkey"
#define XWAYLAND_BIN        "/usr/bin/Xwayland"

/* Pebble icon font glyphs (U+E000..U+E15A) */
#define PEBBLE_CURVE        "\xee\x85\x9a" /* U+E15A curve-linux */
#define PEBBLE_LOGOUT       "\xee\x80\x86" /* U+E006 logout */
#define PEBBLE_APP_GRID     "\xee\x80\x8c" /* U+E00C app-grid */
#define PEBBLE_WS_ACTIVE    "\xee\x80\xa0" /* U+E020 ws-active */
#define PEBBLE_WIN_CLOSE    "\xee\x80\xae" /* U+E02E win-close */
#define PEBBLE_CLOCK        "\xee\x83\x84" /* U+E0C4 clock */
#define PEBBLE_TERMINAL     "\xee\x84\xb0" /* U+E130 app-terminal */

/* Curve Linux warm charcoal + #EA8383 rose brand palette */
static const float COLOR_DESKTOP_BG[4]      = { 24.0f / 255.0f,  20.0f / 255.0f,  22.0f / 255.0f,  1.0f }; /* #181416 */
static const float COLOR_BORDER_ACTIVE[4]   = { 234.0f / 255.0f, 131.0f / 255.0f, 131.0f / 255.0f, 1.0f }; /* #ea8383 */
static const float COLOR_BORDER_INACTIVE[4] = { 56.0f / 255.0f,  44.0f / 255.0f,  46.0f / 255.0f,  1.0f }; /* #382c2e */

enum curve_cursor_mode {
	CURVE_CURSOR_PASSTHROUGH,
	CURVE_CURSOR_MOVE,
	CURVE_CURSOR_RESIZE,
};

struct curve_pixel_buffer {
	struct wlr_buffer base;
	uint32_t *pixels;
	size_t stride;
	uint32_t format;
};

struct curve_server {
	struct wl_display *wl_display;
	struct wl_event_loop *event_loop;
	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;

	/* Scene layers (bottom to top) */
	struct wlr_scene_tree *layer_bg;
	struct wlr_scene_tree *layer_bottom;
	struct wlr_scene_tree *layer_windows;
	struct wlr_scene_tree *layer_bar;
	struct wlr_scene_tree *layer_xwayland_or;
	struct wlr_scene_tree *layer_top;
	struct wlr_scene_tree *layer_overlay;
	struct wlr_scene_tree *layer_popups;

	/* Desktop background and top status bar */
	struct wlr_scene_rect *bg_rect;
	struct wlr_scene_buffer *bar_node;
	int bar_width;
	int logout_btn_x;
	char last_clock[16];
	struct wl_event_source *clock_timer;
	struct wl_event_source *sigint_src;
	struct wl_event_source *sigterm_src;

	/* Font for status bar and window titlebars */
	struct fcft_font *font;
	struct fcft_font *font_bold;

	/* Protocols */
	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_list views;
	int cascade_idx;

	struct wlr_xdg_decoration_manager_v1 *xdg_deco_mgr;
	struct wl_listener new_xdg_decoration;

	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_listener new_layer_surface;
	struct wl_list layer_surfaces;
	struct wlr_layer_surface_v1 *focused_layer;

	/* Optional lazy XWayland bridge (when /usr/bin/Xwayland is installed) */
	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready;
	struct wl_listener xwayland_new_surface;

	/* Cursor and input */
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;

	struct wlr_seat *seat;
	struct wl_listener new_input;
	struct wl_listener request_cursor;
	struct wl_listener request_set_selection;
	struct wl_list keyboards;

	enum curve_cursor_mode cursor_mode;
	struct curve_view *grabbed_view;
	double grab_x, grab_y;
	struct wlr_box grab_geobox;
	uint32_t resize_edges;

	/* Optional rootless yserver child process (--yserver) */
	pid_t yserver_pid;
	int yserver_fd;
	struct wl_event_source *yserver_fd_src;
	struct wl_event_source *yserver_timer;
	const char *pending_startup_cmd;

	/* Outputs & output management (wlr-randr, grim/slurp, swayidle/DPMS) */
	struct wlr_output_layout *output_layout;
	struct wlr_output_manager_v1 *output_mgr;
	struct wl_listener output_mgr_apply;
	struct wl_listener output_mgr_test;
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_output_power_manager_v1 *output_power_mgr;
	struct wl_listener output_power_set_mode;
	struct wl_list outputs;
	struct wl_listener new_output;
};

struct curve_output {
	struct wl_list link;
	struct curve_server *server;
	struct wlr_output *wlr_output;
	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

struct curve_decoration;

enum curve_view_type {
	CURVE_VIEW_XDG = 0,
	CURVE_VIEW_XWAYLAND,
};

struct curve_view {
	struct wl_list link;
	struct curve_server *server;
	enum curve_view_type type;
	struct wlr_xdg_toplevel *xdg_toplevel;
	struct wlr_xwayland_surface *xsurface;
	struct curve_decoration *deco;

	struct wlr_scene_tree *frame_tree;
	struct wlr_scene_rect *border[4];
	struct wlr_scene_buffer *titlebar_node;
	struct wlr_scene_tree *xdg_tree;
	struct wlr_scene_tree *content_tree;

	bool mapped;
	bool associated;
	bool placed;
	bool focused;
	bool maximized;
	int x, y;
	int width, height;
	int geo_x, geo_y;
	struct wlr_box saved_box;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener set_title;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener request_configure;
	struct wl_listener request_activate;
	struct wl_listener set_geometry;
};

struct curve_xwayland_or {
	struct curve_server *server;
	struct wlr_xwayland_surface *xsurface;
	struct wlr_scene_tree *scene_tree;
	bool associated;
	bool mapped;
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener request_configure;
	struct wl_listener set_geometry;
	struct wl_listener destroy;
};

struct curve_popup {
	struct wlr_xdg_popup *xdg_popup;
	struct wl_listener commit;
	struct wl_listener destroy;
};

struct curve_decoration {
	struct wlr_xdg_toplevel_decoration_v1 *deco;
	struct curve_view *view;
	struct wl_listener request_mode;
	struct wl_listener destroy;
};

struct curve_layer_surface {
	struct wl_list link;
	struct curve_server *server;
	struct wlr_layer_surface_v1 *layer_surface;
	struct wlr_scene_layer_surface_v1 *scene_layer;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
};

struct curve_keyboard {
	struct wl_list link;
	struct curve_server *server;
	struct wlr_keyboard *wlr_keyboard;
	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
};

/* Forward declarations */
static void update_status_bar(struct curve_server *server);
static void focus_view(struct curve_view *view);
static void view_update_decoration(struct curve_view *view);
static void arrange_layer_surfaces(struct curve_server *server, struct wlr_output *output);
static void update_output_manager_config(struct curve_server *server);

/* ---------- Custom Pixman-backed wlr_buffer ---------- */

static void pixel_buffer_destroy(struct wlr_buffer *wlr_buf) {
	struct curve_pixel_buffer *buf = wl_container_of(wlr_buf, buf, base);
	free(buf->pixels);
	free(buf);
}

static bool pixel_buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buf,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct curve_pixel_buffer *buf = wl_container_of(wlr_buf, buf, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = buf->pixels;
	*format = buf->format;
	*stride = buf->stride;
	return true;
}

static void pixel_buffer_end_data_ptr_access(struct wlr_buffer *wlr_buf) {
	(void)wlr_buf;
}

static const struct wlr_buffer_impl pixel_buffer_impl = {
	.destroy = pixel_buffer_destroy,
	.begin_data_ptr_access = pixel_buffer_begin_data_ptr_access,
	.end_data_ptr_access = pixel_buffer_end_data_ptr_access,
};

static struct curve_pixel_buffer *pixel_buffer_create(int width, int height) {
	if (width <= 0 || height <= 0) {
		return NULL;
	}
	struct curve_pixel_buffer *buf = calloc(1, sizeof(*buf));
	if (!buf) {
		return NULL;
	}
	size_t stride = (size_t)width * 4;
	buf->pixels = calloc((size_t)height, stride);
	if (!buf->pixels) {
		free(buf);
		return NULL;
	}
	buf->stride = stride;
	buf->format = DRM_FORMAT_ARGB8888;
	wlr_buffer_init(&buf->base, &pixel_buffer_impl, width, height);
	return buf;
}

/* ---------- UTF-8 & fcft + pixman text rendering ---------- */

static uint32_t utf8_next(const char **p) {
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
	return 0xfffd;
}

static void fill_rect_argb(uint32_t *pixels, int buf_w, int buf_h,
		int x, int y, int w, int h, uint32_t argb) {
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w) > buf_w ? buf_w : (x + w);
	int y1 = (y + h) > buf_h ? buf_h : (y + h);
	for (int row = y0; row < y1; row++) {
		uint32_t *dst = pixels + (size_t)row * (size_t)buf_w + x0;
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
	if (!font || !text) {
		return 0;
	}
	int width = 0;
	const char *p = text;
	uint32_t cp;
	while ((cp = utf8_next(&p)) != 0) {
		const struct fcft_glyph *glyph = fcft_rasterize_char_utf32(
			font, cp, FCFT_SUBPIXEL_NONE);
		if (glyph) {
			width += glyph->advance.x;
		}
	}
	return width;
}

static int draw_text(pixman_image_t *dst, struct fcft_font *font,
		const char *text, int x, int baseline_y, int max_x, uint32_t argb) {
	if (!dst || !font || !text || !*text || x >= max_x) {
		return x;
	}
	pixman_color_t pcol = argb_to_pixman(argb);
	pixman_image_t *src = pixman_image_create_solid_fill(&pcol);
	if (!src) {
		return x;
	}

	int pen_x = x;
	const char *p = text;
	uint32_t cp;
	while ((cp = utf8_next(&p)) != 0) {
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

/* ---------- Utility helpers ---------- */

static struct wlr_output *primary_output(struct curve_server *server) {
	if (wl_list_empty(&server->outputs)) {
		return NULL;
	}
	struct curve_output *out = wl_container_of(server->outputs.next, out, link);
	return out->wlr_output;
}

static void get_primary_output_size(struct curve_server *server, int *w, int *h) {
	struct wlr_output *out = primary_output(server);
	if (out) {
		wlr_output_effective_resolution(out, w, h);
	} else {
		*w = 1024;
		*h = 768;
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
		pid_t grand = fork();
		if (grand == 0) {
			execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		_exit(grand < 0 ? 127 : 0);
	} else if (pid > 0) {
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
			/* reap intermediate double-fork child without touching wlroots children */
		}
	}
}

static struct wlr_surface *view_surface(struct curve_view *view) {
	if (!view) {
		return NULL;
	}
	if (view->type == CURVE_VIEW_XWAYLAND) {
		return view->xsurface ? view->xsurface->surface : NULL;
	}
	return (view->xdg_toplevel && view->xdg_toplevel->base)
		? view->xdg_toplevel->base->surface : NULL;
}

static void view_set_activated(struct curve_view *view, bool activated) {
	if (!view) {
		return;
	}
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface) {
			wlr_xwayland_surface_activate(view->xsurface, activated);
			if (activated) {
				wlr_xwayland_surface_restack(view->xsurface, NULL, XCB_STACK_MODE_ABOVE);
			}
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_activated(view->xdg_toplevel, activated);
	}
}

static void view_set_maximized(struct curve_view *view, bool maximized) {
	if (!view) {
		return;
	}
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface) {
			wlr_xwayland_surface_set_maximized(view->xsurface, maximized);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, maximized);
	}
}

static void view_configure_geometry(struct curve_view *view, int w, int h) {
	if (!view) {
		return;
	}
	if (w < MIN_WIN_WIDTH) w = MIN_WIN_WIDTH;
	if (h < MIN_WIN_HEIGHT) h = MIN_WIN_HEIGHT;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface) {
			wlr_xwayland_surface_configure(view->xsurface,
				(int16_t)(view->x + BORDER_WIDTH),
				(int16_t)(view->y + BORDER_WIDTH + TITLEBAR_HEIGHT),
				(uint16_t)w, (uint16_t)h);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, w, h);
	}
}

static void view_close(struct curve_view *view) {
	if (!view) {
		return;
	}
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface) {
			wlr_xwayland_surface_close(view->xsurface);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_send_close(view->xdg_toplevel);
	}
}

static void view_get_geometry(struct curve_view *view, struct wlr_box *geo) {
	memset(geo, 0, sizeof(*geo));
	if (!view) {
		return;
	}
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface) {
			if (view->xsurface->surface &&
					view->xsurface->surface->current.width > 0 &&
					view->xsurface->surface->current.height > 0) {
				geo->width = view->xsurface->surface->current.width;
				geo->height = view->xsurface->surface->current.height;
			} else {
				geo->width = view->xsurface->width;
				geo->height = view->xsurface->height;
			}
		}
	} else if (view->xdg_toplevel && view->xdg_toplevel->base) {
		wlr_xdg_surface_get_geometry(view->xdg_toplevel->base, geo);
	}
}

static const char *view_title_str(struct curve_view *view) {
	if (!view) {
		return "Window";
	}
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->title && view->xsurface->title[0] != '\0') {
			return view->xsurface->title;
		}
		if (view->xsurface && view->xsurface->class && view->xsurface->class[0] != '\0') {
			return view->xsurface->class;
		}
		return "Window";
	}
	if (view->xdg_toplevel && view->xdg_toplevel->title &&
			view->xdg_toplevel->title[0] != '\0') {
		return view->xdg_toplevel->title;
	}
	if (view->xdg_toplevel && view->xdg_toplevel->app_id &&
			view->xdg_toplevel->app_id[0] != '\0') {
		return view->xdg_toplevel->app_id;
	}
	return "Window";
}

static struct curve_view *focused_view(struct curve_server *server) {
	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v->mapped && v->focused) {
			return v;
		}
	}
	return NULL;
}

/* ---------- Top Status Bar Rendering ---------- */

static void format_utc_clock(char *buf, size_t len) {
	time_t now = time(NULL);
	struct tm tm_utc;
	if (gmtime_r(&now, &tm_utc)) {
		snprintf(buf, len, "%02d:%02d UTC", tm_utc.tm_hour, tm_utc.tm_min);
	} else {
		snprintf(buf, len, "--:-- UTC");
	}
}

static void update_status_bar(struct curve_server *server) {
	int out_w, out_h;
	get_primary_output_size(server, &out_w, &out_h);
	if (out_w <= 0) {
		return;
	}

	struct curve_pixel_buffer *buf = pixel_buffer_create(out_w, BAR_HEIGHT);
	if (!buf) {
		return;
	}

	/* Warm deep charcoal bar background + #EA8383 bottom accent line */
	fill_rect_argb(buf->pixels, out_w, BAR_HEIGHT, 0, 0, out_w, BAR_HEIGHT - 1, 0xff161214);
	fill_rect_argb(buf->pixels, out_w, BAR_HEIGHT, 0, BAR_HEIGHT - 1, out_w, 1, 0xffea8383);

	pixman_image_t *dst = pixman_image_create_bits(
		PIXMAN_a8r8g8b8, out_w, BAR_HEIGHT, buf->pixels, (int)buf->stride);
	if (dst) {
		struct fcft_font *f_main = server->font;
		struct fcft_font *f_bold = server->font_bold ? server->font_bold : server->font;

		int baseline = BAR_HEIGHT / 2 + 4;
		if (f_main) {
			baseline = (BAR_HEIGHT - 1 + f_main->ascent - f_main->descent) / 2;
		}

		/* Left: Curve Linux pill badge with Pebble Curve glyph (#EA8383) */
		const char *logo_icon = PEBBLE_CURVE;
		const char *brand = "Curve Linux";
		int logo_w = measure_text(f_main, logo_icon);
		int brand_w = measure_text(f_bold, brand);
		int logo_gap = (logo_w > 0) ? 5 : 0;
		int badge_x = 8;
		int badge_w = logo_w + logo_gap + (brand_w > 0 ? brand_w : 88) + 20;
		fill_rect_argb(buf->pixels, out_w, BAR_HEIGHT, badge_x, 4, badge_w, BAR_HEIGHT - 9, 0xff2e2022);
		fill_rect_argb(buf->pixels, out_w, BAR_HEIGHT, badge_x, 4, 3, BAR_HEIGHT - 9, 0xffea8383);
		int badge_tx = badge_x + 10;
		if (logo_w > 0) {
			draw_text(dst, f_main, logo_icon, badge_tx, baseline, badge_x + badge_w - 4, 0xffea8383);
			badge_tx += logo_w + logo_gap;
		}
		draw_text(dst, f_bold, brand, badge_tx, baseline, badge_x + badge_w - 4, 0xfffdf2f2);

		/* Far right: clickable [Logout] button/pill (#EA8383 accent on #181416 charcoal) */
		const char *logout_icon = PEBBLE_LOGOUT;
		const char *logout_lbl = "Logout";
		int logout_iw = measure_text(f_main, logout_icon);
		int logout_tw = measure_text(f_bold, logout_lbl);
		int logout_gap = (logout_iw > 0) ? 5 : 0;
		int logout_total = logout_iw + logout_gap + (logout_tw > 0 ? logout_tw : 50);
		int btn_w = logout_total + 18;
		int btn_h = BAR_HEIGHT - 9;
		int btn_y = 4;
		int btn_x = out_w - btn_w - 8;
		if (btn_x < 0) {
			btn_x = 0;
		}
		fill_rect_argb(buf->pixels, out_w, BAR_HEIGHT, btn_x, btn_y, btn_w, btn_h, 0xffea8383);
		if (btn_w > 2 && btn_h > 2) {
			fill_rect_argb(buf->pixels, out_w, BAR_HEIGHT,
				btn_x + 1, btn_y + 1, btn_w - 2, btn_h - 2, 0xff181416);
		}
		int btn_tx = btn_x + (btn_w - logout_total) / 2;
		if (logout_iw > 0) {
			draw_text(dst, f_main, logout_icon, btn_tx, baseline, btn_x + btn_w - 3, 0xffea8383);
			btn_tx += logout_iw + logout_gap;
		}
		draw_text(dst, f_bold, logout_lbl, btn_tx, baseline, btn_x + btn_w - 3, 0xffea8383);
		server->logout_btn_x = btn_x;

		/* Right: Pebble keybinding cues + UTC clock */
		char clock_str[16];
		format_utc_clock(clock_str, sizeof(clock_str));
		snprintf(server->last_clock, sizeof(server->last_clock), "%s", clock_str);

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
			/* Narrow display fallback: clock only */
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

		/* Center: active window title with Pebble workspace cue */
		struct curve_view *fv = focused_view(server);
		const char *title = fv ? view_title_str(fv) : "Curve Desktop";
		int left_bound = badge_x + badge_w + 16;
		int right_bound = (right_x > badge_x + badge_w + 8 ? right_x : btn_x) - 16;
		if (right_bound > left_bound + 40) {
			const char *win_icon = fv ? PEBBLE_WS_ACTIVE : NULL;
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
				fv ? 0xfff5eaea : 0xff9a8588);
		}

		pixman_image_unref(dst);
	}

	if (!server->bar_node) {
		server->bar_node = wlr_scene_buffer_create(server->layer_bar, &buf->base);
		wlr_scene_node_set_position(&server->bar_node->node, 0, 0);
	} else {
		wlr_scene_buffer_set_buffer(server->bar_node, &buf->base);
	}
	server->bar_width = out_w;
	wlr_buffer_drop(&buf->base);
}

static int clock_timer_callback(void *data) {
	struct curve_server *server = data;
	char now_clock[16];
	format_utc_clock(now_clock, sizeof(now_clock));
	if (strcmp(now_clock, server->last_clock) != 0) {
		update_status_bar(server);
	}
	wl_event_source_timer_update(server->clock_timer, CLOCK_TIMER_MS);
	return 0;
}

/* ---------- Window Decorations ---------- */

static void view_update_decoration(struct curve_view *view) {
	if (!view || !view->frame_tree) {
		return;
	}
	struct wlr_box geo = {0};
	view_get_geometry(view, &geo);
	int w = geo.width > 0 ? geo.width : (view->width > 0 ? view->width : 640);
	int h = geo.height > 0 ? geo.height : (view->height > 0 ? view->height : 400);
	view->width = w;
	view->height = h;
	view->geo_x = geo.x;
	view->geo_y = geo.y;

	int total_w = w + 2 * BORDER_WIDTH;
	int total_h = h + TITLEBAR_HEIGHT + 2 * BORDER_WIDTH;
	const float *bcol = view->focused ? COLOR_BORDER_ACTIVE : COLOR_BORDER_INACTIVE;

	/* 4 perimeter border rects strictly framing geo.width x geo.height */
	wlr_scene_node_set_position(&view->border[0]->node, 0, 0);
	wlr_scene_rect_set_size(view->border[0], total_w, BORDER_WIDTH);
	wlr_scene_rect_set_color(view->border[0], bcol);

	wlr_scene_node_set_position(&view->border[1]->node, 0, total_h - BORDER_WIDTH);
	wlr_scene_rect_set_size(view->border[1], total_w, BORDER_WIDTH);
	wlr_scene_rect_set_color(view->border[1], bcol);

	wlr_scene_node_set_position(&view->border[2]->node, 0, BORDER_WIDTH);
	wlr_scene_rect_set_size(view->border[2], BORDER_WIDTH, total_h - 2 * BORDER_WIDTH);
	wlr_scene_rect_set_color(view->border[2], bcol);

	wlr_scene_node_set_position(&view->border[3]->node, total_w - BORDER_WIDTH, BORDER_WIDTH);
	wlr_scene_rect_set_size(view->border[3], BORDER_WIDTH, total_h - 2 * BORDER_WIDTH);
	wlr_scene_rect_set_color(view->border[3], bcol);

	/*
	 * Place the client content tree at (BORDER_WIDTH, BORDER_WIDTH + TITLEBAR_HEIGHT)
	 * so both XDG toplevels (with CSD geometry already offset by wlroots) and
	 * managed XWayland surfaces sit pixel-perfectly inside the SSD frame.
	 */
	if (view->xdg_tree) {
		wlr_scene_node_set_position(&view->xdg_tree->node,
			BORDER_WIDTH, BORDER_WIDTH + TITLEBAR_HEIGHT);
	} else if (view->content_tree) {
		wlr_scene_node_set_position(&view->content_tree->node,
			BORDER_WIDTH, BORDER_WIDTH + TITLEBAR_HEIGHT);
	}

	/* Render titlebar via pixman + fcft */
	struct curve_pixel_buffer *tb = pixel_buffer_create(w, TITLEBAR_HEIGHT);
	if (tb) {
		uint32_t bg = view->focused ? 0xff2b1f21 : 0xff1e181a;
		uint32_t sep = view->focused ? 0xff5e3a3c : 0xff382c2e;
		uint32_t dot = view->focused ? 0xffea8383 : 0xff6b5659;
		uint32_t fg = view->focused ? 0xfffdf2f2 : 0xffa89496;

		fill_rect_argb(tb->pixels, w, TITLEBAR_HEIGHT, 0, 0, w, TITLEBAR_HEIGHT - 1, bg);
		fill_rect_argb(tb->pixels, w, TITLEBAR_HEIGHT, 0, TITLEBAR_HEIGHT - 1, w, 1, sep);
		/* Subtle status dot on left of titlebar */
		if (w > 24) {
			fill_rect_argb(tb->pixels, w, TITLEBAR_HEIGHT, 10, (TITLEBAR_HEIGHT - 8) / 2, 8, 8, dot);
		}

		pixman_image_t *dst = pixman_image_create_bits(
			PIXMAN_a8r8g8b8, w, TITLEBAR_HEIGHT, tb->pixels, (int)tb->stride);
		if (dst) {
			struct fcft_font *font = view->server->font;
			int baseline = TITLEBAR_HEIGHT / 2 + 4;
			if (font) {
				baseline = (TITLEBAR_HEIGHT - 1 + font->ascent - font->descent) / 2;
			}
			const char *title = view_title_str(view);
			draw_text(dst, font, title, 26, baseline, w - 10, fg);
			pixman_image_unref(dst);
		}

		wlr_scene_buffer_set_buffer(view->titlebar_node, &tb->base);
		wlr_scene_node_set_position(&view->titlebar_node->node, BORDER_WIDTH, BORDER_WIDTH);
		wlr_buffer_drop(&tb->base);
	}
}

/* ---------- Focus & Window Management ---------- */

static void focus_view(struct curve_view *view) {
	if (!view || !view->mapped) {
		return;
	}
	struct curve_server *server = view->server;
	if (server->focused_layer) {
		/* Exclusive/on-demand layer shell (e.g. fuzzel) holds keyboard focus. */
		return;
	}

	struct wlr_seat *seat = server->seat;
	struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	struct wlr_surface *surface = view_surface(view);
	if (!surface) {
		return;
	}

	if (prev_surface && prev_surface != surface) {
		bool found_prev = false;
		struct curve_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (view_surface(v) == prev_surface) {
				v->focused = false;
				view_set_activated(v, false);
				view_update_decoration(v);
				found_prev = true;
				break;
			}
		}
		if (!found_prev) {
			struct wlr_xwayland_surface *prev_x =
				wlr_xwayland_surface_try_from_wlr_surface(prev_surface);
			if (prev_x) {
				wlr_xwayland_surface_activate(prev_x, false);
			}
		}
	}

	wlr_scene_node_raise_to_top(&view->frame_tree->node);
	wl_list_remove(&view->link);
	wl_list_insert(&server->views, &view->link);

	view->focused = true;
	view_set_activated(view, true);
	view_update_decoration(view);

	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
	if (keyboard) {
		wlr_seat_keyboard_notify_enter(seat, surface,
			keyboard->keycodes, keyboard->num_keycodes, &keyboard->modifiers);
	}
	update_status_bar(server);
}

static void focus_topmost_view(struct curve_server *server) {
	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v->mapped) {
			focus_view(v);
			return;
		}
	}
	wlr_seat_keyboard_clear_focus(server->seat);
	update_status_bar(server);
}

static void toggle_maximize(struct curve_view *view) {
	if (!view || !view->mapped) {
		return;
	}
	int out_w, out_h;
	get_primary_output_size(view->server, &out_w, &out_h);

	if (!view->maximized) {
		view->saved_box.x = view->x;
		view->saved_box.y = view->y;
		view->saved_box.width = view->width;
		view->saved_box.height = view->height;
		view->maximized = true;

		int new_w = out_w - 2 * BORDER_WIDTH;
		int new_h = out_h - BAR_HEIGHT - TITLEBAR_HEIGHT - 2 * BORDER_WIDTH;
		if (new_w < MIN_WIN_WIDTH) new_w = MIN_WIN_WIDTH;
		if (new_h < MIN_WIN_HEIGHT) new_h = MIN_WIN_HEIGHT;

		view->x = 0;
		view->y = BAR_HEIGHT;
		wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
		view_set_maximized(view, true);
		view_configure_geometry(view, new_w, new_h);
	} else {
		view->maximized = false;
		view->x = view->saved_box.x;
		view->y = view->saved_box.y;
		if (view->y < BAR_HEIGHT) {
			view->y = BAR_HEIGHT;
		}
		wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
		view_set_maximized(view, false);
		view_configure_geometry(view,
			view->saved_box.width > 0 ? view->saved_box.width : 800,
			view->saved_box.height > 0 ? view->saved_box.height : 500);
	}
}

/* ---------- Keyboard Handling ---------- */

static void keyboard_handle_modifiers(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
	wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(keyboard->server->seat,
		&keyboard->wlr_keyboard->modifiers);
}

static bool handle_media_key(uint32_t mods, xkb_keysym_t sym, uint32_t evdev_code) {
	bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;

	switch (sym) {
	case XKB_KEY_XF86AudioRaiseVolume:
		spawn_command(HOTKEY_BIN " vol-up");
		return true;
	case XKB_KEY_XF86AudioLowerVolume:
		spawn_command(HOTKEY_BIN " vol-down");
		return true;
	case XKB_KEY_XF86AudioMute:
		spawn_command(HOTKEY_BIN " vol-mute");
		return true;
	case XKB_KEY_XF86AudioMicMute:
		spawn_command(HOTKEY_BIN " mic-mute");
		return true;
	case XKB_KEY_XF86MonBrightnessUp:
		spawn_command(HOTKEY_BIN " bright-up");
		return true;
	case XKB_KEY_XF86MonBrightnessDown:
		spawn_command(HOTKEY_BIN " bright-down");
		return true;
	case XKB_KEY_Print:
	case XKB_KEY_Sys_Req:
		spawn_command(shift ? HOTKEY_BIN " screenshot-region" : HOTKEY_BIN " screenshot");
		return true;
	default:
		break;
	}

	switch (evdev_code) {
	case KEY_VOLUMEUP:
		spawn_command(HOTKEY_BIN " vol-up");
		return true;
	case KEY_VOLUMEDOWN:
		spawn_command(HOTKEY_BIN " vol-down");
		return true;
	case KEY_MUTE:
		spawn_command(HOTKEY_BIN " vol-mute");
		return true;
	case KEY_MICMUTE:
		spawn_command(HOTKEY_BIN " mic-mute");
		return true;
	case KEY_BRIGHTNESSUP:
		spawn_command(HOTKEY_BIN " bright-up");
		return true;
	case KEY_BRIGHTNESSDOWN:
		spawn_command(HOTKEY_BIN " bright-down");
		return true;
	case KEY_SYSRQ:
		spawn_command(shift ? HOTKEY_BIN " screenshot-region" : HOTKEY_BIN " screenshot");
		return true;
	default:
		return false;
	}
}

static bool handle_keybinding(struct curve_server *server, uint32_t mods, xkb_keysym_t sym) {
	bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;

	if (shift && (sym == XKB_KEY_E || sym == XKB_KEY_e)) {
		wl_display_terminate(server->wl_display);
		return true;
	}
	if (shift && (sym == XKB_KEY_L || sym == XKB_KEY_l)) {
		spawn_command(HOTKEY_BIN " lock");
		return true;
	}
	if (shift) {
		return false;
	}

	switch (sym) {
	case XKB_KEY_Return: {
		const char *term = getenv("TERMINAL");
		spawn_command((term && *term) ? term : "foot");
		return true;
	}
	case XKB_KEY_d:
	case XKB_KEY_D: {
		const char *menu = getenv("MENU");
		spawn_command((menu && *menu) ? menu : "fuzzel");
		return true;
	}
	case XKB_KEY_q:
	case XKB_KEY_Q: {
		struct curve_view *fv = focused_view(server);
		if (fv) {
			view_close(fv);
		}
		return true;
	}
	case XKB_KEY_f:
	case XKB_KEY_F: {
		struct curve_view *fv = focused_view(server);
		if (fv) {
			toggle_maximize(fv);
		}
		return true;
	}
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab: {
		if (wl_list_length(&server->views) < 2) {
			return true;
		}
		struct curve_view *next = wl_container_of(server->views.prev, next, link);
		if (next->mapped) {
			focus_view(next);
		}
		return true;
	}
	default:
		return false;
	}
}

static void keyboard_handle_key(struct wl_listener *listener, void *data) {
	struct curve_keyboard *keyboard = wl_container_of(listener, keyboard, key);
	struct curve_server *server = keyboard->server;
	struct wlr_keyboard_key_event *event = data;

	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}

	uint32_t keycode = event->keycode + 8;
	const xkb_keysym_t *syms;
	int nsyms = xkb_state_key_get_syms(
		keyboard->wlr_keyboard->xkb_state, keycode, &syms);

	bool handled = false;
	uint32_t mods = wlr_keyboard_get_modifiers(keyboard->wlr_keyboard);
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		unsigned int vt = 0;
		for (int i = 0; i < nsyms; i++) {
			if (syms[i] >= XKB_KEY_XF86Switch_VT_1 &&
					syms[i] <= XKB_KEY_XF86Switch_VT_12) {
				vt = (unsigned int)(syms[i] - XKB_KEY_XF86Switch_VT_1 + 1);
				break;
			}
		}
		if (vt == 0 && (mods & WLR_MODIFIER_CTRL) && (mods & WLR_MODIFIER_ALT)) {
			for (int i = 0; i < nsyms; i++) {
				if (syms[i] >= XKB_KEY_F1 && syms[i] <= XKB_KEY_F12) {
					vt = (unsigned int)(syms[i] - XKB_KEY_F1 + 1);
					break;
				}
			}
			if (vt == 0) {
				if (event->keycode >= KEY_F1 && event->keycode <= KEY_F10) {
					vt = (unsigned int)(event->keycode - KEY_F1 + 1);
				} else if (event->keycode == KEY_F11) {
					vt = 11;
				} else if (event->keycode == KEY_F12) {
					vt = 12;
				}
			}
		}
		if (vt >= 1 && vt <= 12) {
			if (server->session) {
				wlr_session_change_vt(server->session, vt);
			}
			return;
		}
		for (int i = 0; i < nsyms; i++) {
			if (handle_media_key(mods, syms[i], 0)) {
				handled = true;
				break;
			}
		}
		if (!handled && handle_media_key(mods, XKB_KEY_NoSymbol, event->keycode)) {
			handled = true;
		}
	}
	if (!handled && (mods & WLR_MODIFIER_ALT) && event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		for (int i = 0; i < nsyms; i++) {
			if (handle_keybinding(server, mods, syms[i])) {
				handled = true;
				break;
			}
		}
	}

	if (!handled) {
		wlr_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
		wlr_seat_keyboard_notify_key(server->seat, event->time_msec,
			event->keycode, event->state);
	}
}

static void keyboard_handle_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
	wl_list_remove(&keyboard->modifiers.link);
	wl_list_remove(&keyboard->key.link);
	wl_list_remove(&keyboard->destroy.link);
	wl_list_remove(&keyboard->link);
	free(keyboard);
}

static void server_new_keyboard(struct curve_server *server,
		struct wlr_input_device *device) {
	struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);

	struct curve_keyboard *keyboard = calloc(1, sizeof(*keyboard));
	if (!keyboard) {
		return;
	}
	keyboard->server = server;
	keyboard->wlr_keyboard = wlr_keyboard;

	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (ctx) {
		struct xkb_keymap *keymap = xkb_keymap_new_from_names(
			ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
		if (keymap) {
			wlr_keyboard_set_keymap(wlr_keyboard, keymap);
			xkb_keymap_unref(keymap);
		}
		xkb_context_unref(ctx);
	}
	wlr_keyboard_set_repeat_info(wlr_keyboard, 25, 400);

	keyboard->modifiers.notify = keyboard_handle_modifiers;
	wl_signal_add(&wlr_keyboard->events.modifiers, &keyboard->modifiers);
	keyboard->key.notify = keyboard_handle_key;
	wl_signal_add(&wlr_keyboard->events.key, &keyboard->key);
	keyboard->destroy.notify = keyboard_handle_destroy;
	wl_signal_add(&device->events.destroy, &keyboard->destroy);

	wlr_seat_set_keyboard(server->seat, wlr_keyboard);
	wl_list_insert(&server->keyboards, &keyboard->link);
}

static void server_new_input(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_input);
	struct wlr_input_device *device = data;

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		server_new_keyboard(server, device);
		break;
	case WLR_INPUT_DEVICE_POINTER:
	case WLR_INPUT_DEVICE_TOUCH:
	case WLR_INPUT_DEVICE_TABLET:
		wlr_cursor_attach_input_device(server->cursor, device);
		break;
	default:
		break;
	}

	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	wlr_seat_set_capabilities(server->seat, caps);
}

static void seat_request_cursor(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	if (server->seat->pointer_state.focused_client == event->seat_client) {
		wlr_cursor_set_surface(server->cursor, event->surface,
			event->hotspot_x, event->hotspot_y);
	}
}

static void seat_request_set_selection(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, request_set_selection);
	struct wlr_seat_request_set_selection_event *event = data;
	wlr_seat_set_selection(server->seat, event->source, event->serial);
}

/* ---------- Pointer Hit-Testing & Interactive Move/Resize ---------- */

static struct wlr_surface *layer_surface_at(struct wlr_scene_tree *tree,
		double lx, double ly, double *sx, double *sy) {
	struct wlr_scene_node *node = wlr_scene_node_at(&tree->node, lx, ly, sx, sy);
	if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}
	struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
	return ss ? ss->surface : NULL;
}

static struct curve_view *desktop_view_at(struct curve_server *server,
		double lx, double ly, struct wlr_surface **surface,
		double *sx, double *sy, bool *on_titlebar) {
	*surface = NULL;
	*on_titlebar = false;

	struct wlr_scene_node *node = wlr_scene_node_at(
		&server->layer_windows->node, lx, ly, sx, sy);
	if (!node) {
		return NULL;
	}

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
		struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
		if (ss) {
			*surface = ss->surface;
		}
	}

	struct wlr_scene_tree *tree = node->parent;
	while (tree && !tree->node.data) {
		tree = tree->node.parent;
	}
	if (!tree) {
		return NULL;
	}
	struct curve_view *view = tree->node.data;
	if (!*surface && node == &view->titlebar_node->node) {
		*on_titlebar = true;
	}
	return view;
}

static void reset_cursor_mode(struct curve_server *server) {
	server->cursor_mode = CURVE_CURSOR_PASSTHROUGH;
	server->grabbed_view = NULL;
}

static void begin_interactive(struct curve_view *view,
		enum curve_cursor_mode mode, uint32_t edges) {
	if (!view || !view->mapped) {
		return;
	}
	struct curve_server *server = view->server;
	if (view->maximized) {
		toggle_maximize(view);
	}
	server->grabbed_view = view;
	server->cursor_mode = mode;

	if (mode == CURVE_CURSOR_MOVE) {
		server->grab_x = server->cursor->x - view->x;
		server->grab_y = server->cursor->y - view->y;
	} else {
		struct wlr_box geo = {0};
		view_get_geometry(view, &geo);
		if (geo.width <= 0) geo.width = view->width;
		if (geo.height <= 0) geo.height = view->height;

		int content_x = view->x + BORDER_WIDTH;
		int content_y = view->y + BORDER_WIDTH + TITLEBAR_HEIGHT;
		double bx = content_x + ((edges & WLR_EDGE_RIGHT) ? geo.width : 0);
		double by = content_y + ((edges & WLR_EDGE_BOTTOM) ? geo.height : 0);
		server->grab_x = server->cursor->x - bx;
		server->grab_y = server->cursor->y - by;
		server->grab_geobox.x = content_x;
		server->grab_geobox.y = content_y;
		server->grab_geobox.width = geo.width;
		server->grab_geobox.height = geo.height;
		server->resize_edges = edges;
	}
}

static void process_cursor_move(struct curve_server *server) {
	struct curve_view *view = server->grabbed_view;
	if (!view) {
		return;
	}
	int nx = (int)(server->cursor->x - server->grab_x);
	int ny = (int)(server->cursor->y - server->grab_y);
	if (ny < BAR_HEIGHT) {
		ny = BAR_HEIGHT;
	}
	view->x = nx;
	view->y = ny;
	wlr_scene_node_set_position(&view->frame_tree->node, nx, ny);
	if (view->type == CURVE_VIEW_XWAYLAND) {
		view_configure_geometry(view, view->width, view->height);
	}
}

static void process_cursor_resize(struct curve_server *server) {
	struct curve_view *view = server->grabbed_view;
	if (!view) {
		return;
	}
	double bx = server->cursor->x - server->grab_x;
	double by = server->cursor->y - server->grab_y;
	int left = server->grab_geobox.x;
	int right = server->grab_geobox.x + server->grab_geobox.width;
	int top = server->grab_geobox.y;
	int bottom = server->grab_geobox.y + server->grab_geobox.height;

	if (server->resize_edges & WLR_EDGE_TOP) {
		top = (int)by;
		if (top > bottom - MIN_WIN_HEIGHT) top = bottom - MIN_WIN_HEIGHT;
		if (top < BAR_HEIGHT + BORDER_WIDTH + TITLEBAR_HEIGHT) {
			top = BAR_HEIGHT + BORDER_WIDTH + TITLEBAR_HEIGHT;
		}
	} else if (server->resize_edges & WLR_EDGE_BOTTOM) {
		bottom = (int)by;
		if (bottom < top + MIN_WIN_HEIGHT) bottom = top + MIN_WIN_HEIGHT;
	}
	if (server->resize_edges & WLR_EDGE_LEFT) {
		left = (int)bx;
		if (left > right - MIN_WIN_WIDTH) left = right - MIN_WIN_WIDTH;
	} else if (server->resize_edges & WLR_EDGE_RIGHT) {
		right = (int)bx;
		if (right < left + MIN_WIN_WIDTH) right = left + MIN_WIN_WIDTH;
	}

	view->x = left - BORDER_WIDTH;
	view->y = top - BORDER_WIDTH - TITLEBAR_HEIGHT;
	wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
	view_configure_geometry(view, right - left, bottom - top);
}

static void process_cursor_motion(struct curve_server *server, uint32_t time_msec) {
	if (server->cursor_mode == CURVE_CURSOR_MOVE) {
		process_cursor_move(server);
		return;
	}
	if (server->cursor_mode == CURVE_CURSOR_RESIZE) {
		process_cursor_resize(server);
		return;
	}

	double sx = 0, sy = 0;
	struct wlr_surface *surface = NULL;

	/* Check overlay, top layer-shell, and XWayland override-redirect surfaces first */
	surface = layer_surface_at(server->layer_overlay,
		server->cursor->x, server->cursor->y, &sx, &sy);
	if (!surface) {
		surface = layer_surface_at(server->layer_top,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!surface && server->layer_xwayland_or) {
		surface = layer_surface_at(server->layer_xwayland_or,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!surface) {
		bool on_titlebar = false;
		desktop_view_at(server, server->cursor->x, server->cursor->y,
			&surface, &sx, &sy, &on_titlebar);
	}
	if (!surface) {
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
		wlr_seat_pointer_clear_focus(server->seat);
		return;
	}

	wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
	wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
}

static void server_cursor_motion(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *event = data;
	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}
	wlr_cursor_move(server->cursor, &event->pointer->base,
		event->delta_x, event->delta_y);
	process_cursor_motion(server, event->time_msec);
}

static void server_cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;
	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}
	wlr_cursor_warp_absolute(server->cursor, &event->pointer->base,
		event->x, event->y);
	process_cursor_motion(server, event->time_msec);
}

static void server_cursor_button(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *event = data;

	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}

	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		reset_cursor_mode(server);
		wlr_seat_pointer_notify_button(server->seat,
			event->time_msec, event->button, event->state);
		return;
	}

	/* Check overlay, top layer-shell, and XWayland override-redirect surfaces first */
	double sx = 0, sy = 0;
	struct wlr_surface *ls = layer_surface_at(server->layer_overlay,
		server->cursor->x, server->cursor->y, &sx, &sy);
	if (!ls) {
		ls = layer_surface_at(server->layer_top,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!ls && server->layer_xwayland_or) {
		ls = layer_surface_at(server->layer_xwayland_or,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (ls) {
		wlr_seat_pointer_notify_button(server->seat,
			event->time_msec, event->button, event->state);
		return;
	}

	/* Top-right status bar [Logout] button */
	if (event->button == BTN_LEFT &&
			server->cursor->y >= 0 && server->cursor->y < BAR_HEIGHT &&
			server->logout_btn_x > 0 &&
			server->cursor->x >= server->logout_btn_x &&
			server->cursor->x <= server->bar_width) {
		spawn_command("/usr/bin/curve-logout");
		return;
	}

	struct wlr_surface *surface = NULL;
	bool on_titlebar = false;
	struct curve_view *view = desktop_view_at(server,
		server->cursor->x, server->cursor->y, &surface, &sx, &sy, &on_titlebar);

	if (view) {
		focus_view(view);
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
		uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;

		if (event->button == BTN_LEFT && ((mods & WLR_MODIFIER_ALT) || on_titlebar)) {
			begin_interactive(view, CURVE_CURSOR_MOVE, 0);
			return;
		}
		if (event->button == BTN_RIGHT && (mods & WLR_MODIFIER_ALT)) {
			uint32_t edges = WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
			int cx = view->x + BORDER_WIDTH + view->width / 2;
			int cy = view->y + BORDER_WIDTH + TITLEBAR_HEIGHT + view->height / 2;
			edges = (server->cursor->x < cx ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT) |
				(server->cursor->y < cy ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
			begin_interactive(view, CURVE_CURSOR_RESIZE, edges);
			return;
		}
	}

	wlr_seat_pointer_notify_button(server->seat,
		event->time_msec, event->button, event->state);
}

static void server_cursor_axis(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, cursor_axis);
	struct wlr_pointer_axis_event *event = data;
	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}
	wlr_seat_pointer_notify_axis(server->seat, event->time_msec,
		event->orientation, event->delta, event->delta_discrete,
		event->source, event->relative_direction);
}

static void server_cursor_frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_server *server = wl_container_of(listener, server, cursor_frame);
	wlr_seat_pointer_notify_frame(server->seat);
}

/* ---------- XDG Toplevel & Popup ---------- */

static void view_place_initial(struct curve_view *view) {
	struct curve_server *server = view->server;
	int out_w, out_h;
	get_primary_output_size(server, &out_w, &out_h);

	int win_w = out_w - 120;
	int win_h = out_h - BAR_HEIGHT - TITLEBAR_HEIGHT - 2 * BORDER_WIDTH - 80;
	if (win_w > 920) win_w = 920;
	if (win_h > 560) win_h = 560;
	if (win_w < MIN_WIN_WIDTH) win_w = MIN_WIN_WIDTH;
	if (win_h < MIN_WIN_HEIGHT) win_h = MIN_WIN_HEIGHT;

	int step = (server->cascade_idx++ % 6) * 28;
	int x = (out_w - (win_w + 2 * BORDER_WIDTH)) / 2 + step - 40;
	int y = BAR_HEIGHT + 28 + step;
	if (x < 16) x = 16;
	if (y < BAR_HEIGHT + 8) y = BAR_HEIGHT + 8;
	if (x + win_w + 2 * BORDER_WIDTH > out_w) x = 16;
	if (y + win_h + TITLEBAR_HEIGHT + 2 * BORDER_WIDTH > out_h) y = BAR_HEIGHT + 16;

	view->x = x;
	view->y = y;
	view->width = win_w;
	view->height = win_h;
	wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
}

static void xdg_toplevel_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, map);
	view->mapped = true;
	wl_list_insert(&view->server->views, &view->link);
	wlr_scene_node_set_enabled(&view->frame_tree->node, true);
	view_update_decoration(view);
	focus_view(view);
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, unmap);
	struct curve_server *server = view->server;

	if (view == server->grabbed_view) {
		reset_cursor_mode(server);
	}
	if (view->mapped) {
		view->mapped = false;
		view->focused = false;
		wl_list_remove(&view->link);
	}
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);
	focus_topmost_view(server);
}

static void xdg_toplevel_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, commit);

	if (view->xdg_toplevel->base->initial_commit) {
		view_place_initial(view);
		wlr_xdg_toplevel_set_tiled(view->xdg_toplevel,
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
		if (view->deco && view->deco->deco) {
			wlr_xdg_toplevel_decoration_v1_set_mode(
				view->deco->deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
		}
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, view->width, view->height);
		return;
	}
	if (view->mapped) {
		struct wlr_box geo = {0};
		wlr_xdg_surface_get_geometry(view->xdg_toplevel->base, &geo);
		if (geo.width > 0 && geo.height > 0 &&
				(geo.width != view->width || geo.height != view->height ||
				 geo.x != view->geo_x || geo.y != view->geo_y)) {
			view_update_decoration(view);
		}
	}
}

static void xdg_toplevel_set_title(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_title);
	if (view->mapped) {
		view_update_decoration(view);
		if (view->focused) {
			update_status_bar(view->server);
		}
	}
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, destroy);

	if (view->mapped) {
		view->mapped = false;
		wl_list_remove(&view->link);
	}
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_fullscreen.link);

	if (view->deco && view->deco->view == view) {
		view->deco->view = NULL;
	}
	if (view->frame_tree) {
		wlr_scene_node_destroy(&view->frame_tree->node);
	}
	free(view);
}

static void xdg_toplevel_request_move(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_move);
	begin_interactive(view, CURVE_CURSOR_MOVE, 0);
}

static void xdg_toplevel_request_resize(struct wl_listener *listener, void *data) {
	struct wlr_xdg_toplevel_resize_event *event = data;
	struct curve_view *view = wl_container_of(listener, view, request_resize);
	begin_interactive(view, CURVE_CURSOR_RESIZE, event->edges);
}

static void xdg_toplevel_request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_maximize);
	if (view->xdg_toplevel->base->initialized) {
		toggle_maximize(view);
	}
}

static void xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_fullscreen);
	if (view->xdg_toplevel->base->initialized) {
		wlr_xdg_surface_schedule_configure(view->xdg_toplevel->base);
	}
}

static void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *xdg_toplevel = data;

	struct curve_view *view = calloc(1, sizeof(*view));
	if (!view) {
		return;
	}
	view->server = server;
	view->xdg_toplevel = xdg_toplevel;

	view->frame_tree = wlr_scene_tree_create(server->layer_windows);
	view->frame_tree->node.data = view;
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);

	for (int i = 0; i < 4; i++) {
		view->border[i] = wlr_scene_rect_create(
			view->frame_tree, BORDER_WIDTH, BORDER_WIDTH, COLOR_BORDER_INACTIVE);
	}
	view->titlebar_node = wlr_scene_buffer_create(view->frame_tree, NULL);
	view->xdg_tree = wlr_scene_xdg_surface_create(view->frame_tree, xdg_toplevel->base);
	xdg_toplevel->base->data = view->xdg_tree;

	view->map.notify = xdg_toplevel_map;
	wl_signal_add(&xdg_toplevel->base->surface->events.map, &view->map);
	view->unmap.notify = xdg_toplevel_unmap;
	wl_signal_add(&xdg_toplevel->base->surface->events.unmap, &view->unmap);
	view->commit.notify = xdg_toplevel_commit;
	wl_signal_add(&xdg_toplevel->base->surface->events.commit, &view->commit);
	view->destroy.notify = xdg_toplevel_destroy;
	wl_signal_add(&xdg_toplevel->events.destroy, &view->destroy);
	view->set_title.notify = xdg_toplevel_set_title;
	wl_signal_add(&xdg_toplevel->events.set_title, &view->set_title);
	view->request_move.notify = xdg_toplevel_request_move;
	wl_signal_add(&xdg_toplevel->events.request_move, &view->request_move);
	view->request_resize.notify = xdg_toplevel_request_resize;
	wl_signal_add(&xdg_toplevel->events.request_resize, &view->request_resize);
	view->request_maximize.notify = xdg_toplevel_request_maximize;
	wl_signal_add(&xdg_toplevel->events.request_maximize, &view->request_maximize);
	view->request_fullscreen.notify = xdg_toplevel_request_fullscreen;
	wl_signal_add(&xdg_toplevel->events.request_fullscreen, &view->request_fullscreen);
}

static void xdg_popup_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_popup *popup = wl_container_of(listener, popup, commit);
	if (popup->xdg_popup->base->initial_commit) {
		wlr_xdg_surface_schedule_configure(popup->xdg_popup->base);
	}
}

static void xdg_popup_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_popup *popup = wl_container_of(listener, popup, destroy);
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->destroy.link);
	free(popup);
}

static void server_new_xdg_popup(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_xdg_popup);
	struct wlr_xdg_popup *xdg_popup = data;

	struct curve_popup *popup = calloc(1, sizeof(*popup));
	if (!popup) {
		return;
	}
	popup->xdg_popup = xdg_popup;

	struct wlr_scene_tree *parent_tree = server->layer_popups;
	struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent);
	if (parent && parent->data) {
		parent_tree = parent->data;
	}
	xdg_popup->base->data = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);

	popup->commit.notify = xdg_popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);
	popup->destroy.notify = xdg_popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

/* ---------- XDG Decoration (Server-Side) ---------- */

static void deco_request_mode(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_decoration *d = wl_container_of(listener, d, request_mode);
	if (d->deco->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(
			d->deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void deco_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_decoration *d = wl_container_of(listener, d, destroy);
	if (d->view && d->view->deco == d) {
		d->view->deco = NULL;
	}
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void server_new_xdg_decoration(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct curve_decoration *d = calloc(1, sizeof(*d));
	if (!d) {
		return;
	}
	d->deco = deco;
	struct wlr_scene_tree *xdg_tree = deco->toplevel->base->data;
	if (xdg_tree && xdg_tree->node.parent && xdg_tree->node.parent->node.data) {
		d->view = xdg_tree->node.parent->node.data;
		d->view->deco = d;
	}
	d->request_mode.notify = deco_request_mode;
	wl_signal_add(&deco->events.request_mode, &d->request_mode);
	d->destroy.notify = deco_destroy;
	wl_signal_add(&deco->events.destroy, &d->destroy);
	if (deco->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(
			deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

/* ---------- Layer Shell (fuzzel, panels, overlays) ---------- */

static struct wlr_scene_tree *scene_tree_for_layer(struct curve_server *server,
		enum zwlr_layer_shell_v1_layer layer) {
	switch (layer) {
	case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
		return server->layer_bg;
	case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
		return server->layer_bottom;
	case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
		return server->layer_top;
	case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
	default:
		return server->layer_overlay;
	}
}

static void arrange_layer_surfaces(struct curve_server *server, struct wlr_output *output) {
	if (!output) {
		return;
	}
	int w, h;
	wlr_output_effective_resolution(output, &w, &h);
	struct wlr_box full_area = { 0, 0, w, h };
	struct wlr_box usable_area = { 0, BAR_HEIGHT, w, h > BAR_HEIGHT ? h - BAR_HEIGHT : h };

	struct curve_layer_surface *ls;
	wl_list_for_each(ls, &server->layer_surfaces, link) {
		if (ls->layer_surface->output == output && ls->scene_layer) {
			wlr_scene_layer_surface_v1_configure(ls->scene_layer, &full_area, &usable_area);
		}
	}
}

static void layer_surface_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, map);
	struct curve_server *server = ls->server;
	if (ls->layer_surface->current.keyboard_interactive !=
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
		server->focused_layer = ls->layer_surface;
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
		if (kb) {
			wlr_seat_keyboard_notify_enter(server->seat, ls->layer_surface->surface,
				kb->keycodes, kb->num_keycodes, &kb->modifiers);
		}
	}
}

static void layer_surface_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, unmap);
	struct curve_server *server = ls->server;
	if (server->focused_layer == ls->layer_surface) {
		server->focused_layer = NULL;
		focus_topmost_view(server);
	}
}

static void layer_surface_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, commit);
	struct wlr_layer_surface_v1 *surf = ls->layer_surface;
	if (surf->initial_commit || surf->current.committed != 0) {
		arrange_layer_surfaces(ls->server, surf->output);
	}
}

static void layer_surface_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, destroy);
	if (ls->server->focused_layer == ls->layer_surface) {
		ls->server->focused_layer = NULL;
		focus_topmost_view(ls->server);
	}
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->unmap.link);
	wl_list_remove(&ls->commit.link);
	wl_list_remove(&ls->destroy.link);
	wl_list_remove(&ls->link);
	free(ls);
}

static void server_new_layer_surface(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_layer_surface);
	struct wlr_layer_surface_v1 *layer_surface = data;

	if (!layer_surface->output) {
		layer_surface->output = primary_output(server);
		if (!layer_surface->output) {
			wlr_layer_surface_v1_destroy(layer_surface);
			return;
		}
	}

	struct curve_layer_surface *ls = calloc(1, sizeof(*ls));
	if (!ls) {
		return;
	}
	ls->server = server;
	ls->layer_surface = layer_surface;

	struct wlr_scene_tree *parent = scene_tree_for_layer(
		server, layer_surface->pending.layer);
	ls->scene_layer = wlr_scene_layer_surface_v1_create(parent, layer_surface);
	layer_surface->data = ls->scene_layer;

	ls->map.notify = layer_surface_map;
	wl_signal_add(&layer_surface->surface->events.map, &ls->map);
	ls->unmap.notify = layer_surface_unmap;
	wl_signal_add(&layer_surface->surface->events.unmap, &ls->unmap);
	ls->commit.notify = layer_surface_commit;
	wl_signal_add(&layer_surface->surface->events.commit, &ls->commit);
	ls->destroy.notify = layer_surface_destroy;
	wl_signal_add(&layer_surface->events.destroy, &ls->destroy);

	wl_list_insert(&server->layer_surfaces, &ls->link);
}

/* ---------- Optional Lazy XWayland Support ---------- */

static void xwayland_view_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, map);
	struct curve_server *server = view->server;
	struct wlr_xwayland_surface *xsurface = view->xsurface;

	if (!view->placed) {
		view_place_initial(view);
		int out_w, out_h;
		get_primary_output_size(server, &out_w, &out_h);
		if (xsurface && xsurface->width >= MIN_WIN_WIDTH &&
				xsurface->height >= MIN_WIN_HEIGHT) {
			int w = xsurface->width;
			int h = xsurface->height;
			int max_w = out_w - 2 * BORDER_WIDTH;
			int max_h = out_h - BAR_HEIGHT - TITLEBAR_HEIGHT - 2 * BORDER_WIDTH;
			if (w > max_w) w = max_w;
			if (h > max_h) h = max_h;
			if (w < MIN_WIN_WIDTH) w = MIN_WIN_WIDTH;
			if (h < MIN_WIN_HEIGHT) h = MIN_WIN_HEIGHT;
			view->width = w;
			view->height = h;
			if (view->x + view->width + 2 * BORDER_WIDTH > out_w) {
				view->x = 16;
			}
			if (view->y + view->height + TITLEBAR_HEIGHT + 2 * BORDER_WIDTH > out_h) {
				view->y = BAR_HEIGHT + 16;
			}
			wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
		}
		view->placed = true;
		view_configure_geometry(view, view->width, view->height);
	}

	if (!view->mapped) {
		view->mapped = true;
		wl_list_insert(&server->views, &view->link);
	}
	wlr_scene_node_set_enabled(&view->frame_tree->node, true);
	view_update_decoration(view);
	focus_view(view);
}

static void xwayland_view_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, unmap);
	struct curve_server *server = view->server;

	if (view == server->grabbed_view) {
		reset_cursor_mode(server);
	}
	if (view->mapped) {
		view->mapped = false;
		view->focused = false;
		wl_list_remove(&view->link);
	}
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);
	focus_topmost_view(server);
}

static void xwayland_view_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, commit);
	if (!view->mapped) {
		return;
	}
	struct wlr_box geo = {0};
	view_get_geometry(view, &geo);
	if (geo.width > 0 && geo.height > 0 &&
			(geo.width != view->width || geo.height != view->height)) {
		view_update_decoration(view);
	}
}

static void xwayland_view_associate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, associate);
	if (view->associated || !view->xsurface || !view->xsurface->surface) {
		return;
	}
	view->content_tree = wlr_scene_tree_create(view->frame_tree);
	wlr_scene_node_set_position(&view->content_tree->node,
		BORDER_WIDTH, BORDER_WIDTH + TITLEBAR_HEIGHT);
	wlr_scene_surface_create(view->content_tree, view->xsurface->surface);

	view->map.notify = xwayland_view_map;
	wl_signal_add(&view->xsurface->surface->events.map, &view->map);
	view->unmap.notify = xwayland_view_unmap;
	wl_signal_add(&view->xsurface->surface->events.unmap, &view->unmap);
	view->commit.notify = xwayland_view_commit;
	wl_signal_add(&view->xsurface->surface->events.commit, &view->commit);
	view->associated = true;

	if (view->xsurface->surface->mapped) {
		xwayland_view_map(&view->map, NULL);
	}
}

static void xwayland_view_dissociate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, dissociate);
	if (view->mapped) {
		xwayland_view_unmap(&view->unmap, NULL);
	}
	if (view->associated) {
		wl_list_remove(&view->map.link);
		wl_list_remove(&view->unmap.link);
		wl_list_remove(&view->commit.link);
		view->associated = false;
	}
	if (view->content_tree) {
		wlr_scene_node_destroy(&view->content_tree->node);
		view->content_tree = NULL;
	}
}

static void xwayland_view_request_configure(struct wl_listener *listener, void *data) {
	struct curve_view *view = wl_container_of(listener, view, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (!view->xsurface) {
		return;
	}
	if (!view->mapped) {
		wlr_xwayland_surface_configure(view->xsurface,
			ev->x, ev->y, ev->width, ev->height);
		return;
	}
	if (view->maximized) {
		view_configure_geometry(view, view->width, view->height);
		return;
	}
	int nw = ev->width >= MIN_WIN_WIDTH ? ev->width : view->width;
	int nh = ev->height >= MIN_WIN_HEIGHT ? ev->height : view->height;
	view->width = nw;
	view->height = nh;
	view_configure_geometry(view, nw, nh);
	view_update_decoration(view);
}

static void xwayland_view_set_geometry(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_geometry);
	if (view->mapped) {
		view_update_decoration(view);
	}
}

static void xwayland_view_request_move(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_move);
	begin_interactive(view, CURVE_CURSOR_MOVE, 0);
}

static void xwayland_view_request_resize(struct wl_listener *listener, void *data) {
	struct wlr_xwayland_resize_event *ev = data;
	struct curve_view *view = wl_container_of(listener, view, request_resize);
	begin_interactive(view, CURVE_CURSOR_RESIZE, ev->edges);
}

static void xwayland_view_request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_maximize);
	toggle_maximize(view);
}

static void xwayland_view_request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_fullscreen);
	if (view->xsurface) {
		wlr_xwayland_surface_set_fullscreen(view->xsurface, view->xsurface->fullscreen);
	}
}

static void xwayland_view_request_activate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_activate);
	if (view->mapped) {
		focus_view(view);
	}
}

static void xwayland_view_set_title(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_title);
	if (view->mapped) {
		view_update_decoration(view);
		if (view->focused) {
			update_status_bar(view->server);
		}
	}
}

static void xwayland_view_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, destroy);
	if (view->associated) {
		xwayland_view_dissociate(&view->dissociate, NULL);
	} else if (view->mapped) {
		view->mapped = false;
		wl_list_remove(&view->link);
	}
	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_geometry.link);

	if (view->frame_tree) {
		wlr_scene_node_destroy(&view->frame_tree->node);
	}
	free(view);
}

static void xwayland_or_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, map);
	struct wlr_xwayland_surface *xsurface = or->xsurface;
	or->mapped = true;
	if (or->scene_tree && xsurface) {
		wlr_scene_node_set_position(&or->scene_tree->node, xsurface->x, xsurface->y);
		wlr_scene_node_set_enabled(&or->scene_tree->node, true);
		wlr_scene_node_raise_to_top(&or->scene_tree->node);
	}
	if (xsurface && xsurface->surface &&
			wlr_xwayland_or_surface_wants_focus(xsurface) &&
			wlr_xwayland_icccm_input_model(xsurface) != WLR_ICCCM_INPUT_MODEL_NONE) {
		wlr_xwayland_surface_activate(xsurface, true);
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(or->server->seat);
		if (kb) {
			wlr_seat_keyboard_notify_enter(or->server->seat, xsurface->surface,
				kb->keycodes, kb->num_keycodes, &kb->modifiers);
		}
	}
}

static void xwayland_or_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, unmap);
	or->mapped = false;
	if (or->scene_tree) {
		wlr_scene_node_set_enabled(&or->scene_tree->node, false);
	}
	if (or->xsurface && or->xsurface->surface &&
			or->server->seat->keyboard_state.focused_surface == or->xsurface->surface) {
		focus_topmost_view(or->server);
	}
}

static void xwayland_or_associate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, associate);
	if (or->associated || !or->xsurface || !or->xsurface->surface) {
		return;
	}
	or->scene_tree = wlr_scene_tree_create(or->server->layer_xwayland_or);
	wlr_scene_node_set_position(&or->scene_tree->node,
		or->xsurface->x, or->xsurface->y);
	wlr_scene_node_set_enabled(&or->scene_tree->node, false);
	wlr_scene_surface_create(or->scene_tree, or->xsurface->surface);

	or->map.notify = xwayland_or_map;
	wl_signal_add(&or->xsurface->surface->events.map, &or->map);
	or->unmap.notify = xwayland_or_unmap;
	wl_signal_add(&or->xsurface->surface->events.unmap, &or->unmap);
	or->associated = true;

	if (or->xsurface->surface->mapped) {
		xwayland_or_map(&or->map, NULL);
	}
}

static void xwayland_or_dissociate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, dissociate);
	if (or->mapped) {
		xwayland_or_unmap(&or->unmap, NULL);
	}
	if (or->associated) {
		wl_list_remove(&or->map.link);
		wl_list_remove(&or->unmap.link);
		or->associated = false;
	}
	if (or->scene_tree) {
		wlr_scene_node_destroy(&or->scene_tree->node);
		or->scene_tree = NULL;
	}
}

static void xwayland_or_request_configure(struct wl_listener *listener, void *data) {
	struct curve_xwayland_or *or = wl_container_of(listener, or, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (or->xsurface) {
		wlr_xwayland_surface_configure(or->xsurface,
			ev->x, ev->y, ev->width, ev->height);
	}
	if (or->scene_tree) {
		wlr_scene_node_set_position(&or->scene_tree->node, ev->x, ev->y);
	}
}

static void xwayland_or_set_geometry(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, set_geometry);
	if (or->scene_tree && or->xsurface) {
		wlr_scene_node_set_position(&or->scene_tree->node,
			or->xsurface->x, or->xsurface->y);
	}
}

static void xwayland_or_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, destroy);
	if (or->associated) {
		xwayland_or_dissociate(&or->dissociate, NULL);
	}
	wl_list_remove(&or->associate.link);
	wl_list_remove(&or->dissociate.link);
	wl_list_remove(&or->request_configure.link);
	wl_list_remove(&or->set_geometry.link);
	wl_list_remove(&or->destroy.link);
	free(or);
}

static void server_xwayland_ready(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_server *server = wl_container_of(listener, server, xwayland_ready);
	if (!server->xwayland) {
		return;
	}
	wlr_xwayland_set_seat(server->xwayland, server->seat);
	if (server->xwayland->display_name && server->xwayland->display_name[0] != '\0') {
		setenv("DISPLAY", server->xwayland->display_name, 1);
	}
	struct wlr_xcursor *xcursor =
		wlr_xcursor_manager_get_xcursor(server->cursor_mgr, "default", 1);
	if (xcursor && xcursor->image_count > 0 && xcursor->images[0]) {
		struct wlr_xcursor_image *img = xcursor->images[0];
		wlr_xwayland_set_cursor(server->xwayland, img->buffer,
			img->width * 4, img->width, img->height,
			(int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
	}
	wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s",
		server->xwayland->display_name ? server->xwayland->display_name : "(none)");
}

static void server_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, xwayland_new_surface);
	struct wlr_xwayland_surface *xsurface = data;

	if (xsurface->override_redirect) {
		struct curve_xwayland_or *or = calloc(1, sizeof(*or));
		if (!or) {
			return;
		}
		or->server = server;
		or->xsurface = xsurface;

		or->associate.notify = xwayland_or_associate;
		wl_signal_add(&xsurface->events.associate, &or->associate);
		or->dissociate.notify = xwayland_or_dissociate;
		wl_signal_add(&xsurface->events.dissociate, &or->dissociate);
		or->request_configure.notify = xwayland_or_request_configure;
		wl_signal_add(&xsurface->events.request_configure, &or->request_configure);
		or->set_geometry.notify = xwayland_or_set_geometry;
		wl_signal_add(&xsurface->events.set_geometry, &or->set_geometry);
		or->destroy.notify = xwayland_or_destroy;
		wl_signal_add(&xsurface->events.destroy, &or->destroy);

		if (xsurface->surface) {
			xwayland_or_associate(&or->associate, NULL);
		}
		return;
	}

	struct curve_view *view = calloc(1, sizeof(*view));
	if (!view) {
		return;
	}
	view->server = server;
	view->type = CURVE_VIEW_XWAYLAND;
	view->xsurface = xsurface;

	view->frame_tree = wlr_scene_tree_create(server->layer_windows);
	view->frame_tree->node.data = view;
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);

	for (int i = 0; i < 4; i++) {
		view->border[i] = wlr_scene_rect_create(
			view->frame_tree, BORDER_WIDTH, BORDER_WIDTH, COLOR_BORDER_INACTIVE);
	}
	view->titlebar_node = wlr_scene_buffer_create(view->frame_tree, NULL);

	view->associate.notify = xwayland_view_associate;
	wl_signal_add(&xsurface->events.associate, &view->associate);
	view->dissociate.notify = xwayland_view_dissociate;
	wl_signal_add(&xsurface->events.dissociate, &view->dissociate);
	view->destroy.notify = xwayland_view_destroy;
	wl_signal_add(&xsurface->events.destroy, &view->destroy);
	view->request_configure.notify = xwayland_view_request_configure;
	wl_signal_add(&xsurface->events.request_configure, &view->request_configure);
	view->request_move.notify = xwayland_view_request_move;
	wl_signal_add(&xsurface->events.request_move, &view->request_move);
	view->request_resize.notify = xwayland_view_request_resize;
	wl_signal_add(&xsurface->events.request_resize, &view->request_resize);
	view->request_maximize.notify = xwayland_view_request_maximize;
	wl_signal_add(&xsurface->events.request_maximize, &view->request_maximize);
	view->request_fullscreen.notify = xwayland_view_request_fullscreen;
	wl_signal_add(&xsurface->events.request_fullscreen, &view->request_fullscreen);
	view->request_activate.notify = xwayland_view_request_activate;
	wl_signal_add(&xsurface->events.request_activate, &view->request_activate);
	view->set_title.notify = xwayland_view_set_title;
	wl_signal_add(&xsurface->events.set_title, &view->set_title);
	view->set_geometry.notify = xwayland_view_set_geometry;
	wl_signal_add(&xsurface->events.set_geometry, &view->set_geometry);

	if (xsurface->surface) {
		xwayland_view_associate(&view->associate, NULL);
	}
}

/* ---------- Outputs ---------- */

static void update_desktop_layout(struct curve_server *server) {
	int out_w, out_h;
	get_primary_output_size(server, &out_w, &out_h);
	if (server->bg_rect) {
		wlr_scene_rect_set_size(server->bg_rect, out_w, out_h);
	}
	update_status_bar(server);
	struct wlr_output *out = primary_output(server);
	if (out) {
		arrange_layer_surfaces(server, out);
	}
}

static void output_frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_output *output = wl_container_of(listener, output, frame);
	struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(
		output->server->scene, output->wlr_output);
	if (!scene_output) {
		return;
	}
	wlr_scene_output_commit(scene_output, NULL);

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
}

static void output_request_state(struct wl_listener *listener, void *data) {
	struct curve_output *output = wl_container_of(listener, output, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(output->wlr_output, event->state);
	update_desktop_layout(output->server);
	update_output_manager_config(output->server);
}

static void update_output_manager_config(struct curve_server *server) {
	if (!server->output_mgr) {
		return;
	}
	struct wlr_output_configuration_v1 *cfg = wlr_output_configuration_v1_create();
	if (!cfg) {
		return;
	}
	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(cfg, out->wlr_output);
		if (!head) {
			continue;
		}
		struct wlr_box box = {0};
		wlr_output_layout_get_box(server->output_layout, out->wlr_output, &box);
		head->state.enabled = out->wlr_output->enabled;
		head->state.x = box.x;
		head->state.y = box.y;
	}
	wlr_output_manager_v1_set_configuration(server->output_mgr, cfg);
}

static void apply_output_config(struct curve_server *server,
		struct wlr_output_configuration_v1 *cfg, bool test_only) {
	bool ok = true;
	struct wlr_output_configuration_head_v1 *head;
	wl_list_for_each(head, &cfg->heads, link) {
		struct wlr_output *out = head->state.output;
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_head_v1_state_apply(&head->state, &state);
		if (test_only) {
			ok &= wlr_output_test_state(out, &state);
		} else {
			ok &= wlr_output_commit_state(out, &state);
			if (ok && head->state.enabled) {
				wlr_output_layout_add(server->output_layout, out,
					head->state.x, head->state.y);
			}
		}
		wlr_output_state_finish(&state);
	}
	if (ok) {
		wlr_output_configuration_v1_send_succeeded(cfg);
	} else {
		wlr_output_configuration_v1_send_failed(cfg);
	}
	wlr_output_configuration_v1_destroy(cfg);
	if (!test_only) {
		update_desktop_layout(server);
		update_output_manager_config(server);
	}
}

static void handle_output_mgr_apply(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, output_mgr_apply);
	apply_output_config(server, data, false);
}

static void handle_output_mgr_test(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, output_mgr_test);
	apply_output_config(server, data, true);
}

static void handle_output_power_set_mode(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, output_power_set_mode);
	struct wlr_output_power_v1_set_mode_event *event = data;
	if (!event || !event->output) {
		return;
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
	if (!wlr_output_commit_state(event->output, &state)) {
		wlr_log(WLR_ERROR, "output power commit failed for %s (mode=%d)",
			event->output->name, (int)event->mode);
	}
	wlr_output_state_finish(&state);
	update_output_manager_config(server);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_output *output = wl_container_of(listener, output, destroy);
	struct curve_server *server = output->server;
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->link);
	free(output);
	update_output_manager_config(server);
}

static void server_new_output(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	if (!wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
		wlr_log(WLR_ERROR, "failed to initialize output render for %s", wlr_output->name);
		return;
	}

	const char *no_hw = getenv("WLR_NO_HARDWARE_CURSORS");
	if (no_hw && strcmp(no_hw, "1") == 0) {
		wlr_output_lock_software_cursors(wlr_output, true);
	}

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);

	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode) {
		wlr_output_state_set_mode(&state, mode);
	}
	if (!wlr_output_commit_state(wlr_output, &state)) {
		wlr_log(WLR_ERROR, "failed to commit initial state for %s", wlr_output->name);
	}
	wlr_output_state_finish(&state);

	struct curve_output *output = calloc(1, sizeof(*output));
	if (!output) {
		return;
	}
	output->wlr_output = wlr_output;
	output->server = server;

	output->frame.notify = output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);
	output->request_state.notify = output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);
	output->destroy.notify = output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);

	bool first_output = wl_list_empty(&server->outputs);
	wl_list_insert(&server->outputs, &output->link);

	struct wlr_output_layout_output *l_output =
		wlr_output_layout_add_auto(server->output_layout, wlr_output);
	struct wlr_scene_output *scene_output =
		wlr_scene_output_create(server->scene, wlr_output);
	wlr_scene_output_layout_add_output(server->scene_layout, l_output, scene_output);

	update_desktop_layout(server);
	update_output_manager_config(server);

	if (first_output) {
		int w, h;
		wlr_output_effective_resolution(wlr_output, &w, &h);
		wlr_cursor_warp_closest(server->cursor, NULL, w / 2.0, h / 2.0);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
	}
}

/* ---------- POSIX Signals ---------- */

static int handle_term_signal(int sig, void *data) {
	(void)sig;
	struct curve_server *server = data;
	wl_display_terminate(server->wl_display);
	return 0;
}

/* ---------- Entrypoint ---------- */

static void launch_pending_startup(struct curve_server *server) {
	if (server->yserver_timer) {
		wl_event_source_remove(server->yserver_timer);
		server->yserver_timer = NULL;
	}
	if (server->pending_startup_cmd) {
		const char *cmd = server->pending_startup_cmd;
		server->pending_startup_cmd = NULL;
		spawn_command(cmd);
	}
}

static int on_yserver_timeout(void *data) {
	struct curve_server *server = data;
	wlr_log(WLR_ERROR, "timed out waiting for rootless yserver displayfd; continuing startup");
	launch_pending_startup(server);
	return 0;
}

static int on_yserver_displayfd(int fd, uint32_t mask, void *data) {
	(void)mask;
	struct curve_server *server = data;
	char buf[32];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	if (n > 0) {
		buf[n] = '\0';
		char *nl = strchr(buf, '\n');
		if (nl) *nl = '\0';
		if (buf[0] >= '0' && buf[0] <= '9') {
			char disp[40];
			snprintf(disp, sizeof(disp), ":%s", buf);
			setenv("DISPLAY", disp, 1);
			wlr_log(WLR_INFO, "rootless yserver ready on DISPLAY=%s (pid %ld)",
				disp, (long)server->yserver_pid);
		}
	}
	if (server->yserver_fd_src) {
		wl_event_source_remove(server->yserver_fd_src);
		server->yserver_fd_src = NULL;
	}
	if (server->yserver_fd >= 0) {
		close(server->yserver_fd);
		server->yserver_fd = -1;
	}
	launch_pending_startup(server);
	return 0;
}

static bool start_yserver_rootless(struct curve_server *server) {
	mkdir("/tmp/.X11-unix", 01777);
	chmod("/tmp/.X11-unix", 01777);

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		wlr_log(WLR_ERROR, "pipe() failed for yserver: %s", strerror(errno));
		return false;
	}

	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	if (pid == 0) {
		close(pipefd[0]);
		signal(SIGCHLD, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		char fd_str[16];
		snprintf(fd_str, sizeof(fd_str), "%d", pipefd[1]);
		setenv("YSERVER_ALLOW_SOFTWARE_VULKAN", "1", 0);
		execlp("yserver", "yserver", "-displayfd", fd_str, "--rootless",
			"-nolisten", "tcp", (char *)NULL);
		_exit(127);
	}
	close(pipefd[1]);

	server->yserver_pid = pid;
	server->yserver_fd = pipefd[0];
	server->yserver_fd_src = wl_event_loop_add_fd(
		server->event_loop, pipefd[0], WL_EVENT_READABLE | WL_EVENT_HANGUP,
		on_yserver_displayfd, server);
	server->yserver_timer = wl_event_loop_add_timer(
		server->event_loop, on_yserver_timeout, server);
	wl_event_source_timer_update(server->yserver_timer, 4000);
	return true;
}

static void usage(const char *prog) {
	fprintf(stderr, "Usage: %s [-s startup-command] [-y | --yserver] [-h]\n", prog);
}

int main(int argc, char *argv[]) {
	wlr_log_init(WLR_INFO, NULL);

	const char *startup_cmd = NULL;
	bool enable_yserver = false;
	static const struct option long_opts[] = {
		{ "startup", required_argument, NULL, 's' },
		{ "yserver", no_argument,       NULL, 'y' },
		{ "help",    no_argument,       NULL, 'h' },
		{ NULL,      0,                 NULL, 0   },
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "s:yh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			startup_cmd = optarg;
			break;
		case 'y':
			enable_yserver = true;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}
	if (optind < argc) {
		usage(argv[0]);
		return 1;
	}

	/* Initialize fcft for status bar and titlebar text rendering */
	struct curve_server server = {0};
	if (fcft_init(FCFT_LOG_COLORIZE_NEVER, false, FCFT_LOG_CLASS_ERROR)) {
		const char *font_pat = getenv("CURVEWM_FONT");
		if (!font_pat || !*font_pat) {
			font_pat = "monospace:size=10";
		}
		const char *names[3] = { font_pat, "Pebble:size=11", "sans-serif:size=10" };
		server.font = fcft_from_name(3, names, NULL);
		server.font_bold = fcft_from_name(3, names, "weight=bold");
	}

	server.wl_display = wl_display_create();
	if (!server.wl_display) {
		wlr_log(WLR_ERROR, "failed to create wl_display");
		return 1;
	}
	server.event_loop = wl_display_get_event_loop(server.wl_display);

	server.backend = wlr_backend_autocreate(server.event_loop, &server.session);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "failed to create wlr_backend");
		wl_display_destroy(server.wl_display);
		return 1;
	}

	server.renderer = wlr_renderer_autocreate(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_INFO, "default renderer unavailable; falling back to pixman");
		setenv("WLR_RENDERER", "pixman", 1);
		server.renderer = wlr_pixman_renderer_create();
	}
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "failed to create wlr_renderer");
		wlr_backend_destroy(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}
	wlr_renderer_init_wl_display(server.renderer, server.wl_display);

	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "failed to create wlr_allocator");
		wlr_renderer_destroy(server.renderer);
		wlr_backend_destroy(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}

	server.compositor = wlr_compositor_create(server.wl_display, 5, server.renderer);
	wlr_subcompositor_create(server.wl_display);
	wlr_data_device_manager_create(server.wl_display);
	wlr_screencopy_manager_v1_create(server.wl_display);

	server.output_layout = wlr_output_layout_create(server.wl_display);
	wlr_xdg_output_manager_v1_create(server.wl_display, server.output_layout);
	server.output_mgr = wlr_output_manager_v1_create(server.wl_display);
	server.output_mgr_apply.notify = handle_output_mgr_apply;
	wl_signal_add(&server.output_mgr->events.apply, &server.output_mgr_apply);
	server.output_mgr_test.notify = handle_output_mgr_test;
	wl_signal_add(&server.output_mgr->events.test, &server.output_mgr_test);
	server.idle_notifier = wlr_idle_notifier_v1_create(server.wl_display);
	server.output_power_mgr = wlr_output_power_manager_v1_create(server.wl_display);
	if (server.output_power_mgr) {
		server.output_power_set_mode.notify = handle_output_power_set_mode;
		wl_signal_add(&server.output_power_mgr->events.set_mode,
			&server.output_power_set_mode);
	}
	wl_list_init(&server.outputs);
	server.new_output.notify = server_new_output;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);

	/* Scene graph & explicit layer hierarchy */
	server.scene = wlr_scene_create();
	server.scene_layout = wlr_scene_attach_output_layout(
		server.scene, server.output_layout);

	server.layer_bg          = wlr_scene_tree_create(&server.scene->tree);
	server.layer_bottom      = wlr_scene_tree_create(&server.scene->tree);
	server.layer_windows     = wlr_scene_tree_create(&server.scene->tree);
	server.layer_bar         = wlr_scene_tree_create(&server.scene->tree);
	server.layer_xwayland_or = wlr_scene_tree_create(&server.scene->tree);
	server.layer_top         = wlr_scene_tree_create(&server.scene->tree);
	server.layer_overlay     = wlr_scene_tree_create(&server.scene->tree);
	server.layer_popups      = wlr_scene_tree_create(&server.scene->tree);

	server.bg_rect = wlr_scene_rect_create(server.layer_bg, 1024, 768, COLOR_DESKTOP_BG);
	wlr_scene_node_set_position(&server.bg_rect->node, 0, 0);

	/* XDG shell + server-side decorations + layer shell */
	wl_list_init(&server.views);
	server.xdg_shell = wlr_xdg_shell_create(server.wl_display, 3);
	server.new_xdg_toplevel.notify = server_new_xdg_toplevel;
	wl_signal_add(&server.xdg_shell->events.new_toplevel, &server.new_xdg_toplevel);
	server.new_xdg_popup.notify = server_new_xdg_popup;
	wl_signal_add(&server.xdg_shell->events.new_popup, &server.new_xdg_popup);

	server.xdg_deco_mgr = wlr_xdg_decoration_manager_v1_create(server.wl_display);
	server.new_xdg_decoration.notify = server_new_xdg_decoration;
	wl_signal_add(&server.xdg_deco_mgr->events.new_toplevel_decoration,
		&server.new_xdg_decoration);

	wl_list_init(&server.layer_surfaces);
	server.layer_shell = wlr_layer_shell_v1_create(server.wl_display, 4);
	server.new_layer_surface.notify = server_new_layer_surface;
	wl_signal_add(&server.layer_shell->events.new_surface, &server.new_layer_surface);

	/* Cursor & seat */
	server.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server.cursor, server.output_layout);
	server.cursor_mgr = wlr_xcursor_manager_create(NULL, 24);
	wlr_xcursor_manager_load(server.cursor_mgr, 1);

	server.cursor_mode = CURVE_CURSOR_PASSTHROUGH;
	server.cursor_motion.notify = server_cursor_motion;
	wl_signal_add(&server.cursor->events.motion, &server.cursor_motion);
	server.cursor_motion_absolute.notify = server_cursor_motion_absolute;
	wl_signal_add(&server.cursor->events.motion_absolute, &server.cursor_motion_absolute);
	server.cursor_button.notify = server_cursor_button;
	wl_signal_add(&server.cursor->events.button, &server.cursor_button);
	server.cursor_axis.notify = server_cursor_axis;
	wl_signal_add(&server.cursor->events.axis, &server.cursor_axis);
	server.cursor_frame.notify = server_cursor_frame;
	wl_signal_add(&server.cursor->events.frame, &server.cursor_frame);

	wl_list_init(&server.keyboards);
	server.new_input.notify = server_new_input;
	wl_signal_add(&server.backend->events.new_input, &server.new_input);
	server.seat = wlr_seat_create(server.wl_display, "seat0");
	server.request_cursor.notify = seat_request_cursor;
	wl_signal_add(&server.seat->events.request_set_cursor, &server.request_cursor);
	server.request_set_selection.notify = seat_request_set_selection;
	wl_signal_add(&server.seat->events.request_set_selection, &server.request_set_selection);

	/* Periodic UTC clock timer and POSIX signal handlers */
	server.clock_timer = wl_event_loop_add_timer(
		server.event_loop, clock_timer_callback, &server);
	wl_event_source_timer_update(server.clock_timer, CLOCK_TIMER_MS);
	server.sigint_src = wl_event_loop_add_signal(
		server.event_loop, SIGINT, handle_term_signal, &server);
	server.sigterm_src = wl_event_loop_add_signal(
		server.event_loop, SIGTERM, handle_term_signal, &server);

	const char *socket = wl_display_add_socket_auto(server.wl_display);
	if (!socket) {
		wlr_log(WLR_ERROR, "failed to create Wayland socket");
		wlr_backend_destroy(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}

	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "failed to start wlr_backend");
		wlr_backend_destroy(server.backend);
		wl_display_destroy(server.wl_display);
		return 1;
	}

	setenv("WAYLAND_DISPLAY", socket, 1);
	update_status_bar(&server);
	server.yserver_fd = -1;

	/* Optional lazy XWayland when /usr/bin/Xwayland is installed (skipped in pure-Wayland core or --yserver) */
	if (!enable_yserver && access(XWAYLAND_BIN, X_OK) == 0) {
		mkdir("/tmp/.X11-unix", 01777);
		chmod("/tmp/.X11-unix", 01777);
		server.xwayland = wlr_xwayland_create(server.wl_display, server.compositor, true);
		if (server.xwayland) {
			server.xwayland_ready.notify = server_xwayland_ready;
			wl_signal_add(&server.xwayland->events.ready, &server.xwayland_ready);
			server.xwayland_new_surface.notify = server_new_xwayland_surface;
			wl_signal_add(&server.xwayland->events.new_surface, &server.xwayland_new_surface);
			wlr_xwayland_set_seat(server.xwayland, server.seat);
			if (server.xwayland->display_name && server.xwayland->display_name[0] != '\0') {
				setenv("DISPLAY", server.xwayland->display_name, 1);
				wlr_log(WLR_INFO, "lazy XWayland enabled on DISPLAY=%s",
					server.xwayland->display_name);
			}
		} else {
			wlr_log(WLR_ERROR, "failed to initialize XWayland; continuing in pure Wayland mode");
		}
	}

	if (enable_yserver && start_yserver_rootless(&server)) {
		server.pending_startup_cmd = startup_cmd;
	} else {
		if (getenv("DBUS_SESSION_BUS_ADDRESS") &&
				access("/usr/bin/dbus-update-activation-environment", X_OK) == 0) {
			if (getenv("DISPLAY")) {
				spawn_command("dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE");
			} else {
				spawn_command("dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE");
			}
		}
		if (startup_cmd) {
			spawn_command(startup_cmd);
		}
	}

	wlr_log(WLR_INFO, "curvewm running on WAYLAND_DISPLAY=%s", socket);
	wl_display_run(server.wl_display);

	if (server.xwayland) {
		wl_list_remove(&server.xwayland_ready.link);
		wl_list_remove(&server.xwayland_new_surface.link);
		wlr_xwayland_destroy(server.xwayland);
		server.xwayland = NULL;
	}
	if (server.yserver_timer) wl_event_source_remove(server.yserver_timer);
	if (server.yserver_fd_src) wl_event_source_remove(server.yserver_fd_src);
	if (server.yserver_fd >= 0) close(server.yserver_fd);
	if (server.yserver_pid > 0) {
		kill(server.yserver_pid, SIGTERM);
		waitpid(server.yserver_pid, NULL, 0);
	}

	wl_display_destroy_clients(server.wl_display);
	if (server.clock_timer) wl_event_source_remove(server.clock_timer);
	if (server.sigint_src) wl_event_source_remove(server.sigint_src);
	if (server.sigterm_src) wl_event_source_remove(server.sigterm_src);
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_xcursor_manager_destroy(server.cursor_mgr);
	wlr_cursor_destroy(server.cursor);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	wlr_backend_destroy(server.backend);
	wl_display_destroy(server.wl_display);

	if (server.font_bold) fcft_destroy(server.font_bold);
	if (server.font) fcft_destroy(server.font);
	fcft_fini();
	return 0;
}
