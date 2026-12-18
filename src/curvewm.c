/* SPDX-License-Identifier: 0BSD */
/*
 * curvewm - Wayland desktop compositor and hybrid tiling/floating window manager
 * for Curve Linux (0.2.9).
 *
 * Built on wlroots-0.18, wayland-server, pixman-1, fcft, libpng, stb_image,
 * libdbus-1, libxcb, and libxkbcommon.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE 1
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
#include "xembed_worker.h"

#include <ctype.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/input-event-codes.h>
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
#include <ucontext.h>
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
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/xcursor.h>
#include <wlr/xwayland.h>
#include <xkbcommon/xkbcommon.h>

#define BORDER_ACTIVE_W     2
#define BORDER_INACTIVE_W   1
#define MIN_WIN_WIDTH       200
#define MIN_WIN_HEIGHT      120
#define TELEMETRY_TIMER_MS  2000
#define ASYNC_DRAIN_MS      200
#define HOTKEY_BIN          "/usr/bin/curve-hotkey"
#define HOTKEY_BIN_FALLBACK "/usr/lib/curvewm/curve-hotkey"
#define XWAYLAND_BIN        "/usr/bin/Xwayland"
#define MAX_IPC_SUBS        16
#define MAX_TILED_VIEWS     64
#define XWAYLAND_COORD_MIN  (-16384)
#define XWAYLAND_COORD_MAX  16384
#define XWAYLAND_SIZE_MAX   16384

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

struct curve_ipc_sub {
	int fd;
	struct wl_event_source *ev_src;
	int eagain_count;
};

struct curve_session_lock;

struct curve_server {
	struct wl_display *wl_display;
	struct wl_event_loop *event_loop;
	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wl_listener session_active;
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
	struct wlr_scene_tree *layer_fullscreen;
	struct wlr_scene_tree *layer_xwayland_or;
	struct wlr_scene_tree *layer_top;
	struct wlr_scene_tree *layer_overlay;
	struct wlr_scene_tree *layer_popups;
	struct wlr_scene_tree *layer_lock;
	struct wlr_scene_tree *layer_gamma;

	/* Desktop wallpaper, brightness, theme, and top status bar settings */
	char wallpaper_path[1024];
	int scrim_pct;
	int brightness_pct;
	enum curve_theme_id theme;
	bool no_bar;
	char last_clock_key[32];
	struct wl_event_source *telemetry_timer;
	struct wl_event_source *async_timer;
	struct wl_event_source *wake_timer;
	int wake_pass;
	struct wl_event_source *sigint_src;
	struct wl_event_source *sigterm_src;

	/* Telemetry & typography */
	struct curve_telemetry telemetry;
	struct curve_fonts fonts;

	/* Native MPRIS, SNI/AppIndicator/XEmbed tray, notifications, and tray menu */
	struct mpris *mpris;
	struct wl_event_source *mpris_fd_src;
	int mpris_fd;
	struct app_tray *app_tray;
	struct wl_event_source *tray_fd_src;
	int tray_fd;
	struct xembed_worker *xembed_worker;
	struct wl_event_source *xembed_fd_src;
	struct notif_watch notif;
	struct wl_event_source *notif_fd_src;

	struct tray_menu *active_menu;
	struct wlr_scene_buffer *menu_node;
	struct wlr_output *menu_output;
	int menu_anchor_x, menu_anchor_y;
	int menu_x, menu_y, menu_w, menu_h;

	/* Workspaces & hybrid layout state */
	int current_ws;              /* 1..10 */
	int ws_scroll;               /* 1..6 */
	enum curve_layout_mode layout_mode;
	float master_ratio;
	uint64_t next_view_id;

	/* UNIX IPC control server */
	int ipc_fd;
	char ipc_sock_path[256];
	struct wl_event_source *ipc_ev_src;
	struct curve_ipc_sub ipc_subs[MAX_IPC_SUBS];

	/* Protocols */
	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_list views;      /* MRU focus/stacking order */
	struct wl_list tile_order; /* Stable tiling order */
	int cascade_idx;

	struct wlr_xdg_decoration_manager_v1 *xdg_deco_mgr;
	struct wl_listener new_xdg_decoration;

	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_listener new_layer_surface;
	struct wl_list layer_surfaces;
	struct wlr_layer_surface_v1 *focused_layer;

	/* ext-session-lock-v1 (swaylock) */
	struct wlr_session_lock_manager_v1 *session_lock_mgr;
	struct wl_listener new_session_lock;
	struct curve_session_lock *cur_lock;
	bool locked;

	/* wlr-gamma-control-unstable-v1 & compositor brightness LUT */
	struct wlr_gamma_control_manager_v1 *gamma_control_mgr;
	struct wl_listener gamma_control_set_gamma;

	/* Optional lazy XWayland bridge */
	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready;
	struct wl_listener xwayland_new_surface;
	xcb_atom_t xwayland_atom_dialog;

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
	struct wlr_virtual_keyboard_manager_v1 *virtual_kbd_mgr;
	struct wl_listener new_virtual_keyboard;
	struct wlr_virtual_pointer_manager_v1 *virtual_ptr_mgr;
	struct wl_listener new_virtual_pointer;
	struct wl_list keyboards;
	bool has_had_keyboard;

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

	/* Outputs & output management */
	struct wlr_output_layout *output_layout;
	struct wlr_output *active_output;
	struct wlr_output_manager_v1 *output_mgr;
	struct wl_listener output_mgr_apply;
	struct wl_listener output_mgr_test;
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_output_power_manager_v1 *output_power_mgr;
	struct wl_listener output_power_set_mode;
	struct wl_list outputs;
	struct wl_listener new_output;
	bool shutting_down;
};

struct curve_output {
	struct wl_list link;
	struct curve_server *server;
	struct wlr_output *wlr_output;

	/* Per-output scene nodes (multi-monitor desktop, bar, lock blackout, gamma fallback) */
	struct wlr_scene_rect *bg_rect;
	struct wlr_scene_buffer *bg_wallpaper;
	struct wlr_scene_buffer *bar_node;
	struct curve_bar_hitboxes bar_hits;
	struct wlr_scene_rect *lock_bg_rect;
	struct wlr_scene_rect *gamma_dim_rect;
	struct wlr_scene_rect *wake_flash_rect;
	bool bar_hidden_by_layer;
	bool bg_hidden_by_layer;
	bool bar_hidden_by_fullscreen;
	bool gamma_dirty;
	bool force_full_damage;
	bool sw_cursor_locked;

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
	struct wl_list link;      /* server->views (MRU) */
	struct wl_list tile_link; /* server->tile_order */
	struct curve_server *server;
	struct wlr_output *output;
	uint64_t id;
	enum curve_view_type type;
	struct wlr_xdg_toplevel *xdg_toplevel;
	struct wlr_xwayland_surface *xsurface;
	struct curve_decoration *deco;

	struct wlr_scene_tree *frame_tree;
	struct wlr_scene_rect *border[4];
	struct wlr_scene_tree *xdg_tree;
	struct wlr_scene_tree *content_tree;

	bool mapped;
	bool associated;
	bool placed;
	bool focused;
	bool maximized;
	bool fullscreen;
	bool minimized;
	bool floating;
	bool is_popup;
	int workspace; /* 1..10 */

	int x, y;
	int width, height;
	int geo_x, geo_y;
	struct wlr_box saved_box;
	struct wlr_box saved_fs_box;
	bool saved_fs_max;
	bool saved_fs_floating;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener set_title;
	struct wl_listener set_app_id;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener request_minimize;
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener request_configure;
	struct wl_listener request_activate;
	struct wl_listener set_geometry;
	struct wl_listener set_class;
	struct wl_listener set_role;
	struct wl_listener set_parent;
	struct wl_listener set_window_type;
	struct wl_listener set_hints;
	struct wl_listener set_decorations;
	struct wl_listener set_override_redirect;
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
	struct wl_listener set_override_redirect;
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

struct curve_lock_surface {
	struct wl_list link;
	struct curve_session_lock *parent;
	struct wlr_session_lock_surface_v1 *lock_surface;
	struct wlr_scene_tree *tree;
	struct wl_listener map;
	struct wl_listener destroy;
};

struct curve_session_lock {
	struct curve_server *server;
	struct wlr_session_lock_v1 *lock;
	struct wl_list surfaces;
	struct wl_listener new_surface;
	struct wl_listener unlock;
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
static void update_wallpaper(struct curve_server *server);
static void update_lock_and_gamma_overlays(struct curve_server *server);
static void focus_view(struct curve_view *view);
static void focus_topmost_view(struct curve_server *server);
static void view_update_decoration(struct curve_view *view);
static void arrange_workspace(struct curve_server *server);
static void arrange_layer_surfaces(struct curve_server *server, struct wlr_output *output);
static void update_output_manager_config(struct curve_server *server);
static void ipc_notify_subscribers(struct curve_server *server);
static void switch_workspace(struct curve_server *server, int ws);
static void move_focused_to_workspace(struct curve_server *server, int ws);
static void set_layout_mode(struct curve_server *server, enum curve_layout_mode mode);
static void toggle_maximize(struct curve_view *view);
static void set_fullscreen(struct curve_view *view, bool fs);
static void set_minimized(struct curve_view *view, bool min);
static void process_cursor_motion(struct curve_server *server, uint32_t time_msec);
static void reload_and_restore_cursor(struct curve_server *server);
static void wake_all_outputs(struct curve_server *server, bool schedule_retries);
static void dismiss_shell_overlays(struct curve_server *server);
static void update_seat_capabilities(struct curve_server *server);
static struct wlr_keyboard *ensure_seat_keyboard(struct curve_server *server);
static void seat_focus_surface(struct curve_server *server,
		struct wlr_surface *surface, bool force_reenter);
static void restore_keyboard_focus(struct curve_server *server, bool force_reenter);
static bool xwayland_surface_wants_floating(const struct curve_server *server,
		const struct wlr_xwayland_surface *xs);
static bool view_accepts_keyboard_focus(const struct curve_view *view);
static bool view_wants_auto_focus(const struct curve_view *view);
static struct curve_view *create_xwayland_view(struct curve_server *server,
		struct wlr_xwayland_surface *xsurface);
static struct curve_xwayland_or *create_xwayland_or(struct curve_server *server,
		struct wlr_xwayland_surface *xsurface);
static void xwayland_view_teardown(struct curve_view *view);
static void xwayland_or_teardown(struct curve_xwayland_or *or);
static void xwayland_view_refresh_hints(struct curve_view *view, bool relayout);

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

/* ---------- Output & Utility Helpers ---------- */

static struct curve_output *find_curve_output(struct curve_server *server,
		const struct wlr_output *wlr_out) {
	if (!wlr_out) return NULL;
	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->wlr_output == wlr_out) return out;
	}
	return NULL;
}

static struct wlr_output *primary_output(struct curve_server *server) {
	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->wlr_output && out->wlr_output->enabled) {
			return out->wlr_output;
		}
	}
	if (!wl_list_empty(&server->outputs)) {
		out = wl_container_of(server->outputs.next, out, link);
		return out->wlr_output;
	}
	return NULL;
}

static struct wlr_output *get_active_output(struct curve_server *server) {
	if (server->active_output && find_curve_output(server, server->active_output)) {
		return server->active_output;
	}
	if (server->output_layout && server->cursor) {
		struct wlr_output *co = wlr_output_layout_output_at(
			server->output_layout, server->cursor->x, server->cursor->y);
		if (co) {
			server->active_output = co;
			return co;
		}
	}
	server->active_output = primary_output(server);
	return server->active_output;
}

static void get_output_layout_box(struct curve_server *server,
		struct wlr_output *wlr_out, struct wlr_box *box) {
	memset(box, 0, sizeof(*box));
	if (!wlr_out) {
		box->width = 1024;
		box->height = 768;
		return;
	}
	if (server->output_layout) {
		wlr_output_layout_get_box(server->output_layout, wlr_out, box);
	}
	if (box->width <= 0 || box->height <= 0) {
		int w = 0, h = 0;
		wlr_output_effective_resolution(wlr_out, &w, &h);
		box->width = w > 0 ? w : 1024;
		box->height = h > 0 ? h : 768;
	}
}

static bool bar_is_visible_on(const struct curve_server *server,
		const struct curve_output *out) {
	if (server->no_bar) return false;
	if (out && (out->bar_hidden_by_layer || out->bar_hidden_by_fullscreen)) {
		return false;
	}
	return true;
}

static int active_bar_height_on(const struct curve_server *server,
		const struct curve_output *out) {
	return bar_is_visible_on(server, out) ? CURVE_BAR_HEIGHT : 0;
}

static const char *resolve_hotkey_bin(void) {
	if (access(HOTKEY_BIN, X_OK) == 0) return HOTKEY_BIN;
	return HOTKEY_BIN_FALLBACK;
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
		}
	}
}

static void spawn_hotkey(const char *arg) {
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "%s %s", resolve_hotkey_bin(), arg);
	spawn_command(cmd);
}

static void spawn_palette(void) {
	if (access("/usr/bin/curve-palette", X_OK) == 0) {
		spawn_command("/usr/bin/curve-palette");
		return;
	}
	const char *menu = getenv("MENU");
	spawn_command((menu && *menu) ? menu : "fuzzel");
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

static struct wlr_surface *view_surface(struct curve_view *view) {
	if (!view) return NULL;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		return view->xsurface ? view->xsurface->surface : NULL;
	}
	return (view->xdg_toplevel && view->xdg_toplevel->base)
		? view->xdg_toplevel->base->surface : NULL;
}

static const char *view_app_id_str(struct curve_view *view) {
	if (!view) return "";
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->class && view->xsurface->class[0]) {
			return view->xsurface->class;
		}
		if (view->xsurface && view->xsurface->instance && view->xsurface->instance[0]) {
			return view->xsurface->instance;
		}
		return "";
	}
	if (view->xdg_toplevel && view->xdg_toplevel->app_id && view->xdg_toplevel->app_id[0]) {
		return view->xdg_toplevel->app_id;
	}
	return "";
}

static const char *view_title_str(struct curve_view *view) {
	if (!view) return "Window";
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->title && view->xsurface->title[0]) {
			return view->xsurface->title;
		}
		const char *app = view_app_id_str(view);
		return app[0] ? app : "Window";
	}
	if (view->xdg_toplevel && view->xdg_toplevel->title && view->xdg_toplevel->title[0]) {
		return view->xdg_toplevel->title;
	}
	const char *app = view_app_id_str(view);
	return app[0] ? app : "Window";
}

/* Reserved outer border slot: 0px in fullscreen, popup/menu, or tiled gapless mode, 2px otherwise */
static int view_frame_border_w(const struct curve_view *view) {
	if (!view || view->fullscreen || view->is_popup) {
		return 0;
	}
	if (!view->floating && !view->maximized &&
			view->server->layout_mode == CURVE_LAYOUT_GAPLESS) {
		return 0;
	}
	return BORDER_ACTIVE_W;
}

static bool xwayland_coord_is_reasonable(int v) {
	return v >= XWAYLAND_COORD_MIN && v <= XWAYLAND_COORD_MAX;
}

static void safe_xwayland_configure(struct wlr_xwayland_surface *xs,
		int x, int y, int w, int h) {
	if (!xs || !xs->xwm) return;
	if (x < XWAYLAND_COORD_MIN) x = XWAYLAND_COORD_MIN;
	if (x > XWAYLAND_COORD_MAX) x = XWAYLAND_COORD_MAX;
	if (y < XWAYLAND_COORD_MIN) y = XWAYLAND_COORD_MIN;
	if (y > XWAYLAND_COORD_MAX) y = XWAYLAND_COORD_MAX;
	if (w < 1) w = 1;
	if (w > XWAYLAND_SIZE_MAX) w = XWAYLAND_SIZE_MAX;
	if (h < 1) h = 1;
	if (h > XWAYLAND_SIZE_MAX) h = XWAYLAND_SIZE_MAX;
	wlr_xwayland_surface_configure(xs,
		(int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h);
}

static bool view_is_visible(const struct curve_view *view) {
	return view && view->mapped && !view->minimized &&
		view->workspace == view->server->current_ws;
}

static struct wlr_output *view_effective_output(struct curve_view *view) {
	if (view && view->output && find_curve_output(view->server, view->output)) {
		return view->output;
	}
	struct wlr_output *act = get_active_output(view->server);
	if (view) view->output = act;
	return act;
}

static void view_set_activated(struct curve_view *view, bool activated) {
	if (!view) return;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->xwm &&
				!view->xsurface->override_redirect) {
			wlr_xwayland_surface_activate(view->xsurface, activated);
			if (activated) {
				wlr_xwayland_surface_restack(view->xsurface, NULL, XCB_STACK_MODE_ABOVE);
			}
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_activated(view->xdg_toplevel, activated);
	}
}

static void view_set_maximized_state(struct curve_view *view, bool maximized) {
	if (!view) return;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->xwm &&
				!view->xsurface->override_redirect) {
			wlr_xwayland_surface_set_maximized(view->xsurface, maximized);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, maximized);
	}
}

static void view_set_fullscreen_state(struct curve_view *view, bool fs) {
	if (!view) return;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->xwm &&
				!view->xsurface->override_redirect) {
			wlr_xwayland_surface_set_fullscreen(view->xsurface, fs);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, fs);
	}
}

static void view_configure_geometry(struct curve_view *view, int w, int h) {
	if (!view) return;
	int min_w = view->is_popup ? 1 : MIN_WIN_WIDTH;
	int min_h = view->is_popup ? 1 : MIN_WIN_HEIGHT;
	if (w < min_w) w = min_w;
	if (h < min_h) h = min_h;
	if (w > XWAYLAND_SIZE_MAX) w = XWAYLAND_SIZE_MAX;
	if (h > XWAYLAND_SIZE_MAX) h = XWAYLAND_SIZE_MAX;
	int bw = view_frame_border_w(view);
	if (view->type == CURVE_VIEW_XWAYLAND) {
		safe_xwayland_configure(view->xsurface,
			view->x + bw, view->y + bw, w, h);
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, w, h);
	}
}

static void view_close(struct curve_view *view) {
	if (!view) return;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (view->xsurface && view->xsurface->xwm) {
			wlr_xwayland_surface_close(view->xsurface);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_send_close(view->xdg_toplevel);
	}
}

static void view_get_geometry(struct curve_view *view, struct wlr_box *geo) {
	memset(geo, 0, sizeof(*geo));
	if (!view) return;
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

static struct curve_view *focused_view(struct curve_server *server) {
	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (view_is_visible(v) && v->focused) {
			return v;
		}
	}
	return NULL;
}

static uint32_t compute_ws_occupied(struct curve_server *server) {
	uint32_t mask = 0;
	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v->mapped && v->workspace >= 1 && v->workspace <= CURVE_NUM_WORKSPACES) {
			mask |= (1u << (v->workspace - 1));
		}
	}
	return mask;
}

/* ---------- Per-Output Wallpaper, Top Bar, Lock Blackout, and Gamma Dim ---------- */

static void update_lock_and_gamma_overlays(struct curve_server *server) {
	int pct = server->brightness_pct;
	if (pct < 5) pct = 5;
	if (pct > 100) pct = 100;

	float lock_col[4] = { 0x18 / 255.0f, 0x14 / 255.0f, 0x16 / 255.0f, 1.0f };
	float dim_alpha = (float)(100 - pct) / 100.0f;
	float dim_col[4] = { 0.0f, 0.0f, 0.0f, dim_alpha };

	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (!out->wlr_output || !out->wlr_output->enabled) continue;
		struct wlr_box box = {0};
		get_output_layout_box(server, out->wlr_output, &box);
		if (box.width <= 0 || box.height <= 0) continue;

		if (!out->lock_bg_rect) {
			out->lock_bg_rect = wlr_scene_rect_create(
				server->layer_lock, box.width, box.height, lock_col);
		} else {
			wlr_scene_rect_set_size(out->lock_bg_rect, box.width, box.height);
			wlr_scene_rect_set_color(out->lock_bg_rect, lock_col);
		}
		wlr_scene_node_set_position(&out->lock_bg_rect->node, box.x, box.y);
		wlr_scene_node_lower_to_bottom(&out->lock_bg_rect->node);
		wlr_scene_node_set_enabled(&out->lock_bg_rect->node, server->locked);

		size_t gamma_sz = wlr_output_get_gamma_size(out->wlr_output);
		bool need_scene_dim = (gamma_sz == 0 && pct < 100);
		if (!out->gamma_dim_rect) {
			out->gamma_dim_rect = wlr_scene_rect_create(
				server->layer_gamma, box.width, box.height, dim_col);
		} else {
			wlr_scene_rect_set_size(out->gamma_dim_rect, box.width, box.height);
			wlr_scene_rect_set_color(out->gamma_dim_rect, dim_col);
		}
		wlr_scene_node_set_position(&out->gamma_dim_rect->node, box.x, box.y);
		wlr_scene_node_set_enabled(&out->gamma_dim_rect->node, need_scene_dim);

		out->gamma_dirty = true;
		wlr_output_schedule_frame(out->wlr_output);
	}
}

static void update_wallpaper(struct curve_server *server) {
	const struct curve_palette *pal = curve_palette_get(server->theme);
	float bgf[4];
	curve_argb_to_float4(pal->bg_backdrop, bgf);
	const char *wp_path = server->wallpaper_path[0]
		? server->wallpaper_path : CURVE_WALLPAPER_DEFAULT;

	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (!out->wlr_output || !out->wlr_output->enabled) continue;
		struct wlr_box box = {0};
		get_output_layout_box(server, out->wlr_output, &box);
		if (box.width <= 0 || box.height <= 0) continue;

		if (!out->bg_rect) {
			out->bg_rect = wlr_scene_rect_create(
				server->layer_bg, box.width, box.height, bgf);
		} else {
			wlr_scene_rect_set_size(out->bg_rect, box.width, box.height);
			wlr_scene_rect_set_color(out->bg_rect, bgf);
		}
		wlr_scene_node_set_position(&out->bg_rect->node, box.x, box.y);

		if (out->bg_hidden_by_layer) {
			if (out->bg_wallpaper) {
				wlr_scene_node_set_enabled(&out->bg_wallpaper->node, false);
			}
			continue;
		}

		struct curve_pixel_buffer *buf = pixel_buffer_create(box.width, box.height);
		if (!buf) continue;
		ui_render_wallpaper(wp_path, box.width, box.height,
			server->scrim_pct, server->theme, buf->pixels);

		if (!out->bg_wallpaper) {
			out->bg_wallpaper = wlr_scene_buffer_create(server->layer_bg, &buf->base);
		} else {
			wlr_scene_buffer_set_buffer(out->bg_wallpaper, &buf->base);
		}
		wlr_scene_node_set_position(&out->bg_wallpaper->node, box.x, box.y);
		wlr_scene_node_set_enabled(&out->bg_wallpaper->node, true);
		wlr_buffer_drop(&buf->base);
	}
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

