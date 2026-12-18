/* SPDX-License-Identifier: 0BSD */
/*
 * sni_test_client.c - Raw libdbus-1 StatusNotifierItem test client.
 *
 * Modes (argv[1]):
 *   kde          - Well-known name org.kde.StatusNotifierItem-<pid>-1,
 *                  registered by bus name; IconPixmap (22x22 green + 16x16 red);
 *                  dbusmenu at /MenuBar with submenu, separator, checkmark,
 *                  disabled item and leaf item. SIGUSR1 -> blue IconPixmap + NewIcon.
 *   appindicator - Registered by object path /org/ayatana/NotificationItem/test;
 *                  IconName + IconThemePath pointing to a temp dir with a real PNG;
 *                  ItemIsMenu = true; menu at /org/ayatana/NotificationItem/test/Menu
 *                  whose AboutToShow returns an error (must be ignored).
 *                  SIGUSR1 -> new PNG + NewIcon.
 *   passive      - Implements org.freedesktop.StatusNotifierItem only; starts
 *                  Status = Passive, no Menu. SIGUSR1 toggles Passive <-> Active
 *                  and emits NewStatus.
 *
 * Every incoming Activate, SecondaryActivate, ContextMenu, Scroll and dbusmenu
 * Event is logged on stdout (line-buffered).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <dbus/dbus.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WATCHER_KDE   "org.kde.StatusNotifierWatcher"
#define WATCHER_FDO   "org.freedesktop.StatusNotifierWatcher"
#define WATCHER_PATH  "/StatusNotifierWatcher"
#define ITEM_KDE      "org.kde.StatusNotifierItem"
#define ITEM_FDO      "org.freedesktop.StatusNotifierItem"
#define PROPS_IFACE   "org.freedesktop.DBus.Properties"
#define MENU_IFACE    "com.canonical.dbusmenu"

enum client_mode {
	MODE_KDE,
	MODE_APPINDICATOR,
	MODE_PASSIVE,
};

struct client_state {
	enum client_mode mode;
	DBusConnection *conn;
	char bus_name[128];
	char item_path[128];
	char item_iface[64];
	char menu_path[128];
	char theme_dir[256];
	char icon_name[64];
	char status[32];
	int icon_variant;
};

static volatile sig_atomic_t g_usr1 = 0;
static volatile sig_atomic_t g_stop = 0;

static void on_usr1(int sig) {
	(void)sig;
	g_usr1++;
}

static void on_term(int sig) {
	(void)sig;
	g_stop = 1;
}

/* ------------------------------------------------------------------------ */
/* Minimal uncompressed RGBA PNG writer (no libpng/zlib needed)             */
/* ------------------------------------------------------------------------ */

static void put_be32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t crc32_buf(const uint8_t *buf, size_t len) {
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < len; i++) {
		crc ^= buf[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
		}
	}
	return ~crc;
}

static uint32_t adler32_buf(const uint8_t *buf, size_t len) {
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < len; i++) {
		a = (a + buf[i]) % 65521u;
		b = (b + a) % 65521u;
	}
	return (b << 16) | a;
}

static bool write_chunk(FILE *f, const char type[4], const uint8_t *data, size_t len) {
	uint8_t hdr[8];
	put_be32(hdr, (uint32_t)len);
	memcpy(hdr + 4, type, 4);

	uint8_t *crc_in = malloc(4 + len);
	if (!crc_in) return false;
	memcpy(crc_in, type, 4);
	if (len > 0) memcpy(crc_in + 4, data, len);
	uint32_t crc = crc32_buf(crc_in, 4 + len);
	free(crc_in);

	uint8_t tail[4];
	put_be32(tail, crc);
	return fwrite(hdr, 1, 8, f) == 8 &&
		(len == 0 || fwrite(data, 1, len, f) == len) &&
		fwrite(tail, 1, 4, f) == 4;
}

