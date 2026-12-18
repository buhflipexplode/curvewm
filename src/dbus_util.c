/* SPDX-License-Identifier: 0BSD */
/*
 * dbus_util.c - Small, boring helpers around libdbus-1 (see dbus_util.h).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "dbus_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* libdbus forbids dispatching from inside a handler; track nesting here.
 * curvewm is single-threaded, so one counter for all connections is enough. */
static int g_pump_depth = 0;

void curve_dbus_strlcpy(char *dst, const char *src, size_t cap) {
	if (!dst || cap == 0) return;
	if (!src) src = "";
	size_t n = strlen(src);
	if (n >= cap) n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

DBusConnection *curve_dbus_open_session(void) {
	const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
	char fallback[320];

	if (!addr || !*addr) {
		const char *rt = getenv("XDG_RUNTIME_DIR");
		struct stat st;
		if (!rt || !*rt) return NULL;
		snprintf(fallback, sizeof(fallback), "%s/bus", rt);
		if (stat(fallback, &st) != 0 || !S_ISSOCK(st.st_mode)) return NULL;
		snprintf(fallback, sizeof(fallback), "unix:path=%s/bus", rt);
		addr = fallback;
	}

	DBusError err;
	dbus_error_init(&err);
	DBusConnection *conn = dbus_connection_open_private(addr, &err);
	if (!conn) {
		dbus_error_free(&err);
		return NULL;
	}
	/* Hello handshake: the only blocking round-trip we ever make. */
	if (!dbus_bus_register(conn, &err)) {
		dbus_error_free(&err);
		dbus_connection_close(conn);
		dbus_connection_unref(conn);
		return NULL;
	}
	dbus_connection_set_exit_on_disconnect(conn, FALSE);
	return conn;
}

void curve_dbus_close(DBusConnection *conn) {
	if (!conn) return;
	dbus_connection_close(conn);
	dbus_connection_unref(conn);
}

int curve_dbus_fd(DBusConnection *conn) {
	int fd = -1;
	if (!conn || !dbus_connection_get_unix_fd(conn, &fd)) return -1;
	return fd;
}

bool curve_dbus_pump(DBusConnection *conn) {
	if (!conn || !dbus_connection_get_is_connected(conn)) return false;
	if (g_pump_depth > 0) {
		/* Called from a handler: just push pending output out. */
		dbus_connection_flush(conn);
		return true;
	}
	g_pump_depth++;
	dbus_connection_read_write(conn, 0);
	while (dbus_connection_dispatch(conn) == DBUS_DISPATCH_DATA_REMAINS) {
	}
	g_pump_depth--;
	return dbus_connection_get_is_connected(conn) ? true : false;
}

bool curve_dbus_send(DBusConnection *conn, DBusMessage *msg) {
	if (!conn || !msg) return false;
	if (!dbus_connection_send(conn, msg, NULL)) return false;
	dbus_connection_flush(conn);
	return true;
}

struct async_ctx {
	curve_dbus_reply_fn on_reply;
	void *user_data;
	void (*free_data)(void *);
};

static void async_ctx_free(void *p) {
	struct async_ctx *ctx = p;
	if (!ctx) return;
	if (ctx->free_data && ctx->user_data) ctx->free_data(ctx->user_data);
	free(ctx);
}

static void async_notify(DBusPendingCall *pending, void *p) {
	struct async_ctx *ctx = p;
	DBusMessage *reply = dbus_pending_call_steal_reply(pending);
	if (ctx && ctx->on_reply) ctx->on_reply(reply, ctx->user_data);
	if (reply) dbus_message_unref(reply);
	dbus_pending_call_unref(pending);
}

bool curve_dbus_call_async(DBusConnection *conn, DBusMessage *msg,
		curve_dbus_reply_fn on_reply, void *user_data, void (*free_data)(void *)) {
	if (!conn || !msg) {
		if (free_data && user_data) free_data(user_data);
		return false;
	}
	struct async_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		if (free_data && user_data) free_data(user_data);
		return false;
	}
	ctx->on_reply = on_reply;
	ctx->user_data = user_data;
	ctx->free_data = free_data;

	DBusPendingCall *pending = NULL;
	if (!dbus_connection_send_with_reply(conn, msg, &pending, CURVE_DBUS_CALL_TIMEOUT_MS) ||
			!pending) {
		async_ctx_free(ctx);
		return false;
	}
	if (!dbus_pending_call_set_notify(pending, async_notify, ctx, async_ctx_free)) {
		dbus_pending_call_cancel(pending);
		dbus_pending_call_unref(pending);
		async_ctx_free(ctx);
		return false;
	}
	dbus_connection_flush(conn);
	return true;
}

