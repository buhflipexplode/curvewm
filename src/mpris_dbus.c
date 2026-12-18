/* SPDX-License-Identifier: 0BSD */
/*
 * mpris_dbus.c - Native MPRIS2 "now playing" tracker (see mpris_dbus.h).
 *
 * Everything is asynchronous; replies and signals are handled from inside
 * curve_dbus_pump():
 *
 *   connect_bus()
 *     -> AddMatch NameOwnerChanged (org.mpris.MediaPlayer2.*)
 *     -> AddMatch PropertiesChanged (/org/mpris/MediaPlayer2)
 *     -> ListNames                          -> on_list_names()
 *          for every org.mpris.MediaPlayer2.* name:
 *            GetNameOwner(name)             -> on_name_owner()  (":1.42")
 *            Properties.GetAll(Player)      -> on_get_all()     (status, metadata)
 *
 *   message_filter() handles the two signals:
 *     NameOwnerChanged  -> add, remove or re-query a player
 *     PropertiesChanged -> update the player(s) owned by the signal's sender
 *                          (signals carry the unique name, e.g. ":1.42",
 *                          never the well-known org.mpris.MediaPlayer2.foo)
 *
 * After every pump we recompute mpris_get_now_playing() and call on_change
 * if the result differs from the last one we reported.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpris_dbus.h"
#include "dbus_util.h"

#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MPRIS_PREFIX       "org.mpris.MediaPlayer2."
#define MPRIS_PATH         "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define PROPS_IFACE        "org.freedesktop.DBus.Properties"
#define BUS_NAME           "org.freedesktop.DBus"
#define BUS_PATH           "/org/freedesktop/DBus"

#define MATCH_NAME_OWNER \
	"type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus'," \
	"member='NameOwnerChanged',arg0namespace='org.mpris.MediaPlayer2'"
#define MATCH_PROPS_CHANGED \
	"type='signal',interface='org.freedesktop.DBus.Properties'," \
	"member='PropertiesChanged',path='/org/mpris/MediaPlayer2'"

#define MAX_PLAYERS    16
#define RECONNECT_SECS 5

struct player {
	char bus_name[128];          /* well-known name, org.mpris.MediaPlayer2.foo */
	char owner[64];              /* unique name, ":1.42" ("" until known) */
	enum mpris_status status;
	char artist[96];
	char title[128];
	unsigned long playing_since; /* m->clock when it last became Playing */
	unsigned long paused_since;  /* m->clock when it last became Paused */
};

struct mpris {
	void (*on_change)(void *data);
	void *data;

	DBusConnection *conn;        /* NULL while disconnected */
	unsigned generation;         /* bumped on every (re)connect/drop */
	long long last_connect_ms;   /* CLOCK_MONOTONIC ms */

	bool list_names_done;        /* ListNames reply has arrived */
	int pending_calls;           /* replies still outstanding (mpris_wait_ready) */

	struct player players[MAX_PLAYERS]; /* players[0..player_count-1] */
	int player_count;

	unsigned long clock;         /* event counter used for "most recent" */
	struct mpris_now_playing reported; /* last value on_change was called for */
};

/* Context passed to every async reply handler. A reply whose generation
 * differs from m->generation belongs to an old connection and is ignored. */
struct call_ctx {
	struct mpris *m;
	unsigned generation;
	char bus_name[128];
};

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static long long monotonic_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool is_mpris_name(const char *name) {
	size_t n = strlen(MPRIS_PREFIX);
	return name && strncmp(name, MPRIS_PREFIX, n) == 0 && name[n] != '\0';
}

static enum mpris_status parse_status(const char *s) {
	if (strcmp(s, "Playing") == 0) return MPRIS_STATUS_PLAYING;
	if (strcmp(s, "Paused") == 0) return MPRIS_STATUS_PAUSED;
	return MPRIS_STATUS_STOPPED;
}

static struct player *find_player(struct mpris *m, const char *bus_name) {
	for (int i = 0; i < m->player_count; i++) {
		if (strcmp(m->players[i].bus_name, bus_name) == 0) return &m->players[i];
	}
	return NULL;
}

