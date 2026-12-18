/* SPDX-License-Identifier: 0BSD */
/*
 * app_tray.c - StatusNotifierItem / AppIndicator tray for the curvewm bar.
 *
 * Overview of how this module works:
 *   1. On connect we try to acquire both watcher names
 *      (org.kde.StatusNotifierWatcher and org.freedesktop.StatusNotifierWatcher)
 *      and our own host name (org.kde.StatusNotifierHost-<pid>).
 *   2. If we own the watcher, we handle RegisterStatusNotifierItem,
 *      RegisterStatusNotifierHost, Properties Get/GetAll and Introspect on
 *      /StatusNotifierWatcher, and emit the Registered/Unregistered signals.
 *      If another watcher already exists, we fall back to host-only mode:
 *      read its RegisteredStatusNotifierItems list and follow its signals.
 *   3. For each registered item we asynchronously call Properties.GetAll on
 *      org.kde.StatusNotifierItem (falling back to org.freedesktop.* on error),
 *      subscribe to its NewIcon/NewAttentionIcon/NewStatus/NewTitle/NewToolTip
 *      signals, and remove it immediately when its D-Bus owner vanishes.
 *   4. Icons are decoded and scaled to APP_TRAY_ICON_SIZE x APP_TRAY_ICON_SIZE
 *      premultiplied ARGB32 by tray_icon.c; context menus use dbusmenu.c.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "app_tray.h"

#include <dbus/dbus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dbus_util.h"
#include "dbusmenu.h"
#include "tray_icon.h"

#define WATCHER_PATH       "/StatusNotifierWatcher"
#define KDE_WATCHER        "org.kde.StatusNotifierWatcher"
#define FDO_WATCHER        "org.freedesktop.StatusNotifierWatcher"
#define KDE_ITEM_IFACE     "org.kde.StatusNotifierItem"
#define FDO_ITEM_IFACE     "org.freedesktop.StatusNotifierItem"
#define DBUS_SERVICE       "org.freedesktop.DBus"
#define DBUS_PATH          "/org/freedesktop/DBus"
#define DBUS_IFACE         "org.freedesktop.DBus"
#define DBUS_PROPS_IFACE   "org.freedesktop.DBus.Properties"
#define DBUS_INTRO_IFACE   "org.freedesktop.DBus.Introspectable"

#define ICON_PIXELS        (APP_TRAY_ICON_SIZE * APP_TRAY_ICON_SIZE)
#define MAX_OPEN_MENUS     8
#define MAX_PIXMAP_ENTRIES 16

/*
 * Lifetime guard shared with in-flight asynchronous D-Bus calls.
 * app_tray_destroy() clears guard->tray so any late callback becomes a no-op.
 */
struct tray_guard {
	struct app_tray *tray;
	int refs;
};

struct tray_item {
	uint64_t seq;                    /* unique id for async callbacks */
	char service[128];               /* bus name used to address the item */
	char unique_name[128];           /* ":1.x" owner, for NameOwnerChanged */
	char path[256];                  /* object path, starts with '/' */
	char iface[64];                  /* KDE_ITEM_IFACE or FDO_ITEM_IFACE */
	bool signals_watched;            /* match rules installed for unique_name */
	bool props_loaded;               /* true after first GetAll succeeds */

	char id[128];
	char title[256];
	enum app_tray_status status;
	char icon_name[256];
	char icon_theme_path[512];
	char attn_icon_name[256];
	char menu_path[256];
	bool item_is_menu;

	bool has_normal_pixmap;
	uint32_t normal_pixmap[ICON_PIXELS];
	bool has_attn_pixmap;
	uint32_t attn_pixmap[ICON_PIXELS];

	/* Final resolved icon exposed through app_tray_item(). */
	bool has_icon;
	uint32_t icon[ICON_PIXELS];
};

struct app_tray {
	struct app_tray_callbacks cb;
	DBusConnection *conn;
	struct tray_guard *guard;
	struct tray_icon_cache *icon_cache;

	bool is_watcher;                 /* true if we own at least one watcher name */
	bool owns_kde_watcher;
	bool owns_fdo_watcher;
	char host_name[128];             /* our StatusNotifierHost bus name */
	char ext_watcher[64];            /* watcher service used in host-only mode */

	struct tray_item items[APP_TRAY_MAX_ITEMS];
	int n_items;
	uint64_t next_seq;

	uint64_t menu_req_seq;           /* cancels stale in-flight menu opens */
	struct tray_menu *open_menus[MAX_OPEN_MENUS];
	bool destroying;
};

/* Snapshot of what the bar sees for one item, used to suppress no-op redraws. */
struct visible_snap {
	bool visible;
	char id[128];
	char title[256];
	enum app_tray_status status;
	bool has_icon;
	uint32_t icon[ICON_PIXELS];
};

static int g_host_instance = 0;

/* Forward declarations. */
static void item_fetch_props(struct app_tray *t, struct tray_item *it, bool use_fdo);
static void item_open_menu(struct app_tray *t, struct tray_item *it, int x, int y);
static void item_watch_signals(struct app_tray *t, struct tray_item *it);

/* ------------------------------------------------------------------------ */
/* Lifetime guard helpers                                                   */
/* ------------------------------------------------------------------------ */

static struct tray_guard *guard_ref(struct tray_guard *g) {
	if (g) g->refs++;
	return g;
}

static void guard_unref(struct tray_guard *g) {
	if (g && --g->refs <= 0) free(g);
}

/* ------------------------------------------------------------------------ */
/* Item lookup & change detection                                           */
/* ------------------------------------------------------------------------ */

static void notify_change(struct app_tray *t) {
	if (t && !t->destroying && t->cb.on_change) {
		t->cb.on_change(t->cb.data);
	}
}

static bool item_is_visible(const struct tray_item *it) {
	return it->props_loaded && it->status != APP_TRAY_PASSIVE;
}

static void snap_take(const struct tray_item *it, struct visible_snap *s) {
	memset(s, 0, sizeof(*s));
	s->visible = item_is_visible(it);
	if (!s->visible) return;
	curve_dbus_strlcpy(s->id, it->id, sizeof(s->id));
	curve_dbus_strlcpy(s->title, it->title, sizeof(s->title));
	s->status = it->status;
	s->has_icon = it->has_icon;
	if (it->has_icon) memcpy(s->icon, it->icon, sizeof(s->icon));
}

static bool snap_differs(const struct visible_snap *a, const struct visible_snap *b) {
	if (a->visible != b->visible) return true;
	if (!a->visible) return false;
	if (a->status != b->status || a->has_icon != b->has_icon) return true;
	if (strcmp(a->id, b->id) != 0 || strcmp(a->title, b->title) != 0) return true;
	if (a->has_icon && memcmp(a->icon, b->icon, sizeof(a->icon)) != 0) return true;
	return false;
}

static struct tray_item *find_by_seq(struct app_tray *t, uint64_t seq) {
	for (int i = 0; i < t->n_items; i++) {
		if (t->items[i].seq == seq) return &t->items[i];
	}
	return NULL;
}