static void close_tray_menu(struct curve_server *server) {
	if (!server) return;
	if (server->menu_node) {
		wlr_scene_node_destroy(&server->menu_node->node);
		server->menu_node = NULL;
	}
	if (server->active_menu) {
		struct tray_menu *m = server->active_menu;
		server->active_menu = NULL;
		if (server->app_tray) {
			app_tray_menu_close(server->app_tray, m);
		}
	}
	server->menu_output = NULL;
	server->menu_w = 0;
	server->menu_h = 0;
}

static void render_tray_menu(struct curve_server *server) {
	if (!server || !server->active_menu) return;
	int w = 0, h = 0;
	tray_menu_measure(server->active_menu, &server->fonts, &w, &h);
	if (w <= 0 || h <= 0) return;

	struct wlr_output *out = server->menu_output ? server->menu_output : get_active_output(server);
	struct wlr_box box = { 0, 0, 1280, 720 };
	if (out) {
		get_output_layout_box(server, out, &box);
	}
	int x = server->menu_anchor_x;
	int y = server->menu_anchor_y;
	int min_y = box.y + CURVE_BAR_HEIGHT + 4;
	if (y < min_y) y = min_y;
	if (x + w > box.x + box.width - 8) x = box.x + box.width - 8 - w;
	if (x < box.x + 8) x = box.x + 8;
	if (y + h > box.y + box.height - 8) y = box.y + box.height - 8 - h;
	if (y < box.y + 4) y = box.y + 4;

	struct curve_pixel_buffer *buf = pixel_buffer_create(w, h);
	if (!buf) return;
	tray_menu_render(server->active_menu, &server->fonts, server->theme, buf->pixels, w, h);

	if (!server->menu_node) {
		server->menu_node = wlr_scene_buffer_create(server->layer_popups, &buf->base);
	} else {
		wlr_scene_buffer_set_buffer(server->menu_node, &buf->base);
	}
	wlr_scene_node_set_position(&server->menu_node->node, x, y);
	wlr_scene_node_set_enabled(&server->menu_node->node, true);
	wlr_buffer_drop(&buf->base);

	server->menu_x = x;
	server->menu_y = y;
	server->menu_w = w;
	server->menu_h = h;
}

static void on_tray_menu_open(void *data, struct tray_menu *menu, int x, int y) {
	struct curve_server *server = data;
	if (!server || !menu) return;
	curve_shell_notify_hide();
	if (server->menu_node) {
		wlr_scene_node_destroy(&server->menu_node->node);
		server->menu_node = NULL;
	}
	server->active_menu = menu;
	server->menu_anchor_x = x;
	server->menu_anchor_y = y;
	server->menu_output = wlr_output_layout_output_at(server->output_layout, x, y);
	if (!server->menu_output) server->menu_output = get_active_output(server);
	render_tray_menu(server);
}

static void update_status_bar(struct curve_server *server) {
	format_clock_key(server->last_clock_key, sizeof(server->last_clock_key));

	struct curve_view *fv = focused_view(server);
	struct mpris_now_playing np;
	memset(&np, 0, sizeof(np));
	bool has_media = server->mpris && mpris_get_now_playing(server->mpris, &np);

	struct curve_tray_slot slots[CURVE_BAR_MAX_TRAY];
	int n_slots = 0;
	int n_sni = server->app_tray ? app_tray_count(server->app_tray) : 0;
	for (int i = 0; i < n_sni && n_slots < CURVE_BAR_MAX_TRAY; i++) {
		struct app_tray_item_view v;
		if (!app_tray_item(server->app_tray, i, &v)) continue;
		struct curve_tray_slot *s = &slots[n_slots++];
		memset(s, 0, sizeof(*s));
		s->argb = v.icon;
		s->w = v.icon_w;
		s->h = v.icon_h;
		s->native = false;
		s->attention = (v.status == APP_TRAY_ATTENTION);
		tray_badge_from_strings(v.title, v.id, s->badge);
	}
	struct xembed_worker_snapshot xsnap;
	int n_xembed = server->xembed_worker
		? xembed_worker_snapshot(server->xembed_worker, &xsnap) : 0;
	for (int i = 0; i < n_xembed && n_slots < CURVE_BAR_MAX_TRAY; i++) {
		struct curve_tray_slot *s = &slots[n_slots++];
		memset(s, 0, sizeof(*s));
		if (xsnap.has_pixels[i]) {
			s->argb = xsnap.pixels[i];
			s->w = XEMBED_TRAY_ICON_SIZE;
			s->h = XEMBED_TRAY_ICON_SIZE;
		}
		s->native = false;
		s->badge[0] = 'X';
		s->badge[1] = '\0';
	}

	struct curve_bar_state st;
	memset(&st, 0, sizeof(st));
	st.is_wayland = true;
	st.theme = server->theme;
	st.active_ws = server->current_ws;
	st.ws_scroll = server->ws_scroll;
	st.ws_occupied = compute_ws_occupied(server);
	st.layout = server->layout_mode;
	st.has_focused = (fv != NULL);
	st.focused_app = fv ? view_app_id_str(fv) : NULL;
	st.focused_title = fv ? view_title_str(fv) : NULL;
	st.telemetry = &server->telemetry.data;
	st.media_visible = has_media;
	st.media_artist = has_media ? np.artist : NULL;
	st.media_title = has_media ? np.title : NULL;
	st.notif_enabled = true;
	st.notif_unread = server->notif.cur.unread;
	st.notif_dnd = server->notif.cur.dnd;
	st.tray = slots;
	st.tray_count = n_slots;

	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (!out->wlr_output || !out->wlr_output->enabled) continue;
		struct wlr_box box = {0};
		get_output_layout_box(server, out->wlr_output, &box);
		if (box.width <= 0) continue;

		if (!bar_is_visible_on(server, out)) {
			if (out->bar_node) {
				wlr_scene_node_set_enabled(&out->bar_node->node, false);
			}
			memset(&out->bar_hits, 0, sizeof(out->bar_hits));
			continue;
		}

		struct curve_pixel_buffer *buf = pixel_buffer_create(box.width, CURVE_BAR_HEIGHT);
		if (!buf) continue;
		bar_render(buf->pixels, box.width, CURVE_BAR_HEIGHT,
			&server->fonts, &st, &out->bar_hits);

		if (!out->bar_node) {
			out->bar_node = wlr_scene_buffer_create(server->layer_bar, &buf->base);
		} else {
			wlr_scene_buffer_set_buffer(out->bar_node, &buf->base);
		}
		wlr_scene_node_set_position(&out->bar_node->node, box.x, box.y);
		wlr_scene_node_set_enabled(&out->bar_node->node, true);
		wlr_buffer_drop(&buf->base);
	}
}

static int async_drain_callback(void *data) {
	struct curve_server *server = data;
	if (sys_telemetry_drain_async(&server->telemetry)) {
		update_status_bar(server);
	}
	if (server->telemetry.helper_fd >= 0) {
		wl_event_source_timer_update(server->async_timer, ASYNC_DRAIN_MS);
	}
	return 0;
}

static void on_mpris_change(void *data) {
	struct curve_server *server = data;
	if (server && !server->shutting_down) update_status_bar(server);
}

static void on_tray_change(void *data) {
	struct curve_server *server = data;
	if (server && !server->shutting_down) update_status_bar(server);
}

static void sync_mpris_fd(struct curve_server *server);
static void sync_tray_fd(struct curve_server *server);

static int mpris_fd_callback(int fd, uint32_t mask, void *data) {
	(void)fd;
	(void)mask;
	struct curve_server *server = data;
	if (server->mpris) {
		mpris_dispatch(server->mpris);
		sync_mpris_fd(server);
	}
	return 0;
}

static void sync_mpris_fd(struct curve_server *server) {
	int fd = server->mpris ? mpris_get_fd(server->mpris) : -1;
	if (fd == server->mpris_fd) return;
	if (server->mpris_fd_src) {
		wl_event_source_remove(server->mpris_fd_src);
		server->mpris_fd_src = NULL;
	}
	server->mpris_fd = fd;
	if (fd >= 0 && server->event_loop) {
		server->mpris_fd_src = wl_event_loop_add_fd(
			server->event_loop, fd, WL_EVENT_READABLE, mpris_fd_callback, server);
	}
}

static int tray_fd_callback(int fd, uint32_t mask, void *data) {
	(void)fd;
	(void)mask;
	struct curve_server *server = data;
	if (server->app_tray) {
		app_tray_dispatch(server->app_tray);
		sync_tray_fd(server);
	}
	return 0;
}

static void sync_tray_fd(struct curve_server *server) {
	int fd = server->app_tray ? app_tray_get_fd(server->app_tray) : -1;
	if (fd == server->tray_fd) return;
	if (server->tray_fd_src) {
		wl_event_source_remove(server->tray_fd_src);
		server->tray_fd_src = NULL;
	}
	server->tray_fd = fd;
	if (fd >= 0 && server->event_loop) {
		server->tray_fd_src = wl_event_loop_add_fd(
			server->event_loop, fd, WL_EVENT_READABLE, tray_fd_callback, server);
	}
}

static void teardown_xembed(struct curve_server *server) {
	if (!server) return;
	if (server->xembed_fd_src) {
		wl_event_source_remove(server->xembed_fd_src);
		server->xembed_fd_src = NULL;
	}
	if (server->xembed_worker) {
		xembed_worker_stop(server->xembed_worker);
		server->xembed_worker = NULL;
	}
}

static int xembed_fd_callback(int fd, uint32_t mask, void *data) {
	(void)fd;
	struct curve_server *server = data;
	if (!server->xembed_worker) return 0;
	bool alive = xembed_worker_drain_notify(server->xembed_worker);
	xcb_atom_t dlg = xembed_worker_dialog_atom(server->xembed_worker);
	if (dlg != XCB_ATOM_NONE && server->xwayland_atom_dialog != dlg) {
		server->xwayland_atom_dialog = dlg;
		struct curve_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (v->type == CURVE_VIEW_XWAYLAND && v->mapped) {
				xwayland_view_refresh_hints(v, true);
			}
		}
	}
	if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) || !alive) {
		teardown_xembed(server);
	}
	if (!server->shutting_down) update_status_bar(server);
	return 0;
}

static int notif_fd_callback(int fd, uint32_t mask, void *data) {
	(void)fd;
	(void)mask;
	struct curve_server *server = data;
	if (notif_watch_dispatch(&server->notif) && !server->shutting_down) {
		update_status_bar(server);
	}
	return 0;
}

static int telemetry_timer_callback(void *data) {
	struct curve_server *server = data;
	bool changed = sys_telemetry_poll(&server->telemetry);
	if (server->mpris) {
		mpris_tick(server->mpris);
		sync_mpris_fd(server);
	}
	if (server->app_tray) {
		app_tray_tick(server->app_tray);
		sync_tray_fd(server);
	}
	if (notif_watch_refresh(&server->notif)) {
		changed = true;
	}
	char ck[32];
	format_clock_key(ck, sizeof(ck));
	if (changed || strcmp(ck, server->last_clock_key) != 0) {
		update_status_bar(server);
	}
	if (server->telemetry.helper_fd >= 0 && server->async_timer) {
		wl_event_source_timer_update(server->async_timer, ASYNC_DRAIN_MS);
	}
	wl_event_source_timer_update(server->telemetry_timer, TELEMETRY_TIMER_MS);
	return 0;
}

/* ---------- Frameless Window Borders (2px #EA8383 active / 1px inactive / 0px gapless) ---------- */

static void view_update_decoration(struct curve_view *view) {
	if (!view || !view->frame_tree) {
		return;
	}

	struct wlr_box geo = {0};
	view_get_geometry(view, &geo);
	int fallback_w = view->is_popup ? 1 : 640;
	int fallback_h = view->is_popup ? 1 : 400;
	int w = geo.width > 0 ? geo.width : (view->width > 0 ? view->width : fallback_w);
	int h = geo.height > 0 ? geo.height : (view->height > 0 ? view->height : fallback_h);
	if (w < 1) w = 1;
	if (h < 1) h = 1;
	if (w > XWAYLAND_SIZE_MAX) w = XWAYLAND_SIZE_MAX;
	if (h > XWAYLAND_SIZE_MAX) h = XWAYLAND_SIZE_MAX;
	view->width = w;
	view->height = h;
	view->geo_x = geo.x;
	view->geo_y = geo.y;

	int bw = view_frame_border_w(view);
	int total_w = w + 2 * bw;
	int total_h = h + 2 * bw;

	const struct curve_palette *pal = curve_palette_get(view->server->theme);
	float bcol[4];
	curve_argb_to_float4(view->focused ? pal->border_active : pal->border_inactive, bcol);

	if (bw == 0) {
		for (int i = 0; i < 4; i++) {
			wlr_scene_node_set_enabled(&view->border[i]->node, false);
		}
	} else {
		int thick = view->focused ? BORDER_ACTIVE_W : BORDER_INACTIVE_W;
		int inset = bw - thick;
		int horiz_w = total_w - 2 * inset;
		int vert_h = total_h - 2 * inset - 2 * thick;
		if (horiz_w < 0) horiz_w = 0;
		if (vert_h < 0) vert_h = 0;
		for (int i = 0; i < 4; i++) {
			wlr_scene_node_set_enabled(&view->border[i]->node, true);
			wlr_scene_rect_set_color(view->border[i], bcol);
		}
		/* Top */
		wlr_scene_node_set_position(&view->border[0]->node, inset, inset);
		wlr_scene_rect_set_size(view->border[0], horiz_w, thick);
		/* Bottom */
		wlr_scene_node_set_position(&view->border[1]->node, inset, total_h - bw);
		wlr_scene_rect_set_size(view->border[1], horiz_w, thick);
		/* Left */
		wlr_scene_node_set_position(&view->border[2]->node, inset, inset + thick);
		wlr_scene_rect_set_size(view->border[2], thick, vert_h);
		/* Right */
		wlr_scene_node_set_position(&view->border[3]->node, total_w - bw, inset + thick);
		wlr_scene_rect_set_size(view->border[3], thick, vert_h);
	}

	if (view->xdg_tree) {
		wlr_scene_node_set_position(&view->xdg_tree->node, bw, bw);
	} else if (view->content_tree) {
		wlr_scene_node_set_position(&view->content_tree->node, bw, bw);
	}
}

/* ---------- Multi-Monitor Workspace & Hybrid 3-Mode Layout Engine ---------- */

static void arrange_workspace(struct curve_server *server) {
	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		out->bar_hidden_by_fullscreen = false;
	}

	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		struct wlr_output *vo = view_effective_output(v);
		struct curve_output *co = find_curve_output(server, vo);
		bool vis = view_is_visible(v);
		if (vis && v->fullscreen && co) {
			co->bar_hidden_by_fullscreen = true;
		}
		if (v->frame_tree) {
			wlr_scene_node_set_enabled(&v->frame_tree->node, vis);
			struct wlr_scene_tree *target_layer = (vis && v->fullscreen)
				? server->layer_fullscreen : server->layer_windows;
			if (v->frame_tree->node.parent != target_layer) {
				wlr_scene_node_reparent(&v->frame_tree->node, target_layer);
			}
		}
	}

	wl_list_for_each(out, &server->outputs, link) {
		if (!out->wlr_output || !out->wlr_output->enabled) continue;
		struct wlr_box obox = {0};
		get_output_layout_box(server, out->wlr_output, &obox);
		int bar_h = active_bar_height_on(server, out);

		struct curve_view *tiled[MAX_TILED_VIEWS];
		int ntiled = 0;

		wl_list_for_each(v, &server->tile_order, tile_link) {
			if (!view_is_visible(v) || view_effective_output(v) != out->wlr_output) {
				continue;
			}
			if (v->fullscreen) {
				v->x = obox.x;
				v->y = obox.y;
				wlr_scene_node_set_position(&v->frame_tree->node, v->x, v->y);
				view_configure_geometry(v, obox.width, obox.height);
				view_update_decoration(v);
				continue;
			}
			if (v->maximized) {
				int bw = view_frame_border_w(v);
				int cw = obox.width - 2 * bw;
				int ch = obox.height - bar_h - 2 * bw;
				if (cw < MIN_WIN_WIDTH) cw = MIN_WIN_WIDTH;
				if (ch < MIN_WIN_HEIGHT) ch = MIN_WIN_HEIGHT;
				v->x = obox.x;
				v->y = obox.y + bar_h;
				wlr_scene_node_set_position(&v->frame_tree->node, v->x, v->y);
				view_configure_geometry(v, cw, ch);
				view_update_decoration(v);
				continue;
			}
			if (!v->floating && server->layout_mode != CURVE_LAYOUT_FLOATING) {
				if (ntiled < MAX_TILED_VIEWS) {
					tiled[ntiled++] = v;
				}
			} else {
				if (!v->is_popup && v->y < obox.y + bar_h) {
					v->y = obox.y + bar_h;
					wlr_scene_node_set_position(&v->frame_tree->node, v->x, v->y);
					if (v->type == CURVE_VIEW_XWAYLAND) {
						view_configure_geometry(v, v->width, v->height);
					}
				}
				view_update_decoration(v);
			}
		}

		if (ntiled > 0 && server->layout_mode != CURVE_LAYOUT_FLOATING) {
			struct curve_rect usable = {
				obox.x, obox.y + bar_h, obox.width,
				obox.height > bar_h ? obox.height - bar_h : obox.height
			};
			struct curve_rect rects[MAX_TILED_VIEWS];
			if (curve_layout_compute(server->layout_mode, usable, ntiled,
					server->master_ratio, rects)) {
				for (int i = 0; i < ntiled; i++) {
					struct curve_view *tv = tiled[i];
					int bw = view_frame_border_w(tv);
					int cw = rects[i].w - 2 * bw;
					int ch = rects[i].h - 2 * bw;
					if (cw < MIN_WIN_WIDTH) cw = MIN_WIN_WIDTH;
					if (ch < MIN_WIN_HEIGHT) ch = MIN_WIN_HEIGHT;
					tv->x = rects[i].x;
					tv->y = rects[i].y;
					wlr_scene_node_set_position(&tv->frame_tree->node, tv->x, tv->y);
					view_configure_geometry(tv, cw, ch);
					view_update_decoration(tv);
				}
			}
		}
	}

	update_status_bar(server);
	ipc_notify_subscribers(server);
}

/* ---------- Focus & Window Actions ---------- */

static void update_seat_capabilities(struct curve_server *server) {
	if (!server || !server->seat) return;
	if (!wl_list_empty(&server->keyboards)) {
		server->has_had_keyboard = true;
	}
	const char *drop_env = getenv("CURVEWM_DROP_KBD_CAP_ON_EMPTY");
	bool drop_on_empty = (drop_env && strcmp(drop_env, "1") == 0);
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server->keyboards) || (!drop_on_empty && server->has_had_keyboard)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	wlr_seat_set_capabilities(server->seat, caps);
}

static struct wlr_keyboard *ensure_seat_keyboard(struct curve_server *server) {
	if (!server || !server->seat) return NULL;
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	if (!kb && !wl_list_empty(&server->keyboards)) {
		struct curve_keyboard *ckb =
			wl_container_of(server->keyboards.next, ckb, link);
		kb = ckb->wlr_keyboard;
		if (kb) {
			wlr_seat_set_keyboard(server->seat, kb);
		}
	}
	return kb;
}

static void seat_focus_surface(struct curve_server *server,
		struct wlr_surface *surface, bool force_reenter) {
	if (!server || !server->seat || !surface) return;
	if (force_reenter && server->seat->keyboard_state.focused_surface == surface) {
		wlr_seat_keyboard_clear_focus(server->seat);
	}
	struct wlr_keyboard *kb = ensure_seat_keyboard(server);
	if (kb) {
		wlr_seat_keyboard_notify_enter(server->seat, surface,
			kb->keycodes, kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(server->seat, surface,
			NULL, 0, NULL);
	}
}

static struct wlr_layer_surface_v1 *find_topmost_interactive_layer(
		struct curve_server *server) {
	static const enum zwlr_layer_shell_v1_layer order[2] = {
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
		ZWLR_LAYER_SHELL_V1_LAYER_TOP,
	};
	for (int pass = 0; pass < 2; pass++) {
		struct curve_layer_surface *ls;
		wl_list_for_each(ls, &server->layer_surfaces, link) {
			struct wlr_layer_surface_v1 *s = ls->layer_surface;
			if (!s || !s->surface || !s->surface->mapped) continue;
			if (s->current.layer != order[pass]) continue;
			if (s->current.keyboard_interactive ==
					ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
				return s;
			}
		}
	}
	return NULL;
}

static void focus_lock_surface_if_any(struct curve_server *server) {
	if (!server->locked || !server->cur_lock) return;
	struct curve_lock_surface *ls;
	wl_list_for_each(ls, &server->cur_lock->surfaces, link) {
		if (ls->lock_surface && ls->lock_surface->surface &&
				ls->lock_surface->surface->mapped) {
			seat_focus_surface(server, ls->lock_surface->surface, false);
			return;
		}
	}
}

static void restore_keyboard_focus(struct curve_server *server, bool force_reenter) {
	if (!server || !server->seat) return;
	if (server->locked) {
		focus_lock_surface_if_any(server);
		return;
	}
	if (server->focused_layer) {
		if (!server->focused_layer->surface ||
				!server->focused_layer->surface->mapped ||
				server->focused_layer->current.keyboard_interactive ==
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
			server->focused_layer = NULL;
		}
	}
	if (!server->focused_layer) {
		server->focused_layer = find_topmost_interactive_layer(server);
	}
	if (server->focused_layer && server->focused_layer->surface) {
		seat_focus_surface(server, server->focused_layer->surface, force_reenter);
		return;
	}
	struct curve_view *fv = focused_view(server);
	if (fv && view_surface(fv)) {
		seat_focus_surface(server, view_surface(fv), force_reenter);
	} else {
		focus_topmost_view(server);
	}
}

static void focus_view(struct curve_view *view) {
	if (!view || !view_is_visible(view)) {
		return;
	}
	if (!view_accepts_keyboard_focus(view)) {
		if (view->frame_tree) {
			wlr_scene_node_raise_to_top(&view->frame_tree->node);
		}
		return;
	}
	struct curve_server *server = view->server;
	if (server->locked) {
		return;
	}
	if (server->focused_layer) {
		if (server->focused_layer->surface &&
				server->focused_layer->surface->mapped &&
				server->focused_layer->current.keyboard_interactive ==
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
			return;
		}
		server->focused_layer = NULL;
	}

	struct wlr_output *vo = view_effective_output(view);
	if (vo) server->active_output = vo;

	struct wlr_seat *seat = server->seat;
	struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	struct wlr_surface *surface = view_surface(view);
	if (!surface) {
		return;
	}

	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v != view && v->focused) {
			v->focused = false;
			view_set_activated(v, false);
			view_update_decoration(v);
		}
	}
	if (prev_surface && prev_surface != surface) {
		struct wlr_xwayland_surface *prev_x =
			wlr_xwayland_surface_try_from_wlr_surface(prev_surface);
		if (prev_x && prev_x->xwm) {
			wlr_xwayland_surface_activate(prev_x, false);
		}
	}

	wlr_scene_node_raise_to_top(&view->frame_tree->node);
	wl_list_remove(&view->link);
	wl_list_insert(&server->views, &view->link);

	view->focused = true;
	view_set_activated(view, true);
	view_update_decoration(view);

	seat_focus_surface(server, surface, false);
	update_status_bar(server);
	ipc_notify_subscribers(server);
}

