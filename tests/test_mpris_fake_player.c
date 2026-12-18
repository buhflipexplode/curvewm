/* SPDX-License-Identifier: 0BSD */
/*
 * test_mpris_fake_player.c - Minimal libdbus-1 MPRIS2 player for tests.
 *
 * Usage:
 *   test_mpris_fake_player <suffix> <status> <artist> <title> [as|s|multi]
 *
 * Prints "READY <bus_name>" once registered, "CALL <Method>" when PlayPause,
 * Next or Previous is received, and "GETALL" when Properties.GetAll is served.
 * SIGUSR1 switches title to "After Invalidate" / status to "Playing" and emits
 * PropertiesChanged with empty changed dict + invalidated ["PlaybackStatus", "Metadata"].
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <dbus/dbus.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MPRIS_PATH         "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define PROPS_IFACE        "org.freedesktop.DBus.Properties"

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_invalidate = 0;

static void on_term(int sig) {
	(void)sig;
	g_stop = 1;
}

static void on_usr1(int sig) {
	(void)sig;
	g_invalidate = 1;
}

struct state {
	char bus_name[128];
	char status[32];
	char artist[96];
	char title[128];
	int artist_mode; /* 0 = as (1), 1 = s, 2 = as (2: artist + "Co-Artist") */
};

static void append_dict_str(DBusMessageIter *dict, const char *key, const char *val) {
	DBusMessageIter entry, var;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
	dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &val);
	dbus_message_iter_close_container(&entry, &var);
	dbus_message_iter_close_container(dict, &entry);
}

static void append_metadata(DBusMessageIter *props, const struct state *st) {
	DBusMessageIter entry, var, meta;
	const char *mkey = "Metadata";

	dbus_message_iter_open_container(props, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
	dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &mkey);
	dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "a{sv}", &var);
	dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "{sv}", &meta);

	append_dict_str(&meta, "xesam:title", st->title);

	if (st->artist_mode == 1) {
		append_dict_str(&meta, "xesam:artist", st->artist);
	} else {
		DBusMessageIter ae, av, arr;
		const char *akey = "xesam:artist";
		const char *a1 = st->artist;
		const char *a2 = "Co-Artist";
		dbus_message_iter_open_container(&meta, DBUS_TYPE_DICT_ENTRY, NULL, &ae);
		dbus_message_iter_append_basic(&ae, DBUS_TYPE_STRING, &akey);
		dbus_message_iter_open_container(&ae, DBUS_TYPE_VARIANT, "as", &av);
		dbus_message_iter_open_container(&av, DBUS_TYPE_ARRAY, "s", &arr);
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &a1);
		if (st->artist_mode == 2) {
			dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &a2);
		}
		dbus_message_iter_close_container(&av, &arr);
		dbus_message_iter_close_container(&ae, &av);
		dbus_message_iter_close_container(&meta, &ae);
	}

	dbus_message_iter_close_container(&var, &meta);
	dbus_message_iter_close_container(&entry, &var);
	dbus_message_iter_close_container(props, &entry);
}

static void emit_status_changed(DBusConnection *conn, const struct state *st) {
	DBusMessage *sig = dbus_message_new_signal(MPRIS_PATH, PROPS_IFACE, "PropertiesChanged");
	if (!sig) return;
	DBusMessageIter it, changed, inv;
	const char *iface = MPRIS_PLAYER_IFACE;
	dbus_message_iter_init_append(sig, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &iface);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &changed);
	append_dict_str(&changed, "PlaybackStatus", st->status);
	dbus_message_iter_close_container(&it, &changed);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &inv);
	dbus_message_iter_close_container(&it, &inv);
	dbus_connection_send(conn, sig, NULL);
	dbus_connection_flush(conn);
	dbus_message_unref(sig);
}

static void emit_invalidated(DBusConnection *conn) {
	DBusMessage *sig = dbus_message_new_signal(MPRIS_PATH, PROPS_IFACE, "PropertiesChanged");
	if (!sig) return;
	DBusMessageIter it, changed, inv;
	const char *iface = MPRIS_PLAYER_IFACE;
	const char *p1 = "PlaybackStatus";
	const char *p2 = "Metadata";
	dbus_message_iter_init_append(sig, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &iface);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &changed);
	dbus_message_iter_close_container(&it, &changed);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &inv);
	dbus_message_iter_append_basic(&inv, DBUS_TYPE_STRING, &p1);
	dbus_message_iter_append_basic(&inv, DBUS_TYPE_STRING, &p2);
	dbus_message_iter_close_container(&it, &inv);
	dbus_connection_send(conn, sig, NULL);
	dbus_connection_flush(conn);
	dbus_message_unref(sig);
}