static struct tray_item *find_by_visible_idx(struct app_tray *t, int idx) {
	if (!t || idx < 0) return NULL;
	int seen = 0;
	for (int i = 0; i < t->n_items; i++) {
		if (!item_is_visible(&t->items[i])) continue;
		if (seen == idx) return &t->items[i];
		seen++;
	}
	return NULL;
}

static struct tray_item *find_by_addr(struct app_tray *t, const char *service, const char *path) {
	for (int i = 0; i < t->n_items; i++) {
		if (strcmp(t->items[i].service, service) == 0 &&
				strcmp(t->items[i].path, path) == 0) {
			return &t->items[i];
		}
	}
	return NULL;
}

static void format_item_entry(const struct tray_item *it, char *out, size_t cap) {
	snprintf(out, cap, "%s%s", it->service, it->path);
}

/* Parse "service/path" (or bare "service" -> "/StatusNotifierItem"). */
static bool parse_item_entry(const char *entry, char *service, size_t scap,
		char *path, size_t pcap) {
	if (!entry || !*entry || entry[0] == '/') return false;
	const char *slash = strchr(entry, '/');
	if (!slash) {
		curve_dbus_strlcpy(service, entry, scap);
		curve_dbus_strlcpy(path, "/StatusNotifierItem", pcap);
		return service[0] != '\0';
	}
	size_t slen = (size_t)(slash - entry);
	if (slen == 0 || slen >= scap) return false;
	memcpy(service, entry, slen);
	service[slen] = '\0';
	curve_dbus_strlcpy(path, slash, pcap);
	return path[0] == '/';
}

/* Pick the right icon pixels for the item's current status. */
static void item_resolve_icon(struct app_tray *t, struct tray_item *it) {
	it->has_icon = false;

	if (it->status == APP_TRAY_ATTENTION) {
		if (it->attn_icon_name[0] && tray_icon_cache_lookup(t->icon_cache,
				it->attn_icon_name, it->icon_theme_path, it->icon)) {
			it->has_icon = true;
			return;
		}
		if (it->has_attn_pixmap) {
			memcpy(it->icon, it->attn_pixmap, sizeof(it->icon));
			it->has_icon = true;
			return;
		}
	}

	if (it->icon_name[0] && tray_icon_cache_lookup(t->icon_cache,
			it->icon_name, it->icon_theme_path, it->icon)) {
		it->has_icon = true;
		return;
	}
	if (it->has_normal_pixmap) {
		memcpy(it->icon, it->normal_pixmap, sizeof(it->icon));
		it->has_icon = true;
	}
}

/* ------------------------------------------------------------------------ */
/* Watcher signals & D-Bus match rules                                      */
/* ------------------------------------------------------------------------ */

static void emit_watcher_signal_str(struct app_tray *t, const char *sig_name, const char *arg) {
	if (!t->conn || !t->is_watcher) return;
	const char *ifaces[2] = {
		t->owns_kde_watcher ? KDE_WATCHER : NULL,
		t->owns_fdo_watcher ? FDO_WATCHER : NULL,
	};
	for (int i = 0; i < 2; i++) {
		if (!ifaces[i]) continue;
		DBusMessage *sig = dbus_message_new_signal(WATCHER_PATH, ifaces[i], sig_name);
		if (!sig) continue;
		if (!arg || dbus_message_append_args(sig, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID)) {
			curve_dbus_send(t->conn, sig);
		}
		dbus_message_unref(sig);
	}
}

/* True if another item still uses this unique_name (so keep its match rules). */
static bool unique_name_still_used(const struct app_tray *t, const char *uniq, int skip_idx) {
	if (!uniq || !*uniq) return false;
	for (int i = 0; i < t->n_items; i++) {
		if (i == skip_idx) continue;
		if (strcmp(t->items[i].unique_name, uniq) == 0) return true;
	}
	return false;
}

static void toggle_sender_matches(DBusConnection *conn, const char *sender, bool add) {
	if (!conn || !sender || !*sender) return;
	static const char *const k_ifaces[] = { KDE_ITEM_IFACE, FDO_ITEM_IFACE };
	char rule[256];

	for (size_t i = 0; i < 2; i++) {
		snprintf(rule, sizeof(rule), "type='signal',sender='%s',interface='%s'",
			sender, k_ifaces[i]);
		if (add) curve_dbus_add_match(conn, rule);
		else dbus_bus_remove_match(conn, rule, NULL);
	}
}

static void item_watch_signals(struct app_tray *t, struct tray_item *it) {
	if (!t->conn || !it->unique_name[0] || it->signals_watched) return;
	/* Only install once per unique sender (safe if repeated, cleaner once). */
	int idx = (int)(it - t->items);
	if (!unique_name_still_used(t, it->unique_name, idx)) {
		toggle_sender_matches(t->conn, it->unique_name, true);
	}
	it->signals_watched = true;
}

/* ------------------------------------------------------------------------ */
/* Item registration & removal                                              */
/* ------------------------------------------------------------------------ */

struct owner_ctx {
	struct tray_guard *guard;
	uint64_t seq;
};

static void owner_ctx_free(void *p) {
	struct owner_ctx *ctx = p;
	if (!ctx) return;
	guard_unref(ctx->guard);
	free(ctx);
}

static void remove_item_at(struct app_tray *t, int idx, bool emit_signal) {
	if (idx < 0 || idx >= t->n_items) return;
	bool was_visible = item_is_visible(&t->items[idx]);
	char entry[400];
	char uniq[128];

	format_item_entry(&t->items[idx], entry, sizeof(entry));
	curve_dbus_strlcpy(uniq, t->items[idx].unique_name, sizeof(uniq));
	bool had_watch = t->items[idx].signals_watched;

	if (idx + 1 < t->n_items) {
		memmove(&t->items[idx], &t->items[idx + 1],
			(size_t)(t->n_items - idx - 1) * sizeof(t->items[0]));
	}
	t->n_items--;

	if (had_watch && t->conn && !unique_name_still_used(t, uniq, -1)) {
		toggle_sender_matches(t->conn, uniq, false);
	}
	if (emit_signal && t->is_watcher) {
		emit_watcher_signal_str(t, "StatusNotifierItemUnregistered", entry);
	}
	if (was_visible) notify_change(t);
}

static void on_get_name_owner(DBusMessage *reply, void *user_data) {
	struct owner_ctx *ctx = user_data;
	struct app_tray *t = ctx->guard->tray;
	if (!t) return;

	struct tray_item *it = find_by_seq(t, ctx->seq);
	if (!it) return;

	if (!reply || dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN) {
		return;
	}
	DBusMessageIter iter;
	char owner[128];
	if (!dbus_message_iter_init(reply, &iter) ||
			!curve_dbus_iter_string(&iter, owner, sizeof(owner)) || !owner[0]) {
		return;
	}
	if (strcmp(it->unique_name, owner) != 0) {
		int idx = (int)(it - t->items);
		if (it->signals_watched && !unique_name_still_used(t, it->unique_name, idx)) {
			toggle_sender_matches(t->conn, it->unique_name, false);
		}
		it->signals_watched = false;
		curve_dbus_strlcpy(it->unique_name, owner, sizeof(it->unique_name));
		item_watch_signals(t, it);
	}
}