static void focus_topmost_view(struct curve_server *server) {
	if (server->locked) {
		focus_lock_surface_if_any(server);
		return;
	}
	struct wlr_output *act = get_active_output(server);
	struct curve_view *v;
	if (act) {
		wl_list_for_each(v, &server->views, link) {
			if (view_is_visible(v) && view_wants_auto_focus(v) &&
					view_effective_output(v) == act) {
				focus_view(v);
				return;
			}
		}
	}
	wl_list_for_each(v, &server->views, link) {
		if (view_is_visible(v) && view_wants_auto_focus(v)) {
			focus_view(v);
			return;
		}
	}
	wl_list_for_each(v, &server->views, link) {
		if (view_is_visible(v) && view_accepts_keyboard_focus(v) &&
				!(v->is_popup && (v->width <= 4 || v->height <= 4))) {
			focus_view(v);
			return;
		}
	}
	wl_list_for_each(v, &server->views, link) {
		if (v->focused) {
			v->focused = false;
			view_set_activated(v, false);
			view_update_decoration(v);
		}
	}
	wlr_seat_keyboard_clear_focus(server->seat);
	update_status_bar(server);
	ipc_notify_subscribers(server);
}

static void focus_cycle_tile(struct curve_server *server, int dir) {
	struct curve_view *vis[MAX_TILED_VIEWS];
	int n = 0;
	int cur = -1;
	struct curve_view *v;
	wl_list_for_each(v, &server->tile_order, tile_link) {
		if (!view_is_visible(v) || !view_wants_auto_focus(v)) continue;
		if (v->focused) cur = n;
		if (n < MAX_TILED_VIEWS) vis[n++] = v;
	}
	if (n < 2) {
		if (n == 1) focus_view(vis[0]);
		return;
	}
	int next = (cur < 0) ? 0 : ((cur + dir + n) % n);
	focus_view(vis[next]);
}

static void focus_output_cycle(struct curve_server *server, int dir, bool move_win) {
	struct wlr_output *outs[CURVE_MAX_OUTPUTS];
	int n = 0, cur = -1;
	struct wlr_output *act = get_active_output(server);
	struct curve_output *co;
	wl_list_for_each(co, &server->outputs, link) {
		if (!co->wlr_output || !co->wlr_output->enabled) continue;
		if (co->wlr_output == act) cur = n;
		if (n < CURVE_MAX_OUTPUTS) outs[n++] = co->wlr_output;
	}
	if (n <= 1) return;
	int next = (cur < 0) ? 0 : ((cur + dir + n) % n);
	struct wlr_output *target = outs[next];

	struct curve_view *fv = focused_view(server);
	if (move_win && fv) {
		fv->output = target;
		server->active_output = target;
		arrange_workspace(server);
		focus_view(fv);
		return;
	}
	server->active_output = target;
	struct wlr_box box = {0};
	get_output_layout_box(server, target, &box);
	if (box.width > 0 && box.height > 0) {
		wlr_cursor_warp_closest(server->cursor, NULL,
			box.x + box.width * 0.5, box.y + box.height * 0.5);
	}
	focus_topmost_view(server);
}

static void promote_focused_to_master(struct curve_server *server) {
	struct curve_view *fv = focused_view(server);
	if (!fv) return;
	wl_list_remove(&fv->tile_link);
	wl_list_insert(&server->tile_order, &fv->tile_link);
	fv->floating = false;
	arrange_workspace(server);
}

static void dismiss_shell_overlays(struct curve_server *server) {
	close_tray_menu(server);
	curve_shell_notify_hide();
	if (server && server->focused_layer) {
		const char *ns = server->focused_layer->namespace;
		if (ns && strncmp(ns, "curve-shell", 11) == 0) {
			server->focused_layer = NULL;
		}
	}
}

static void switch_workspace(struct curve_server *server, int ws) {
	if (ws < 1) ws = 1;
	if (ws > CURVE_NUM_WORKSPACES) ws = CURVE_NUM_WORKSPACES;
	dismiss_shell_overlays(server);
	if (ws == server->current_ws) {
		focus_topmost_view(server);
		return;
	}

	server->current_ws = ws;
	if (ws < server->ws_scroll) server->ws_scroll = ws;
	if (ws > server->ws_scroll + 4) server->ws_scroll = ws - 4;
	if (server->ws_scroll < 1) server->ws_scroll = 1;
	if (server->ws_scroll > 6) server->ws_scroll = 6;

	arrange_workspace(server);
	focus_topmost_view(server);
}

static void move_focused_to_workspace(struct curve_server *server, int ws) {
	if (ws < 1) ws = 1;
	if (ws > CURVE_NUM_WORKSPACES) ws = CURVE_NUM_WORKSPACES;
	dismiss_shell_overlays(server);
	struct curve_view *fv = focused_view(server);
	if (!fv || fv->workspace == ws) {
		focus_topmost_view(server);
		return;
	}

	fv->workspace = ws;
	fv->focused = false;
	view_set_activated(fv, false);
	arrange_workspace(server);
	focus_topmost_view(server);
}

static void set_layout_mode(struct curve_server *server, enum curve_layout_mode mode) {
	server->layout_mode = mode;
	if (mode != CURVE_LAYOUT_FLOATING) {
		struct curve_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (!view_is_visible(v)) continue;
			if (v->is_popup || (v->type == CURVE_VIEW_XWAYLAND &&
					xwayland_surface_wants_floating(server, v->xsurface))) {
				v->floating = true;
			} else {
				v->floating = false;
			}
		}
	}
	arrange_workspace(server);
}

static void toggle_maximize(struct curve_view *view) {
	if (!view || !view->mapped) return;
	if (view->fullscreen) {
		set_fullscreen(view, false);
	}
	if (!view->maximized) {
		view->saved_box = (struct wlr_box){ view->x, view->y, view->width, view->height };
		view->maximized = true;
		view_set_maximized_state(view, true);
	} else {
		view->maximized = false;
		view_set_maximized_state(view, false);
		if (view->floating || view->server->layout_mode == CURVE_LAYOUT_FLOATING) {
			struct wlr_output *vo = view_effective_output(view);
			struct curve_output *co = find_curve_output(view->server, vo);
			struct wlr_box obox = {0};
			get_output_layout_box(view->server, vo, &obox);
			int min_y = obox.y + active_bar_height_on(view->server, co);
			view->x = view->saved_box.x;
			view->y = view->saved_box.y < min_y ? min_y : view->saved_box.y;
			wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
			view_configure_geometry(view,
				view->saved_box.width > 0 ? view->saved_box.width : 800,
				view->saved_box.height > 0 ? view->saved_box.height : 500);
		}
	}
	arrange_workspace(view->server);
}

static void set_fullscreen(struct curve_view *view, bool fs) {
	if (!view || !view->mapped || view->fullscreen == fs) return;
	if (fs) {
		view->saved_fs_box = (struct wlr_box){ view->x, view->y, view->width, view->height };
		view->saved_fs_max = view->maximized;
		view->saved_fs_floating = view->floating;
		view->fullscreen = true;
		view->maximized = false;
		view_set_fullscreen_state(view, true);
	} else {
		view->fullscreen = false;
		view->maximized = view->saved_fs_max;
		view->floating = view->saved_fs_floating;
		view_set_fullscreen_state(view, false);
		if (view->floating || view->server->layout_mode == CURVE_LAYOUT_FLOATING) {
			struct wlr_output *vo = view_effective_output(view);
			struct curve_output *co = find_curve_output(view->server, vo);
			struct wlr_box obox = {0};
			get_output_layout_box(view->server, vo, &obox);
			int min_y = obox.y + active_bar_height_on(view->server, co);
			view->x = view->saved_fs_box.x;
			view->y = view->saved_fs_box.y < min_y ? min_y : view->saved_fs_box.y;
			wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
			view_configure_geometry(view,
				view->saved_fs_box.width > 0 ? view->saved_fs_box.width : 800,
				view->saved_fs_box.height > 0 ? view->saved_fs_box.height : 500);
		}
	}
	arrange_workspace(view->server);
}

static void set_minimized(struct curve_view *view, bool min) {
	if (!view || !view->mapped || view->minimized == min) return;
	view->minimized = min;
	if (min && view->focused) {
		view->focused = false;
		view_set_activated(view, false);
	}
	arrange_workspace(view->server);
	if (min) {
		focus_topmost_view(view->server);
	} else if (view->workspace == view->server->current_ws) {
		focus_view(view);
	}
}

/* ---------- UNIX IPC Server ($XDG_RUNTIME_DIR/curvewm.sock) ---------- */

static void build_status_snapshot(struct curve_server *server,
		struct curve_status_snapshot *st,
		const char *apps_ptrs[64], char apps_buf[64][64],
		struct curve_output_info out_infos[CURVE_MAX_OUTPUTS]) {
	memset(st, 0, sizeof(*st));
	st->backend = "wayland";
	st->ws = server->current_ws;
	st->ws_occupied = compute_ws_occupied(server);
	st->layout = curve_layout_name(server->layout_mode);
	st->theme = (server->theme == CURVE_THEME_LIGHT) ? "light" : "dark";
	st->scrim = server->scrim_pct;
	st->brightness = server->brightness_pct;
	st->wallpaper = server->wallpaper_path;
	st->bar_height = CURVE_BAR_HEIGHT;

	struct wlr_output *act_wlr = get_active_output(server);
	struct curve_output *act_co = find_curve_output(server, act_wlr);
	st->bar_visible = bar_is_visible_on(server, act_co) ? 1 : 0;

	int nout = 0;
	int act_idx = 0;
	struct curve_output *co;
	wl_list_for_each(co, &server->outputs, link) {
		if (!co->wlr_output || !co->wlr_output->enabled) continue;
		if (nout >= CURVE_MAX_OUTPUTS) break;
		struct wlr_box box = {0};
		get_output_layout_box(server, co->wlr_output, &box);
		struct curve_output_info *oi = &out_infos[nout];
		memset(oi, 0, sizeof(*oi));
		snprintf(oi->name, sizeof(oi->name), "%s",
			(co->wlr_output->name && co->wlr_output->name[0])
				? co->wlr_output->name : "WL-0");
		oi->x = box.x;
		oi->y = box.y;
		oi->w = box.width;
		oi->h = box.height;
		oi->focused = (co->wlr_output == act_wlr) ? 1 : 0;
		if (oi->focused) act_idx = nout;
		nout++;
	}
	if (nout == 0) {
		memset(&out_infos[0], 0, sizeof(out_infos[0]));
		snprintf(out_infos[0].name, sizeof(out_infos[0].name), "WL-0");
		out_infos[0].w = 1024;
		out_infos[0].h = 768;
		out_infos[0].focused = 1;
		nout = 1;
		act_idx = 0;
	}
	st->outputs = out_infos;
	st->output_count = nout;
	st->active_output = out_infos[act_idx].name;
	st->active_output_x = out_infos[act_idx].x;
	st->active_output_y = out_infos[act_idx].y;
	st->active_output_w = out_infos[act_idx].w;
	st->active_output_h = out_infos[act_idx].h;

	struct curve_view *fv = focused_view(server);
	if (fv) {
		st->focused_id = fv->id;
		const char *app = view_app_id_str(fv);
		st->focused_app = app[0] ? app : view_title_str(fv);
		st->focused_title = view_title_str(fv);
		st->focused_maximized = fv->maximized ? 1 : 0;
		st->focused_fullscreen = fv->fullscreen ? 1 : 0;
		st->focused_floating = (fv->floating || server->layout_mode == CURVE_LAYOUT_FLOATING) ? 1 : 0;
		st->focused_minimized = fv->minimized ? 1 : 0;
	} else {
		st->focused_app = "Desktop";
		st->focused_title = "";
	}

	int count = 0;
	int napps = 0;
	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (!v->mapped) continue;
		count++;
		const char *aid = view_app_id_str(v);
		if (!aid || !*aid) aid = view_title_str(v);
		if (aid && *aid && napps < 64) {
			bool dup = false;
			for (int i = 0; i < napps; i++) {
				if (strcmp(apps_buf[i], aid) == 0) {
					dup = true;
					break;
				}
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

static void ipc_drop_sub(struct curve_server *server, int idx) {
	if (idx < 0 || idx >= MAX_IPC_SUBS) return;
	if (server->ipc_subs[idx].ev_src) {
		wl_event_source_remove(server->ipc_subs[idx].ev_src);
		server->ipc_subs[idx].ev_src = NULL;
	}
	if (server->ipc_subs[idx].fd >= 0) {
		close(server->ipc_subs[idx].fd);
		server->ipc_subs[idx].fd = -1;
	}
	server->ipc_subs[idx].eagain_count = 0;
}

static int ipc_sub_readable(int fd, uint32_t mask, void *data) {
	struct curve_server *server = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		for (int i = 0; i < MAX_IPC_SUBS; i++) {
			if (server->ipc_subs[i].fd == fd) {
				ipc_drop_sub(server, i);
				break;
			}
		}
		return 0;
	}
	char tmp[64];
	ssize_t n = read(fd, tmp, sizeof(tmp));
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
		for (int i = 0; i < MAX_IPC_SUBS; i++) {
			if (server->ipc_subs[i].fd == fd) {
				ipc_drop_sub(server, i);
				break;
			}
		}
	}
	return 0;
}

static void ipc_notify_subscribers(struct curve_server *server) {
	bool any = false;
	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		if (server->ipc_subs[i].fd >= 0) {
			any = true;
			break;
		}
	}
	if (!any) return;

	struct curve_status_snapshot st;
	const char *apps_ptrs[64];
	char apps_buf[64][64];
	struct curve_output_info out_infos[CURVE_MAX_OUTPUTS];
	build_status_snapshot(server, &st, apps_ptrs, apps_buf, out_infos);

	char json[8192];
	int len = curve_format_status_json(json, sizeof(json), &st);
	if (len <= 0) return;

	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		int fd = server->ipc_subs[i].fd;
		if (fd < 0) continue;
		ssize_t n = send(fd, json, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n == (ssize_t)len) {
			server->ipc_subs[i].eagain_count = 0;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (++server->ipc_subs[i].eagain_count >= 8) {
				ipc_drop_sub(server, i);
			}
		} else {
			/* Partial write or error: drop so subscriber never reads corrupt JSON */
			ipc_drop_sub(server, i);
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
	if (v >= 1 && v <= CURVE_NUM_WORKSPACES) return v;
	return -1;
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

static void ipc_handle_client(struct curve_server *server, int cfd) {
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

	/* Preserve spaces in file path for wallpaper <path> */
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
		snprintf(server->wallpaper_path, sizeof(server->wallpaper_path), "%s", resolved);
		ui_save_wallpaper_config(server->wallpaper_path);
		update_wallpaper(server);
		ipc_notify_subscribers(server);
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
		int ox = 0, oy = 0, ow = 1024, oh = 768;
		if (server->cursor) {
			cx = (int)server->cursor->x;
			cy = (int)server->cursor->y;
		}
		struct wlr_output *out = NULL;
		if (server->output_layout && server->cursor) {
			out = wlr_output_layout_output_at(
				server->output_layout, server->cursor->x, server->cursor->y);
		}
		if (!out) out = get_active_output(server);
		if (out) {
			struct wlr_box box = {0};
			get_output_layout_box(server, out, &box);
			if (box.width > 0 && box.height > 0) {
				ox = box.x;
				oy = box.y;
				ow = box.width;
				oh = box.height;
			}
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
		struct curve_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (!v->mapped || v->is_popup) continue;
			struct curve_window_info wi;
			memset(&wi, 0, sizeof(wi));
			wi.id = v->id;
			wi.ws = v->workspace;
			wi.focused = v->focused ? 1 : 0;
			wi.minimized = v->minimized ? 1 : 0;
			wi.maximized = v->maximized ? 1 : 0;
			wi.fullscreen = v->fullscreen ? 1 : 0;
			wi.floating = v->floating ? 1 : 0;
			wi.x = v->x;
			wi.y = v->y;
			wi.w = v->width;
			wi.h = v->height;
			wi.app_id = view_app_id_str(v);
			wi.title = view_title_str(v);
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
		struct curve_output_info out_infos[CURVE_MAX_OUTPUTS];
		build_status_snapshot(server, &st, apps_ptrs, apps_buf, out_infos);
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
			if (server->ipc_subs[i].fd < 0) {
				slot = i;
				break;
			}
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
		struct curve_output_info out_infos[CURVE_MAX_OUTPUTS];
		build_status_snapshot(server, &st, apps_ptrs, apps_buf, out_infos);
		char json[8192];
		int jlen = curve_format_status_json(json, sizeof(json), &st);
		if (jlen <= 0 || !curve_ipc_send_nonblock(cfd, json, (size_t)jlen, 25)) {
			close(cfd);
			return;
		}
		server->ipc_subs[slot].fd = cfd;
		server->ipc_subs[slot].eagain_count = 0;
		server->ipc_subs[slot].ev_src = wl_event_loop_add_fd(server->event_loop, cfd,
			WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
			ipc_sub_readable, server);
		return;
	}

	if (strcmp(tok[0], "ws") == 0 && ntok >= 2) {
		int ws = parse_ws_arg(server->current_ws, tok[1]);
		if (ws < 1) {
			ipc_send_str(cfd, "ERR invalid_ws\n");
		} else {
			switch_workspace(server, ws);
			ipc_send_str(cfd, "OK\n");
		}
	} else if (strcmp(tok[0], "move-ws") == 0 && ntok >= 2) {
		int ws = parse_ws_arg(server->current_ws, tok[1]);
		if (ws < 1) {
			ipc_send_str(cfd, "ERR invalid_ws\n");
		} else {
			move_focused_to_workspace(server, ws);
			ipc_send_str(cfd, "OK\n");
		}
	} else if (strcmp(tok[0], "layout") == 0 && ntok >= 2) {
		enum curve_layout_mode m;
		if (strcmp(tok[1], "cycle") == 0) {
			set_layout_mode(server, curve_layout_next(server->layout_mode));
			ipc_send_str(cfd, "OK\n");
		} else if (curve_layout_parse(tok[1], &m)) {
			set_layout_mode(server, m);
			ipc_send_str(cfd, "OK\n");
		} else {
			ipc_send_str(cfd, "ERR invalid_layout\n");
		}
	} else if (strcmp(tok[0], "focus") == 0 && ntok >= 2) {
		if (strcmp(tok[1], "next") == 0) {
			focus_cycle_tile(server, +1);
			ipc_send_str(cfd, "OK\n");
		} else if (strcmp(tok[1], "prev") == 0) {
			focus_cycle_tile(server, -1);
			ipc_send_str(cfd, "OK\n");
		} else if (strcmp(tok[1], "master") == 0) {
			promote_focused_to_master(server);
			ipc_send_str(cfd, "OK\n");
		} else if (strcmp(tok[1], "id") == 0 && ntok >= 3) {
			uint64_t want = strtoull(tok[2], NULL, 0);
			struct curve_view *v, *found = NULL;
			wl_list_for_each(v, &server->views, link) {
				if (v->mapped && v->id == want) { found = v; break; }
			}
			if (found) {
				if (found->minimized) set_minimized(found, false);
				if (found->workspace != server->current_ws) switch_workspace(server, found->workspace);
				else arrange_workspace(server);
				focus_view(found);
				ipc_send_str(cfd, "OK\n");
			} else {
				ipc_send_str(cfd, "ERR not_found\n");
			}
		} else if (strcmp(tok[1], "app") == 0 && ntok >= 3) {
			struct curve_view *v, *found = NULL;
			wl_list_for_each(v, &server->views, link) {
				if (!v->mapped) continue;
				if (strcasecmp(view_app_id_str(v), tok[2]) == 0 ||
						strcasecmp(view_title_str(v), tok[2]) == 0) {
					found = v;
					break;
				}
			}
			if (found) {
				if (found->minimized) set_minimized(found, false);
				if (found->workspace != server->current_ws) switch_workspace(server, found->workspace);
				else arrange_workspace(server);
				focus_view(found);
				ipc_send_str(cfd, "OK\n");
			} else {
				ipc_send_str(cfd, "ERR not_found\n");
			}
		} else {
			ipc_send_str(cfd, "ERR invalid_focus\n");
		}
	} else if (strcmp(tok[0], "focus-window") == 0 && ntok >= 2) {
		uint64_t want = strtoull(tok[1], NULL, 0);
		struct curve_view *v, *found = NULL;
		wl_list_for_each(v, &server->views, link) {
			if (v->mapped && v->id == want) { found = v; break; }
		}
		if (found) {
			if (found->minimized) set_minimized(found, false);
			if (found->workspace != server->current_ws) switch_workspace(server, found->workspace);
			else arrange_workspace(server);
			focus_view(found);
			ipc_send_str(cfd, "OK\n");
		} else {
			ipc_send_str(cfd, "ERR not_found\n");
		}
	} else if (strcmp(tok[0], "minimize-window") == 0 && ntok >= 2) {
		uint64_t want = strtoull(tok[1], NULL, 0);
		struct curve_view *v, *found = NULL;
		wl_list_for_each(v, &server->views, link) {
			if (v->mapped && v->id == want) { found = v; break; }
		}
		if (found) {
			bool want_min = !found->minimized;
			if (ntok >= 3 && strcmp(tok[2], "on") == 0) want_min = true;
			else if (ntok >= 3 && strcmp(tok[2], "off") == 0) want_min = false;
			set_minimized(found, want_min);
			ipc_notify_subscribers(server);
			ipc_send_str(cfd, "OK\n");
		} else {
			ipc_send_str(cfd, "ERR not_found\n");
		}
	} else if (strcmp(tok[0], "close-window") == 0 && ntok >= 2) {
		uint64_t want = strtoull(tok[1], NULL, 0);
		struct curve_view *v, *found = NULL;
		wl_list_for_each(v, &server->views, link) {
			if (v->mapped && v->id == want) { found = v; break; }
		}
		if (found) {
			view_close(found);
			ipc_send_str(cfd, "OK\n");
		} else {
			ipc_send_str(cfd, "ERR not_found\n");
		}
	} else if (strcmp(tok[0], "maximize") == 0) {
		struct curve_view *fv = focused_view(server);
		if (fv) {
			bool want = !fv->maximized;
			if (ntok >= 2 && strcmp(tok[1], "on") == 0) want = true;
			else if (ntok >= 2 && strcmp(tok[1], "off") == 0) want = false;
			if (want != fv->maximized) toggle_maximize(fv);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "minimize") == 0) {
		struct curve_view *fv = focused_view(server);
		if (ntok >= 2 && strcmp(tok[1], "off") == 0) {
			struct curve_view *v;
			wl_list_for_each(v, &server->views, link) {
				if (v->mapped && v->minimized && v->workspace == server->current_ws) {
					set_minimized(v, false);
					break;
				}
			}
		} else if (fv) {
			set_minimized(fv, true);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "fullscreen") == 0) {
		struct curve_view *fv = focused_view(server);
		if (fv) {
			bool want = !fv->fullscreen;
			if (ntok >= 2 && strcmp(tok[1], "on") == 0) want = true;
			else if (ntok >= 2 && strcmp(tok[1], "off") == 0) want = false;
			set_fullscreen(fv, want);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "close") == 0) {
		struct curve_view *fv = focused_view(server);
		if (fv) view_close(fv);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "float-resize") == 0) {
		struct curve_view *fv = focused_view(server);
		if (fv) {
			if (fv->maximized) toggle_maximize(fv);
			if (fv->fullscreen) set_fullscreen(fv, false);
			fv->floating = !fv->floating;
			arrange_workspace(server);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "brightness") == 0 && ntok >= 2) {
		server->brightness_pct = parse_brightness_arg(server->brightness_pct, tok[1]);
		update_lock_and_gamma_overlays(server);
		ipc_notify_subscribers(server);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "wake-outputs") == 0) {
		wake_all_outputs(server, true);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "scrim") == 0 && ntok >= 2) {
		int v = atoi(tok[1]);
		if (v < 0) v = 0;
		if (v > 100) v = 100;
		server->scrim_pct = v;
		update_wallpaper(server);
		ipc_notify_subscribers(server);
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "notif-changed") == 0) {
		if (notif_watch_refresh(&server->notif)) {
			update_status_bar(server);
		}
		ipc_send_str(cfd, "OK\n");
	} else if (strcmp(tok[0], "bar-info") == 0) {
		struct mpris_now_playing np;
		memset(&np, 0, sizeof(np));
		bool has_media = server->mpris && mpris_get_now_playing(server->mpris, &np);
		int n_sni = server->app_tray ? app_tray_count(server->app_tray) : 0;
		int n_xembed = server->xembed_worker ? xembed_worker_count(server->xembed_worker) : 0;
		struct curve_output *co = find_curve_output(server, get_active_output(server));
		struct curve_bar_hitboxes hb;
		memset(&hb, 0, sizeof(hb));
		if (co) hb = co->bar_hits;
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
			server->notif.cur.unread, server->notif.cur.dnd ? 1 : 0, server->notif.cur.total,
			server->active_menu ? 1 : 0,
			hb.window_menu.x, hb.window_menu.y, hb.window_menu.w, hb.window_menu.h,
			hb.notif.x, hb.notif.y, hb.notif.w, hb.notif.h,
			hb.media_pill.x, hb.media_pill.y, hb.media_pill.w, hb.media_pill.h,
			hb.app_tray.x, hb.app_tray.y, hb.app_tray.w, hb.app_tray.h,
			hb.quick_settings.x, hb.quick_settings.y, hb.quick_settings.w, hb.quick_settings.h);
		ipc_send_str(cfd, resp);
	} else if (strcmp(tok[0], "theme") == 0 && ntok >= 2) {
		if (strcmp(tok[1], "dark") == 0) server->theme = CURVE_THEME_DARK;
		else if (strcmp(tok[1], "light") == 0) server->theme = CURVE_THEME_LIGHT;
		else if (strcmp(tok[1], "toggle") == 0) {
			server->theme = (server->theme == CURVE_THEME_DARK)
				? CURVE_THEME_LIGHT : CURVE_THEME_DARK;
		} else {
			ipc_send_str(cfd, "ERR invalid_theme\n");
			close(cfd);
			return;
		}
		if (server->xembed_worker) {
			xembed_worker_set_bg(server->xembed_worker,
				curve_palette_get(server->theme)->bg_surface & 0x00ffffffu);
		}
		update_wallpaper(server);
		struct curve_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (v->mapped) view_update_decoration(v);
		}
		update_status_bar(server);
		if (server->active_menu) render_tray_menu(server);
		ipc_notify_subscribers(server);
		ipc_send_str(cfd, "OK\n");
	} else {
		ipc_send_str(cfd, "ERR unknown_command\n");
	}
	close(cfd);
}