void curve_dbus_add_match(DBusConnection *conn, const char *rule) {
	if (!conn || !rule) return;
	/* NULL error => libdbus does not wait for the reply. */
	dbus_bus_add_match(conn, rule, NULL);
}

bool curve_dbus_iter_string(DBusMessageIter *it, char *out, size_t cap) {
	int t = dbus_message_iter_get_arg_type(it);
	if (t != DBUS_TYPE_STRING && t != DBUS_TYPE_OBJECT_PATH && t != DBUS_TYPE_SIGNATURE) {
		return false;
	}
	const char *s = NULL;
	dbus_message_iter_get_basic(it, &s);
	curve_dbus_strlcpy(out, s, cap);
	return true;
}

bool curve_dbus_variant_string(DBusMessageIter *variant, char *out, size_t cap) {
	if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_VARIANT) return false;
	DBusMessageIter inner;
	dbus_message_iter_recurse(variant, &inner);
	if (curve_dbus_iter_string(&inner, out, cap)) return true;

	/* Array of strings (e.g. MPRIS xesam:artist "as"): join with ", " */
	if (dbus_message_iter_get_arg_type(&inner) == DBUS_TYPE_ARRAY &&
			dbus_message_iter_get_element_type(&inner) == DBUS_TYPE_STRING) {
		DBusMessageIter arr;
		size_t len = 0;
		if (cap > 0) out[0] = '\0';
		dbus_message_iter_recurse(&inner, &arr);
		while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
			const char *s = NULL;
			dbus_message_iter_get_basic(&arr, &s);
			if (s && *s && len + 1 < cap) {
				int n = snprintf(out + len, cap - len, "%s%s", len ? ", " : "", s);
				if (n > 0) {
					len += (size_t)n;
					if (len >= cap) len = cap - 1;
				}
			}
			dbus_message_iter_next(&arr);
		}
		return true;
	}
	return false;
}

bool curve_dbus_variant_bool(DBusMessageIter *variant, bool *out) {
	if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_VARIANT) return false;
	DBusMessageIter inner;
	dbus_message_iter_recurse(variant, &inner);
	if (dbus_message_iter_get_arg_type(&inner) != DBUS_TYPE_BOOLEAN) return false;
	dbus_bool_t b = FALSE;
	dbus_message_iter_get_basic(&inner, &b);
	*out = b ? true : false;
	return true;
}

bool curve_dbus_variant_int64(DBusMessageIter *variant, int64_t *out) {
	if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_VARIANT) return false;
	DBusMessageIter inner;
	dbus_message_iter_recurse(variant, &inner);
	switch (dbus_message_iter_get_arg_type(&inner)) {
	case DBUS_TYPE_BYTE: {
		uint8_t v; dbus_message_iter_get_basic(&inner, &v); *out = v; return true;
	}
	case DBUS_TYPE_INT16: {
		int16_t v; dbus_message_iter_get_basic(&inner, &v); *out = v; return true;
	}
	case DBUS_TYPE_UINT16: {
		uint16_t v; dbus_message_iter_get_basic(&inner, &v); *out = v; return true;
	}
	case DBUS_TYPE_INT32: {
		int32_t v; dbus_message_iter_get_basic(&inner, &v); *out = v; return true;
	}
	case DBUS_TYPE_UINT32: {
		uint32_t v; dbus_message_iter_get_basic(&inner, &v); *out = v; return true;
	}
	case DBUS_TYPE_INT64: {
		int64_t v; dbus_message_iter_get_basic(&inner, &v); *out = v; return true;
	}
	case DBUS_TYPE_UINT64: {
		uint64_t v; dbus_message_iter_get_basic(&inner, &v); *out = (int64_t)v; return true;
	}
	default:
		return false;
	}
}