static void item_resolve_owner(struct app_tray *t, struct tray_item *it) {
	if (!t->conn || it->service[0] == ':') return;
	DBusMessage *m = dbus_message_new_method_call(DBUS_SERVICE, DBUS_PATH,
		DBUS_IFACE, "GetNameOwner");
	if (!m) return;
	const char *name = it->service;
	if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID)) {
		dbus_message_unref(m);
		return;
	}
	struct owner_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		dbus_message_unref(m);
		return;
	}
	ctx->guard = guard_ref(t->guard);
	ctx->seq = it->seq;
	curve_dbus_call_async(t->conn, m, on_get_name_owner, ctx, owner_ctx_free);
	dbus_message_unref(m);
}

static void register_item(struct app_tray *t, const char *service, const char *path,
		const char *sender_hint, bool emit_signal) {
	if (!service || !*service || !path || path[0] != '/') return;

	/* Deduplicate: if already registered, just re-fetch its properties. */
	struct tray_item *existing = find_by_addr(t, service, path);
	if (existing) {
		item_fetch_props(t, existing, strcmp(existing->iface, FDO_ITEM_IFACE) == 0);
		return;
	}
	if (t->n_items >= APP_TRAY_MAX_ITEMS) return;

	struct tray_item *it = &t->items[t->n_items++];
	memset(it, 0, sizeof(*it));
	it->seq = ++t->next_seq;
	it->status = APP_TRAY_ACTIVE;
	curve_dbus_strlcpy(it->service, service, sizeof(it->service));
	curve_dbus_strlcpy(it->path, path, sizeof(it->path));
	curve_dbus_strlcpy(it->iface, KDE_ITEM_IFACE, sizeof(it->iface));

	if (service[0] == ':') {
		curve_dbus_strlcpy(it->unique_name, service, sizeof(it->unique_name));
	} else if (sender_hint && sender_hint[0] == ':') {
		curve_dbus_strlcpy(it->unique_name, sender_hint, sizeof(it->unique_name));
	}

	item_watch_signals(t, it);
	item_resolve_owner(t, it);

	if (emit_signal && t->is_watcher) {
		char entry[400];
		format_item_entry(it, entry, sizeof(entry));
		emit_watcher_signal_str(t, "StatusNotifierItemRegistered", entry);
	}
	item_fetch_props(t, it, false);
}

/* ------------------------------------------------------------------------ */
/* Item property fetching (GetAll)                                          */
/* ------------------------------------------------------------------------ */

static enum app_tray_status parse_status(const char *s) {
	if (!s) return APP_TRAY_ACTIVE;
	if (strcmp(s, "Passive") == 0) return APP_TRAY_PASSIVE;
	if (strcmp(s, "NeedsAttention") == 0) return APP_TRAY_ATTENTION;
	return APP_TRAY_ACTIVE;
}

/* Decode an SNI IconPixmap / AttentionIconPixmap variant (a(iiay)). */
static bool parse_pixmap_variant(DBusMessageIter *variant, uint32_t *out) {
	if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_VARIANT) return false;
	DBusMessageIter arr;
	dbus_message_iter_recurse(variant, &arr);
	if (dbus_message_iter_get_arg_type(&arr) != DBUS_TYPE_ARRAY) return false;

	struct tray_pixmap list[MAX_PIXMAP_ENTRIES];
	int n = 0;

	DBusMessageIter el;
	dbus_message_iter_recurse(&arr, &el);
	while (dbus_message_iter_get_arg_type(&el) == DBUS_TYPE_STRUCT && n < MAX_PIXMAP_ENTRIES) {
		DBusMessageIter st;
		dbus_int32_t w = 0, h = 0;
		dbus_message_iter_recurse(&el, &st);
		if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
			dbus_message_iter_get_basic(&st, &w);
			if (dbus_message_iter_next(&st) &&
					dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
				dbus_message_iter_get_basic(&st, &h);
				if (dbus_message_iter_next(&st) &&
						dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY &&
						dbus_message_iter_get_element_type(&st) == DBUS_TYPE_BYTE) {
					DBusMessageIter bytes;
					const uint8_t *data = NULL;
					int len = 0;
					dbus_message_iter_recurse(&st, &bytes);
					dbus_message_iter_get_fixed_array(&bytes, &data, &len);
					list[n].w = w;
					list[n].h = h;
					list[n].data = data;
					list[n].len = len;
					n++;
				}
			}
		}
		dbus_message_iter_next(&el);
	}
	return n > 0 && tray_icon_from_pixmaps(list, n, APP_TRAY_ICON_SIZE, out);
}

static void apply_item_property(struct tray_item *it, const char *key, DBusMessageIter *var) {
	char s[256];
	bool b;

	if (strcmp(key, "Id") == 0) {
		curve_dbus_variant_string(var, it->id, sizeof(it->id));
	} else if (strcmp(key, "Title") == 0) {
		curve_dbus_variant_string(var, it->title, sizeof(it->title));
	} else if (strcmp(key, "Status") == 0) {
		if (curve_dbus_variant_string(var, s, sizeof(s))) {
			it->status = parse_status(s);
		}
	} else if (strcmp(key, "IconName") == 0) {
		curve_dbus_variant_string(var, it->icon_name, sizeof(it->icon_name));
	} else if (strcmp(key, "IconThemePath") == 0) {
		curve_dbus_variant_string(var, it->icon_theme_path, sizeof(it->icon_theme_path));
	} else if (strcmp(key, "AttentionIconName") == 0) {
		curve_dbus_variant_string(var, it->attn_icon_name, sizeof(it->attn_icon_name));
	} else if (strcmp(key, "IconPixmap") == 0) {
		it->has_normal_pixmap = parse_pixmap_variant(var, it->normal_pixmap);
	} else if (strcmp(key, "AttentionIconPixmap") == 0) {
		it->has_attn_pixmap = parse_pixmap_variant(var, it->attn_pixmap);
	} else if (strcmp(key, "Menu") == 0) {
		if (curve_dbus_variant_string(var, s, sizeof(s))) {
			if (s[0] == '/' && s[1] != '\0' && strcmp(s, "/NO_DBUSMENU") != 0) {
				curve_dbus_strlcpy(it->menu_path, s, sizeof(it->menu_path));
			} else {
				it->menu_path[0] = '\0';
			}
		}
	} else if (strcmp(key, "ItemIsMenu") == 0) {
		if (curve_dbus_variant_bool(var, &b)) it->item_is_menu = b;
	}
}

struct fetch_ctx {
	struct tray_guard *guard;
	uint64_t seq;
	bool used_fdo;
};

static void fetch_ctx_free(void *p) {
	struct fetch_ctx *ctx = p;
	if (!ctx) return;
	guard_unref(ctx->guard);
	free(ctx);
}