static int ipc_accept_cb(int fd, uint32_t mask, void *data) {
	(void)mask;
	struct curve_server *server = data;
	for (;;) {
		int cfd = accept(fd, NULL, NULL);
		if (cfd < 0) {
			break;
		}
		fcntl(cfd, F_SETFD, FD_CLOEXEC);
		int cfl = fcntl(cfd, F_GETFL, 0);
		if (cfl >= 0) fcntl(cfd, F_SETFL, cfl | O_NONBLOCK);
		ipc_handle_client(server, cfd);
	}
	return 0;
}

static void ipc_server_init(struct curve_server *server) {
	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		server->ipc_subs[i].fd = -1;
		server->ipc_subs[i].ev_src = NULL;
	}
	server->ipc_fd = -1;
	curve_ipc_socket_path(server->ipc_sock_path, sizeof(server->ipc_sock_path), false);
	unlink(server->ipc_sock_path);

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return;
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (strlen(server->ipc_sock_path) >= sizeof(sa.sun_path)) {
		close(fd);
		return;
	}
	memcpy(sa.sun_path, server->ipc_sock_path, strlen(server->ipc_sock_path) + 1);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 16) != 0) {
		close(fd);
		return;
	}
	chmod(server->ipc_sock_path, 0600);
	server->ipc_fd = fd;
	server->ipc_ev_src = wl_event_loop_add_fd(server->event_loop, fd,
		WL_EVENT_READABLE, ipc_accept_cb, server);
}

