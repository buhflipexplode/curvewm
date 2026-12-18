/* SPDX-License-Identifier: 0BSD */
/*
 * ipc_proto.h - Shared UNIX socket path and KV/JSON formatting helpers for
 * curvewm, curvewm-x11, and curvewm-ctl.
 */
#ifndef CURVE_IPC_PROTO_H
#define CURVE_IPC_PROTO_H

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CURVE_MAX_OUTPUTS 16

static inline void curve_shell_socket_path(char *buf, size_t len) {
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	if (xdg && *xdg) {
		snprintf(buf, len, "%s/curve-shell.sock", xdg);
	} else {
		snprintf(buf, len, "/tmp/curve-shell-%u.sock", (unsigned)getuid());
	}
}

/* Non-blocking fire-and-forget IPC command to curve-shell daemon if running */
static inline void curve_shell_notify_cmd(const char *cmd) {
	if (!cmd || !*cmd) {
		return;
	}
	char path[256];
	curve_shell_socket_path(path, sizeof(path));
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) {
		return;
	}
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return;
	}
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	size_t plen = strlen(path);
	if (plen < sizeof(sa.sun_path)) {
		memcpy(sa.sun_path, path, plen + 1);
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
			(void)send(fd, cmd, strlen(cmd), MSG_NOSIGNAL | MSG_DONTWAIT);
		}
	}
	close(fd);
}

/* Bounded non-blocking UNIX socket send so a stalled IPC client can never block the WM. */
static inline bool curve_ipc_send_nonblock(int fd, const char *buf, size_t len, int timeout_ms) {
	if (fd < 0 || !buf || len == 0) return false;
	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	size_t off = 0;
	while (off < len) {
		ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			long elapsed = (now.tv_sec - start.tv_sec) * 1000L +
				(now.tv_nsec - start.tv_nsec) / 1000000L;
			int rem = timeout_ms - (int)elapsed;
			if (rem <= 0) return false;
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			int pr = poll(&pfd, 1, rem);
			if (pr <= 0) return false;
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
			continue;
		}
		return false;
	}
	return true;
}

/* Non-blocking fire-and-forget notification so any desktop/bar/window click collapses the dock */
static inline void curve_shell_notify_collapse_dock(void) {
	curve_shell_notify_cmd("collapse-dock\n");
}

/* Non-blocking fire-and-forget notification so workspace switch / WM keybind closes open popovers */
static inline void curve_shell_notify_hide(void) {
	curve_shell_notify_cmd("hide\n");
}

static inline void curve_ipc_socket_path(char *buf, size_t len, bool is_x11) {
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	const char *name = is_x11 ? "curvewm-x11.sock" : "curvewm.sock";
	if (xdg && *xdg) {
		snprintf(buf, len, "%s/%s", xdg, name);
	} else {
		snprintf(buf, len, "/tmp/%s-%lu.sock",
			is_x11 ? "curvewm-x11" : "curvewm",
			(unsigned long)getuid());
	}
}

/* Append JSON-escaped string (without surrounding quotes) into dst */
static inline size_t curve_json_escape(char *dst, size_t cap, const char *src) {
	if (!dst || cap == 0) return 0;
	size_t out = 0;
	if (!src) {
		dst[0] = '\0';
		return 0;
	}
	for (const unsigned char *p = (const unsigned char *)src; *p && out + 6 < cap; p++) {
		unsigned char c = *p;
		if (c == '"' || c == '\\') {
			dst[out++] = '\\';
			dst[out++] = (char)c;
		} else if (c == '\n') {
			dst[out++] = '\\';
			dst[out++] = 'n';
		} else if (c == '\r') {
			dst[out++] = '\\';
			dst[out++] = 'r';
		} else if (c == '\t') {
			dst[out++] = '\\';
			dst[out++] = 't';
		} else if (c < 0x20) {
			/* skip raw control bytes */
		} else {
			dst[out++] = (char)c;
		}
	}
	dst[out] = '\0';
	return out;
}

struct curve_output_info {
	char name[64];
	int x;
	int y;
	int w;
	int h;
	int focused;
};

struct curve_status_snapshot {
	const char *backend; /* "wayland" or "x11" */
	int ws;              /* 1..10 */
	uint32_t ws_occupied;
	const char *layout;  /* "master-stack", "gapless", "floating" */
	const char *theme;   /* "dark", "light" */
	int scrim;           /* 0..100 */
	int brightness;      /* 5..100 */
	const char *wallpaper;
	int bar_height;
	int bar_visible;
	uint64_t focused_id;
	const char *focused_app;
	const char *focused_title;
	int focused_maximized;
	int focused_fullscreen;
	int focused_floating;
	int focused_minimized;
	int window_count;
	const struct curve_output_info *outputs;
	int output_count;
	const char *active_output;
	int active_output_x;
	int active_output_y;
	int active_output_w;
	int active_output_h;
	const char **apps_running;
	int apps_count;
};