static void on_item_props(DBusMessage *reply, void *user_data) {
	struct fetch_ctx *ctx = user_data;
	struct app_tray *t = ctx->guard->tray;
	if (!t) return;

	struct tray_item *it = find_by_seq(t, ctx->seq);
	if (!it) return;

	if (!reply || dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN) {
		/* KDE interface failed: retry once with org.freedesktop.StatusNotifierItem. */
		if (!ctx->used_fdo) item_fetch_props(t, it, true);
		return;
	}

	DBusMessageIter root, dict;
	if (!dbus_message_iter_init(reply, &root) ||
			dbus_message_iter_get_arg_type(&root) != DBUS_TYPE_ARRAY) {
		return;
	}

	struct visible_snap before, after;
	snap_take(it, &before);

	/* Reset fields that may have been cleared on the item since last fetch. */
	it->id[0] = '\0';
	it->title[0] = '\0';
	it->status = APP_TRAY_ACTIVE;
	it->icon_name[0] = '\0';
	it->icon_theme_path[0] = '\0';
	it->attn_icon_name[0] = '\0';
	it->menu_path[0] = '\0';
	it->item_is_menu = false;
	it->has_normal_pixmap = false;
	it->has_attn_pixmap = false;

	curve_dbus_strlcpy(it->iface, ctx->used_fdo ? FDO_ITEM_IFACE : KDE_ITEM_IFACE,
		sizeof(it->iface));

	dbus_message_iter_recurse(&root, &dict);
	while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
		DBusMessageIter entry;
		const char *key = NULL;
		dbus_message_iter_recurse(&dict, &entry);
		if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
			dbus_message_iter_get_basic(&entry, &key);
			if (dbus_message_iter_next(&entry) && key) {
				apply_item_property(it, key, &entry);
			}
		}
		dbus_message_iter_next(&dict);
	}

	it->props_loaded = true;
	item_resolve_icon(t, it);
	snap_take(it, &after);
	if (snap_differs(&before, &after)) notify_change(t);
}

static void item_fetch_props(struct app_tray *t, struct tray_item *it, bool use_fdo) {
	if (!t->conn) return;
	const char *iface = use_fdo ? FDO_ITEM_IFACE : KDE_ITEM_IFACE;
	DBusMessage *m = dbus_message_new_method_call(it->service, it->path,
		DBUS_PROPS_IFACE, "GetAll");
	if (!m) return;
	if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID)) {
		dbus_message_unref(m);
		return;
	}
	struct fetch_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		dbus_message_unref(m);
		return;
	}
	ctx->guard = guard_ref(t->guard);
	ctx->seq = it->seq;
	ctx->used_fdo = use_fdo;
	curve_dbus_call_async(t->conn, m, on_item_props, ctx, fetch_ctx_free);
	dbus_message_unref(m);
}

/* ------------------------------------------------------------------------ */
/* Watcher server (when we own org.kde/freedesktop.StatusNotifierWatcher)   */
/* ------------------------------------------------------------------------ */

static const char k_watcher_xml[] =
	"<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
	" \"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
	"<node name=\"/StatusNotifierWatcher\">\n"
	"  <interface name=\"org.kde.StatusNotifierWatcher\">\n"
	"    <method name=\"RegisterStatusNotifierItem\">\n"
	"      <arg name=\"service\" type=\"s\" direction=\"in\"/>\n"
	"    </method>\n"
	"    <method name=\"RegisterStatusNotifierHost\">\n"
	"      <arg name=\"service\" type=\"s\" direction=\"in\"/>\n"
	"    </method>\n"
	"    <property name=\"RegisteredStatusNotifierItems\" type=\"as\" access=\"read\"/>\n"
	"    <property name=\"IsStatusNotifierHostRegistered\" type=\"b\" access=\"read\"/>\n"
	"    <property name=\"ProtocolVersion\" type=\"i\" access=\"read\"/>\n"
	"    <signal name=\"StatusNotifierItemRegistered\">\n"
	"      <arg name=\"service\" type=\"s\"/>\n"
	"    </signal>\n"
	"    <signal name=\"StatusNotifierItemUnregistered\">\n"
	"      <arg name=\"service\" type=\"s\"/>\n"
	"    </signal>\n"
	"    <signal name=\"StatusNotifierHostRegistered\"/>\n"
	"  </interface>\n"
	"  <interface name=\"org.freedesktop.StatusNotifierWatcher\">\n"
	"    <method name=\"RegisterStatusNotifierItem\">\n"
	"      <arg name=\"service\" type=\"s\" direction=\"in\"/>\n"
	"    </method>\n"
	"    <method name=\"RegisterStatusNotifierHost\">\n"
	"      <arg name=\"service\" type=\"s\" direction=\"in\"/>\n"
	"    </method>\n"
	"    <property name=\"RegisteredStatusNotifierItems\" type=\"as\" access=\"read\"/>\n"
	"    <property name=\"IsStatusNotifierHostRegistered\" type=\"b\" access=\"read\"/>\n"
	"    <property name=\"ProtocolVersion\" type=\"i\" access=\"read\"/>\n"
	"    <signal name=\"StatusNotifierItemRegistered\">\n"
	"      <arg name=\"service\" type=\"s\"/>\n"
	"    </signal>\n"
	"    <signal name=\"StatusNotifierItemUnregistered\">\n"
	"      <arg name=\"service\" type=\"s\"/>\n"
	"    </signal>\n"
	"    <signal name=\"StatusNotifierHostRegistered\"/>\n"
	"  </interface>\n"
	"  <interface name=\"org.freedesktop.DBus.Properties\">\n"
	"    <method name=\"Get\">\n"
	"      <arg name=\"interface\" type=\"s\" direction=\"in\"/>\n"
	"      <arg name=\"property\" type=\"s\" direction=\"in\"/>\n"
	"      <arg name=\"value\" type=\"v\" direction=\"out\"/>\n"
	"    </method>\n"
	"    <method name=\"GetAll\">\n"
	"      <arg name=\"interface\" type=\"s\" direction=\"in\"/>\n"
	"      <arg name=\"properties\" type=\"a{sv}\" direction=\"out\"/>\n"
	"    </method>\n"
	"  </interface>\n"
	"  <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
	"    <method name=\"Introspect\">\n"
	"      <arg name=\"xml\" type=\"s\" direction=\"out\"/>\n"
	"    </method>\n"
	"  </interface>\n"
	"</node>\n";

static bool is_watcher_iface(const char *iface) {
	return iface && (strcmp(iface, KDE_WATCHER) == 0 || strcmp(iface, FDO_WATCHER) == 0);
}

static bool append_items_variant(const struct app_tray *t, DBusMessageIter *it) {
	DBusMessageIter var, arr;
	if (!dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, "as", &var)) return false;
	if (!dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "s", &arr)) return false;
	for (int i = 0; i < t->n_items; i++) {
		char entry[400];
		format_item_entry(&t->items[i], entry, sizeof(entry));
		const char *s = entry;
		if (!dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &s)) return false;
	}
	return dbus_message_iter_close_container(&var, &arr) &&
		dbus_message_iter_close_container(it, &var);
}