static void ipc_server_fini(struct curve_server *server) {
	for (int i = 0; i < MAX_IPC_SUBS; i++) {
		ipc_drop_sub(server, i);
	}
	if (server->ipc_ev_src) {
		wl_event_source_remove(server->ipc_ev_src);
		server->ipc_ev_src = NULL;
	}
	if (server->ipc_fd >= 0) {
		close(server->ipc_fd);
		server->ipc_fd = -1;
	}
	if (server->ipc_sock_path[0]) {
		unlink(server->ipc_sock_path);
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

static bool handle_media_key(struct curve_server *server, uint32_t mods,
		xkb_keysym_t sym, uint32_t evdev_code) {
	bool locked = server->locked;
	bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;

	switch (sym) {
	case XKB_KEY_XF86AudioRaiseVolume: spawn_hotkey("vol-up"); return true;
	case XKB_KEY_XF86AudioLowerVolume: spawn_hotkey("vol-down"); return true;
	case XKB_KEY_XF86AudioMute:        spawn_hotkey("vol-mute"); return true;
	case XKB_KEY_XF86AudioMicMute:     spawn_hotkey("mic-mute"); return true;
	case XKB_KEY_XF86AudioPlay:
	case XKB_KEY_XF86AudioPause:
		if (!server->mpris || !mpris_play_pause(server->mpris)) spawn_hotkey("media-play-pause");
		return true;
	case XKB_KEY_XF86AudioNext:
		if (!server->mpris || !mpris_next(server->mpris)) spawn_hotkey("media-next");
		return true;
	case XKB_KEY_XF86AudioPrev:
		if (!server->mpris || !mpris_previous(server->mpris)) spawn_hotkey("media-prev");
		return true;
	case XKB_KEY_XF86MonBrightnessUp:  spawn_hotkey("bright-up"); return true;
	case XKB_KEY_XF86MonBrightnessDown:spawn_hotkey("bright-down"); return true;
	case XKB_KEY_Print:
	case XKB_KEY_Sys_Req:
		if (!locked) spawn_hotkey(shift ? "screenshot-region" : "screenshot");
		return true;
	default:
		break;
	}

	switch (evdev_code) {
	case KEY_VOLUMEUP:       spawn_hotkey("vol-up"); return true;
	case KEY_VOLUMEDOWN:     spawn_hotkey("vol-down"); return true;
	case KEY_MUTE:           spawn_hotkey("vol-mute"); return true;
	case KEY_MICMUTE:        spawn_hotkey("mic-mute"); return true;
	case KEY_PLAYPAUSE:
		if (!server->mpris || !mpris_play_pause(server->mpris)) spawn_hotkey("media-play-pause");
		return true;
	case KEY_NEXTSONG:
		if (!server->mpris || !mpris_next(server->mpris)) spawn_hotkey("media-next");
		return true;
	case KEY_PREVIOUSSONG:
		if (!server->mpris || !mpris_previous(server->mpris)) spawn_hotkey("media-prev");
		return true;
	case KEY_BRIGHTNESSUP:   spawn_hotkey("bright-up"); return true;
	case KEY_BRIGHTNESSDOWN: spawn_hotkey("bright-down"); return true;
	case KEY_SYSRQ:
		if (!locked) spawn_hotkey(shift ? "screenshot-region" : "screenshot");
		return true;
	default:
		return false;
	}
}

static int evdev_digit_to_ws(uint32_t evdev_code) {
	if (evdev_code >= KEY_1 && evdev_code <= KEY_9) {
		return (int)(evdev_code - KEY_1 + 1);
	}
	if (evdev_code == KEY_0) {
		return 10;
	}
	return 0;
}

static bool handle_alt_keybinding(struct curve_server *server, uint32_t mods,
		xkb_keysym_t sym, uint32_t evdev_code) {
	bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;

	/* Alt+1..0 (switch ws) / Alt+Shift+1..0 (move focused window to ws) */
	int ws_num = evdev_digit_to_ws(evdev_code);
	if (ws_num == 0 && sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
		ws_num = (int)(sym - XKB_KEY_1 + 1);
	} else if (ws_num == 0 && sym == XKB_KEY_0) {
		ws_num = 10;
	}
	if (ws_num >= 1 && ws_num <= CURVE_NUM_WORKSPACES) {
		if (shift) {
			move_focused_to_workspace(server, ws_num);
		} else {
			switch_workspace(server, ws_num);
		}
		return true;
	}

	if (shift) {
		if (sym == XKB_KEY_E || sym == XKB_KEY_e) {
			dismiss_shell_overlays(server);
			wl_display_terminate(server->wl_display);
			return true;
		}
		if (sym == XKB_KEY_L || sym == XKB_KEY_l) {
			dismiss_shell_overlays(server);
			spawn_hotkey("lock");
			return true;
		}
		if (sym == XKB_KEY_F || sym == XKB_KEY_f) {
			dismiss_shell_overlays(server);
			struct curve_view *fv = focused_view(server);
			if (fv) set_fullscreen(fv, !fv->fullscreen);
			return true;
		}
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			dismiss_shell_overlays(server);
			promote_focused_to_master(server);
			return true;
		}
		if (sym == XKB_KEY_comma || sym == XKB_KEY_less) {
			dismiss_shell_overlays(server);
			focus_output_cycle(server, -1, true);
			return true;
		}
		if (sym == XKB_KEY_period || sym == XKB_KEY_greater) {
			dismiss_shell_overlays(server);
			focus_output_cycle(server, +1, true);
			return true;
		}
		return false;
	}

	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter: {
		dismiss_shell_overlays(server);
		const char *term = getenv("TERMINAL");
		spawn_command((term && *term) ? term : "foot");
		return true;
	}
	case XKB_KEY_space:
	case XKB_KEY_d:
	case XKB_KEY_D:
		dismiss_shell_overlays(server);
		spawn_palette();
		return true;
	case XKB_KEY_m:
	case XKB_KEY_M:
		spawn_shell_view("--app-menu");
		return true;
	case XKB_KEY_s:
	case XKB_KEY_S:
		spawn_shell_view("--quick-settings");
		return true;
	case XKB_KEY_t:
	case XKB_KEY_T:
		dismiss_shell_overlays(server);
		set_layout_mode(server, curve_layout_next(server->layout_mode));
		return true;
	case XKB_KEY_h:
	case XKB_KEY_H:
		dismiss_shell_overlays(server);
		server->master_ratio -= 0.05f;
		if (server->master_ratio < CURVE_MASTER_MIN) server->master_ratio = CURVE_MASTER_MIN;
		arrange_workspace(server);
		return true;
	case XKB_KEY_l:
	case XKB_KEY_L:
		dismiss_shell_overlays(server);
		server->master_ratio += 0.05f;
		if (server->master_ratio > CURVE_MASTER_MAX) server->master_ratio = CURVE_MASTER_MAX;
		arrange_workspace(server);
		return true;
	case XKB_KEY_j:
	case XKB_KEY_J:
		dismiss_shell_overlays(server);
		focus_cycle_tile(server, +1);
		return true;
	case XKB_KEY_k:
	case XKB_KEY_K:
		dismiss_shell_overlays(server);
		focus_cycle_tile(server, -1);
		return true;
	case XKB_KEY_comma:
		dismiss_shell_overlays(server);
		focus_output_cycle(server, -1, false);
		return true;
	case XKB_KEY_period:
		dismiss_shell_overlays(server);
		focus_output_cycle(server, +1, false);
		return true;
	case XKB_KEY_q:
	case XKB_KEY_Q: {
		dismiss_shell_overlays(server);
		struct curve_view *fv = focused_view(server);
		if (fv) view_close(fv);
		return true;
	}
	case XKB_KEY_f:
	case XKB_KEY_F: {
		dismiss_shell_overlays(server);
		struct curve_view *fv = focused_view(server);
		if (fv) toggle_maximize(fv);
		return true;
	}
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab:
		dismiss_shell_overlays(server);
		focus_cycle_tile(server, +1);
		return true;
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
	const xkb_keysym_t *syms = NULL;
	int nsyms = keyboard->wlr_keyboard->xkb_state
		? xkb_state_key_get_syms(keyboard->wlr_keyboard->xkb_state, keycode, &syms)
		: 0;

	bool handled = false;
	uint32_t mods = wlr_keyboard_get_modifiers(keyboard->wlr_keyboard);
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		/* VT switching: XF86Switch_VT_1..12 or Ctrl+Alt+F1..F12 */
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
			if (handle_media_key(server, mods, syms[i], 0)) {
				handled = true;
				break;
			}
		}
		if (!handled && handle_media_key(server, mods, XKB_KEY_NoSymbol, event->keycode)) {
			handled = true;
		}

		/* Native tray context menu keyboard navigation */
		if (!handled && !server->locked && server->active_menu) {
			for (int i = 0; i < nsyms; i++) {
				if (syms[i] == XKB_KEY_Escape) {
					close_tray_menu(server);
					handled = true;
					break;
				} else if (syms[i] == XKB_KEY_Down || syms[i] == XKB_KEY_Up) {
					int n = tray_menu_row_count(server->active_menu);
					if (n > 0) {
						int cur = server->active_menu->hover;
						if (cur < 0 || cur >= n) cur = (syms[i] == XKB_KEY_Down) ? 0 : (n - 1);
						else cur = (cur + (syms[i] == XKB_KEY_Down ? 1 : n - 1)) % n;
						server->active_menu->hover = cur;
						render_tray_menu(server);
					}
					handled = true;
					break;
				} else if (syms[i] == XKB_KEY_Return || syms[i] == XKB_KEY_KP_Enter) {
					int res = tray_menu_activate_row(server->active_menu, server->active_menu->hover);
					if (res >= 0) {
						if (server->app_tray) {
							app_tray_menu_clicked(server->app_tray, server->active_menu, res);
						}
						close_tray_menu(server);
					} else if (res == -1) {
						render_tray_menu(server);
					}
					handled = true;
					break;
				}
			}
		}

		if (!server->locked && !handled) {
			/* Ctrl+K command palette */
			if (!handled && (mods & WLR_MODIFIER_CTRL) &&
					!(mods & (WLR_MODIFIER_ALT | WLR_MODIFIER_SHIFT | WLR_MODIFIER_LOGO))) {
				for (int i = 0; i < nsyms; i++) {
					if (syms[i] == XKB_KEY_k || syms[i] == XKB_KEY_K) {
						dismiss_shell_overlays(server);
						spawn_palette();
						handled = true;
						break;
					}
				}
			}

			if (!handled && (mods & WLR_MODIFIER_ALT)) {
				for (int i = 0; i < nsyms; i++) {
					if (handle_alt_keybinding(server, mods, syms[i], event->keycode)) {
						handled = true;
						break;
					}
				}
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
	struct curve_server *server = keyboard->server;
	wl_list_remove(&keyboard->modifiers.link);
	wl_list_remove(&keyboard->key.link);
	wl_list_remove(&keyboard->destroy.link);
	wl_list_remove(&keyboard->link);
	free(keyboard);

	if (!server->shutting_down) {
		ensure_seat_keyboard(server);
		update_seat_capabilities(server);
	}
}

static void server_new_keyboard(struct curve_server *server,
		struct wlr_input_device *device) {
	struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);
	struct curve_keyboard *keyboard = calloc(1, sizeof(*keyboard));
	if (!keyboard) return;
	keyboard->server = server;
	keyboard->wlr_keyboard = wlr_keyboard;

	if (!wlr_keyboard->keymap) {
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
	}
	wlr_keyboard_set_repeat_info(wlr_keyboard, 25, 400);

	keyboard->modifiers.notify = keyboard_handle_modifiers;
	wl_signal_add(&wlr_keyboard->events.modifiers, &keyboard->modifiers);
	keyboard->key.notify = keyboard_handle_key;
	wl_signal_add(&wlr_keyboard->events.key, &keyboard->key);
	keyboard->destroy.notify = keyboard_handle_destroy;
	wl_signal_add(&device->events.destroy, &keyboard->destroy);

	bool was_empty = wl_list_empty(&server->keyboards);
	wlr_seat_set_keyboard(server->seat, wlr_keyboard);
	wl_list_insert(&server->keyboards, &keyboard->link);
	update_seat_capabilities(server);
	restore_keyboard_focus(server, was_empty);
}

static void server_new_virtual_keyboard(struct wl_listener *listener, void *data) {
	struct curve_server *server =
		wl_container_of(listener, server, new_virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *vkb = data;
	server_new_keyboard(server, &vkb->keyboard.base);
}

static void server_new_virtual_pointer(struct wl_listener *listener, void *data) {
	struct curve_server *server =
		wl_container_of(listener, server, new_virtual_pointer);
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	struct wlr_input_device *dev = &event->new_pointer->pointer.base;
	wlr_cursor_attach_input_device(server->cursor, dev);
	if (event->suggested_output) {
		wlr_cursor_map_input_to_output(server->cursor, dev, event->suggested_output);
	}
	update_seat_capabilities(server);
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

	update_seat_capabilities(server);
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

/* ---------- Pointer Hit-Testing, Multi-Monitor Bar Clicks & Move/Resize ---------- */

static struct wlr_surface *scene_tree_surface_at(struct wlr_scene_tree *tree,
		double lx, double ly, double *sx, double *sy) {
	if (!tree) return NULL;
	struct wlr_scene_node *node = wlr_scene_node_at(&tree->node, lx, ly, sx, sy);
	if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}
	struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
	return ss ? ss->surface : NULL;
}

static struct curve_output *builtin_bar_at(struct curve_server *server,
		double lx, double ly, int *out_bx, int *out_by) {
	if (!server->output_layout) return NULL;
	struct wlr_output *wo = wlr_output_layout_output_at(server->output_layout, lx, ly);
	struct curve_output *co = find_curve_output(server, wo);
	if (!co || !bar_is_visible_on(server, co)) return NULL;
	struct wlr_box box = {0};
	get_output_layout_box(server, wo, &box);
	if (lx >= box.x && lx < box.x + box.width &&
			ly >= box.y && ly < box.y + CURVE_BAR_HEIGHT) {
		if (out_bx) *out_bx = (int)(lx - box.x);
		if (out_by) *out_by = (int)(ly - box.y);
		return co;
	}
	return NULL;
}

static struct curve_view *desktop_view_at(struct curve_server *server,
		double lx, double ly, struct wlr_surface **surface,
		double *sx, double *sy) {
	*surface = NULL;

	struct wlr_scene_node *node = wlr_scene_node_at(
		&server->layer_fullscreen->node, lx, ly, sx, sy);
	if (!node) {
		node = wlr_scene_node_at(&server->layer_windows->node, lx, ly, sx, sy);
	}
	if (!node) return NULL;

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
	if (!tree) return NULL;
	return tree->node.data;
}

static void reset_cursor_mode(struct curve_server *server) {
	server->cursor_mode = CURVE_CURSOR_PASSTHROUGH;
	server->grabbed_view = NULL;
}

static void begin_interactive(struct curve_view *view,
		enum curve_cursor_mode mode, uint32_t edges) {
	if (!view || !view->mapped) return;
	struct curve_server *server = view->server;
	if (view->fullscreen) set_fullscreen(view, false);
	if (view->maximized) toggle_maximize(view);
	if (!view->floating && server->layout_mode != CURVE_LAYOUT_FLOATING) {
		view->floating = true;
		arrange_workspace(server);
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

		int bw = view_frame_border_w(view);
		int content_x = view->x + bw;
		int content_y = view->y + bw;
		double bx = content_x + ((edges & WLR_EDGE_RIGHT) ? geo.width : 0);
		double by = content_y + ((edges & WLR_EDGE_BOTTOM) ? geo.height : 0);
		server->grab_x = server->cursor->x - bx;
		server->grab_y = server->cursor->y - by;
		server->grab_geobox = (struct wlr_box){ content_x, content_y, geo.width, geo.height };
		server->resize_edges = edges;
	}
}

static void process_cursor_move(struct curve_server *server) {
	struct curve_view *view = server->grabbed_view;
	if (!view) return;
	struct wlr_output *co_wlr = wlr_output_layout_output_at(
		server->output_layout, server->cursor->x, server->cursor->y);
	if (co_wlr) {
		view->output = co_wlr;
		server->active_output = co_wlr;
	}
	struct wlr_output *vo = view_effective_output(view);
	struct curve_output *co = find_curve_output(server, vo);
	struct wlr_box obox = {0};
	get_output_layout_box(server, vo, &obox);
	int min_y = obox.y + active_bar_height_on(server, co);

	int nx = (int)(server->cursor->x - server->grab_x);
	int ny = (int)(server->cursor->y - server->grab_y);
	if (ny < min_y) ny = min_y;
	view->x = nx;
	view->y = ny;
	wlr_scene_node_set_position(&view->frame_tree->node, nx, ny);
	if (view->type == CURVE_VIEW_XWAYLAND) {
		view_configure_geometry(view, view->width, view->height);
	}
}

static void process_cursor_resize(struct curve_server *server) {
	struct curve_view *view = server->grabbed_view;
	if (!view) return;
	struct wlr_output *vo = view_effective_output(view);
	struct curve_output *co = find_curve_output(server, vo);
	struct wlr_box obox = {0};
	get_output_layout_box(server, vo, &obox);
	int min_y = obox.y + active_bar_height_on(server, co);
	int bw = view_frame_border_w(view);

	double bx = server->cursor->x - server->grab_x;
	double by = server->cursor->y - server->grab_y;
	int left = server->grab_geobox.x;
	int right = server->grab_geobox.x + server->grab_geobox.width;
	int top = server->grab_geobox.y;
	int bottom = server->grab_geobox.y + server->grab_geobox.height;

	if (server->resize_edges & WLR_EDGE_TOP) {
		top = (int)by;
		if (top > bottom - MIN_WIN_HEIGHT) top = bottom - MIN_WIN_HEIGHT;
		if (top < min_y + bw) top = min_y + bw;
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

	view->x = left - bw;
	view->y = top - bw;
	wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
	view_configure_geometry(view, right - left, bottom - top);
}

static void process_cursor_motion(struct curve_server *server, uint32_t time_msec) {
	if (server->locked) {
		double sx = 0, sy = 0;
		struct wlr_surface *lsurf = scene_tree_surface_at(
			server->layer_lock, server->cursor->x, server->cursor->y, &sx, &sy);
		if (!lsurf) {
			wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
			wlr_seat_pointer_clear_focus(server->seat);
			return;
		}
		bool same = (server->seat->pointer_state.focused_surface == lsurf);
		wlr_seat_pointer_notify_enter(server->seat, lsurf, sx, sy);
		if (same || time_msec > 0) {
			wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
		}
		return;
	}

	if (server->output_layout && time_msec > 0) {
		struct wlr_output *hovered_out = wlr_output_layout_output_at(
			server->output_layout, server->cursor->x, server->cursor->y);
		if (hovered_out && hovered_out != server->active_output) {
			server->active_output = hovered_out;
		}
	}

	if (server->cursor_mode == CURVE_CURSOR_MOVE) {
		process_cursor_move(server);
		return;
	}
	if (server->cursor_mode == CURVE_CURSOR_RESIZE) {
		process_cursor_resize(server);
		return;
	}

	if (server->active_menu && server->menu_w > 0 && server->menu_h > 0) {
		int cx = (int)server->cursor->x;
		int cy = (int)server->cursor->y;
		int row = -1;
		if (cx >= server->menu_x && cx < server->menu_x + server->menu_w &&
				cy >= server->menu_y && cy < server->menu_y + server->menu_h) {
			row = tray_menu_hit(server->active_menu, &server->fonts,
				cx - server->menu_x, cy - server->menu_y);
			wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
			wlr_seat_pointer_clear_focus(server->seat);
			if (row != server->active_menu->hover) {
				server->active_menu->hover = row;
				render_tray_menu(server);
			}
			return;
		}
		if (server->active_menu->hover != -1) {
			server->active_menu->hover = -1;
			render_tray_menu(server);
		}
	}

	double sx = 0, sy = 0;
	struct wlr_surface *surface = NULL;

	/* Layer-shell popups, overlay, top layer-shell, and XWayland override-redirect first */
	surface = scene_tree_surface_at(server->layer_popups,
		server->cursor->x, server->cursor->y, &sx, &sy);
	if (!surface) {
		surface = scene_tree_surface_at(server->layer_overlay,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!surface) {
		surface = scene_tree_surface_at(server->layer_top,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!surface && server->layer_xwayland_or) {
		surface = scene_tree_surface_at(server->layer_xwayland_or,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}

	/* Built-in 38px top bar takes pointer over windows below it */
	if (!surface && builtin_bar_at(server, server->cursor->x, server->cursor->y, NULL, NULL)) {
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
		wlr_seat_pointer_clear_focus(server->seat);
		return;
	}

	if (!surface) {
		(void)desktop_view_at(server, server->cursor->x, server->cursor->y,
			&surface, &sx, &sy);
	}
	if (!surface) {
		surface = scene_tree_surface_at(server->layer_bottom,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}

	if (!surface) {
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
		wlr_seat_pointer_clear_focus(server->seat);
		return;
	}

	bool same = (server->seat->pointer_state.focused_surface == surface);
	wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
	if (same && time_msec > 0) {
		wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
	}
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

static void handle_bar_click(struct curve_server *server,
		struct curve_output *co, int bx, int by, uint32_t button) {
	server->active_output = co->wlr_output;
	ipc_notify_subscribers(server);

	int idx = 0;
	enum curve_bar_hit hit = bar_hit_test(&co->bar_hits, bx, by, &idx);

	if (hit == BAR_HIT_NOTIFICATIONS) {
		if (button == BTN_LEFT) {
			char args[96];
			snprintf(args, sizeof(args), "--toggle notifications --anchor-x %d",
				co->bar_hits.notif.x);
			spawn_shell_view(args);
		} else if (button == BTN_RIGHT) {
			if (resolve_shell_bin()) {
				spawn_shell_view("--notif-dnd-toggle");
			} else if (notif_state_toggle_dnd_file(server->notif.path) &&
					notif_watch_refresh(&server->notif)) {
				update_status_bar(server);
			}
		}
		return;
	}

	if (hit == BAR_HIT_APP_TRAY) {
		close_tray_menu(server);
		struct wlr_box obox = {0};
		get_output_layout_box(server, co->wlr_output, &obox);
		int gx = obox.x + bx;
		int gy = obox.y + by;
		int n_sni = server->app_tray ? app_tray_count(server->app_tray) : 0;
		if (idx >= 0 && idx < n_sni) {
			if (button == BTN_LEFT) {
				app_tray_activate(server->app_tray, idx, gx, gy);
			} else if (button == BTN_MIDDLE) {
				app_tray_secondary_activate(server->app_tray, idx, gx, gy);
			} else if (button == BTN_RIGHT) {
				app_tray_context_menu(server->app_tray, idx, gx, gy);
			}
		} else if (server->xembed_worker && idx >= n_sni) {
			int xidx = idx - n_sni;
			int xbtn = (button == BTN_LEFT) ? 1 : (button == BTN_MIDDLE ? 2 : 3);
			xembed_worker_click(server->xembed_worker, xidx, xbtn, gx, gy);
		}
		return;
	}

	if (button != BTN_LEFT) return;

	switch (hit) {
	case BAR_HIT_APP_MENU:
		spawn_shell_view("--app-menu");
		break;
	case BAR_HIT_WS_DOT:
		if (idx >= 1 && idx <= CURVE_NUM_WORKSPACES) {
			switch_workspace(server, idx);
		}
		break;
	case BAR_HIT_WINDOW_MENU:
		spawn_shell_view("--window-menu");
		break;
	case BAR_HIT_CLOCK:
		spawn_shell_view("--calendar");
		break;
	case BAR_HIT_MEDIA_PREV:
		dismiss_shell_overlays(server);
		if (!server->mpris || !mpris_previous(server->mpris)) spawn_hotkey("media-prev");
		break;
	case BAR_HIT_MEDIA_TOGGLE:
		dismiss_shell_overlays(server);
		if (!server->mpris || !mpris_play_pause(server->mpris)) spawn_hotkey("media-play-pause");
		break;
	case BAR_HIT_MEDIA_NEXT:
		dismiss_shell_overlays(server);
		if (!server->mpris || !mpris_next(server->mpris)) spawn_hotkey("media-next");
		break;
	case BAR_HIT_TELEMETRY:
		dismiss_shell_overlays(server);
		spawn_command("if command -v btop >/dev/null 2>&1; then foot -e btop; else foot -e htop; fi");
		break;
	case BAR_HIT_QUICK_SETTINGS:
		spawn_shell_view("--quick-settings");
		break;
	case BAR_HIT_LAYOUT:
		dismiss_shell_overlays(server);
		set_layout_mode(server, curve_layout_next(server->layout_mode));
		break;
	default:
		break;
	}
}

static void server_cursor_button(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *event = data;

	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}

	if (server->locked) {
		wlr_seat_pointer_notify_button(server->seat,
			event->time_msec, event->button, event->state);
		return;
	}

	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		reset_cursor_mode(server);
		wlr_seat_pointer_notify_button(server->seat,
			event->time_msec, event->button, event->state);
		return;
	}

	struct wlr_output *clicked_out = wlr_output_layout_output_at(
		server->output_layout, server->cursor->x, server->cursor->y);
	if (clicked_out) {
		server->active_output = clicked_out;
	}

	if (server->active_menu && server->menu_w > 0 && server->menu_h > 0) {
		int cx = (int)server->cursor->x;
		int cy = (int)server->cursor->y;
		if (cx >= server->menu_x && cx < server->menu_x + server->menu_w &&
				cy >= server->menu_y && cy < server->menu_y + server->menu_h) {
			if (event->button == BTN_LEFT) {
				int row = tray_menu_hit(server->active_menu, &server->fonts,
					cx - server->menu_x, cy - server->menu_y);
				int res = tray_menu_activate_row(server->active_menu, row);
				if (res >= 0) {
					if (server->app_tray) {
						app_tray_menu_clicked(server->app_tray, server->active_menu, res);
					}
					close_tray_menu(server);
				} else if (res == -1) {
					render_tray_menu(server);
				}
			}
		} else {
			close_tray_menu(server);
		}
		return;
	}

	/* Check popups, overlay, top layer-shell, and XWayland override-redirect surfaces first */
	double sx = 0, sy = 0;
	struct wlr_surface *ls = scene_tree_surface_at(server->layer_popups,
		server->cursor->x, server->cursor->y, &sx, &sy);
	if (!ls) {
		ls = scene_tree_surface_at(server->layer_overlay,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!ls) {
		ls = scene_tree_surface_at(server->layer_top,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (!ls && server->layer_xwayland_or) {
		ls = scene_tree_surface_at(server->layer_xwayland_or,
			server->cursor->x, server->cursor->y, &sx, &sy);
	}
	if (ls) {
		struct wlr_layer_surface_v1 *wls = wlr_layer_surface_v1_try_from_wlr_surface(ls);
		if (wls && wls->current.keyboard_interactive !=
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE &&
				(server->focused_layer != wls ||
				 server->seat->keyboard_state.focused_surface != ls)) {
			server->focused_layer = wls;
			seat_focus_surface(server, ls, false);
		}
		wlr_seat_pointer_notify_button(server->seat,
			event->time_msec, event->button, event->state);
		return;
	}

	/* Clicking outside layer-shell surfaces (top bar, client window, or desktop) collapses radial dock */
	curve_shell_notify_collapse_dock();

	/* Per-output 38px Kerno top bar clicks */
	int bx = 0, by = 0;
	struct curve_output *bar_co = builtin_bar_at(
		server, server->cursor->x, server->cursor->y, &bx, &by);
	if (bar_co) {
		if (event->button == BTN_LEFT || event->button == BTN_MIDDLE ||
				event->button == BTN_RIGHT) {
			handle_bar_click(server, bar_co, bx, by, event->button);
		}
		return;
	}

	struct wlr_surface *surface = NULL;
	struct curve_view *view = desktop_view_at(server,
		server->cursor->x, server->cursor->y, &surface, &sx, &sy);

	if (view) {
		focus_view(view);
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
		uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;

		if (event->button == BTN_LEFT && (mods & WLR_MODIFIER_ALT)) {
			begin_interactive(view, CURVE_CURSOR_MOVE, 0);
			return;
		}
		if (event->button == BTN_RIGHT && (mods & WLR_MODIFIER_ALT)) {
			int bw = view_frame_border_w(view);
			int cx = view->x + bw + view->width / 2;
			int cy = view->y + bw + view->height / 2;
			uint32_t edges =
				(server->cursor->x < cx ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT) |
				(server->cursor->y < cy ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
			begin_interactive(view, CURVE_CURSOR_RESIZE, edges);
			return;
		}
	} else if (server->focused_layer &&
			server->focused_layer->current.keyboard_interactive ==
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND) {
		/* Clicking empty desktop wallpaper releases ON_DEMAND layer keyboard focus */
		server->focused_layer = NULL;
		focus_topmost_view(server);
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
	if (server->locked) {
		wlr_seat_pointer_notify_axis(server->seat, event->time_msec,
			event->orientation, event->delta, event->delta_discrete,
			event->source, event->relative_direction);
		return;
	}

	double sx = 0, sy = 0;
	bool on_layer = (
		scene_tree_surface_at(server->layer_popups, server->cursor->x, server->cursor->y, &sx, &sy) != NULL ||
		scene_tree_surface_at(server->layer_overlay, server->cursor->x, server->cursor->y, &sx, &sy) != NULL ||
		scene_tree_surface_at(server->layer_top, server->cursor->x, server->cursor->y, &sx, &sy) != NULL);
	if (!on_layer) {
		int bx = 0, by = 0;
		struct curve_output *bar_co = builtin_bar_at(
			server, server->cursor->x, server->cursor->y, &bx, &by);
		if (bar_co) {
			int idx = 0;
			enum curve_bar_hit hit = bar_hit_test(&bar_co->bar_hits, bx, by, &idx);
			if (hit == BAR_HIT_WS_DOT || hit == BAR_HIT_WS_STRIP) {
				if (event->delta > 0) {
					switch_workspace(server, (server->current_ws % CURVE_NUM_WORKSPACES) + 1);
				} else if (event->delta < 0) {
					switch_workspace(server, ((server->current_ws + CURVE_NUM_WORKSPACES - 2) % CURVE_NUM_WORKSPACES) + 1);
				}
				return;
			}
			if (hit == BAR_HIT_APP_TRAY && (event->delta != 0 || event->delta_discrete != 0)) {
				bool vert = (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL);
				int delta = event->delta_discrete ? -event->delta_discrete
					: (event->delta > 0 ? -1 : 1);
				int n_sni = server->app_tray ? app_tray_count(server->app_tray) : 0;
				if (idx >= 0 && idx < n_sni) {
					app_tray_scroll(server->app_tray, idx, delta, vert);
				} else if (server->xembed_worker && idx >= n_sni) {
					struct wlr_box obox = {0};
					get_output_layout_box(server, bar_co->wlr_output, &obox);
					xembed_worker_click(server->xembed_worker, idx - n_sni,
						delta > 0 ? 4 : 5, obox.x + bx, obox.y + by);
				}
				return;
			}
		}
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
	struct wlr_output *vo = view_effective_output(view);
	struct curve_output *co = find_curve_output(server, vo);
	struct wlr_box obox = {0};
	get_output_layout_box(server, vo, &obox);
	int bar_h = active_bar_height_on(server, co);
	int bw = view_frame_border_w(view);

	int win_w = obox.width - 120;
	int win_h = obox.height - bar_h - 2 * bw - 80;
	if (win_w > 920) win_w = 920;
	if (win_h > 560) win_h = 560;
	if (win_w < MIN_WIN_WIDTH) win_w = MIN_WIN_WIDTH;
	if (win_h < MIN_WIN_HEIGHT) win_h = MIN_WIN_HEIGHT;

	int step = (server->cascade_idx++ % 6) * 28;
	int x = obox.x + (obox.width - (win_w + 2 * bw)) / 2 + step - 40;
	int y = obox.y + bar_h + 28 + step;
	if (x < obox.x + 16) x = obox.x + 16;
	if (y < obox.y + bar_h + 8) y = obox.y + bar_h + 8;
	if (x + win_w + 2 * bw > obox.x + obox.width) x = obox.x + 16;
	if (y + win_h + 2 * bw > obox.y + obox.height) y = obox.y + bar_h + 16;

	view->x = x;
	view->y = y;
	view->width = win_w;
	view->height = win_h;
	wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
}

static void xdg_toplevel_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, map);
	struct curve_server *server = view->server;
	view->mapped = true;
	view->workspace = server->current_ws;
	if (!view->output || !find_curve_output(server, view->output)) {
		view->output = get_active_output(server);
	}
	wl_list_insert(&server->views, &view->link);
	wl_list_insert(server->tile_order.prev, &view->tile_link);
	wlr_scene_node_set_enabled(&view->frame_tree->node, true);
	arrange_workspace(server);
	focus_view(view);
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, unmap);
	struct curve_server *server = view->server;

	if (view == server->grabbed_view) reset_cursor_mode(server);
	if (view->mapped) {
		view->mapped = false;
		view->focused = false;
		wl_list_remove(&view->link);
		wl_list_init(&view->link);
		wl_list_remove(&view->tile_link);
		wl_list_init(&view->tile_link);
	}
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);
	arrange_workspace(server);
	focus_topmost_view(server);
	if (server->seat && (!server->seat->pointer_state.focused_surface ||
			server->seat->pointer_state.focused_surface == view_surface(view))) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
	}
	process_cursor_motion(server, 0);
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
	if (view->mapped && view->focused) {
		update_status_bar(view->server);
		ipc_notify_subscribers(view->server);
	}
}

static void xdg_toplevel_set_app_id(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_app_id);
	if (view->mapped && view->focused) {
		update_status_bar(view->server);
		ipc_notify_subscribers(view->server);
	}
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, destroy);
	if (view == view->server->grabbed_view) {
		reset_cursor_mode(view->server);
	}
	if (view->mapped) {
		view->mapped = false;
		wl_list_remove(&view->link);
		wl_list_init(&view->link);
		wl_list_remove(&view->tile_link);
		wl_list_init(&view->tile_link);
	}
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_app_id.link);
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
		set_fullscreen(view, view->xdg_toplevel->requested.fullscreen);
	}
}

static void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *xdg_toplevel = data;

	struct curve_view *view = calloc(1, sizeof(*view));
	if (!view) return;
	wl_list_init(&view->link);
	wl_list_init(&view->tile_link);
	view->server = server;
	view->output = get_active_output(server);
	view->id = ++server->next_view_id;
	view->workspace = server->current_ws;
	view->xdg_toplevel = xdg_toplevel;

	view->frame_tree = wlr_scene_tree_create(server->layer_windows);
	view->frame_tree->node.data = view;
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);

	const struct curve_palette *pal = curve_palette_get(server->theme);
	float bcol[4];
	curve_argb_to_float4(pal->border_inactive, bcol);
	for (int i = 0; i < 4; i++) {
		view->border[i] = wlr_scene_rect_create(
			view->frame_tree, BORDER_ACTIVE_W, BORDER_ACTIVE_W, bcol);
	}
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
	view->set_app_id.notify = xdg_toplevel_set_app_id;
	wl_signal_add(&xdg_toplevel->events.set_app_id, &view->set_app_id);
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
	if (!popup) return;
	popup->xdg_popup = xdg_popup;

	struct wlr_scene_tree *parent_tree = server->layer_popups;
	if (xdg_popup->parent) {
		struct wlr_xdg_surface *xdg_parent =
			wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent);
		if (xdg_parent && xdg_parent->data) {
			parent_tree = xdg_parent->data;
		} else {
			struct wlr_layer_surface_v1 *ls_parent =
				wlr_layer_surface_v1_try_from_wlr_surface(xdg_popup->parent);
			if (ls_parent && ls_parent->data) {
				struct wlr_scene_layer_surface_v1 *sl = ls_parent->data;
				if (sl->tree) parent_tree = sl->tree;
			}
		}
	}
	xdg_popup->base->data = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);

	popup->commit.notify = xdg_popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);
	popup->destroy.notify = xdg_popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

/* ---------- XDG Decoration (Server-Side Frameless Border Negotiation) ---------- */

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
	if (d->view && d->view->deco == d) d->view->deco = NULL;
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void server_new_xdg_decoration(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct curve_decoration *d = calloc(1, sizeof(*d));
	if (!d) return;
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

/* ---------- Layer Shell (curve-shell, fuzzel, mako, swaybg, external bars) ---------- */

static struct wlr_scene_tree *scene_tree_for_layer(struct curve_server *server,
		enum zwlr_layer_shell_v1_layer layer) {
	switch (layer) {
	case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND: return server->layer_bg;
	case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:     return server->layer_bottom;
	case ZWLR_LAYER_SHELL_V1_LAYER_TOP:        return server->layer_top;
	case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
	default:                                   return server->layer_overlay;
	}
}

static void arrange_layer_surfaces(struct curve_server *server, struct wlr_output *output) {
	if (!output) return;
	struct curve_output *co = find_curve_output(server, output);
	if (!co) return;

	struct wlr_box full_area = {0};
	get_output_layout_box(server, output, &full_area);
	if (full_area.width <= 0 || full_area.height <= 0) return;

	bool ext_top_bar = false;
	bool ext_bg = false;
	struct curve_layer_surface *ls;
	wl_list_for_each(ls, &server->layer_surfaces, link) {
		struct wlr_layer_surface_v1 *s = ls->layer_surface;
		if (s->output != output || !s->surface || !s->surface->mapped) continue;
		if (s->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
			ext_bg = true;
		}
		if ((s->current.anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
				s->current.exclusive_zone > 0) {
			ext_top_bar = true;
		}
	}

	bool bar_changed = (ext_top_bar != co->bar_hidden_by_layer);
	bool bg_changed = (ext_bg != co->bg_hidden_by_layer);
	co->bar_hidden_by_layer = ext_top_bar;
	co->bg_hidden_by_layer = ext_bg;

	int bar_h = active_bar_height_on(server, co);
	struct wlr_box usable_area = {
		full_area.x,
		full_area.y + bar_h,
		full_area.width,
		full_area.height > bar_h ? full_area.height - bar_h : full_area.height
	};

	wl_list_for_each(ls, &server->layer_surfaces, link) {
		if (ls->layer_surface->output == output && ls->scene_layer) {
			struct wlr_scene_tree *want_parent = scene_tree_for_layer(
				server, ls->layer_surface->current.layer);
			if (ls->scene_layer->tree && ls->scene_layer->tree->node.parent != want_parent) {
				wlr_scene_node_reparent(&ls->scene_layer->tree->node, want_parent);
			}
			wlr_scene_layer_surface_v1_configure(ls->scene_layer, &full_area, &usable_area);
		}
	}

	if (bg_changed) update_wallpaper(server);
	if (bar_changed) arrange_workspace(server);
}

static void layer_surface_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, map);
	struct curve_server *server = ls->server;
	if (!server->locked && ls->layer_surface->current.keyboard_interactive !=
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
		server->focused_layer = ls->layer_surface;
		seat_focus_surface(server, ls->layer_surface->surface, false);
	}
	arrange_layer_surfaces(server, ls->layer_surface->output);
	process_cursor_motion(server, 0);
}