/* Returns the new player, or NULL when the table is full. */
static struct player *add_player(struct mpris *m, const char *bus_name) {
	if (m->player_count >= MAX_PLAYERS) return NULL;
	struct player *p = &m->players[m->player_count++];
	memset(p, 0, sizeof(*p));
	curve_dbus_strlcpy(p->bus_name, bus_name, sizeof(p->bus_name));
	p->status = MPRIS_STATUS_STOPPED;
	return p;
}

static void remove_player(struct mpris *m, const char *bus_name) {
	struct player *p = find_player(m, bus_name);
	if (!p) return;
	int idx = (int)(p - m->players);
	int tail = m->player_count - idx - 1;
	memmove(&m->players[idx], &m->players[idx + 1], (size_t)tail * sizeof(*p));
	m->player_count--;
}

static void set_status(struct mpris *m, struct player *p, enum mpris_status st) {
	if (p->status == st) return;
	p->status = st;
	if (st == MPRIS_STATUS_PLAYING) p->playing_since = ++m->clock;
	if (st == MPRIS_STATUS_PAUSED) p->paused_since = ++m->clock;
}

/* The most recent player that is currently in status st (PLAYING or PAUSED). */
static const struct player *most_recent(const struct mpris *m, enum mpris_status st) {
	const struct player *best = NULL;
	unsigned long best_since = 0;
	for (int i = 0; i < m->player_count; i++) {
		const struct player *p = &m->players[i];
		if (p->status != st) continue;
		unsigned long since = st == MPRIS_STATUS_PLAYING ? p->playing_since : p->paused_since;
		if (!best || since > best_since) {
			best = p;
			best_since = since;
		}
	}
	return best;
}

/* Control target: most recently Playing, else most recently Paused, else any. */
static const struct player *control_target(const struct mpris *m) {
	const struct player *p = most_recent(m, MPRIS_STATUS_PLAYING);
	if (!p) p = most_recent(m, MPRIS_STATUS_PAUSED);
	if (!p && m->player_count > 0) p = &m->players[0];
	return p;
}

static void fill_view(const struct player *p, struct mpris_now_playing *out) {
	memset(out, 0, sizeof(*out));
	out->visible = p->status == MPRIS_STATUS_PLAYING;
	out->status = p->status;
	curve_dbus_strlcpy(out->bus_name, p->bus_name, sizeof(out->bus_name));
	curve_dbus_strlcpy(out->artist, p->artist, sizeof(out->artist));
	curve_dbus_strlcpy(out->title, p->title, sizeof(out->title));
}

/* ------------------------------------------------------------------ */
/* Parsing properties                                                  */
/* ------------------------------------------------------------------ */

/* variant -> a{sv} metadata. Only xesam:title and xesam:artist are used. */
static void parse_metadata(struct player *p, DBusMessageIter *variant) {
	DBusMessageIter dict, entry, value;

	if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_VARIANT) return;
	dbus_message_iter_recurse(variant, &dict);
	if (dbus_message_iter_get_arg_type(&dict) != DBUS_TYPE_ARRAY) return;

	/* A new Metadata value replaces the old one completely. */
	p->artist[0] = '\0';
	p->title[0] = '\0';

	dbus_message_iter_recurse(&dict, &entry);
	while (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_DICT_ENTRY) {
		DBusMessageIter kv;
		char key[64];
		dbus_message_iter_recurse(&entry, &kv);
		if (curve_dbus_iter_string(&kv, key, sizeof(key)) && dbus_message_iter_next(&kv)) {
			value = kv;
			/* curve_dbus_variant_string accepts "s" and "as" (joined). */
			if (strcmp(key, "xesam:title") == 0 &&
					!curve_dbus_variant_string(&value, p->title, sizeof(p->title))) {
				p->title[0] = '\0';
			} else if (strcmp(key, "xesam:artist") == 0 &&
					!curve_dbus_variant_string(&value, p->artist, sizeof(p->artist))) {
				p->artist[0] = '\0';
			}
		}
		dbus_message_iter_next(&entry);
	}
}

/* a{sv} of org.mpris.MediaPlayer2.Player properties (from GetAll or
 * PropertiesChanged). Keys we do not care about are skipped; keys that are
 * missing keep their old value. */