static bool write_solid_png(const char *path, int w, int h,
		uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
	size_t stride = 1 + (size_t)w * 4;
	size_t raw_len = (size_t)h * stride;
	uint8_t *raw = malloc(raw_len);
	uint8_t *zbuf = malloc(2 + 5 + raw_len + 4);
	if (!raw || !zbuf) {
		free(raw);
		free(zbuf);
		return false;
	}
	for (int y = 0; y < h; y++) {
		uint8_t *row = raw + (size_t)y * stride;
		row[0] = 0; /* filter: None */
		for (int x = 0; x < w; x++) {
			row[1 + x * 4 + 0] = r;
			row[1 + x * 4 + 1] = g;
			row[1 + x * 4 + 2] = b;
			row[1 + x * 4 + 3] = a;
		}
	}

	/* Zlib header + single uncompressed DEFLATE block + Adler-32. */
	size_t zlen = 0;
	zbuf[zlen++] = 0x78;
	zbuf[zlen++] = 0x01;
	zbuf[zlen++] = 0x01; /* BFINAL=1, BTYPE=00 */
	zbuf[zlen++] = (uint8_t)(raw_len & 0xFF);
	zbuf[zlen++] = (uint8_t)((raw_len >> 8) & 0xFF);
	uint16_t nlen = (uint16_t)~raw_len;
	zbuf[zlen++] = (uint8_t)(nlen & 0xFF);
	zbuf[zlen++] = (uint8_t)((nlen >> 8) & 0xFF);
	memcpy(zbuf + zlen, raw, raw_len);
	zlen += raw_len;
	put_be32(zbuf + zlen, adler32_buf(raw, raw_len));
	zlen += 4;

	FILE *f = fopen(path, "wb");
	bool ok = false;
	if (f) {
		static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
		uint8_t ihdr[13];
		put_be32(ihdr + 0, (uint32_t)w);
		put_be32(ihdr + 4, (uint32_t)h);
		ihdr[8] = 8;  /* 8 bits per channel */
		ihdr[9] = 6;  /* RGBA */
		ihdr[10] = 0;
		ihdr[11] = 0;
		ihdr[12] = 0;
		ok = fwrite(sig, 1, 8, f) == 8 &&
			write_chunk(f, "IHDR", ihdr, sizeof(ihdr)) &&
			write_chunk(f, "IDAT", zbuf, zlen) &&
			write_chunk(f, "IEND", NULL, 0);
		fclose(f);
	}
	free(raw);
	free(zbuf);
	return ok;
}

/* ------------------------------------------------------------------------ */
/* D-Bus encoding helpers                                                   */
/* ------------------------------------------------------------------------ */

static void append_dict_str(DBusMessageIter *dict, const char *key, const char *val) {
	DBusMessageIter ent, var;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
	dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "s", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &val);
	dbus_message_iter_close_container(&ent, &var);
	dbus_message_iter_close_container(dict, &ent);
}

static void append_dict_obj(DBusMessageIter *dict, const char *key, const char *val) {
	DBusMessageIter ent, var;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
	dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "o", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_OBJECT_PATH, &val);
	dbus_message_iter_close_container(&ent, &var);
	dbus_message_iter_close_container(dict, &ent);
}

static void append_dict_bool(DBusMessageIter *dict, const char *key, dbus_bool_t val) {
	DBusMessageIter ent, var;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
	dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "b", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &val);
	dbus_message_iter_close_container(&ent, &var);
	dbus_message_iter_close_container(dict, &ent);
}

static void append_dict_int32(DBusMessageIter *dict, const char *key, dbus_int32_t val) {
	DBusMessageIter ent, var;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
	dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "i", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &val);
	dbus_message_iter_close_container(&ent, &var);
	dbus_message_iter_close_container(dict, &ent);
}

static void append_solid_pixmap(DBusMessageIter *arr, int w, int h,
		uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
	int len = w * h * 4;
	uint8_t *buf = malloc((size_t)len);
	if (!buf) return;
	for (int i = 0; i < w * h; i++) {
		buf[i * 4 + 0] = a;
		buf[i * 4 + 1] = r;
		buf[i * 4 + 2] = g;
		buf[i * 4 + 3] = b;
	}
	DBusMessageIter st, bytes;
	dbus_int32_t vw = w, vh = h;
	dbus_message_iter_open_container(arr, DBUS_TYPE_STRUCT, NULL, &st);
	dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &vw);
	dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &vh);
	dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "y", &bytes);
	dbus_message_iter_append_fixed_array(&bytes, DBUS_TYPE_BYTE, &buf, len);
	dbus_message_iter_close_container(&st, &bytes);
	dbus_message_iter_close_container(arr, &st);
	free(buf);
}

/* ------------------------------------------------------------------------ */
/* SNI item properties & methods                                            */
/* ------------------------------------------------------------------------ */