static bool append_bool_variant(DBusMessageIter *it, dbus_bool_t val) {
	DBusMessageIter var;
	return dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, "b", &var) &&
		dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &val) &&
		dbus_message_iter_close_container(it, &var);
}

static bool append_int32_variant(DBusMessageIter *it, dbus_int32_t val) {
	DBusMessageIter var;
	return dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, "i", &var) &&
		dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &val) &&
		dbus_message_iter_close_container(it, &var);
}

static void reply_watcher_prop_get(struct app_tray *t, DBusMessage *msg) {
	const char *iface = NULL, *prop = NULL;
	DBusError err;
	dbus_error_init(&err);
	if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &iface,
			DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID)) {
		dbus_error_free(&err);
		DBusMessage *e = dbus_message_new_error(msg, DBUS_ERROR_INVALID_ARGS, "Invalid args");
		if (e) { curve_dbus_send(t->conn, e); dbus_message_unref(e); }
		return;
	}
	if (iface[0] != '\0' && !is_watcher_iface(iface)) {
		DBusMessage *e = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_INTERFACE,
			"Unknown interface");
		if (e) { curve_dbus_send(t->conn, e); dbus_message_unref(e); }
		return;
	}

	DBusMessage *reply = dbus_message_new_method_return(msg);
	if (!reply) return;
	DBusMessageIter it;
	dbus_message_iter_init_append(reply, &it);

	bool ok = false;
	if (strcmp(prop, "RegisteredStatusNotifierItems") == 0) {
		ok = append_items_variant(t, &it);
	} else if (strcmp(prop, "IsStatusNotifierHostRegistered") == 0) {
		ok = append_bool_variant(&it, TRUE);
	} else if (strcmp(prop, "ProtocolVersion") == 0) {
		ok = append_int32_variant(&it, 0);
	} else {
		dbus_message_unref(reply);
		DBusMessage *e = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY,
			"Unknown property");
		if (e) { curve_dbus_send(t->conn, e); dbus_message_unref(e); }
		return;
	}
	if (ok) curve_dbus_send(t->conn, reply);
	dbus_message_unref(reply);
}

static void reply_watcher_prop_getall(struct app_tray *t, DBusMessage *msg) {
	const char *iface = NULL;
	DBusError err;
	dbus_error_init(&err);
	if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID)) {
		dbus_error_free(&err);
		return;
	}
	if (iface[0] != '\0' && !is_watcher_iface(iface)) {
		DBusMessage *e = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_INTERFACE,
			"Unknown interface");
		if (e) { curve_dbus_send(t->conn, e); dbus_message_unref(e); }
		return;
	}

	DBusMessage *reply = dbus_message_new_method_return(msg);
	if (!reply) return;
	DBusMessageIter it, dict, ent;
	dbus_message_iter_init_append(reply, &it);
	if (!dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict)) {
		dbus_message_unref(reply);
		return;
	}

	const char *k1 = "RegisteredStatusNotifierItems";
	if (dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent)) {
		dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k1);
		append_items_variant(t, &ent);
		dbus_message_iter_close_container(&dict, &ent);
	}
	const char *k2 = "IsStatusNotifierHostRegistered";
	if (dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent)) {
		dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k2);
		append_bool_variant(&ent, TRUE);
		dbus_message_iter_close_container(&dict, &ent);
	}
	const char *k3 = "ProtocolVersion";
	if (dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent)) {
		dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k3);
		append_int32_variant(&ent, 0);
		dbus_message_iter_close_container(&dict, &ent);
	}

	if (dbus_message_iter_close_container(&it, &dict)) {
		curve_dbus_send(t->conn, reply);
	}
	dbus_message_unref(reply);
}

static DBusHandlerResult handle_watcher_call(struct app_tray *t, DBusMessage *msg) {
	const char *iface = dbus_message_get_interface(msg);
	const char *member = dbus_message_get_member(msg);
	if (!member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	if (iface && strcmp(iface, DBUS_INTRO_IFACE) == 0 && strcmp(member, "Introspect") == 0) {
		DBusMessage *reply = dbus_message_new_method_return(msg);
		const char *xml = k_watcher_xml;
		if (reply) {
			if (dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID)) {
				curve_dbus_send(t->conn, reply);
			}
			dbus_message_unref(reply);
		}
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	if (iface && strcmp(iface, DBUS_PROPS_IFACE) == 0) {
		if (strcmp(member, "Get") == 0) {
			reply_watcher_prop_get(t, msg);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
		if (strcmp(member, "GetAll") == 0) {
			reply_watcher_prop_getall(t, msg);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
	}

	if (!iface || is_watcher_iface(iface)) {
		if (strcmp(member, "RegisterStatusNotifierItem") == 0) {
			const char *arg = NULL;
			DBusError err;
			dbus_error_init(&err);
			if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &arg,
					DBUS_TYPE_INVALID) || !arg || !*arg) {
				dbus_error_free(&err);
				DBusMessage *e = dbus_message_new_error(msg, DBUS_ERROR_INVALID_ARGS,
					"Expected service name or object path");
				if (e) { curve_dbus_send(t->conn, e); dbus_message_unref(e); }
				return DBUS_HANDLER_RESULT_HANDLED;
			}
			const char *sender = dbus_message_get_sender(msg);
			char service[128], path[256];
			bool parsed = false;
			if (arg[0] == '/') {
				/* Ayatana / libappindicator style: argument is the object path. */
				if (sender && *sender) {
					curve_dbus_strlcpy(service, sender, sizeof(service));
					curve_dbus_strlcpy(path, arg, sizeof(path));
					parsed = true;
				}
			} else {
				/* KDE style: bus name (or busname/objpath). */
				parsed = parse_item_entry(arg, service, sizeof(service),
					path, sizeof(path));
			}

			DBusMessage *reply = dbus_message_new_method_return(msg);
			if (reply) { curve_dbus_send(t->conn, reply); dbus_message_unref(reply); }
			if (parsed) register_item(t, service, path, sender, true);
			return DBUS_HANDLER_RESULT_HANDLED;
		}

		if (strcmp(member, "RegisterStatusNotifierHost") == 0) {
			DBusMessage *reply = dbus_message_new_method_return(msg);
			if (reply) { curve_dbus_send(t->conn, reply); dbus_message_unref(reply); }
			emit_watcher_signal_str(t, "StatusNotifierHostRegistered", NULL);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* ------------------------------------------------------------------------ */
/* Host-only fallback (when another watcher already owns the name)          */
/* ------------------------------------------------------------------------ */

struct host_list_ctx {
	struct tray_guard *guard;
	bool used_fdo;
};

static void host_list_ctx_free(void *p) {
	struct host_list_ctx *ctx = p;
	if (!ctx) return;
	guard_unref(ctx->guard);
	free(ctx);
}

static void host_fetch_existing_items(struct app_tray *t, bool use_fdo);

static void on_ext_items(DBusMessage *reply, void *user_data) {
	struct host_list_ctx *ctx = user_data;
	struct app_tray *t = ctx->guard->tray;
	if (!t || t->is_watcher) return;

	if (!reply || dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN) {
		if (!ctx->used_fdo) host_fetch_existing_items(t, true);
		return;
	}

	DBusMessageIter root, var, arr;
	if (!dbus_message_iter_init(reply, &root) ||
			dbus_message_iter_get_arg_type(&root) != DBUS_TYPE_VARIANT) {
		return;
	}
	dbus_message_iter_recurse(&root, &var);
	if (dbus_message_iter_get_arg_type(&var) != DBUS_TYPE_ARRAY) return;

	dbus_message_iter_recurse(&var, &arr);
	while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
		const char *entry = NULL;
		dbus_message_iter_get_basic(&arr, &entry);
		char service[128], path[256];
		if (parse_item_entry(entry, service, sizeof(service), path, sizeof(path))) {
			register_item(t, service, path, NULL, false);
		}
		dbus_message_iter_next(&arr);
	}
}

static void host_fetch_existing_items(struct app_tray *t, bool use_fdo) {
	if (!t->conn) return;
	const char *svc = use_fdo ? FDO_WATCHER : KDE_WATCHER;
	const char *prop = "RegisteredStatusNotifierItems";
	DBusMessage *m = dbus_message_new_method_call(svc, WATCHER_PATH, DBUS_PROPS_IFACE, "Get");
	if (!m) return;
	if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &svc,
			DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID)) {
		dbus_message_unref(m);
		return;
	}
	struct host_list_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		dbus_message_unref(m);
		return;
	}
	ctx->guard = guard_ref(t->guard);
	ctx->used_fdo = use_fdo;
	curve_dbus_call_async(t->conn, m, on_ext_items, ctx, host_list_ctx_free);
	dbus_message_unref(m);
}