static void parse_player_props(struct mpris *m, struct player *p, DBusMessageIter *props) {
	DBusMessageIter entry;

	if (dbus_message_iter_get_arg_type(props) != DBUS_TYPE_ARRAY) return;
	dbus_message_iter_recurse(props, &entry);
	while (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_DICT_ENTRY) {
		DBusMessageIter kv;
		char key[64];
		dbus_message_iter_recurse(&entry, &kv);
		if (curve_dbus_iter_string(&kv, key, sizeof(key)) && dbus_message_iter_next(&kv)) {
			if (strcmp(key, "PlaybackStatus") == 0) {
				char status[32];
				if (curve_dbus_variant_string(&kv, status, sizeof(status))) {
					set_status(m, p, parse_status(status));
				}
			} else if (strcmp(key, "Metadata") == 0) {
				parse_metadata(p, &kv);
			}
		}
		dbus_message_iter_next(&entry);
	}
}

/* ------------------------------------------------------------------ */
/* Async method calls                                                  */
/* ------------------------------------------------------------------ */

/* Send msg (and unref it); on_reply gets a struct call_ctx. */
static void call_async(struct mpris *m, DBusMessage *msg, curve_dbus_reply_fn on_reply,
		const char *bus_name) {
	if (!msg) return;
	struct call_ctx *ctx = calloc(1, sizeof(*ctx));
	if (ctx) {
		ctx->m = m;
		ctx->generation = m->generation;
		curve_dbus_strlcpy(ctx->bus_name, bus_name, sizeof(ctx->bus_name));
		/* On failure curve_dbus_call_async frees ctx itself. */
		if (curve_dbus_call_async(m->conn, msg, on_reply, ctx, free)) m->pending_calls++;
	}
	dbus_message_unref(msg);
}

static void on_get_all(DBusMessage *reply, void *user_data) {
	struct call_ctx *ctx = user_data;
	struct mpris *m = ctx->m;
	if (ctx->generation != m->generation) return; /* from an old connection */
	m->pending_calls--;

	struct player *p = find_player(m, ctx->bus_name);
	if (!p || !reply || dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN) return;

	/* The reply comes from the player itself, so its sender is the owner. */
	if (!p->owner[0] && dbus_message_get_sender(reply)) {
		curve_dbus_strlcpy(p->owner, dbus_message_get_sender(reply), sizeof(p->owner));
	}
	DBusMessageIter it;
	if (dbus_message_iter_init(reply, &it)) parse_player_props(m, p, &it);
}

static void request_get_all(struct mpris *m, const struct player *p) {
	DBusMessage *msg = dbus_message_new_method_call(p->bus_name, MPRIS_PATH,
		PROPS_IFACE, "GetAll");
	const char *iface = MPRIS_PLAYER_IFACE;
	if (msg && !dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID)) {
		dbus_message_unref(msg);
		return;
	}
	call_async(m, msg, on_get_all, p->bus_name);
}

static void on_name_owner(DBusMessage *reply, void *user_data) {
	struct call_ctx *ctx = user_data;
	struct mpris *m = ctx->m;
	if (ctx->generation != m->generation) return;
	m->pending_calls--;

	struct player *p = find_player(m, ctx->bus_name);
	const char *owner = NULL;
	if (!p || !reply) return;
	if (dbus_message_get_args(reply, NULL, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID)) {
		curve_dbus_strlcpy(p->owner, owner, sizeof(p->owner));
	}
}

static void request_name_owner(struct mpris *m, const struct player *p) {
	DBusMessage *msg = dbus_message_new_method_call(BUS_NAME, BUS_PATH, BUS_NAME,
		"GetNameOwner");
	const char *name = p->bus_name;
	if (msg && !dbus_message_append_args(msg, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID)) {
		dbus_message_unref(msg);
		return;
	}
	call_async(m, msg, on_name_owner, p->bus_name);
}

static void on_list_names(DBusMessage *reply, void *user_data) {
	struct call_ctx *ctx = user_data;
	struct mpris *m = ctx->m;
	if (ctx->generation != m->generation) return;
	m->pending_calls--;
	m->list_names_done = true;

	DBusMessageIter it, names;
	if (!reply || !dbus_message_iter_init(reply, &it) ||
			dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) {
		return;
	}
	dbus_message_iter_recurse(&it, &names);
	while (dbus_message_iter_get_arg_type(&names) == DBUS_TYPE_STRING) {
		const char *name = NULL;
		dbus_message_iter_get_basic(&names, &name);
		/* Skip players NameOwnerChanged already told us about. */
		if (is_mpris_name(name) && !find_player(m, name)) {
			struct player *p = add_player(m, name);
			if (p) {
				request_name_owner(m, p);
				request_get_all(m, p);
			}
		}
		dbus_message_iter_next(&names);
	}
}

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