static void layer_surface_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, unmap);
	struct curve_server *server = ls->server;
	if (server->focused_layer == ls->layer_surface) {
		server->focused_layer = NULL;
		focus_topmost_view(server);
	}
	arrange_layer_surfaces(server, ls->layer_surface->output);
	if (server->seat && (!server->seat->pointer_state.focused_surface ||
			server->seat->pointer_state.focused_surface == ls->layer_surface->surface)) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
	}
	process_cursor_motion(server, 0);
}

static void layer_surface_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, commit);
	struct wlr_layer_surface_v1 *surf = ls->layer_surface;
	struct curve_server *server = ls->server;

	if (surf->initial_commit || surf->current.committed != 0) {
		arrange_layer_surfaces(server, surf->output);
		if (!server->locked && surf->surface && surf->surface->mapped &&
				(surf->current.committed & WLR_LAYER_SURFACE_V1_STATE_KEYBOARD_INTERACTIVITY)) {
			if (surf->current.keyboard_interactive !=
					ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
				server->focused_layer = surf;
				seat_focus_surface(server, surf->surface, false);
			} else if (server->focused_layer == surf) {
				server->focused_layer = NULL;
				focus_topmost_view(server);
			}
		}
	}

	/* Ensure any mapped EXCLUSIVE layer surface (such as curve-shell popovers)
	 * immediately regains seat keyboard focus if focus ever drifted across VT/wake. */
	if (!server->locked && surf->surface && surf->surface->mapped &&
			surf->current.keyboard_interactive ==
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
			(server->focused_layer != surf ||
			 server->seat->keyboard_state.focused_surface != surf->surface)) {
		server->focused_layer = surf;
		seat_focus_surface(server, surf->surface, false);
	}
}

static void layer_surface_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_layer_surface *ls = wl_container_of(listener, ls, destroy);
	struct curve_server *server = ls->server;
	struct wlr_output *out = ls->layer_surface->output;
	if (server->focused_layer == ls->layer_surface) {
		server->focused_layer = NULL;
		focus_topmost_view(server);
	}
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->unmap.link);
	wl_list_remove(&ls->commit.link);
	wl_list_remove(&ls->destroy.link);
	wl_list_remove(&ls->link);
	free(ls);
	arrange_layer_surfaces(server, out);
	process_cursor_motion(server, 0);
}

static void server_new_layer_surface(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_layer_surface);
	struct wlr_layer_surface_v1 *layer_surface = data;

	if (!layer_surface->output) {
		layer_surface->output = get_active_output(server);
		if (!layer_surface->output) {
			wlr_layer_surface_v1_destroy(layer_surface);
			return;
		}
	}

	struct curve_layer_surface *ls = calloc(1, sizeof(*ls));
	if (!ls) return;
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

/* ---------- ext-session-lock-v1 (swaylock support) ---------- */

static void lock_surface_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_lock_surface *cls = wl_container_of(listener, cls, map);
	struct curve_server *server = cls->parent->server;
	focus_lock_surface_if_any(server);
	process_cursor_motion(server, 0);
}

static void lock_surface_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_lock_surface *cls = wl_container_of(listener, cls, destroy);
	struct curve_server *server = cls->parent->server;
	wl_list_remove(&cls->map.link);
	wl_list_remove(&cls->destroy.link);
	wl_list_remove(&cls->link);
	if (cls->tree) {
		wlr_scene_node_destroy(&cls->tree->node);
	}
	free(cls);
	if (server->locked) {
		focus_lock_surface_if_any(server);
	}
}

static void session_lock_new_surface(struct wl_listener *listener, void *data) {
	struct curve_session_lock *csl = wl_container_of(listener, csl, new_surface);
	struct wlr_session_lock_surface_v1 *lock_surface = data;
	struct curve_server *server = csl->server;

	struct curve_lock_surface *cls = calloc(1, sizeof(*cls));
	if (!cls) return;
	cls->parent = csl;
	cls->lock_surface = lock_surface;

	struct wlr_box box = {0};
	get_output_layout_box(server, lock_surface->output, &box);
	cls->tree = wlr_scene_subsurface_tree_create(server->layer_lock, lock_surface->surface);
	if (cls->tree) {
		wlr_scene_node_set_position(&cls->tree->node, box.x, box.y);
		wlr_scene_node_raise_to_top(&cls->tree->node);
	}
	lock_surface->data = cls;

	cls->map.notify = lock_surface_map;
	wl_signal_add(&lock_surface->surface->events.map, &cls->map);
	cls->destroy.notify = lock_surface_destroy;
	wl_signal_add(&lock_surface->events.destroy, &cls->destroy);
	wl_list_insert(&csl->surfaces, &cls->link);

	uint32_t cw = box.width > 0 ? (uint32_t)box.width : 1024u;
	uint32_t ch = box.height > 0 ? (uint32_t)box.height : 768u;
	wlr_session_lock_surface_v1_configure(lock_surface, cw, ch);
}

static void session_lock_unlock(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_session_lock *csl = wl_container_of(listener, csl, unlock);
	struct curve_server *server = csl->server;
	server->locked = false;
	server->cur_lock = NULL;
	update_lock_and_gamma_overlays(server);
	restore_keyboard_focus(server, true);
	process_cursor_motion(server, 0);
}

static void session_lock_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_session_lock *csl = wl_container_of(listener, csl, destroy);
	struct curve_server *server = csl->server;
	wl_list_remove(&csl->new_surface.link);
	wl_list_remove(&csl->unlock.link);
	wl_list_remove(&csl->destroy.link);
	if (server->cur_lock == csl) {
		/* Client crashed without unlock: keep server->locked blackout until new locker unlocks */
		server->cur_lock = NULL;
		wlr_seat_keyboard_clear_focus(server->seat);
		wlr_seat_pointer_clear_focus(server->seat);
	}
	free(csl);
}

static void server_new_session_lock(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, new_session_lock);
	struct wlr_session_lock_v1 *lock = data;

	if (server->cur_lock != NULL) {
		wlr_session_lock_v1_destroy(lock);
		return;
	}

	struct curve_session_lock *csl = calloc(1, sizeof(*csl));
	if (!csl) {
		wlr_session_lock_v1_destroy(lock);
		return;
	}
	csl->server = server;
	csl->lock = lock;
	wl_list_init(&csl->surfaces);

	server->cur_lock = csl;
	server->locked = true;
	server->focused_layer = NULL;
	reset_cursor_mode(server);
	wlr_seat_keyboard_clear_focus(server->seat);
	wlr_seat_pointer_clear_focus(server->seat);
	update_lock_and_gamma_overlays(server);

	csl->new_surface.notify = session_lock_new_surface;
	wl_signal_add(&lock->events.new_surface, &csl->new_surface);
	csl->unlock.notify = session_lock_unlock;
	wl_signal_add(&lock->events.unlock, &csl->unlock);
	csl->destroy.notify = session_lock_destroy;
	wl_signal_add(&lock->events.destroy, &csl->destroy);

	wlr_session_lock_v1_send_locked(lock);
}

/* ---------- Optional Lazy XWayland Support ---------- */

static const struct wlr_xwayland_surface *xwayland_find_root_parent(
		const struct wlr_xwayland_surface *xs) {
	if (!xs || !xs->parent || xs->parent == xs) {
		return NULL;
	}
	const struct wlr_xwayland_surface *visited[16];
	int n = 0;
	visited[n++] = xs;
	const struct wlr_xwayland_surface *cur = xs->parent;
	while (cur && n < 16) {
		for (int i = 0; i < n; i++) {
			if (visited[i] == cur) {
				return (n > 1) ? visited[n - 1] : NULL;
			}
		}
		visited[n++] = cur;
		if (!cur->parent) {
			return cur;
		}
		cur = cur->parent;
	}
	return cur;
}

static bool xwayland_surface_has_dialog_type(const struct curve_server *server,
		const struct wlr_xwayland_surface *xs) {
	if (!server || server->xwayland_atom_dialog == XCB_ATOM_NONE ||
			!xs || !xs->window_type) {
		return false;
	}
	for (size_t i = 0; i < xs->window_type_len; i++) {
		if (xs->window_type[i] == server->xwayland_atom_dialog) {
			return true;
		}
	}
	return false;
}

static bool xwayland_surface_is_popup_like(const struct wlr_xwayland_surface *xs) {
	if (!xs) return false;
	if (xs->xwm && !wlr_xwayland_or_surface_wants_focus(xs)) {
		return true;
	}
	if (xs->title && strncmp(xs->title, "contextmenu_", 12) == 0) {
		return true;
	}
	if (xs->role && (strcasecmp(xs->role, "bubble") == 0 ||
			strcasecmp(xs->role, "tooltip") == 0)) {
		return true;
	}
	if ((xs->decorations & WLR_XWAYLAND_SURFACE_DECORATIONS_NO_BORDER) &&
			xs->width > 0 && xs->height > 0 &&
			(xs->width < MIN_WIN_WIDTH || xs->height < MIN_WIN_HEIGHT)) {
		return true;
	}
	if (xs->xwm && wlr_xwayland_icccm_input_model(xs) == WLR_ICCCM_INPUT_MODEL_NONE &&
			xs->width > 0 && xs->height > 0 &&
			(xs->width < MIN_WIN_WIDTH || xs->height < MIN_WIN_HEIGHT)) {
		return true;
	}
	if (xs->size_hints &&
			(xs->size_hints->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
			xs->size_hints->max_width > 0 && xs->size_hints->max_height > 0 &&
			(xs->size_hints->max_width < MIN_WIN_WIDTH ||
			 xs->size_hints->max_height < MIN_WIN_HEIGHT)) {
		return true;
	}
	return false;
}

static bool xwayland_surface_wants_floating(const struct curve_server *server,
		const struct wlr_xwayland_surface *xs) {
	if (!xs) return false;
	if (xwayland_surface_is_popup_like(xs)) return true;
	if (xs->modal) return true;
	if (xwayland_find_root_parent(xs) != NULL) return true;
	if (xwayland_surface_has_dialog_type(server, xs)) return true;
	if (xs->role && (strcasecmp(xs->role, "pop-up") == 0 ||
			strcasecmp(xs->role, "dialog") == 0)) {
		return true;
	}
	if (xs->size_hints &&
			(xs->size_hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) &&
			(xs->size_hints->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
			xs->size_hints->min_width > 0 && xs->size_hints->min_height > 0 &&
			xs->size_hints->min_width == xs->size_hints->max_width &&
			xs->size_hints->min_height == xs->size_hints->max_height) {
		return true;
	}
	return false;
}

static bool view_accepts_keyboard_focus(const struct curve_view *view) {
	if (!view) return false;
	if (view->type == CURVE_VIEW_XWAYLAND) {
		if (!view->xsurface || !view->xsurface->xwm ||
				view->xsurface->override_redirect) {
			return false;
		}
		if (wlr_xwayland_icccm_input_model(view->xsurface) == WLR_ICCCM_INPUT_MODEL_NONE) {
			return false;
		}
	}
	return true;
}

static bool view_wants_auto_focus(const struct curve_view *view) {
	if (!view_accepts_keyboard_focus(view)) return false;
	if (view->type == CURVE_VIEW_XWAYLAND && view->is_popup) {
		return false;
	}
	return true;
}

static void xwayland_view_refresh_hints(struct curve_view *view, bool relayout) {
	if (!view || view->type != CURVE_VIEW_XWAYLAND || !view->xsurface) {
		return;
	}
	struct curve_server *server = view->server;
	struct wlr_xwayland_surface *xs = view->xsurface;
	bool old_popup = view->is_popup;
	bool old_float = view->floating;

	view->is_popup = xwayland_surface_is_popup_like(xs);
	if (xwayland_surface_wants_floating(server, xs)) {
		view->floating = true;
	}

	const struct wlr_xwayland_surface *root_p = xwayland_find_root_parent(xs);
	if (root_p && !root_p->override_redirect && root_p->data) {
		struct curve_view *pview = root_p->data;
		if (pview != view && pview->output && find_curve_output(server, pview->output)) {
			view->output = pview->output;
		}
	}

	if (relayout && view->mapped &&
			(old_popup != view->is_popup || old_float != view->floating)) {
		view_update_decoration(view);
		arrange_workspace(server);
	}
}

static void xwayland_view_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, map);
	struct curve_server *server = view->server;
	struct wlr_xwayland_surface *xsurface = view->xsurface;
	if (!xsurface) return;

	if (xsurface->override_redirect) {
		xwayland_view_teardown(view);
		create_xwayland_or(server, xsurface);
		return;
	}

	xwayland_view_refresh_hints(view, false);
	if (!view->output || !find_curve_output(server, view->output)) {
		view->output = get_active_output(server);
	}

	if (!view->placed) {
		struct wlr_output *vo = view_effective_output(view);
		struct curve_output *co = find_curve_output(server, vo);
		struct wlr_box obox = {0};
		get_output_layout_box(server, vo, &obox);
		int bar_h = active_bar_height_on(server, co);
		int bw = view_frame_border_w(view);

		if (view->is_popup) {
			int w = xsurface->width > 0 ? xsurface->width : 1;
			int h = xsurface->height > 0 ? xsurface->height : 1;
			if (w > XWAYLAND_SIZE_MAX) w = XWAYLAND_SIZE_MAX;
			if (h > XWAYLAND_SIZE_MAX) h = XWAYLAND_SIZE_MAX;
			int x = xwayland_coord_is_reasonable(xsurface->x)
				? (xsurface->x - bw) : (obox.x + (obox.width - w) / 2);
			int y = xwayland_coord_is_reasonable(xsurface->y)
				? (xsurface->y - bw) : (obox.y + bar_h + (obox.height - bar_h - h) / 2);
			view->x = x;
			view->y = y;
			view->width = w;
			view->height = h;
			wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
		} else {
			view_place_initial(view);
			if (xsurface->width > 0 && xsurface->height > 0) {
				int w = xsurface->width;
				int h = xsurface->height;
				int max_w = obox.width - 2 * bw;
				int max_h = obox.height - bar_h - 2 * bw;
				if (max_w < MIN_WIN_WIDTH) max_w = MIN_WIN_WIDTH;
				if (max_h < MIN_WIN_HEIGHT) max_h = MIN_WIN_HEIGHT;
				if (w > max_w) w = max_w;
				if (h > max_h) h = max_h;
				if (w < MIN_WIN_WIDTH) w = MIN_WIN_WIDTH;
				if (h < MIN_WIN_HEIGHT) h = MIN_WIN_HEIGHT;
				view->width = w;
				view->height = h;
				if (view->floating &&
						xwayland_coord_is_reasonable(xsurface->x) &&
						xwayland_coord_is_reasonable(xsurface->y) &&
						(xsurface->x != 0 || xsurface->y != 0)) {
					int fx = xsurface->x - bw;
					int fy = xsurface->y - bw;
					if (fy < obox.y + bar_h) fy = obox.y + bar_h;
					view->x = fx;
					view->y = fy;
				}
				wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
			}
		}
		view->placed = true;
	}

	if (!view->mapped) {
		view->mapped = true;
		view->workspace = server->current_ws;
		wl_list_insert(&server->views, &view->link);
		wl_list_insert(server->tile_order.prev, &view->tile_link);
	}

	if (xsurface->fullscreen && !view->fullscreen) {
		view->saved_fs_box = (struct wlr_box){ view->x, view->y, view->width, view->height };
		view->saved_fs_max = view->maximized;
		view->saved_fs_floating = view->floating;
		view->fullscreen = true;
		view->maximized = false;
	} else if ((xsurface->maximized_horz && xsurface->maximized_vert) &&
			!view->maximized && !view->fullscreen && !view->is_popup) {
		view->saved_box = (struct wlr_box){ view->x, view->y, view->width, view->height };
		view->maximized = true;
	}
	if (xsurface->minimized) {
		view->minimized = true;
	}

	wlr_scene_node_set_enabled(&view->frame_tree->node, !view->minimized);
	if (view->floating || view->is_popup) {
		wlr_scene_node_raise_to_top(&view->frame_tree->node);
		view_configure_geometry(view, view->width, view->height);
	}
	arrange_workspace(server);

	if (!view->minimized) {
		if (view_wants_auto_focus(view)) {
			focus_view(view);
		} else if (focused_view(server) == NULL &&
				view_accepts_keyboard_focus(view) &&
				xsurface->xwm && wlr_xwayland_or_surface_wants_focus(xsurface) &&
				view->width > 16 && view->height > 16) {
			focus_view(view);
		} else {
			wlr_scene_node_raise_to_top(&view->frame_tree->node);
		}
	}
	process_cursor_motion(server, 0);
}

static void xwayland_view_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, unmap);
	struct curve_server *server = view->server;
	struct wlr_surface *vsurf = view_surface(view);

	if (view == server->grabbed_view) reset_cursor_mode(server);
	if (view->mapped) {
		view->mapped = false;
		view->focused = false;
		wl_list_remove(&view->link);
		wl_list_init(&view->link);
		wl_list_remove(&view->tile_link);
		wl_list_init(&view->tile_link);
	}
	if (view->frame_tree) {
		wlr_scene_node_set_enabled(&view->frame_tree->node, false);
	}
	arrange_workspace(server);
	if (server->seat && (!server->seat->keyboard_state.focused_surface ||
			server->seat->keyboard_state.focused_surface == vsurf)) {
		focus_topmost_view(server);
	}
	if (server->seat && (!server->seat->pointer_state.focused_surface ||
			server->seat->pointer_state.focused_surface == vsurf)) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
	}
	process_cursor_motion(server, 0);
}

static void xwayland_view_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, commit);
	if (!view->mapped) return;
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
	if (view->associated || !view->xsurface || !view->xsurface->surface) return;
	if (view->xsurface->override_redirect) {
		struct curve_server *server = view->server;
		struct wlr_xwayland_surface *xs = view->xsurface;
		xwayland_view_teardown(view);
		create_xwayland_or(server, xs);
		return;
	}
	xwayland_view_refresh_hints(view, false);
	int bw = view_frame_border_w(view);
	view->content_tree = wlr_scene_tree_create(view->frame_tree);
	if (view->content_tree) {
		wlr_scene_node_set_position(&view->content_tree->node, bw, bw);
		wlr_scene_subsurface_tree_create(view->content_tree, view->xsurface->surface);
	}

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
	if (view->mapped) xwayland_view_unmap(&view->unmap, NULL);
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
	if (!view->xsurface || !ev) return;

	xwayland_view_refresh_hints(view, false);
	int bw = view_frame_border_w(view);
	int min_w = view->is_popup ? 1 : MIN_WIN_WIDTH;
	int min_h = view->is_popup ? 1 : MIN_WIN_HEIGHT;

	if (!view->mapped) {
		int cx = xwayland_coord_is_reasonable(ev->x) ? ev->x : view->xsurface->x;
		int cy = xwayland_coord_is_reasonable(ev->y) ? ev->y : view->xsurface->y;
		int cw = ev->width > 0 ? ev->width : (view->xsurface->width > 0 ? view->xsurface->width : 1);
		int ch = ev->height > 0 ? ev->height : (view->xsurface->height > 0 ? view->xsurface->height : 1);
		if (view->is_popup || view->floating) {
			if ((ev->mask & XCB_CONFIG_WINDOW_X) && xwayland_coord_is_reasonable(ev->x)) {
				view->x = ev->x - bw;
			}
			if ((ev->mask & XCB_CONFIG_WINDOW_Y) && xwayland_coord_is_reasonable(ev->y)) {
				view->y = ev->y - bw;
			}
			if ((ev->mask & XCB_CONFIG_WINDOW_WIDTH) && ev->width >= min_w) {
				view->width = ev->width > XWAYLAND_SIZE_MAX ? XWAYLAND_SIZE_MAX : ev->width;
			}
			if ((ev->mask & XCB_CONFIG_WINDOW_HEIGHT) && ev->height >= min_h) {
				view->height = ev->height > XWAYLAND_SIZE_MAX ? XWAYLAND_SIZE_MAX : ev->height;
			}
		}
		safe_xwayland_configure(view->xsurface, cx, cy, cw, ch);
		return;
	}

	if (view->maximized || view->fullscreen ||
			(!view->floating && view->server->layout_mode != CURVE_LAYOUT_FLOATING)) {
		view_configure_geometry(view, view->width, view->height);
		return;
	}

	if ((ev->mask & XCB_CONFIG_WINDOW_X) && xwayland_coord_is_reasonable(ev->x)) {
		view->x = ev->x - bw;
	}
	if ((ev->mask & XCB_CONFIG_WINDOW_Y) && xwayland_coord_is_reasonable(ev->y)) {
		int ny = ev->y - bw;
		if (!view->is_popup) {
			struct wlr_output *vo = view_effective_output(view);
			struct curve_output *co = find_curve_output(view->server, vo);
			struct wlr_box obox = {0};
			get_output_layout_box(view->server, vo, &obox);
			int min_y = obox.y + active_bar_height_on(view->server, co);
			if (ny < min_y) ny = min_y;
		}
		view->y = ny;
	}
	int nw = view->width > 0 ? view->width : min_w;
	int nh = view->height > 0 ? view->height : min_h;
	if ((ev->mask & XCB_CONFIG_WINDOW_WIDTH) && ev->width >= min_w) {
		nw = ev->width > XWAYLAND_SIZE_MAX ? XWAYLAND_SIZE_MAX : ev->width;
	}
	if ((ev->mask & XCB_CONFIG_WINDOW_HEIGHT) && ev->height >= min_h) {
		nh = ev->height > XWAYLAND_SIZE_MAX ? XWAYLAND_SIZE_MAX : ev->height;
	}
	view->width = nw;
	view->height = nh;
	if (view->frame_tree) {
		wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
		if (view->is_popup || (ev->mask & XCB_CONFIG_WINDOW_STACK_MODE)) {
			wlr_scene_node_raise_to_top(&view->frame_tree->node);
		}
	}
	view_configure_geometry(view, nw, nh);
	view_update_decoration(view);
	process_cursor_motion(view->server, 0);
}