static void reply_item_getall(struct client_state *st, DBusMessage *msg) {
	const char *iface = NULL;
	DBusError err;
	dbus_error_init(&err);
	if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID)) {
		dbus_error_free(&err);
		return;
	}
	/* Reject the wrong interface so passive mode exercises the fdo fallback. */
	if (iface[0] != '\0' && strcmp(iface, st->item_iface) != 0) {
		DBusMessage *e = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_INTERFACE,
			"Wrong interface");
		if (e) {
			dbus_connection_send(st->conn, e, NULL);
			dbus_message_unref(e);
		}
		return;
	}

	DBusMessage *reply = dbus_message_new_method_return(msg);
	if (!reply) return;
	DBusMessageIter root, dict;
	dbus_message_iter_init_append(reply, &root);
	dbus_message_iter_open_container(&root, DBUS_TYPE_ARRAY, "{sv}", &dict);

	if (st->mode == MODE_KDE) {
		append_dict_str(&dict, "Id", "kde-test");
		append_dict_str(&dict, "Title", "KDE Test");
		append_dict_str(&dict, "Status", st->status);
		append_dict_str(&dict, "IconName", "");
		append_dict_obj(&dict, "Menu", st->menu_path);
		append_dict_bool(&dict, "ItemIsMenu", FALSE);

		DBusMessageIter ent, var, arr;
		const char *k = "IconPixmap";
		dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
		dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k);
		dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "a(iiay)", &var);
		dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "(iiay)", &arr);
		/* 16x16 is red, 22x22 is green (or blue after SIGUSR1): tray must pick 22x22. */
		append_solid_pixmap(&arr, 16, 16, 0xFF, 0xE0, 0x20, 0x20);
		if (st->icon_variant == 0) {
			append_solid_pixmap(&arr, 22, 22, 0xFF, 0x20, 0xA0, 0x40);
		} else {
			append_solid_pixmap(&arr, 22, 22, 0xFF, 0x20, 0x60, 0xF0);
		}
		dbus_message_iter_close_container(&var, &arr);
		dbus_message_iter_close_container(&ent, &var);
		dbus_message_iter_close_container(&dict, &ent);
	} else if (st->mode == MODE_APPINDICATOR) {
		append_dict_str(&dict, "Id", "appindicator-test");
		append_dict_str(&dict, "Title", "AppIndicator Test");
		append_dict_str(&dict, "Status", st->status);
		append_dict_str(&dict, "IconName", st->icon_name);
		append_dict_str(&dict, "IconThemePath", st->theme_dir);
		append_dict_obj(&dict, "Menu", st->menu_path);
		append_dict_bool(&dict, "ItemIsMenu", TRUE);
	} else {
		append_dict_str(&dict, "Id", "passive-test");
		append_dict_str(&dict, "Title", "Passive Test");
		append_dict_str(&dict, "Status", st->status);
		append_dict_str(&dict, "IconName", "nonexistent-svg-only-icon");
		append_dict_bool(&dict, "ItemIsMenu", FALSE);
	}

	dbus_message_iter_close_container(&root, &dict);
	dbus_connection_send(st->conn, reply, NULL);
	dbus_connection_flush(st->conn);
	dbus_message_unref(reply);
}

/* ------------------------------------------------------------------------ */
/* com.canonical.dbusmenu responder                                         */
/* ------------------------------------------------------------------------ */

static void append_leaf_node(DBusMessageIter *av, dbus_int32_t id, const char *label,
		bool enabled, bool separator, const char *toggle_type, int toggle_state) {
	DBusMessageIter var, st, dict, children;
	dbus_message_iter_open_container(av, DBUS_TYPE_VARIANT, "(ia{sv}av)", &var);
	dbus_message_iter_open_container(&var, DBUS_TYPE_STRUCT, NULL, &st);
	dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &id);

	dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "{sv}", &dict);
	if (label) append_dict_str(&dict, "label", label);
	if (!enabled) append_dict_bool(&dict, "enabled", FALSE);
	if (separator) append_dict_str(&dict, "type", "separator");
	if (toggle_type) {
		append_dict_str(&dict, "toggle-type", toggle_type);
		append_dict_int32(&dict, "toggle-state", toggle_state);
	}
	dbus_message_iter_close_container(&st, &dict);

	dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "v", &children);
	dbus_message_iter_close_container(&st, &children);
	dbus_message_iter_close_container(&var, &st);
	dbus_message_iter_close_container(av, &var);
}