static void handle_name_owner_changed(struct mpris *m, DBusMessage *msg) {
	const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
	if (!dbus_message_has_sender(msg, BUS_NAME)) return;
	if (!dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING,
			&old_owner, DBUS_TYPE_STRING, &new_owner, DBUS_TYPE_INVALID)) {
		return;
	}
	if (!is_mpris_name(name)) return;

	if (!new_owner[0]) { /* player exited */
		remove_player(m, name);
		return;
	}

	struct player *p = find_player(m, name);
	if (!p) p = add_player(m, name);
	if (!p || strcmp(p->owner, new_owner) == 0) return;

	/* New player, or another process took over the name: start fresh. */
	curve_dbus_strlcpy(p->owner, new_owner, sizeof(p->owner));
	p->status = MPRIS_STATUS_STOPPED;
	p->artist[0] = '\0';
	p->title[0] = '\0';
	request_get_all(m, p);
}

/* PropertiesChanged(s interface, a{sv} changed, as invalidated) for one player. */
static void apply_properties_changed(struct mpris *m, struct player *p, DBusMessage *msg) {
	DBusMessageIter it, invalidated;
	char iface[64];

	if (!dbus_message_iter_init(msg, &it) || !curve_dbus_iter_string(&it, iface, sizeof(iface)) ||
			strcmp(iface, MPRIS_PLAYER_IFACE) != 0 || !dbus_message_iter_next(&it)) {
		return;
	}
	parse_player_props(m, p, &it);

	/* Invalidated properties carry no value: ask for everything again. */
	if (!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) {
		return;
	}
	dbus_message_iter_recurse(&it, &invalidated);
	while (dbus_message_iter_get_arg_type(&invalidated) == DBUS_TYPE_STRING) {
		const char *name = NULL;
		dbus_message_iter_get_basic(&invalidated, &name);
		if (strcmp(name, "PlaybackStatus") == 0 || strcmp(name, "Metadata") == 0) {
			request_get_all(m, p);
			return;
		}
		dbus_message_iter_next(&invalidated);
	}
}

static void handle_properties_changed(struct mpris *m, DBusMessage *msg) {
	const char *sender = dbus_message_get_sender(msg);
	if (!sender || !dbus_message_has_path(msg, MPRIS_PATH)) return;

	/* One process may own several MPRIS names; update all of them. */
	for (int i = 0; i < m->player_count; i++) {
		if (strcmp(m->players[i].owner, sender) == 0) {
			apply_properties_changed(m, &m->players[i], msg);
		}
	}
}