static void xwayland_view_set_geometry(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_geometry);
	if (view->mapped) {
		if (view->is_popup && view->xsurface && view->frame_tree) {
			if (xwayland_coord_is_reasonable(view->xsurface->x) &&
					xwayland_coord_is_reasonable(view->xsurface->y)) {
				view->x = view->xsurface->x;
				view->y = view->xsurface->y;
				wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
			}
		}
		view_update_decoration(view);
	}
}

static void xwayland_view_request_move(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_move);
	if (!view->mapped || view->server->locked) return;
	begin_interactive(view, CURVE_CURSOR_MOVE, 0);
}

static void xwayland_view_request_resize(struct wl_listener *listener, void *data) {
	struct wlr_xwayland_resize_event *ev = data;
	struct curve_view *view = wl_container_of(listener, view, request_resize);
	if (!view->mapped || view->server->locked || !ev) return;
	begin_interactive(view, CURVE_CURSOR_RESIZE, ev->edges);
}

static void xwayland_view_request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_maximize);
	if (!view->xsurface || view->is_popup) return;
	bool want = view->xsurface->maximized_horz && view->xsurface->maximized_vert;
	if (!view->mapped) {
		view_set_maximized_state(view, want);
		return;
	}
	if (view->maximized != want) {
		toggle_maximize(view);
	}
}

static void xwayland_view_request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_fullscreen);
	if (!view->xsurface) return;
	if (!view->mapped) {
		view_set_fullscreen_state(view, view->xsurface->fullscreen);
		return;
	}
	set_fullscreen(view, view->xsurface->fullscreen);
}

static void xwayland_view_request_minimize(struct wl_listener *listener, void *data) {
	struct wlr_xwayland_minimize_event *ev = data;
	struct curve_view *view = wl_container_of(listener, view, request_minimize);
	if (!view->xsurface || !ev) return;
	if (view->xsurface->xwm && !view->xsurface->override_redirect) {
		wlr_xwayland_surface_set_minimized(view->xsurface, ev->minimize);
	}
	if (view->mapped) {
		set_minimized(view, ev->minimize);
	} else {
		view->minimized = ev->minimize;
	}
}

static void xwayland_view_request_activate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, request_activate);
	if (!view->mapped || view->server->locked || !view_accepts_keyboard_focus(view)) {
		return;
	}
	if (view->is_popup && (view->width <= 4 || view->height <= 4)) {
		return;
	}
	if (view->minimized) {
		view->minimized = false;
		if (view->xsurface && view->xsurface->xwm && !view->xsurface->override_redirect) {
			wlr_xwayland_surface_set_minimized(view->xsurface, false);
		}
	}
	if (view->workspace != view->server->current_ws) {
		switch_workspace(view->server, view->workspace);
	}
	focus_view(view);
}

static void xwayland_view_set_title(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_title);
	xwayland_view_refresh_hints(view, true);
	if (view->mapped && view->focused) {
		update_status_bar(view->server);
		ipc_notify_subscribers(view->server);
	}
}

static void xwayland_view_set_class(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_class);
	xwayland_view_refresh_hints(view, true);
	if (view->mapped && view->focused) {
		update_status_bar(view->server);
		ipc_notify_subscribers(view->server);
	}
}

static void xwayland_view_set_role(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_role);
	xwayland_view_refresh_hints(view, true);
}

static void xwayland_view_set_parent(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_parent);
	xwayland_view_refresh_hints(view, true);
}

static void xwayland_view_set_window_type(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_window_type);
	xwayland_view_refresh_hints(view, true);
}

static void xwayland_view_set_hints(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_hints);
	xwayland_view_refresh_hints(view, true);
}

static void xwayland_view_set_decorations(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_decorations);
	xwayland_view_refresh_hints(view, true);
}

static void xwayland_view_teardown(struct curve_view *view) {
	if (!view) return;
	if (view->xsurface && view->xsurface->data == view) {
		view->xsurface->data = NULL;
	}
	if (view->associated) {
		xwayland_view_dissociate(&view->dissociate, NULL);
	} else if (view->mapped) {
		if (view == view->server->grabbed_view) {
			reset_cursor_mode(view->server);
		}
		view->mapped = false;
		view->focused = false;
		wl_list_remove(&view->link);
		wl_list_init(&view->link);
		wl_list_remove(&view->tile_link);
		wl_list_init(&view->tile_link);
	}
	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->request_minimize.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_class.link);
	wl_list_remove(&view->set_role.link);
	wl_list_remove(&view->set_parent.link);
	wl_list_remove(&view->set_window_type.link);
	wl_list_remove(&view->set_hints.link);
	wl_list_remove(&view->set_decorations.link);
	wl_list_remove(&view->set_override_redirect.link);
	wl_list_remove(&view->set_geometry.link);

	if (view->frame_tree) {
		wlr_scene_node_destroy(&view->frame_tree->node);
		view->frame_tree = NULL;
	}
	free(view);
}

static void xwayland_view_set_override_redirect(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, set_override_redirect);
	struct curve_server *server = view->server;
	struct wlr_xwayland_surface *xsurface = view->xsurface;
	if (!xsurface || !xsurface->override_redirect) {
		return;
	}
	xwayland_view_teardown(view);
	create_xwayland_or(server, xsurface);
}

static void xwayland_view_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_view *view = wl_container_of(listener, view, destroy);
	xwayland_view_teardown(view);
}

static void xwayland_or_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, map);
	struct wlr_xwayland_surface *xsurface = or->xsurface;
	if (!xsurface) return;
	if (!xsurface->override_redirect) {
		struct curve_server *server = or->server;
		xwayland_or_teardown(or);
		create_xwayland_view(server, xsurface);
		return;
	}
	or->mapped = true;
	if (or->scene_tree) {
		int ox = xwayland_coord_is_reasonable(xsurface->x) ? xsurface->x : 0;
		int oy = xwayland_coord_is_reasonable(xsurface->y) ? xsurface->y : 0;
		wlr_scene_node_set_position(&or->scene_tree->node, ox, oy);
		wlr_scene_node_set_enabled(&or->scene_tree->node, true);
		wlr_scene_node_raise_to_top(&or->scene_tree->node);
	}
	if (!or->server->locked && xsurface->surface && xsurface->xwm &&
			wlr_xwayland_or_surface_wants_focus(xsurface) &&
			wlr_xwayland_icccm_input_model(xsurface) != WLR_ICCCM_INPUT_MODEL_NONE) {
		wlr_xwayland_surface_activate(xsurface, true);
		seat_focus_surface(or->server, xsurface->surface, false);
	}
	process_cursor_motion(or->server, 0);
}

static void xwayland_or_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, unmap);
	struct curve_server *server = or->server;
	struct wlr_surface *osurf = or->xsurface ? or->xsurface->surface : NULL;
	or->mapped = false;
	if (or->scene_tree) {
		wlr_scene_node_set_enabled(&or->scene_tree->node, false);
	}
	if (server->seat && osurf &&
			server->seat->keyboard_state.focused_surface == osurf) {
		focus_topmost_view(server);
	}
	if (server->seat && (!server->seat->pointer_state.focused_surface ||
			server->seat->pointer_state.focused_surface == osurf)) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
	}
	process_cursor_motion(server, 0);
}

static void xwayland_or_associate(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, associate);
	if (or->associated || !or->xsurface || !or->xsurface->surface) return;
	if (!or->xsurface->override_redirect) {
		struct curve_server *server = or->server;
		struct wlr_xwayland_surface *xs = or->xsurface;
		xwayland_or_teardown(or);
		create_xwayland_view(server, xs);
		return;
	}
	or->scene_tree = wlr_scene_tree_create(or->server->layer_xwayland_or);
	if (or->scene_tree) {
		int ox = xwayland_coord_is_reasonable(or->xsurface->x) ? or->xsurface->x : 0;
		int oy = xwayland_coord_is_reasonable(or->xsurface->y) ? or->xsurface->y : 0;
		wlr_scene_node_set_position(&or->scene_tree->node, ox, oy);
		wlr_scene_node_set_enabled(&or->scene_tree->node, false);
		wlr_scene_subsurface_tree_create(or->scene_tree, or->xsurface->surface);
	}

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
	if (or->mapped) xwayland_or_unmap(&or->unmap, NULL);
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
	if (!or->xsurface || !ev) return;
	int ox = xwayland_coord_is_reasonable(ev->x) ? ev->x : 0;
	int oy = xwayland_coord_is_reasonable(ev->y) ? ev->y : 0;
	safe_xwayland_configure(or->xsurface, ox, oy, ev->width, ev->height);
	if (or->scene_tree) {
		wlr_scene_node_set_position(&or->scene_tree->node, ox, oy);
	}
}

static void xwayland_or_set_geometry(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, set_geometry);
	if (or->scene_tree && or->xsurface) {
		int ox = xwayland_coord_is_reasonable(or->xsurface->x) ? or->xsurface->x : 0;
		int oy = xwayland_coord_is_reasonable(or->xsurface->y) ? or->xsurface->y : 0;
		wlr_scene_node_set_position(&or->scene_tree->node, ox, oy);
		if (or->mapped) {
			process_cursor_motion(or->server, 0);
		}
	}
}

static void xwayland_or_teardown(struct curve_xwayland_or *or) {
	if (!or) return;
	if (or->associated) {
		xwayland_or_dissociate(&or->dissociate, NULL);
	}
	wl_list_remove(&or->associate.link);
	wl_list_remove(&or->dissociate.link);
	wl_list_remove(&or->request_configure.link);
	wl_list_remove(&or->set_geometry.link);
	wl_list_remove(&or->set_override_redirect.link);
	wl_list_remove(&or->destroy.link);
	free(or);
}

static void xwayland_or_set_override_redirect(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, set_override_redirect);
	struct curve_server *server = or->server;
	struct wlr_xwayland_surface *xsurface = or->xsurface;
	if (!xsurface || xsurface->override_redirect) {
		return;
	}
	xwayland_or_teardown(or);
	create_xwayland_view(server, xsurface);
}

static void xwayland_or_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_xwayland_or *or = wl_container_of(listener, or, destroy);
	xwayland_or_teardown(or);
}

static struct curve_xwayland_or *create_xwayland_or(struct curve_server *server,
		struct wlr_xwayland_surface *xsurface) {
	if (!server || !xsurface) return NULL;
	if (xsurface->data) {
		struct curve_view *stale = xsurface->data;
		xwayland_view_teardown(stale);
	}
	struct curve_xwayland_or *or = calloc(1, sizeof(*or));
	if (!or) return NULL;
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
	or->set_override_redirect.notify = xwayland_or_set_override_redirect;
	wl_signal_add(&xsurface->events.set_override_redirect, &or->set_override_redirect);
	or->destroy.notify = xwayland_or_destroy;
	wl_signal_add(&xsurface->events.destroy, &or->destroy);
	if (xsurface->surface) {
		xwayland_or_associate(&or->associate, NULL);
	}
	return or;
}

static struct curve_view *create_xwayland_view(struct curve_server *server,
		struct wlr_xwayland_surface *xsurface) {
	if (!server || !xsurface) return NULL;
	struct curve_view *view = calloc(1, sizeof(*view));
	if (!view) return NULL;
	wl_list_init(&view->link);
	wl_list_init(&view->tile_link);
	view->server = server;
	view->output = get_active_output(server);
	view->id = ++server->next_view_id;
	view->workspace = server->current_ws;
	view->type = CURVE_VIEW_XWAYLAND;
	view->xsurface = xsurface;
	xsurface->data = view;

	view->frame_tree = wlr_scene_tree_create(server->layer_windows);
	if (!view->frame_tree) {
		xsurface->data = NULL;
		free(view);
		return NULL;
	}
	view->frame_tree->node.data = view;
	wlr_scene_node_set_enabled(&view->frame_tree->node, false);

	const struct curve_palette *pal = curve_palette_get(server->theme);
	float bcol[4];
	curve_argb_to_float4(pal->border_inactive, bcol);
	for (int i = 0; i < 4; i++) {
		view->border[i] = wlr_scene_rect_create(
			view->frame_tree, BORDER_ACTIVE_W, BORDER_ACTIVE_W, bcol);
	}

	xwayland_view_refresh_hints(view, false);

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
	view->request_minimize.notify = xwayland_view_request_minimize;
	wl_signal_add(&xsurface->events.request_minimize, &view->request_minimize);
	view->request_activate.notify = xwayland_view_request_activate;
	wl_signal_add(&xsurface->events.request_activate, &view->request_activate);
	view->set_title.notify = xwayland_view_set_title;
	wl_signal_add(&xsurface->events.set_title, &view->set_title);
	view->set_class.notify = xwayland_view_set_class;
	wl_signal_add(&xsurface->events.set_class, &view->set_class);
	view->set_role.notify = xwayland_view_set_role;
	wl_signal_add(&xsurface->events.set_role, &view->set_role);
	view->set_parent.notify = xwayland_view_set_parent;
	wl_signal_add(&xsurface->events.set_parent, &view->set_parent);
	view->set_window_type.notify = xwayland_view_set_window_type;
	wl_signal_add(&xsurface->events.set_window_type, &view->set_window_type);
	view->set_hints.notify = xwayland_view_set_hints;
	wl_signal_add(&xsurface->events.set_hints, &view->set_hints);
	view->set_decorations.notify = xwayland_view_set_decorations;
	wl_signal_add(&xsurface->events.set_decorations, &view->set_decorations);
	view->set_override_redirect.notify = xwayland_view_set_override_redirect;
	wl_signal_add(&xsurface->events.set_override_redirect, &view->set_override_redirect);
	view->set_geometry.notify = xwayland_view_set_geometry;
	wl_signal_add(&xsurface->events.set_geometry, &view->set_geometry);

	if (xsurface->surface) {
		xwayland_view_associate(&view->associate, NULL);
	}
	return view;
}

static void server_xwayland_ready(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_server *server = wl_container_of(listener, server, xwayland_ready);
	if (!server->xwayland) return;
	/* Never perform synchronous blocking xcb_*_reply() calls on the Wayland
	 * compositor main loop thread: _NET_WM_WINDOW_TYPE_DIALOG and CAPTURE-mode
	 * XEmbed tray management are handled asynchronously by xembed_worker. */
	server->xwayland_atom_dialog = XCB_ATOM_NONE;
	wlr_xwayland_set_seat(server->xwayland, server->seat);
	if (server->xwayland->display_name && server->xwayland->display_name[0] != '\0') {
		setenv("DISPLAY", server->xwayland->display_name, 1);
	}
	struct wlr_output *act = get_active_output(server);
	if (act && server->xwayland->xwm) {
		struct curve_output *co = find_curve_output(server, act);
		struct wlr_box obox = {0};
		get_output_layout_box(server, act, &obox);
		int bar_h = active_bar_height_on(server, co);
		if (obox.width > 0 && obox.height > bar_h) {
			struct wlr_box wa = {
				.x = obox.x,
				.y = obox.y + bar_h,
				.width = obox.width,
				.height = obox.height - bar_h,
			};
			wlr_xwayland_set_workareas(server->xwayland, &wa, 1);
		}
	}
	struct wlr_xcursor *xcursor =
		wlr_xcursor_manager_get_xcursor(server->cursor_mgr, "left_ptr", 1);
	if (!xcursor) {
		xcursor = wlr_xcursor_manager_get_xcursor(server->cursor_mgr, "default", 1);
	}
	if (xcursor && xcursor->image_count > 0 && xcursor->images[0]) {
		struct wlr_xcursor_image *img = xcursor->images[0];
		wlr_xwayland_set_cursor(server->xwayland, img->buffer,
			img->width * 4, img->width, img->height,
			(int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
	}
	if (getenv("DBUS_SESSION_BUS_ADDRESS") &&
			access("/usr/bin/dbus-update-activation-environment", X_OK) == 0 &&
			getenv("DISPLAY")) {
		spawn_command("dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE XCURSOR_THEME XCURSOR_SIZE");
	}
	if (server->xwayland->display_name && server->xwayland->display_name[0] != '\0') {
		teardown_xembed(server);
		uint32_t bg_rgb = curve_palette_get(server->theme)->bg_surface & 0x00ffffffu;
		server->xembed_worker = xembed_worker_start(
			server->xwayland->display_name, bg_rgb);
		if (server->xembed_worker) {
			int nfd = xembed_worker_notify_fd(server->xembed_worker);
			if (nfd >= 0) {
				server->xembed_fd_src = wl_event_loop_add_fd(
					server->event_loop, nfd,
					WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
					xembed_fd_callback, server);
			}
		}
	}
	wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s (async XEmbed worker active)",
		server->xwayland->display_name ? server->xwayland->display_name : "(none)");
}

static void server_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, xwayland_new_surface);
	struct wlr_xwayland_surface *xsurface = data;
	if (!xsurface) return;
	if (server->xembed_worker &&
			xembed_worker_owns_window(server->xembed_worker, xsurface->window_id)) {
		return;
	}
	xsurface->data = NULL;

	if (xsurface->override_redirect) {
		create_xwayland_or(server, xsurface);
		return;
	}
	create_xwayland_view(server, xsurface);
}

/* ---------- Outputs, Gamma LUT Brightness, and DRM Resume Wake-Outputs ---------- */

static bool apply_output_gamma_state(struct curve_server *server,
		struct curve_output *output, struct wlr_output_state *state) {
	size_t sz = wlr_output_get_gamma_size(output->wlr_output);
	if (sz == 0 || sz > 8192) {
		return false;
	}
	int pct = server->brightness_pct;
	if (pct < 5) pct = 5;
	if (pct > 100) pct = 100;

	struct wlr_gamma_control_v1 *ctrl = server->gamma_control_mgr
		? wlr_gamma_control_manager_v1_get_control(server->gamma_control_mgr, output->wlr_output)
		: NULL;

	if (!ctrl && pct == 100) {
		return wlr_output_state_set_gamma_lut(state, 0, NULL, NULL, NULL);
	}

	uint16_t *r = malloc(sz * 3 * sizeof(uint16_t));
	if (!r) return false;
	uint16_t *g = r + sz;
	uint16_t *b = g + sz;

	if (ctrl && ctrl->table && ctrl->ramp_size == sz) {
		const uint16_t *cr = ctrl->table;
		const uint16_t *cg = ctrl->table + sz;
		const uint16_t *cb = ctrl->table + 2 * sz;
		for (size_t i = 0; i < sz; i++) {
			r[i] = (uint16_t)(((uint32_t)cr[i] * (uint32_t)pct + 50u) / 100u);
			g[i] = (uint16_t)(((uint32_t)cg[i] * (uint32_t)pct + 50u) / 100u);
			b[i] = (uint16_t)(((uint32_t)cb[i] * (uint32_t)pct + 50u) / 100u);
		}
	} else {
		uint32_t denom = (sz > 1) ? (uint32_t)(sz - 1) : 1u;
		for (size_t i = 0; i < sz; i++) {
			uint32_t base = ((uint32_t)i * 65535u) / denom;
			uint16_t val = (uint16_t)((base * (uint32_t)pct + 50u) / 100u);
			r[i] = val;
			g[i] = val;
			b[i] = val;
		}
	}

	bool ok = wlr_output_state_set_gamma_lut(state, sz, r, g, b);
	free(r);
	return ok;
}

static void handle_gamma_control_set_gamma(struct wl_listener *listener, void *data) {
	struct curve_server *server = wl_container_of(listener, server, gamma_control_set_gamma);
	const struct wlr_gamma_control_manager_v1_set_gamma_event *event = data;
	struct curve_output *co = find_curve_output(server, event ? event->output : NULL);
	if (co) {
		co->gamma_dirty = true;
		wlr_output_schedule_frame(co->wlr_output);
	}
}

static void update_desktop_layout(struct curve_server *server) {
	update_wallpaper(server);
	update_lock_and_gamma_overlays(server);
	arrange_workspace(server);
	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->wlr_output && out->wlr_output->enabled) {
			arrange_layer_surfaces(server, out->wlr_output);
		}
	}
}

static void damage_entire_output(struct curve_output *output) {
	struct curve_server *server = output->server;
	struct wlr_box box = {0};
	get_output_layout_box(server, output->wlr_output, &box);
	if (box.width <= 0 || box.height <= 0) return;

	/* Toggle a 0%-alpha scene rect covering the output so wlr_scene marks full damage */
	float zero_col[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	if (!output->wake_flash_rect) {
		output->wake_flash_rect = wlr_scene_rect_create(
			server->layer_gamma, box.width, box.height, zero_col);
	} else {
		wlr_scene_rect_set_size(output->wake_flash_rect, box.width, box.height);
	}
	wlr_scene_node_set_position(&output->wake_flash_rect->node, box.x, box.y);
	bool cur = output->wake_flash_rect->node.enabled;
	wlr_scene_node_set_enabled(&output->wake_flash_rect->node, !cur);
	wlr_scene_node_set_enabled(&output->wake_flash_rect->node, false);
}

static void reload_and_restore_cursor(struct curve_server *server) {
	if (!server || !server->cursor || !server->cursor_mgr) return;

	/* Drop any invalidated VRAM cursor BO / stale client cursor surface, reload
	 * scaled Xcursor theme frames, and re-apply left_ptr across all outputs. */
	wlr_cursor_unset_image(server->cursor);
	wlr_xcursor_manager_load(server->cursor_mgr, 1.0f);

	const char *no_hw = getenv("WLR_NO_HARDWARE_CURSORS");
	bool lock_sw = (no_hw && strcmp(no_hw, "1") == 0);

	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (!out->wlr_output) continue;
		if (lock_sw && !out->sw_cursor_locked) {
			wlr_output_lock_software_cursors(out->wlr_output, true);
			out->sw_cursor_locked = true;
		}
		float sc = out->wlr_output->scale > 0.0f ? out->wlr_output->scale : 1.0f;
		wlr_xcursor_manager_load(server->cursor_mgr, sc);
	}

	wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
	wlr_cursor_warp_closest(server->cursor, NULL, server->cursor->x, server->cursor->y);
	wlr_cursor_move(server->cursor, NULL, 0, 0);

	if (server->seat) {
		wlr_seat_pointer_clear_focus(server->seat);
	}
	process_cursor_motion(server, 0);
}