static void host_register_with_ext_watcher(struct app_tray *t) {
	if (!t->conn) return;
	curve_dbus_add_match(t->conn,
		"type='signal',path='" WATCHER_PATH "',interface='" KDE_WATCHER "'");
	curve_dbus_add_match(t->conn,
		"type='signal',path='" WATCHER_PATH "',interface='" FDO_WATCHER "'");

	/* Tell the external watcher a host is present (try KDE then freedesktop). */
	const char *hosts[2] = { KDE_WATCHER, FDO_WATCHER };
	const char *name = t->host_name;
	for (int i = 0; i < 2; i++) {
		DBusMessage *m = dbus_message_new_method_call(hosts[i], WATCHER_PATH,
			hosts[i], "RegisterStatusNotifierHost");
		if (m) {
			if (dbus_message_append_args(m, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID)) {
				dbus_message_set_no_reply(m, TRUE);
				curve_dbus_send(t->conn, m);
			}
			dbus_message_unref(m);
		}
	}
	host_fetch_existing_items(t, false);
}

/* ------------------------------------------------------------------------ */
/* Incoming D-Bus signals & filter                                          */
/* ------------------------------------------------------------------------ */

static void handle_name_owner_changed(struct app_tray *t, DBusMessage *msg) {
	const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
	DBusError err;
	dbus_error_init(&err);
	if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &name,
			DBUS_TYPE_STRING, &old_owner, DBUS_TYPE_STRING, &new_owner,
			DBUS_TYPE_INVALID)) {
		dbus_error_free(&err);
		return;
	}
	if (!name || !new_owner || new_owner[0] != '\0') return;

	/* Walk backwards so removal does not skip entries. */
	for (int i = t->n_items - 1; i >= 0; i--) {
		bool match = (strcmp(t->items[i].unique_name, name) == 0) ||
			(strcmp(t->items[i].service, name) == 0);
		if (match) remove_item_at(t, i, t->is_watcher);
	}
}

static void handle_item_signal(struct app_tray *t, DBusMessage *msg, const char *member) {
	const char *sender = dbus_message_get_sender(msg);
	const char *path = dbus_message_get_path(msg);
	if (!sender || !path) return;

	for (int i = 0; i < t->n_items; i++) {
		struct tray_item *it = &t->items[i];
		if (strcmp(it->path, path) != 0) continue;
		if (strcmp(it->unique_name, sender) != 0 && strcmp(it->service, sender) != 0) continue;

		if (strcmp(member, "NewStatus") == 0) {
			const char *status_str = NULL;
			DBusError err;
			dbus_error_init(&err);
			if (dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &status_str,
					DBUS_TYPE_INVALID) && status_str) {
				struct visible_snap before, after;
				snap_take(it, &before);
				it->status = parse_status(status_str);
				item_resolve_icon(t, it);
				snap_take(it, &after);
				if (snap_differs(&before, &after)) notify_change(t);
			} else {
				dbus_error_free(&err);
			}
			item_fetch_props(t, it, strcmp(it->iface, FDO_ITEM_IFACE) == 0);
		} else if (strcmp(member, "NewIcon") == 0 ||
				strcmp(member, "NewAttentionIcon") == 0 ||
				strcmp(member, "NewTitle") == 0 ||
				strcmp(member, "NewToolTip") == 0) {
			item_fetch_props(t, it, strcmp(it->iface, FDO_ITEM_IFACE) == 0);
		}
	}
}

static void handle_ext_watcher_signal(struct app_tray *t, DBusMessage *msg, const char *member) {
	const char *entry = NULL;
	DBusError err;
	dbus_error_init(&err);
	if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &entry, DBUS_TYPE_INVALID)) {
		dbus_error_free(&err);
		return;
	}
	char service[128], path[256];
	if (!parse_item_entry(entry, service, sizeof(service), path, sizeof(path))) return;

	if (strcmp(member, "StatusNotifierItemRegistered") == 0) {
		register_item(t, service, path, NULL, false);
	} else if (strcmp(member, "StatusNotifierItemUnregistered") == 0) {
		for (int i = t->n_items - 1; i >= 0; i--) {
			if (strcmp(t->items[i].service, service) == 0 &&
					strcmp(t->items[i].path, path) == 0) {
				remove_item_at(t, i, false);
			}
		}
	}
}