static inline int curve_format_status_kv(char *buf, size_t cap,
		const struct curve_status_snapshot *st) {
	int bright = st->brightness > 0 ? st->brightness : 100;
	const char *act_out = (st->active_output && st->active_output[0])
		? st->active_output : "default";
	int off = snprintf(buf, cap,
		"backend=%s\n"
		"ws=%d\n"
		"ws_occupied=%u\n"
		"layout=%s\n"
		"theme=%s\n"
		"scrim=%d\n"
		"brightness=%d\n"
		"wallpaper=%s\n"
		"bar_height=%d\n"
		"bar_visible=%d\n"
		"focused_id=%llu\n"
		"focused_app=%s\n"
		"focused_title=%s\n"
		"focused_maximized=%d\n"
		"focused_fullscreen=%d\n"
		"focused_floating=%d\n"
		"focused_minimized=%d\n"
		"window_count=%d\n"
		"output_count=%d\n"
		"active_output=%s\n"
		"active_output_geom=%d,%d,%d,%d\n"
		"outputs=",
		st->backend ? st->backend : "wayland",
		st->ws,
		(unsigned int)st->ws_occupied,
		st->layout ? st->layout : "master-stack",
		st->theme ? st->theme : "dark",
		st->scrim,
		bright,
		st->wallpaper ? st->wallpaper : "",
		st->bar_height,
		st->bar_visible,
		(unsigned long long)st->focused_id,
		(st->focused_app && st->focused_app[0]) ? st->focused_app : "Desktop",
		st->focused_title ? st->focused_title : "",
		st->focused_maximized ? 1 : 0,
		st->focused_fullscreen ? 1 : 0,
		st->focused_floating ? 1 : 0,
		st->focused_minimized ? 1 : 0,
		st->window_count,
		st->output_count,
		act_out,
		st->active_output_x,
		st->active_output_y,
		st->active_output_w,
		st->active_output_h);
	if (off < 0 || (size_t)off >= cap) return (int)cap - 1;

	if (st->outputs && st->output_count > 0) {
		for (int i = 0; i < st->output_count; i++) {
			const struct curve_output_info *oi = &st->outputs[i];
			int n = snprintf(buf + off, cap - (size_t)off, "%s%s:%d,%d,%d,%d:%d",
				i > 0 ? ";" : "",
				oi->name[0] ? oi->name : "output",
				oi->x, oi->y, oi->w, oi->h, oi->focused ? 1 : 0);
			if (n < 0 || (size_t)(off + n) >= cap) break;
			off += n;
		}
	}

	int na = snprintf(buf + off, cap - (size_t)off, "\napps_running=");
	if (na > 0 && (size_t)(off + na) < cap) off += na;

	for (int i = 0; i < st->apps_count; i++) {
		int n = snprintf(buf + off, cap - (size_t)off, "%s%s",
			i > 0 ? "," : "", st->apps_running[i]);
		if (n < 0 || (size_t)(off + n) >= cap) break;
		off += n;
	}
	int n = snprintf(buf + off, cap - (size_t)off, "\nEND\n");
	if (n > 0 && (size_t)(off + n) < cap) off += n;
	return off;
}