static void wake_all_outputs(struct curve_server *server, bool schedule_retries) {
	reload_and_restore_cursor(server);

	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		struct wlr_output *wo = out->wlr_output;
		if (!wo) continue;

		out->gamma_dirty = true;
		out->force_full_damage = true;
		damage_entire_output(out);

		struct wlr_output_state state;
		wlr_output_state_init(&state);
		state.allow_reconfiguration = true;
		wlr_output_state_set_enabled(&state, true);

		struct wlr_output_mode *mode = wo->current_mode
			? wo->current_mode : wlr_output_preferred_mode(wo);
		if (mode) {
			wlr_output_state_set_mode(&state, mode);
		} else if (wo->width > 0 && wo->height > 0) {
			wlr_output_state_set_custom_mode(&state, wo->width, wo->height, wo->refresh);
		}
		apply_output_gamma_state(server, out, &state);

		struct wlr_scene_output *scene_output =
			wlr_scene_get_scene_output(server->scene, wo);
		bool committed = false;
		if (scene_output && wlr_scene_output_build_state(scene_output, &state, NULL)) {
			pixman_region32_t full_dmg;
			pixman_region32_init_rect(&full_dmg, 0, 0,
				wo->width > 0 ? (unsigned int)wo->width : 1920u,
				wo->height > 0 ? (unsigned int)wo->height : 1080u);
			wlr_output_state_set_damage(&state, &full_dmg);
			pixman_region32_fini(&full_dmg);
			committed = wlr_output_commit_state(wo, &state);
			if (committed) {
				out->gamma_dirty = false;
				out->force_full_damage = false;
			}
		}
		wlr_output_state_finish(&state);

		if (!committed) {
			struct wlr_output_state dpms_st;
			wlr_output_state_init(&dpms_st);
			dpms_st.allow_reconfiguration = true;
			wlr_output_state_set_enabled(&dpms_st, true);
			if (mode) wlr_output_state_set_mode(&dpms_st, mode);
			(void)wlr_output_commit_state(wo, &dpms_st);
			wlr_output_state_finish(&dpms_st);
		}
		wlr_output_schedule_frame(wo);
	}

	update_wallpaper(server);
	update_status_bar(server);
	update_output_manager_config(server);
	restore_keyboard_focus(server, false);

	if (schedule_retries && server->wake_timer) {
		server->wake_pass = 0;
		wl_event_source_timer_update(server->wake_timer, 150);
	}
}

static int wake_timer_callback(void *data) {
	struct curve_server *server = data;
	server->wake_pass++;
	wake_all_outputs(server, false);
	if (server->wake_pass < 2) {
		wl_event_source_timer_update(server->wake_timer, 350);
	}
	return 0;
}

static void handle_session_active(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_server *server = wl_container_of(listener, server, session_active);
	if (server->session && server->session->active) {
		wlr_log(WLR_INFO, "DRM session active: forcing CRTC modeset, DPMS ON, gamma LUT, and full scene damage");
		wake_all_outputs(server, true);
	}
}

static void output_frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_output *output = wl_container_of(listener, output, frame);
	struct curve_server *server = output->server;
	struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(
		server->scene, output->wlr_output);
	if (!scene_output) return;

	if (output->gamma_dirty || output->force_full_damage) {
		if (output->force_full_damage) {
			damage_entire_output(output);
		}
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		if (wlr_scene_output_build_state(scene_output, &state, NULL)) {
			if (output->gamma_dirty) {
				apply_output_gamma_state(server, output, &state);
			}
			if (output->force_full_damage && output->wlr_output->width > 0 &&
					output->wlr_output->height > 0) {
				pixman_region32_t full_dmg;
				pixman_region32_init_rect(&full_dmg, 0, 0,
					(unsigned int)output->wlr_output->width,
					(unsigned int)output->wlr_output->height);
				wlr_output_state_set_damage(&state, &full_dmg);
				pixman_region32_fini(&full_dmg);
			}
			if (wlr_output_commit_state(output->wlr_output, &state)) {
				output->gamma_dirty = false;
				output->force_full_damage = false;
				wlr_output_state_finish(&state);
				goto send_done;
			}
		}
		wlr_output_state_finish(&state);
		output->gamma_dirty = false;
		output->force_full_damage = false;
	}

	wlr_scene_output_commit(scene_output, NULL);

send_done:;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
}

static void output_request_state(struct wl_listener *listener, void *data) {
	struct curve_output *output = wl_container_of(listener, output, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(output->wlr_output, event->state);
	output->gamma_dirty = true;
	update_desktop_layout(output->server);
	update_output_manager_config(output->server);
}

static void update_output_manager_config(struct curve_server *server) {
	if (!server->output_mgr) return;
	struct wlr_output_configuration_v1 *cfg = wlr_output_configuration_v1_create();
	if (!cfg) return;
	struct curve_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(cfg, out->wlr_output);
		if (!head) continue;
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
	if (ok) wlr_output_configuration_v1_send_succeeded(cfg);
	else wlr_output_configuration_v1_send_failed(cfg);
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
	if (!event || !event->output) return;
	bool turn_on = (event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, turn_on);
	if (turn_on) {
		struct curve_output *co = find_curve_output(server, event->output);
		if (co) {
			co->gamma_dirty = true;
			co->force_full_damage = true;
		}
	}
	if (!wlr_output_commit_state(event->output, &state)) {
		wlr_log(WLR_ERROR, "output power commit failed for %s", event->output->name);
	}
	wlr_output_state_finish(&state);
	if (turn_on) {
		wlr_output_schedule_frame(event->output);
	}
	update_output_manager_config(server);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct curve_output *output = wl_container_of(listener, output, destroy);
	struct curve_server *server = output->server;
	struct wlr_output *dead = output->wlr_output;

	if (!server->shutting_down) {
		if (output->bg_rect) wlr_scene_node_destroy(&output->bg_rect->node);
		if (output->bg_wallpaper) wlr_scene_node_destroy(&output->bg_wallpaper->node);
		if (output->bar_node) wlr_scene_node_destroy(&output->bar_node->node);
		if (output->lock_bg_rect) wlr_scene_node_destroy(&output->lock_bg_rect->node);
		if (output->gamma_dim_rect) wlr_scene_node_destroy(&output->gamma_dim_rect->node);
		if (output->wake_flash_rect) wlr_scene_node_destroy(&output->wake_flash_rect->node);
	}

	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->link);
	free(output);

	if (server->shutting_down) {
		return;
	}
	if (server->active_output == dead) {
		server->active_output = primary_output(server);
	}
	struct curve_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v->output == dead) {
			v->output = server->active_output;
		}
	}
	update_desktop_layout(server);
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
	bool lock_sw = (no_hw && strcmp(no_hw, "1") == 0);
	if (lock_sw) {
		wlr_output_lock_software_cursors(wlr_output, true);
	}

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode) wlr_output_state_set_mode(&state, mode);
	if (!wlr_output_commit_state(wlr_output, &state)) {
		wlr_log(WLR_ERROR, "failed to commit initial state for %s", wlr_output->name);
	}
	wlr_output_state_finish(&state);

	struct curve_output *output = calloc(1, sizeof(*output));
	if (!output) return;
	output->wlr_output = wlr_output;
	output->server = server;
	output->gamma_dirty = true;
	output->sw_cursor_locked = lock_sw;

	output->frame.notify = output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);
	output->request_state.notify = output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);
	output->destroy.notify = output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);

	bool first_output = wl_list_empty(&server->outputs);
	wl_list_insert(server->outputs.prev, &output->link);
	if (first_output || !server->active_output) {
		server->active_output = wlr_output;
	}

	struct wlr_output_layout_output *l_output =
		wlr_output_layout_add_auto(server->output_layout, wlr_output);
	struct wlr_scene_output *scene_output =
		wlr_scene_output_create(server->scene, wlr_output);
	wlr_scene_output_layout_add_output(server->scene_layout, l_output, scene_output);

	update_desktop_layout(server);
	update_output_manager_config(server);

	if (first_output) {
		struct wlr_box box = {0};
		get_output_layout_box(server, wlr_output, &box);
		wlr_cursor_warp_closest(server->cursor, NULL,
			box.x + box.width / 2.0, box.y + box.height / 2.0);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "left_ptr");
	}
}

/* ---------- POSIX Signals & Rootless yserver ---------- */

static int handle_term_signal(int sig, void *data) {
	(void)sig;
	struct curve_server *server = data;
	wl_display_terminate(server->wl_display);
	return 0;
}

static void sync_dbus_activation_env(void) {
	if (!getenv("DBUS_SESSION_BUS_ADDRESS")) {
		return;
	}
	if (access("/usr/bin/dbus-update-activation-environment", X_OK) == 0) {
		if (getenv("DISPLAY")) {
			spawn_command("dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE XCURSOR_THEME XCURSOR_SIZE");
		} else {
			spawn_command("dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE XCURSOR_THEME XCURSOR_SIZE");
		}
	}
}

static void launch_pending_startup(struct curve_server *server) {
	if (server->yserver_timer) {
		wl_event_source_remove(server->yserver_timer);
		server->yserver_timer = NULL;
	}
	sync_dbus_activation_env();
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
	if (pipe(pipefd) != 0) return false;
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

/* ---------- Async-Signal-Safe Fatal Crash Diagnostics ---------- */

static void crash_write_str(const char *s) {
	if (!s) return;
	size_t n = 0;
	while (s[n]) n++;
	if (n > 0) {
		ssize_t r = write(STDERR_FILENO, s, n);
		(void)r;
	}
}

static void crash_write_hex(uintptr_t v) {
	char buf[2 + sizeof(uintptr_t) * 2];
	buf[0] = '0';
	buf[1] = 'x';
	static const char hex[] = "0123456789abcdef";
	for (int i = (int)(sizeof(uintptr_t) * 2) - 1; i >= 0; i--) {
		buf[2 + i] = hex[v & 0xfu];
		v >>= 4;
	}
	ssize_t r = write(STDERR_FILENO, buf, sizeof(buf));
	(void)r;
}

static void crash_write_dec(long v) {
	char buf[32];
	int pos = 0;
	unsigned long uv;
	if (v < 0) {
		buf[pos++] = '-';
		uv = (unsigned long)(-(v + 1)) + 1u;
	} else {
		uv = (unsigned long)v;
	}
	char tmp[24];
	int tn = 0;
	do {
		tmp[tn++] = (char)('0' + (uv % 10u));
		uv /= 10u;
	} while (uv > 0 && tn < (int)sizeof(tmp));
	while (tn > 0) buf[pos++] = tmp[--tn];
	ssize_t r = write(STDERR_FILENO, buf, (size_t)pos);
	(void)r;
}

static void curvewm_crash_handler(int sig, siginfo_t *info, void *uctx) {
	crash_write_str("\n=== curvewm FATAL SIGNAL ");
	crash_write_dec(sig);
	crash_write_str(" pid=");
	crash_write_dec((long)getpid());
	if (info) {
		crash_write_str(" si_code=");
		crash_write_dec(info->si_code);
		crash_write_str(" si_addr=");
		crash_write_hex((uintptr_t)info->si_addr);
	}
#if defined(__x86_64__) && defined(__linux__) && defined(REG_RIP)
	if (uctx) {
		const ucontext_t *uc = (const ucontext_t *)uctx;
		crash_write_str(" rip=");
		crash_write_hex((uintptr_t)uc->uc_mcontext.gregs[REG_RIP]);
		crash_write_str(" rsp=");
		crash_write_hex((uintptr_t)uc->uc_mcontext.gregs[REG_RSP]);
		crash_write_str(" rbp=");
		crash_write_hex((uintptr_t)uc->uc_mcontext.gregs[REG_RBP]);
	}
#else
	(void)uctx;
#endif
	crash_write_str(" ===\n");
	raise(sig);
	_exit(128 + sig);
}

static void install_crash_handlers(void) {
	static const int sigs[] = { SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL };
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = curvewm_crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		sigaction(sigs[i], &sa, NULL);
	}
}

/* ---------- Entrypoint ---------- */

static void usage(const char *prog) {
	fprintf(stderr, "Usage: %s [-s startup-command] [-y | --yserver] [--no-bar] [-h]\n", prog);
}

int main(int argc, char *argv[]) {
	setvbuf(stderr, NULL, _IONBF, 0);
	install_crash_handlers();
	signal(SIGPIPE, SIG_IGN);
	wlr_log_init(WLR_INFO, NULL);

	const char *startup_cmd = NULL;
	bool enable_yserver = false;
	bool no_bar = false;
	enum { OPT_NO_BAR = 256 };
	static const struct option long_opts[] = {
		{ "startup", required_argument, NULL, 's' },
		{ "yserver", no_argument,       NULL, 'y' },
		{ "no-bar",  no_argument,       NULL, OPT_NO_BAR },
		{ "help",    no_argument,       NULL, 'h' },
		{ NULL,      0,                 NULL, 0   },
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "s:yh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's': startup_cmd = optarg; break;
		case 'y': enable_yserver = true; break;
		case OPT_NO_BAR: no_bar = true; break;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 1;
		}
	}
	if (optind < argc) {
		usage(argv[0]);
		return 1;
	}

	signal(SIGPIPE, SIG_IGN);
	setenv("XCURSOR_THEME", "Adwaita", 0);
	setenv("XCURSOR_SIZE", "24", 0);
	setenv("XDG_CURRENT_DESKTOP", "curvewm", 0);
	setenv("XDG_SESSION_TYPE", "wayland", 0);

	/* On NVIDIA KMS (nvidia_drm), hardware cursor planes lose VRAM BO state across
	 * S3 suspend/resume; default WLR_NO_HARDWARE_CURSORS=1 before backend init
	 * unless explicitly set to 0 by the user. */
	if (access("/sys/module/nvidia_drm", F_OK) == 0) {
		const char *no_hw_env = getenv("WLR_NO_HARDWARE_CURSORS");
		if (!no_hw_env || strcmp(no_hw_env, "0") != 0) {
			setenv("WLR_NO_HARDWARE_CURSORS", "1", 1);
		}
	}

	struct curve_server server = {0};
	server.current_ws = 1;
	server.ws_scroll = 1;
	server.layout_mode = CURVE_LAYOUT_MASTER_STACK;
	server.master_ratio = CURVE_MASTER_DEFAULT;
	server.scrim_pct = 0;
	server.brightness_pct = 100;
	server.theme = ui_load_initial_theme();
	server.no_bar = no_bar;
	server.ipc_fd = -1;
	server.yserver_fd = -1;
	ui_resolve_initial_wallpaper(server.wallpaper_path, sizeof(server.wallpaper_path));

	ui_fonts_init(&server.fonts);
	sys_telemetry_init(&server.telemetry);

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
	if (server.session) {
		server.session_active.notify = handle_session_active;
		wl_signal_add(&server.session->events.active, &server.session_active);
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
	wlr_data_control_manager_v1_create(server.wl_display);
	wlr_primary_selection_v1_device_manager_create(server.wl_display);
	wlr_viewporter_create(server.wl_display);
	wlr_single_pixel_buffer_manager_v1_create(server.wl_display);
	wlr_screencopy_manager_v1_create(server.wl_display);
	wlr_export_dmabuf_manager_v1_create(server.wl_display);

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
	server.gamma_control_mgr = wlr_gamma_control_manager_v1_create(server.wl_display);
	if (server.gamma_control_mgr) {
		server.gamma_control_set_gamma.notify = handle_gamma_control_set_gamma;
		wl_signal_add(&server.gamma_control_mgr->events.set_gamma,
			&server.gamma_control_set_gamma);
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
	server.layer_fullscreen  = wlr_scene_tree_create(&server.scene->tree);
	server.layer_xwayland_or = wlr_scene_tree_create(&server.scene->tree);
	server.layer_top         = wlr_scene_tree_create(&server.scene->tree);
	server.layer_overlay     = wlr_scene_tree_create(&server.scene->tree);
	server.layer_popups      = wlr_scene_tree_create(&server.scene->tree);
	server.layer_lock        = wlr_scene_tree_create(&server.scene->tree);
	server.layer_gamma       = wlr_scene_tree_create(&server.scene->tree);

	/* XDG shell + server-side decorations + layer shell + ext-session-lock-v1 */
	wl_list_init(&server.views);
	wl_list_init(&server.tile_order);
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

	server.session_lock_mgr = wlr_session_lock_manager_v1_create(server.wl_display);
	if (server.session_lock_mgr) {
		server.new_session_lock.notify = server_new_session_lock;
		wl_signal_add(&server.session_lock_mgr->events.new_lock,
			&server.new_session_lock);
	}

	/* Cursor & seat */
	server.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server.cursor, server.output_layout);
	{
		const char *xcur_theme = getenv("XCURSOR_THEME");
		const char *xcur_sz_s = getenv("XCURSOR_SIZE");
		int xcur_sz = (xcur_sz_s && *xcur_sz_s) ? atoi(xcur_sz_s) : 24;
		if (xcur_sz < 12 || xcur_sz > 128) xcur_sz = 24;
		server.cursor_mgr = wlr_xcursor_manager_create(
			(xcur_theme && *xcur_theme) ? xcur_theme : NULL, (uint32_t)xcur_sz);
	}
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

	server.virtual_kbd_mgr = wlr_virtual_keyboard_manager_v1_create(server.wl_display);
	if (server.virtual_kbd_mgr) {
		server.new_virtual_keyboard.notify = server_new_virtual_keyboard;
		wl_signal_add(&server.virtual_kbd_mgr->events.new_virtual_keyboard,
			&server.new_virtual_keyboard);
	}
	server.virtual_ptr_mgr = wlr_virtual_pointer_manager_v1_create(server.wl_display);
	if (server.virtual_ptr_mgr) {
		server.new_virtual_pointer.notify = server_new_virtual_pointer;
		wl_signal_add(&server.virtual_ptr_mgr->events.new_virtual_pointer,
			&server.new_virtual_pointer);
	}

	server.mpris_fd = -1;
	server.tray_fd = -1;
	notif_watch_init(&server.notif);
	if (notif_watch_fd(&server.notif) >= 0) {
		server.notif_fd_src = wl_event_loop_add_fd(
			server.event_loop, notif_watch_fd(&server.notif),
			WL_EVENT_READABLE, notif_fd_callback, &server);
	}
	server.mpris = mpris_create(on_mpris_change, &server);
	sync_mpris_fd(&server);
	struct app_tray_callbacks tray_cb = {
		.on_change = on_tray_change,
		.on_menu = on_tray_menu_open,
		.data = &server,
	};
	server.app_tray = app_tray_create(&tray_cb);
	sync_tray_fd(&server);

	/* Timers, IPC server, and POSIX signals */
	server.telemetry_timer = wl_event_loop_add_timer(
		server.event_loop, telemetry_timer_callback, &server);
	wl_event_source_timer_update(server.telemetry_timer, TELEMETRY_TIMER_MS);
	server.async_timer = wl_event_loop_add_timer(
		server.event_loop, async_drain_callback, &server);
	if (server.telemetry.helper_fd >= 0) {
		wl_event_source_timer_update(server.async_timer, ASYNC_DRAIN_MS);
	}
	server.wake_timer = wl_event_loop_add_timer(
		server.event_loop, wake_timer_callback, &server);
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
	ipc_server_init(&server);
	update_wallpaper(&server);
	update_status_bar(&server);

	/* Optional lazy XWayland */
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
		sync_dbus_activation_env();
		if (startup_cmd) {
			spawn_command(startup_cmd);
		}
	}

	wlr_log(WLR_INFO, "curvewm 0.2.9 running on WAYLAND_DISPLAY=%s (ipc=%s)",
		socket, server.ipc_sock_path);
	wl_display_run(server.wl_display);
	server.shutting_down = true;

	close_tray_menu(&server);
	if (server.xwayland) {
		wl_list_remove(&server.xwayland_ready.link);
		wl_list_remove(&server.xwayland_new_surface.link);
		wlr_xwayland_destroy(server.xwayland);
		server.xwayland = NULL;
	}
	teardown_xembed(&server);
	if (server.mpris_fd_src) wl_event_source_remove(server.mpris_fd_src);
	if (server.tray_fd_src) wl_event_source_remove(server.tray_fd_src);
	if (server.notif_fd_src) wl_event_source_remove(server.notif_fd_src);
	if (server.app_tray) app_tray_destroy(server.app_tray);
	if (server.mpris) mpris_destroy(server.mpris);
	notif_watch_fini(&server.notif);
	ipc_server_fini(&server);
	if (server.yserver_timer) wl_event_source_remove(server.yserver_timer);
	if (server.yserver_fd_src) wl_event_source_remove(server.yserver_fd_src);
	if (server.yserver_fd >= 0) close(server.yserver_fd);
	if (server.yserver_pid > 0) {
		kill(server.yserver_pid, SIGTERM);
		waitpid(server.yserver_pid, NULL, 0);
	}

	wl_display_destroy_clients(server.wl_display);
	if (server.telemetry_timer) wl_event_source_remove(server.telemetry_timer);
	if (server.async_timer) wl_event_source_remove(server.async_timer);
	if (server.wake_timer) wl_event_source_remove(server.wake_timer);
	if (server.sigint_src) wl_event_source_remove(server.sigint_src);
	if (server.sigterm_src) wl_event_source_remove(server.sigterm_src);
	if (server.session) wl_list_remove(&server.session_active.link);
	if (server.gamma_control_mgr) wl_list_remove(&server.gamma_control_set_gamma.link);
	if (server.session_lock_mgr) wl_list_remove(&server.new_session_lock.link);
	if (server.virtual_kbd_mgr) wl_list_remove(&server.new_virtual_keyboard.link);
	if (server.virtual_ptr_mgr) wl_list_remove(&server.new_virtual_pointer.link);
	if (server.output_power_mgr) wl_list_remove(&server.output_power_set_mode.link);
	if (server.output_mgr) {
		wl_list_remove(&server.output_mgr_apply.link);
		wl_list_remove(&server.output_mgr_test.link);
	}
	wl_list_remove(&server.new_xdg_toplevel.link);
	wl_list_remove(&server.new_xdg_popup.link);
	wl_list_remove(&server.new_xdg_decoration.link);
	wl_list_remove(&server.new_layer_surface.link);
	wl_list_remove(&server.request_cursor.link);
	wl_list_remove(&server.request_set_selection.link);
	wl_list_remove(&server.cursor_motion.link);
	wl_list_remove(&server.cursor_motion_absolute.link);
	wl_list_remove(&server.cursor_button.link);
	wl_list_remove(&server.cursor_axis.link);
	wl_list_remove(&server.cursor_frame.link);
	wl_list_remove(&server.new_input.link);
	wl_list_remove(&server.new_output.link);

	wlr_xcursor_manager_destroy(server.cursor_mgr);
	wlr_cursor_destroy(server.cursor);
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_backend_destroy(server.backend);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	wl_display_destroy(server.wl_display);

	sys_telemetry_fini(&server.telemetry);
	ui_wallpaper_cache_free();
	ui_fonts_fini(&server.fonts);
	return 0;
}