static DBusHandlerResult dbus_filter(DBusConnection *conn, DBusMessage *msg, void *user_data) {
	(void)conn;
	struct app_tray *t = user_data;
	int type = dbus_message_get_type(msg);

	if (type == DBUS_MESSAGE_TYPE_METHOD_CALL) {
		const char *path = dbus_message_get_path(msg);
		if (t->is_watcher && path && strcmp(path, WATCHER_PATH) == 0) {
			return handle_watcher_call(t, msg);
		}
		if (t->is_watcher && path && strcmp(path, "/") == 0 &&
				dbus_message_is_method_call(msg, DBUS_INTRO_IFACE, "Introspect")) {
			static const char root_xml[] =
				"<node><node name=\"StatusNotifierWatcher\"/></node>\n";
			const char *xml = root_xml;
			DBusMessage *reply = dbus_message_new_method_return(msg);
			if (reply) {
				if (dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml,
						DBUS_TYPE_INVALID)) {
					curve_dbus_send(t->conn, reply);
				}
				dbus_message_unref(reply);
			}
			return DBUS_HANDLER_RESULT_HANDLED;
		}
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	if (type != DBUS_MESSAGE_TYPE_SIGNAL) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	const char *iface = dbus_message_get_interface(msg);
	const char *member = dbus_message_get_member(msg);
	if (!iface || !member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	if (strcmp(iface, DBUS_IFACE) == 0 && strcmp(member, "NameOwnerChanged") == 0) {
		handle_name_owner_changed(t, msg);
		return DBUS_HANDLER_RESULT_HANDLED;
	}
	if (strcmp(iface, KDE_ITEM_IFACE) == 0 || strcmp(iface, FDO_ITEM_IFACE) == 0) {
		handle_item_signal(t, msg, member);
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}
	if (!t->is_watcher && is_watcher_iface(iface)) {
		handle_ext_watcher_signal(t, msg, member);
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* ------------------------------------------------------------------------ */
/* Context menu loading (AboutToShow -> GetLayout -> on_menu)               */
/* ------------------------------------------------------------------------ */

struct menu_ctx {
	struct tray_guard *guard;
	uint64_t req_seq;
	char service[128];
	char menu_path[256];
	int x, y;
};

static void menu_ctx_free(void *p) {
	struct menu_ctx *ctx = p;
	if (!ctx) return;
	guard_unref(ctx->guard);
	free(ctx);
}

static void track_open_menu(struct app_tray *t, struct tray_menu *menu) {
	for (int i = 0; i < MAX_OPEN_MENUS; i++) {
		if (!t->open_menus[i]) {
			t->open_menus[i] = menu;
			return;
		}
	}
}

static void on_menu_layout(DBusMessage *reply, void *user_data) {
	struct menu_ctx *ctx = user_data;
	struct app_tray *t = ctx->guard->tray;
	if (!t || t->destroying || ctx->req_seq != t->menu_req_seq) return;
	if (!t->cb.on_menu) return;

	struct tray_menu *menu = calloc(1, sizeof(*menu));
	if (!menu) return;
	menu->hover = -1;
	curve_dbus_strlcpy(menu->service, ctx->service, sizeof(menu->service));
	curve_dbus_strlcpy(menu->menu_path, ctx->menu_path, sizeof(menu->menu_path));

	if (!dbusmenu_parse_layout(reply, menu)) {
		tray_menu_clear(menu);
		free(menu);
		return;
	}
	track_open_menu(t, menu);
	t->cb.on_menu(t->cb.data, menu, ctx->x, ctx->y);
}

static void on_menu_about_to_show(DBusMessage *reply, void *user_data) {
	(void)reply; /* Errors from AboutToShow are intentionally ignored. */
	struct menu_ctx *ctx = user_data;
	struct app_tray *t = ctx->guard->tray;
	if (!t || t->destroying || !t->conn || ctx->req_seq != t->menu_req_seq) return;

	DBusMessage *m = dbusmenu_new_get_layout(ctx->service, ctx->menu_path);
	if (!m) return;

	struct menu_ctx *next = calloc(1, sizeof(*next));
	if (!next) {
		dbus_message_unref(m);
		return;
	}
	*next = *ctx;
	next->guard = guard_ref(t->guard);
	curve_dbus_call_async(t->conn, m, on_menu_layout, next, menu_ctx_free);
	dbus_message_unref(m);
}

static void item_open_menu(struct app_tray *t, struct tray_item *it, int x, int y) {
	if (!t->conn || !it->menu_path[0]) return;

	DBusMessage *m = dbusmenu_new_about_to_show(it->service, it->menu_path, 0);
	if (!m) return;

	struct menu_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		dbus_message_unref(m);
		return;
	}
	ctx->guard = guard_ref(t->guard);
	ctx->req_seq = ++t->menu_req_seq;
	curve_dbus_strlcpy(ctx->service, it->service, sizeof(ctx->service));
	curve_dbus_strlcpy(ctx->menu_path, it->menu_path, sizeof(ctx->menu_path));
	ctx->x = x;
	ctx->y = y;

	curve_dbus_call_async(t->conn, m, on_menu_about_to_show, ctx, menu_ctx_free);
	dbus_message_unref(m);
}

/* ------------------------------------------------------------------------ */
/* Connection management                                                    */
/* ------------------------------------------------------------------------ */

static bool try_own_name(DBusConnection *conn, const char *name) {
	DBusError err;
	dbus_error_init(&err);
	int r = dbus_bus_request_name(conn, name, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
	dbus_error_free(&err);
	return r == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER ||
		r == DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER;
}

static void tray_connect(struct app_tray *t) {
	if (t->conn) return;
	t->conn = curve_dbus_open_session();
	if (!t->conn) return;

	dbus_connection_add_filter(t->conn, dbus_filter, t, NULL);

	/* Claim our StatusNotifierHost names. */
	int pid = (int)getpid();
	int inst = g_host_instance++;
	char fdo_host[128];
	if (inst == 0) {
		snprintf(t->host_name, sizeof(t->host_name), "org.kde.StatusNotifierHost-%d", pid);
		snprintf(fdo_host, sizeof(fdo_host), "org.freedesktop.StatusNotifierHost-%d", pid);
	} else {
		snprintf(t->host_name, sizeof(t->host_name), "org.kde.StatusNotifierHost-%d-%d",
			pid, inst);
		snprintf(fdo_host, sizeof(fdo_host), "org.freedesktop.StatusNotifierHost-%d-%d",
			pid, inst);
	}
	try_own_name(t->conn, t->host_name);
	try_own_name(t->conn, fdo_host);

	/* Track vanished clients immediately. */
	curve_dbus_add_match(t->conn,
		"type='signal',interface='" DBUS_IFACE "',member='NameOwnerChanged'");

	/* Try to become the StatusNotifierWatcher (both KDE and freedesktop names). */
	t->owns_kde_watcher = try_own_name(t->conn, KDE_WATCHER);
	t->owns_fdo_watcher = try_own_name(t->conn, FDO_WATCHER);
	t->is_watcher = t->owns_kde_watcher || t->owns_fdo_watcher;

	if (t->is_watcher) {
		emit_watcher_signal_str(t, "StatusNotifierHostRegistered", NULL);
	} else {
		host_register_with_ext_watcher(t);
	}
}

static void tray_disconnect(struct app_tray *t) {
	if (t->conn) {
		dbus_connection_remove_filter(t->conn, dbus_filter, t);
		curve_dbus_close(t->conn);
		t->conn = NULL;
	}
	bool had_visible = app_tray_count(t) > 0;
	t->n_items = 0;
	t->is_watcher = false;
	t->owns_kde_watcher = false;
	t->owns_fdo_watcher = false;
	if (had_visible) notify_change(t);
}

/* ------------------------------------------------------------------------ */
/* Public API (app_tray.h)                                                  */
/* ------------------------------------------------------------------------ */

struct app_tray *app_tray_create(const struct app_tray_callbacks *cb) {
	struct app_tray *t = calloc(1, sizeof(*t));
	if (!t) return NULL;
	if (cb) t->cb = *cb;

	t->guard = calloc(1, sizeof(*t->guard));
	t->icon_cache = tray_icon_cache_create(APP_TRAY_ICON_SIZE);
	if (!t->guard || !t->icon_cache) {
		free(t->guard);
		tray_icon_cache_destroy(t->icon_cache);
		free(t);
		return NULL;
	}
	t->guard->tray = t;
	t->guard->refs = 1;

	tray_connect(t);
	return t;
}

void app_tray_destroy(struct app_tray *t) {
	if (!t) return;
	t->destroying = true;
	t->guard->tray = NULL;

	tray_disconnect(t);

	for (int i = 0; i < MAX_OPEN_MENUS; i++) {
		if (t->open_menus[i]) {
			tray_menu_clear(t->open_menus[i]);
			free(t->open_menus[i]);
			t->open_menus[i] = NULL;
		}
	}
	tray_icon_cache_destroy(t->icon_cache);
	guard_unref(t->guard);
	free(t);
}

int app_tray_get_fd(const struct app_tray *t) {
	return (t && t->conn) ? curve_dbus_fd(t->conn) : -1;
}

void app_tray_dispatch(struct app_tray *t) {
	if (!t || !t->conn) return;
	if (!curve_dbus_pump(t->conn)) tray_disconnect(t);
}

void app_tray_tick(struct app_tray *t) {
	if (!t) return;
	if (!t->conn) tray_connect(t);
	else app_tray_dispatch(t);
}

int app_tray_count(const struct app_tray *t) {
	if (!t) return 0;
	int n = 0;
	for (int i = 0; i < t->n_items; i++) {
		if (item_is_visible(&t->items[i])) n++;
	}
	return n;
}

bool app_tray_item(const struct app_tray *t, int idx, struct app_tray_item_view *out) {
	if (!t || !out || idx < 0) return false;
	int seen = 0;
	for (int i = 0; i < t->n_items; i++) {
		const struct tray_item *it = &t->items[i];
		if (!item_is_visible(it)) continue;
		if (seen == idx) {
			out->id = it->id;
			out->title = it->title;
			out->status = it->status;
			out->icon = it->has_icon ? it->icon : NULL;
			out->icon_w = it->has_icon ? APP_TRAY_ICON_SIZE : 0;
			out->icon_h = it->has_icon ? APP_TRAY_ICON_SIZE : 0;
			return true;
		}
		seen++;
	}
	return false;
}

/* ---- Interactions ---- */

struct activate_ctx {
	struct tray_guard *guard;
	uint64_t seq;
	int x, y;
};

static void activate_ctx_free(void *p) {
	struct activate_ctx *ctx = p;
	if (!ctx) return;
	guard_unref(ctx->guard);
	free(ctx);
}

static void on_activate_reply(DBusMessage *reply, void *user_data) {
	struct activate_ctx *ctx = user_data;
	struct app_tray *t = ctx->guard->tray;
	if (!t || t->destroying) return;

	/* If Activate failed (e.g. UnknownMethod on an AppIndicator), open its menu. */
	if (!reply || dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
		struct tray_item *it = find_by_seq(t, ctx->seq);
		if (it && it->menu_path[0]) item_open_menu(t, it, ctx->x, ctx->y);
	}
}

static void send_xy_method(struct app_tray *t, struct tray_item *it,
		const char *method, int x, int y) {
	if (!t->conn) return;
	DBusMessage *m = dbus_message_new_method_call(it->service, it->path, it->iface, method);
	if (!m) return;
	dbus_int32_t vx = x, vy = y;
	if (dbus_message_append_args(m, DBUS_TYPE_INT32, &vx, DBUS_TYPE_INT32, &vy,
			DBUS_TYPE_INVALID)) {
		dbus_message_set_no_reply(m, TRUE);
		curve_dbus_send(t->conn, m);
	}
	dbus_message_unref(m);
}

void app_tray_activate(struct app_tray *t, int idx, int x, int y) {
	struct tray_item *it = find_by_visible_idx(t, idx);
	if (!it || !t->conn) return;

	if (it->item_is_menu && it->menu_path[0]) {
		item_open_menu(t, it, x, y);
		return;
	}

	DBusMessage *m = dbus_message_new_method_call(it->service, it->path, it->iface, "Activate");
	if (!m) return;
	dbus_int32_t vx = x, vy = y;
	if (!dbus_message_append_args(m, DBUS_TYPE_INT32, &vx, DBUS_TYPE_INT32, &vy,
			DBUS_TYPE_INVALID)) {
		dbus_message_unref(m);
		return;
	}
	struct activate_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		dbus_message_unref(m);
		return;
	}
	ctx->guard = guard_ref(t->guard);
	ctx->seq = it->seq;
	ctx->x = x;
	ctx->y = y;
	curve_dbus_call_async(t->conn, m, on_activate_reply, ctx, activate_ctx_free);
	dbus_message_unref(m);
}

void app_tray_secondary_activate(struct app_tray *t, int idx, int x, int y) {
	struct tray_item *it = find_by_visible_idx(t, idx);
	if (!it || !t->conn) return;
	send_xy_method(t, it, "SecondaryActivate", x, y);
}

void app_tray_context_menu(struct app_tray *t, int idx, int x, int y) {
	struct tray_item *it = find_by_visible_idx(t, idx);
	if (!it || !t->conn) return;
	if (it->menu_path[0]) item_open_menu(t, it, x, y);
	else send_xy_method(t, it, "ContextMenu", x, y);
}

void app_tray_scroll(struct app_tray *t, int idx, int delta, bool vertical) {
	struct tray_item *it = find_by_visible_idx(t, idx);
	if (!it || !t->conn) return;
	DBusMessage *m = dbus_message_new_method_call(it->service, it->path, it->iface, "Scroll");
	if (!m) return;
	dbus_int32_t d = delta;
	const char *orient = vertical ? "vertical" : "horizontal";
	if (dbus_message_append_args(m, DBUS_TYPE_INT32, &d, DBUS_TYPE_STRING, &orient,
			DBUS_TYPE_INVALID)) {
		dbus_message_set_no_reply(m, TRUE);
		curve_dbus_send(t->conn, m);
	}
	dbus_message_unref(m);
}

void app_tray_menu_clicked(struct app_tray *t, struct tray_menu *menu, int32_t item_id) {
	if (!t || !t->conn || !menu || !menu->service[0] || !menu->menu_path[0]) return;
	DBusMessage *m = dbusmenu_new_clicked_event(menu->service, menu->menu_path,
		item_id, (uint32_t)time(NULL));
	if (!m) return;
	dbus_message_set_no_reply(m, TRUE);
	curve_dbus_send(t->conn, m);
	dbus_message_unref(m);
}

void app_tray_menu_close(struct app_tray *t, struct tray_menu *menu) {
	if (!menu) return;
	if (t) {
		for (int i = 0; i < MAX_OPEN_MENUS; i++) {
			if (t->open_menus[i] == menu) {
				t->open_menus[i] = NULL;
				break;
			}
		}
	}
	tray_menu_clear(menu);
	free(menu);
}
