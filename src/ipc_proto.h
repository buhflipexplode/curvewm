/* SPDX-License-Identifier: 0BSD */
/*
 * ipc_proto.h - Shared UNIX socket path and JSON formatting helpers for
 * curvewm, curvewm-x11, and curvewm-ctl.
 */
#ifndef CURVE_IPC_PROTO_H
#define CURVE_IPC_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

struct curve_status_snapshot {
	const char *backend; /* "wayland" or "x11" */
	int ws;              /* 1..10 */
	uint32_t ws_occupied;
	const char *layout;  /* "master-stack", "gapless", "floating" */
	const char *theme;   /* "dark", "light" */
	int scrim;           /* 0..100 */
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
	const char **apps_running;
	int apps_count;
};

static inline int curve_format_status_kv(char *buf, size_t cap,
		const struct curve_status_snapshot *st) {
	int off = snprintf(buf, cap,
		"backend=%s\n"
		"ws=%d\n"
		"ws_occupied=%u\n"
		"layout=%s\n"
		"theme=%s\n"
		"scrim=%d\n"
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
		"apps_running=",
		st->backend ? st->backend : "wayland",
		st->ws,
		(unsigned int)st->ws_occupied,
		st->layout ? st->layout : "master-stack",
		st->theme ? st->theme : "dark",
		st->scrim,
		st->bar_height,
		st->bar_visible,
		(unsigned long long)st->focused_id,
		(st->focused_app && st->focused_app[0]) ? st->focused_app : "Desktop",
		st->focused_title ? st->focused_title : "",
		st->focused_maximized ? 1 : 0,
		st->focused_fullscreen ? 1 : 0,
		st->focused_floating ? 1 : 0,
		st->focused_minimized ? 1 : 0,
		st->window_count);
	if (off < 0 || (size_t)off >= cap) return (int)cap - 1;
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
	curve_json_escape(esc_app, sizeof(esc_app),
		(st->focused_app && st->focused_app[0]) ? st->focused_app : "Desktop");
	curve_json_escape(esc_title, sizeof(esc_title),
		st->focused_title ? st->focused_title : "");

	int off = snprintf(buf, cap,
		"{\"backend\":\"%s\",\"ws\":%d,\"ws_occupied\":%u,\"layout\":\"%s\","
		"\"theme\":\"%s\",\"scrim\":%d,\"bar_height\":%d,\"bar_visible\":%d,"
		"\"focused_id\":%llu,\"focused_app\":\"%s\",\"focused_title\":\"%s\","
		"\"focused_maximized\":%d,\"focused_fullscreen\":%d,"
		"\"focused_floating\":%d,\"focused_minimized\":%d,"
		"\"window_count\":%d,\"apps_running\":[",
		st->backend ? st->backend : "wayland",
		st->ws,
		(unsigned int)st->ws_occupied,
		st->layout ? st->layout : "master-stack",
		st->theme ? st->theme : "dark",
		st->scrim,
		st->bar_height,
		st->bar_visible,
		(unsigned long long)st->focused_id,
		esc_app,
		esc_title,
		st->focused_maximized ? 1 : 0,
		st->focused_fullscreen ? 1 : 0,
		st->focused_floating ? 1 : 0,
		st->focused_minimized ? 1 : 0,
		st->window_count);
	if (off < 0 || (size_t)off >= cap) return (int)cap - 1;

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

#endif /* CURVE_IPC_PROTO_H */