static DBusHandlerResult message_filter(DBusConnection *conn, DBusMessage *msg, void *data) {
	struct mpris *m = data;
	if (dbus_message_is_signal(msg, BUS_NAME, "NameOwnerChanged")) {
		handle_name_owner_changed(m, msg);
	} else if (dbus_message_is_signal(msg, PROPS_IFACE, "PropertiesChanged")) {
		handle_properties_changed(m, msg);
	}
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* ------------------------------------------------------------------ */
/* Connection management                                               */
/* ------------------------------------------------------------------ */

static void connect_bus(struct mpris *m) {
	m->last_connect_ms = monotonic_ms();

	DBusConnection *conn = curve_dbus_open_session();
	if (!conn) return;
	if (!dbus_connection_add_filter(conn, message_filter, m, NULL)) {
		curve_dbus_close(conn);
		return;
	}

	m->conn = conn;
	m->generation++;
	m->list_names_done = false;
	m->pending_calls = 0;
	m->player_count = 0;

	/* Subscribe first, then list: no player can slip through the gap. */
	curve_dbus_add_match(conn, MATCH_NAME_OWNER);
	curve_dbus_add_match(conn, MATCH_PROPS_CHANGED);
	call_async(m, dbus_message_new_method_call(BUS_NAME, BUS_PATH, BUS_NAME, "ListNames"),
		on_list_names, "");
}

static void drop_connection(struct mpris *m) {
	DBusConnection *conn = m->conn;
	if (!conn) return;

	m->conn = NULL;
	m->generation++; /* replies still in flight are now stale */
	m->list_names_done = false;
	m->pending_calls = 0;
	m->player_count = 0;

	dbus_connection_remove_filter(conn, message_filter, m);
	dbus_connection_close(conn);
	/* Dispatching a closed connection makes libdbus fail every outstanding
	 * call, which runs (and frees) their reply contexts. */
	while (dbus_connection_dispatch(conn) == DBUS_DISPATCH_DATA_REMAINS) {
	}
	dbus_connection_unref(conn);
}

static void notify_if_changed(struct mpris *m) {
	struct mpris_now_playing now;
	mpris_get_now_playing(m, &now); /* memsets now, so memcmp is safe */
	if (memcmp(&now, &m->reported, sizeof(now)) == 0) return;
	memcpy(&m->reported, &now, sizeof(now));
	if (m->on_change) m->on_change(m->data);
}

/* Read and handle whatever is available, then report changes. */
static void pump(struct mpris *m) {
	if (m->conn && !curve_dbus_pump(m->conn)) drop_connection(m);
	notify_if_changed(m);
}

static bool send_player_command(struct mpris *m, const char *method) {
	const struct player *p = control_target(m);
	if (!p || !m->conn) return false;

	DBusMessage *msg = dbus_message_new_method_call(p->bus_name, MPRIS_PATH,
		MPRIS_PLAYER_IFACE, method);
	if (!msg) return false;
	dbus_message_set_no_reply(msg, TRUE);
	bool ok = curve_dbus_send(m->conn, msg); /* sends and flushes */
	dbus_message_unref(msg);
	return ok;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

struct mpris *mpris_create(void (*on_change)(void *data), void *data) {
	struct mpris *m = calloc(1, sizeof(*m));
	if (!m) return NULL;
	m->on_change = on_change;
	m->data = data;
	connect_bus(m); /* may fail quietly; mpris_tick() retries */
	return m;
}

void mpris_destroy(struct mpris *m) {
	if (!m) return;
	drop_connection(m);
	free(m);
}

int mpris_get_fd(const struct mpris *m) {
	return m && m->conn ? curve_dbus_fd(m->conn) : -1;
}

void mpris_dispatch(struct mpris *m) {
	if (m) pump(m);
}

void mpris_tick(struct mpris *m) {
	if (!m) return;
	if (!m->conn && monotonic_ms() - m->last_connect_ms >= RECONNECT_SECS * 1000) {
		connect_bus(m);
	}
	pump(m);
}

/* Visible (status PLAYING) when some player is Playing: the most recently
 * started one. Otherwise *out describes the most recently Paused player with
 * visible = false (curve-mpris status prints it), or is all zero when there
 * is no Playing or Paused player. */
bool mpris_get_now_playing(const struct mpris *m, struct mpris_now_playing *out) {
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!m) return false;
	const struct player *p = most_recent(m, MPRIS_STATUS_PLAYING);
	if (!p) p = most_recent(m, MPRIS_STATUS_PAUSED);
	if (p) fill_view(p, out);
	return out->visible;
}

bool mpris_play_pause(struct mpris *m) {
	return m && send_player_command(m, "PlayPause");
}

bool mpris_next(struct mpris *m) {
	return m && send_player_command(m, "Next");
}

bool mpris_previous(struct mpris *m) {
	return m && send_player_command(m, "Previous");
}

bool mpris_wait_ready(struct mpris *m, int timeout_ms) {
	if (!m) return false;
	long long deadline = monotonic_ms() + timeout_ms;
	for (;;) {
		pump(m);
		if (!m->conn) return false;
		if (m->list_names_done && m->pending_calls == 0) return true;

		long long left = deadline - monotonic_ms();
		if (left <= 0) return false;
		struct pollfd pfd = { .fd = curve_dbus_fd(m->conn), .events = POLLIN };
		poll(&pfd, 1, (int)left);
	}
}

int mpris_player_count(const struct mpris *m) {
	return m ? m->player_count : 0;
}

bool mpris_player_info(const struct mpris *m, int idx, struct mpris_now_playing *out) {
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!m || idx < 0 || idx >= m->player_count) return false;
	fill_view(&m->players[idx], out);
	return true;
}
