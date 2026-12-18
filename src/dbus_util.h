/* SPDX-License-Identifier: 0BSD */
/*
 * dbus_util.h - Small, boring helpers around libdbus-1 shared by the MPRIS
 * (mpris_dbus.c) and status-notifier tray (app_tray.c) modules.
 *
 * Event-loop model used everywhere in curvewm:
 *   - Each module owns one *private* session-bus connection.
 *   - The compositor polls the connection's unix fd for POLLIN and then calls
 *     curve_dbus_pump(), which reads whatever is available without blocking
 *     and dispatches every queued message to the module's filter function.
 *   - Method calls are always asynchronous (dbus_connection_send_with_reply +
 *     dbus_pending_call_set_notify); the reply callback fires from inside
 *     curve_dbus_pump(). Nothing here ever blocks the compositor except the
 *     one-time Hello handshake when connecting.
 */
#ifndef CURVE_DBUS_UTIL_H
#define CURVE_DBUS_UTIL_H

#include <dbus/dbus.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Timeout for asynchronous method calls (ms). */
#define CURVE_DBUS_CALL_TIMEOUT_MS 3000

/*
 * Open a private connection to the session bus.
 * Uses $DBUS_SESSION_BUS_ADDRESS, falling back to unix:path=$XDG_RUNTIME_DIR/bus.
 * Returns NULL (quietly) when no session bus is reachable; callers simply
 * retry later from their periodic tick.
 */
DBusConnection *curve_dbus_open_session(void);

/* Close and unref a connection returned by curve_dbus_open_session(). */
void curve_dbus_close(DBusConnection *conn);

/* Unix fd to poll for POLLIN, or -1. */
int curve_dbus_fd(DBusConnection *conn);

/*
 * Non-blocking: write queued output, read available input and dispatch all
 * complete messages. Safe to call at any time; a nested call made from inside
 * a message handler only flushes output (libdbus forbids recursive dispatch).
 * Returns false if the connection has been lost.
 */
bool curve_dbus_pump(DBusConnection *conn);

/* Send a message and flush it to the socket. Does not take ownership of msg. */
bool curve_dbus_send(DBusConnection *conn, DBusMessage *msg);

/*
 * Send a method call asynchronously; on_reply(reply, user_data) is invoked
 * from curve_dbus_pump() with the reply (METHOD_RETURN or ERROR message) or
 * with NULL if the connection died. free_data (may be NULL) releases
 * user_data afterwards. Does not take ownership of msg.
 */
typedef void (*curve_dbus_reply_fn)(DBusMessage *reply, void *user_data);
bool curve_dbus_call_async(DBusConnection *conn, DBusMessage *msg,
	curve_dbus_reply_fn on_reply, void *user_data, void (*free_data)(void *));

/* Fire-and-forget AddMatch (does not wait for the bus to answer). */
void curve_dbus_add_match(DBusConnection *conn, const char *rule);

/* ---- Message-iterator helpers (all return false on type mismatch) ---- */

/* Read a string-like basic value (s, o or g) and copy it into out. */
bool curve_dbus_iter_string(DBusMessageIter *it, char *out, size_t cap);

/* Read a variant holding a string-like value, or an array of strings
 * (joined with ", "), into out. */
bool curve_dbus_variant_string(DBusMessageIter *variant, char *out, size_t cap);

/* Read a variant holding a boolean. */
bool curve_dbus_variant_bool(DBusMessageIter *variant, bool *out);

/* Read a variant holding any integer type (y, n, q, i, u, x, t). */
bool curve_dbus_variant_int64(DBusMessageIter *variant, int64_t *out);

/* Copy a C string safely (always NUL-terminates). */
void curve_dbus_strlcpy(char *dst, const char *src, size_t cap);

#endif /* CURVE_DBUS_UTIL_H */