static DBusHandlerResult on_message(DBusConnection *conn, DBusMessage *msg, void *data) {
	struct state *st = data;
	if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) {
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}
	if (!dbus_message_has_path(msg, MPRIS_PATH)) {
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	if (dbus_message_is_method_call(msg, PROPS_IFACE, "GetAll")) {
		printf("GETALL\n");
		fflush(stdout);
		DBusMessage *rep = dbus_message_new_method_return(msg);
		if (rep) {
			DBusMessageIter it, dict;
			dbus_message_iter_init_append(rep, &it);
			dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
			append_dict_str(&dict, "PlaybackStatus", st->status);
			append_metadata(&dict, st);
			dbus_message_iter_close_container(&it, &dict);
			dbus_connection_send(conn, rep, NULL);
			dbus_connection_flush(conn);
			dbus_message_unref(rep);
		}
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	if (dbus_message_has_interface(msg, MPRIS_PLAYER_IFACE)) {
		const char *member = dbus_message_get_member(msg);
		if (member && (strcmp(member, "PlayPause") == 0 ||
				strcmp(member, "Next") == 0 ||
				strcmp(member, "Previous") == 0)) {
			printf("CALL %s\n", member);
			fflush(stdout);
			if (!dbus_message_get_no_reply(msg)) {
				DBusMessage *rep = dbus_message_new_method_return(msg);
				if (rep) {
					dbus_connection_send(conn, rep, NULL);
					dbus_message_unref(rep);
				}
			}
			if (strcmp(member, "PlayPause") == 0) {
				if (strcmp(st->status, "Playing") == 0) {
					snprintf(st->status, sizeof(st->status), "Paused");
				} else {
					snprintf(st->status, sizeof(st->status), "Playing");
				}
				emit_status_changed(conn, st);
			}
			dbus_connection_flush(conn);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

int main(int argc, char **argv) {
	if (argc < 5) {
		fprintf(stderr, "Usage: %s <suffix> <status> <artist> <title> [as|s|multi]\n", argv[0]);
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	struct state st;
	memset(&st, 0, sizeof(st));
	snprintf(st.bus_name, sizeof(st.bus_name), "org.mpris.MediaPlayer2.%s", argv[1]);
	snprintf(st.status, sizeof(st.status), "%s", argv[2]);
	snprintf(st.artist, sizeof(st.artist), "%s", argv[3]);
	snprintf(st.title, sizeof(st.title), "%s", argv[4]);
	if (argc >= 6) {
		if (strcmp(argv[5], "s") == 0) st.artist_mode = 1;
		else if (strcmp(argv[5], "multi") == 0) st.artist_mode = 2;
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_term;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sa.sa_handler = on_usr1;
	sigaction(SIGUSR1, &sa, NULL);

	const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
	if (!addr || !*addr) {
		fprintf(stderr, "DBUS_SESSION_BUS_ADDRESS not set\n");
		return 1;
	}

	DBusError err;
	dbus_error_init(&err);
	DBusConnection *conn = dbus_connection_open_private(addr, &err);
	if (!conn || !dbus_bus_register(conn, &err)) {
		fprintf(stderr, "bus connect failed: %s\n", err.message ? err.message : "unknown");
		dbus_error_free(&err);
		if (conn) {
			dbus_connection_close(conn);
			dbus_connection_unref(conn);
		}
		return 1;
	}
	dbus_connection_set_exit_on_disconnect(conn, FALSE);
	dbus_connection_add_filter(conn, on_message, &st, NULL);

	int rc = dbus_bus_request_name(conn, st.bus_name, 0, &err);
	if (rc < 0) {
		fprintf(stderr, "request_name failed: %s\n", err.message ? err.message : "unknown");
		dbus_error_free(&err);
		dbus_connection_close(conn);
		dbus_connection_unref(conn);
		return 1;
	}

	printf("READY %s\n", st.bus_name);
	fflush(stdout);

	int fd = -1;
	dbus_connection_get_unix_fd(conn, &fd);

	while (!g_stop && dbus_connection_get_is_connected(conn)) {
		if (g_invalidate) {
			g_invalidate = 0;
			snprintf(st.status, sizeof(st.status), "Playing");
			snprintf(st.title, sizeof(st.title), "After Invalidate");
			emit_invalidated(conn);
		}
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		poll(&pfd, 1, 100);
		dbus_connection_read_write(conn, 0);
		while (dbus_connection_dispatch(conn) == DBUS_DISPATCH_DATA_REMAINS) {
		}
	}

	dbus_connection_close(conn);
	dbus_connection_unref(conn);
	return 0;
}