static void reply_menu_getlayout(struct client_state *st, DBusMessage *msg) {
	DBusMessage *reply = dbus_message_new_method_return(msg);
	if (!reply) return;

	DBusMessageIter root, node, dict, kids;
	dbus_uint32_t rev = 1;
	dbus_int32_t root_id = 0;

	dbus_message_iter_init_append(reply, &root);
	dbus_message_iter_append_basic(&root, DBUS_TYPE_UINT32, &rev);
	dbus_message_iter_open_container(&root, DBUS_TYPE_STRUCT, NULL, &node);
	dbus_message_iter_append_basic(&node, DBUS_TYPE_INT32, &root_id);
	dbus_message_iter_open_container(&node, DBUS_TYPE_ARRAY, "{sv}", &dict);
	dbus_message_iter_close_container(&node, &dict);

	dbus_message_iter_open_container(&node, DBUS_TYPE_ARRAY, "v", &kids);
	if (st->mode == MODE_KDE) {
		/* Submenu (id 10) with two nested children (11, 12). */
		DBusMessageIter var, sub, sdict, skids;
		dbus_int32_t sid = 10;
		dbus_message_iter_open_container(&kids, DBUS_TYPE_VARIANT, "(ia{sv}av)", &var);
		dbus_message_iter_open_container(&var, DBUS_TYPE_STRUCT, NULL, &sub);
		dbus_message_iter_append_basic(&sub, DBUS_TYPE_INT32, &sid);
		dbus_message_iter_open_container(&sub, DBUS_TYPE_ARRAY, "{sv}", &sdict);
		append_dict_str(&sdict, "label", "_Settings");
		append_dict_str(&sdict, "children-display", "submenu");
		dbus_message_iter_close_container(&sub, &sdict);
		dbus_message_iter_open_container(&sub, DBUS_TYPE_ARRAY, "v", &skids);
		append_leaf_node(&skids, 11, "_Auto__Start", true, false, NULL, 0);
		append_leaf_node(&skids, 12, "Sub _Item", true, false, NULL, 0);
		dbus_message_iter_close_container(&sub, &skids);
		dbus_message_iter_close_container(&var, &sub);
		dbus_message_iter_close_container(&kids, &var);

		/* Separator, checkmark, disabled item, leaf item. */
		append_leaf_node(&kids, 20, NULL, true, true, NULL, 0);
		append_leaf_node(&kids, 30, "_Mute", true, false, "checkmark", 1);
		append_leaf_node(&kids, 40, "Disabled", false, false, NULL, 0);
		append_leaf_node(&kids, 50, "_Quit", true, false, NULL, 0);
	} else {
		append_leaf_node(&kids, 101, "_Open App", true, false, NULL, 0);
	}
	dbus_message_iter_close_container(&node, &kids);
	dbus_message_iter_close_container(&root, &node);

	dbus_connection_send(st->conn, reply, NULL);
	dbus_connection_flush(st->conn);
	dbus_message_unref(reply);
}

/* ------------------------------------------------------------------------ */
/* Message dispatcher                                                       */
/* ------------------------------------------------------------------------ */