static inline int curve_format_status_json(char *buf, size_t cap,
		const struct curve_status_snapshot *st) {
	char esc_app[256];
	char esc_title[512];
	char esc_wp[1024];
	char esc_aout[128];
	int bright = st->brightness > 0 ? st->brightness : 100;

	curve_json_escape(esc_app, sizeof(esc_app),
		(st->focused_app && st->focused_app[0]) ? st->focused_app : "Desktop");
	curve_json_escape(esc_title, sizeof(esc_title),
		st->focused_title ? st->focused_title : "");
	curve_json_escape(esc_wp, sizeof(esc_wp),
		st->wallpaper ? st->wallpaper : "");
	curve_json_escape(esc_aout, sizeof(esc_aout),
		(st->active_output && st->active_output[0]) ? st->active_output : "default");

	int off = snprintf(buf, cap,
		"{\"backend\":\"%s\",\"ws\":%d,\"ws_occupied\":%u,\"layout\":\"%s\","
		"\"theme\":\"%s\",\"scrim\":%d,\"brightness\":%d,\"wallpaper\":\"%s\","
		"\"bar_height\":%d,\"bar_visible\":%d,"
		"\"focused_id\":%llu,\"focused_app\":\"%s\",\"focused_title\":\"%s\","
		"\"focused_maximized\":%d,\"focused_fullscreen\":%d,"
		"\"focused_floating\":%d,\"focused_minimized\":%d,"
		"\"window_count\":%d,\"output_count\":%d,\"active_output\":\"%s\","
		"\"active_output_x\":%d,\"active_output_y\":%d,"
		"\"active_output_w\":%d,\"active_output_h\":%d,\"outputs\":[",
		st->backend ? st->backend : "wayland",
		st->ws,
		(unsigned int)st->ws_occupied,
		st->layout ? st->layout : "master-stack",
		st->theme ? st->theme : "dark",
		st->scrim,
		bright,
		esc_wp,
		st->bar_height,
		st->bar_visible,
		(unsigned long long)st->focused_id,
		esc_app,
		esc_title,
		st->focused_maximized ? 1 : 0,
		st->focused_fullscreen ? 1 : 0,
		st->focused_floating ? 1 : 0,
		st->focused_minimized ? 1 : 0,
		st->window_count,
		st->output_count,
		esc_aout,
		st->active_output_x,
		st->active_output_y,
		st->active_output_w,
		st->active_output_h);
	if (off < 0 || (size_t)off >= cap) return (int)cap - 1;

	if (st->outputs && st->output_count > 0) {
		for (int i = 0; i < st->output_count; i++) {
			const struct curve_output_info *oi = &st->outputs[i];
			char esc_oname[128];
			curve_json_escape(esc_oname, sizeof(esc_oname),
				oi->name[0] ? oi->name : "output");
			int n = snprintf(buf + off, cap - (size_t)off,
				"%s{\"name\":\"%s\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"focused\":%d}",
				i > 0 ? "," : "", esc_oname,
				oi->x, oi->y, oi->w, oi->h, oi->focused ? 1 : 0);
			if (n < 0 || (size_t)(off + n) >= cap) break;
			off += n;
		}
	}

	int na = snprintf(buf + off, cap - (size_t)off, "],\"apps_running\":[");
	if (na > 0 && (size_t)(off + na) < cap) off += na;

	for (int i = 0; i < st->apps_count; i++) {
		char esc_item[256];
		curve_json_escape(esc_item, sizeof(esc_item), st->apps_running[i]);
		int n = snprintf(buf + off, cap - (size_t)off, "%s\"%s\"",
			i > 0 ? "," : "", esc_item);
		if (n < 0 || (size_t)(off + n) >= cap) break;
		off += n;
	}
	int n = snprintf(buf + off, cap - (size_t)off, "]}\n");
	if (n > 0 && (size_t)(off + n) < cap) off += n;
	return off;
}

struct curve_window_info {
	uint64_t id;
	int ws;
	int focused;
	int minimized;
	int maximized;
	int fullscreen;
	int floating;
	int x;
	int y;
	int w;
	int h;
	const char *app_id;
	const char *title;
};

static inline void curve_sanitize_ipc_field(char *dst, size_t cap,
		const char *src, bool replace_spaces) {
	if (!dst || cap == 0) return;
	size_t w = 0;
	if (src) {
		for (const unsigned char *p = (const unsigned char *)src;
				*p && w + 1 < cap; p++) {
			unsigned char c = *p;
			if (c == '\r' || c == '\n' || c == '\t' || c < 0x20) {
				dst[w++] = replace_spaces ? '_' : ' ';
			} else if (replace_spaces && c == ' ') {
				dst[w++] = '_';
			} else {
				dst[w++] = (char)c;
			}
		}
	}
	dst[w] = '\0';
}

static inline int curve_format_window_line(char *buf, size_t cap,
		const struct curve_window_info *wi) {
	if (!buf || cap == 0 || !wi) return 0;
	char app[128];
	char title[256];
	curve_sanitize_ipc_field(app, sizeof(app),
		(wi->app_id && wi->app_id[0]) ? wi->app_id : "window", true);
	curve_sanitize_ipc_field(title, sizeof(title),
		wi->title ? wi->title : "", false);
	int n = snprintf(buf, cap,
		"id=%llu ws=%d focused=%d minimized=%d maximized=%d fullscreen=%d "
		"floating=%d x=%d y=%d w=%d h=%d app=%s title=%s\n",
		(unsigned long long)wi->id,
		wi->ws,
		wi->focused ? 1 : 0,
		wi->minimized ? 1 : 0,
		wi->maximized ? 1 : 0,
		wi->fullscreen ? 1 : 0,
		wi->floating ? 1 : 0,
		wi->x, wi->y, wi->w, wi->h,
		app, title);
	if (n < 0) return 0;
	if ((size_t)n >= cap) return (int)cap - 1;
	return n;
}

#endif /* CURVE_IPC_PROTO_H */