static DBusHandlerResult on_message(DBusConnection *conn, DBusMessage *msg, void *data) {
	struct client_state *st = data;
	if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) {
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}
	const char *path = dbus_message_get_path(msg);
	const char *iface = dbus_message_get_interface(msg);
	const char *member = dbus_message_get_member(msg);
	if (!path || !member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	if (strcmp(path, st->item_path) == 0) {
		if (iface && strcmp(iface, PROPS_IFACE) == 0 && strcmp(member, "GetAll") == 0) {
			reply_item_getall(st, msg);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
		if (strcmp(member, "Activate") == 0 || strcmp(member, "SecondaryActivate") == 0 ||
				strcmp(member, "ContextMenu") == 0) {
			dbus_int32_t x = 0, y = 0;
			DBusError err;
			dbus_error_init(&err);
			dbus_message_get_args(msg, &err, DBUS_TYPE_INT32, &x,
				DBUS_TYPE_INT32, &y, DBUS_TYPE_INVALID);
			dbus_error_free(&err);
			if (strcmp(member, "Activate") == 0) {
				if (x == 999 && y == 999) {
					DBusMessage *e = dbus_message_new_error(msg,
						DBUS_ERROR_UNKNOWN_METHOD, "Use menu");
					if (e) {
						dbus_connection_send(conn, e, NULL);
						dbus_connection_flush(conn);
						dbus_message_unref(e);
					}
					return DBUS_HANDLER_RESULT_HANDLED;
				}
				printf("ACTIVATE %d %d\n", x, y);
			} else if (strcmp(member, "SecondaryActivate") == 0) {
				printf("SECONDARY_ACTIVATE %d %d\n", x, y);
			} else {
				printf("CONTEXT_MENU %d %d\n", x, y);
			}
			fflush(stdout);
			if (!dbus_message_get_no_reply(msg)) {
				DBusMessage *r = dbus_message_new_method_return(msg);
				if (r) { dbus_connection_send(conn, r, NULL); dbus_message_unref(r); }
			}
			dbus_connection_flush(conn);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
		if (strcmp(member, "Scroll") == 0) {
			dbus_int32_t delta = 0;
			const char *orient = "";
			DBusError err;
			dbus_error_init(&err);
			dbus_message_get_args(msg, &err, DBUS_TYPE_INT32, &delta,
				DBUS_TYPE_STRING, &orient, DBUS_TYPE_INVALID);
			dbus_error_free(&err);
			printf("SCROLL %d %s\n", delta, orient);
			fflush(stdout);
			if (!dbus_message_get_no_reply(msg)) {
				DBusMessage *r = dbus_message_new_method_return(msg);
				if (r) { dbus_connection_send(conn, r, NULL); dbus_message_unref(r); }
			}
			dbus_connection_flush(conn);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
	}

	if (st->menu_path[0] && strcmp(path, st->menu_path) == 0 &&
			iface && strcmp(iface, MENU_IFACE) == 0) {
		if (strcmp(member, "AboutToShow") == 0) {
			DBusMessage *r;
			if (st->mode == MODE_APPINDICATOR) {
				/* Return an error to verify app_tray ignores AboutToShow errors. */
				r = dbus_message_new_error(msg, DBUS_ERROR_FAILED, "Not implemented");
			} else {
				r = dbus_message_new_method_return(msg);
				dbus_bool_t need = FALSE;
				if (r) dbus_message_append_args(r, DBUS_TYPE_BOOLEAN, &need,
					DBUS_TYPE_INVALID);
			}
			if (r) {
				dbus_connection_send(conn, r, NULL);
				dbus_connection_flush(conn);
				dbus_message_unref(r);
			}
			return DBUS_HANDLER_RESULT_HANDLED;
		}
		if (strcmp(member, "GetLayout") == 0) {
			reply_menu_getlayout(st, msg);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
		if (strcmp(member, "Event") == 0) {
			DBusMessageIter it;
			dbus_int32_t id = -1;
			const char *ev = "";
			if (dbus_message_iter_init(msg, &it) &&
					dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32) {
				dbus_message_iter_get_basic(&it, &id);
				if (dbus_message_iter_next(&it) &&
						dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
					dbus_message_iter_get_basic(&it, &ev);
				}
			}
			printf("EVENT %d %s\n", id, ev);
			fflush(stdout);
			if (!dbus_message_get_no_reply(msg)) {
				DBusMessage *r = dbus_message_new_method_return(msg);
				if (r) { dbus_connection_send(conn, r, NULL); dbus_message_unref(r); }
			}
			dbus_connection_flush(conn);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void handle_usr1_update(struct client_state *st) {
	if (st->mode == MODE_PASSIVE) {
		if (strcmp(st->status, "Passive") == 0) {
			snprintf(st->status, sizeof(st->status), "Active");
		} else {
			snprintf(st->status, sizeof(st->status), "Passive");
		}
		DBusMessage *sig = dbus_message_new_signal(st->item_path, st->item_iface, "NewStatus");
		if (sig) {
			const char *s = st->status;
			dbus_message_append_args(sig, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID);
			dbus_connection_send(st->conn, sig, NULL);
			dbus_connection_flush(st->conn);
			dbus_message_unref(sig);
		}
	} else {
		st->icon_variant++;
		if (st->mode == MODE_APPINDICATOR) {
			snprintf(st->icon_name, sizeof(st->icon_name), "sni-test-icon-%d",
				st->icon_variant);
			char png[384];
			snprintf(png, sizeof(png), "%s/%s.png", st->theme_dir, st->icon_name);
			write_solid_png(png, 24, 24, 0x80, 0x20, 0xC0, 0xFF);
		}
		DBusMessage *sig = dbus_message_new_signal(st->item_path, st->item_iface, "NewIcon");
		if (sig) {
			dbus_connection_send(st->conn, sig, NULL);
			dbus_connection_flush(st->conn);
			dbus_message_unref(sig);
		}
	}
}

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s <kde|appindicator|passive>\n", argv[0]);
		return 2;
	}

	struct client_state st;
	memset(&st, 0, sizeof(st));
	if (strcmp(argv[1], "kde") == 0) {
		st.mode = MODE_KDE;
		snprintf(st.bus_name, sizeof(st.bus_name), "org.kde.StatusNotifierItem-%d-1",
			(int)getpid());
		snprintf(st.item_path, sizeof(st.item_path), "/StatusNotifierItem");
		snprintf(st.item_iface, sizeof(st.item_iface), "%s", ITEM_KDE);
		snprintf(st.menu_path, sizeof(st.menu_path), "/MenuBar");
		snprintf(st.status, sizeof(st.status), "Active");
	} else if (strcmp(argv[1], "appindicator") == 0) {
		st.mode = MODE_APPINDICATOR;
		snprintf(st.item_path, sizeof(st.item_path), "/org/ayatana/NotificationItem/test");
		snprintf(st.item_iface, sizeof(st.item_iface), "%s", ITEM_KDE);
		snprintf(st.menu_path, sizeof(st.menu_path), "/org/ayatana/NotificationItem/test/Menu");
		snprintf(st.status, sizeof(st.status), "Active");
		snprintf(st.icon_name, sizeof(st.icon_name), "sni-test-icon");
		snprintf(st.theme_dir, sizeof(st.theme_dir), "/tmp/p32-sni-test/icons-%d",
			(int)getpid());
		mkdir("/tmp/p32-sni-test", 0700);
		mkdir(st.theme_dir, 0700);
		char png[384];
		snprintf(png, sizeof(png), "%s/%s.png", st.theme_dir, st.icon_name);
		if (!write_solid_png(png, 24, 24, 0xF0, 0x80, 0x10, 0xFF)) {
			fprintf(stderr, "failed to write %s\n", png);
			return 1;
		}
	} else if (strcmp(argv[1], "passive") == 0) {
		st.mode = MODE_PASSIVE;
		snprintf(st.bus_name, sizeof(st.bus_name), "org.freedesktop.StatusNotifierItem-%d-1",
			(int)getpid());
		snprintf(st.item_path, sizeof(st.item_path), "/StatusNotifierItem");
		snprintf(st.item_iface, sizeof(st.item_iface), "%s", ITEM_FDO);
		snprintf(st.status, sizeof(st.status), "Passive");
	} else {
		fprintf(stderr, "unknown mode: %s\n", argv[1]);
		return 2;
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr1;
	sigaction(SIGUSR1, &sa, NULL);
	sa.sa_handler = on_term;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	DBusError err;
	dbus_error_init(&err);
	st.conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!st.conn) {
		fprintf(stderr, "dbus connect failed: %s\n", err.message ? err.message : "?");
		dbus_error_free(&err);
		return 1;
	}
	dbus_connection_set_exit_on_disconnect(st.conn, FALSE);
	dbus_connection_add_filter(st.conn, on_message, &st, NULL);

	if (st.bus_name[0]) {
		dbus_bus_request_name(st.conn, st.bus_name, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
		dbus_error_free(&err);
	}

	/* Register with the watcher (kde/appindicator use org.kde, passive uses org.freedesktop). */
	const char *watcher = (st.mode == MODE_PASSIVE) ? WATCHER_FDO : WATCHER_KDE;
	const char *reg_arg = (st.mode == MODE_APPINDICATOR) ? st.item_path : st.bus_name;
	DBusMessage *reg = dbus_message_new_method_call(watcher, WATCHER_PATH, watcher,
		"RegisterStatusNotifierItem");
	if (!reg || !dbus_message_append_args(reg, DBUS_TYPE_STRING, &reg_arg, DBUS_TYPE_INVALID)) {
		return 1;
	}
	DBusMessage *reply = dbus_connection_send_with_reply_and_block(st.conn, reg, 3000, &err);
	dbus_message_unref(reg);
	if (!reply) {
		fprintf(stderr, "RegisterStatusNotifierItem failed: %s\n",
			err.message ? err.message : "?");
		dbus_error_free(&err);
		return 1;
	}
	dbus_message_unref(reply);

	printf("READY %s\n", argv[1]);
	fflush(stdout);

	while (!g_stop && dbus_connection_get_is_connected(st.conn)) {
		if (g_usr1 > 0) {
			g_usr1--;
			handle_usr1_update(&st);
		}
		dbus_connection_read_write_dispatch(st.conn, 50);
	}

	dbus_connection_close(st.conn);
	dbus_connection_unref(st.conn);
	return 0;
}
