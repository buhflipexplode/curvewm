/* SPDX-License-Identifier: 0BSD */
/*
 * dbusmenu.c - Minimal com.canonical.dbusmenu client (see dbusmenu.h) and
 * tray_menu_clear(). The renderer half of tray_menu.h lives in tray_menu.c.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "dbusmenu.h"

#include <stdlib.h>
#include <string.h>

#include "dbus_util.h"

/* ------------------------------------------------------------------------ */
/* tray_menu_clear                                                          */
/* ------------------------------------------------------------------------ */

static void free_items(struct tray_menu_item *items, int n) {
	if (!items) return;
	for (int i = 0; i < n; i++) free_items(items[i].children, items[i].n_children);
	free(items);
}

void tray_menu_clear(struct tray_menu *menu) {
	if (!menu) return;
	free_items(menu->items, menu->n_items);
	memset(menu, 0, sizeof(*menu));
	menu->hover = -1;
}

/* ------------------------------------------------------------------------ */
/* Message builders                                                         */
/* ------------------------------------------------------------------------ */

DBusMessage *dbusmenu_new_about_to_show(const char *service, const char *path, int32_t id) {
	DBusMessage *m = dbus_message_new_method_call(service, path, DBUSMENU_INTERFACE,
		"AboutToShow");
	if (!m) return NULL;
	dbus_int32_t v = id;
	if (!dbus_message_append_args(m, DBUS_TYPE_INT32, &v, DBUS_TYPE_INVALID)) {
		dbus_message_unref(m);
		return NULL;
	}
	return m;
}

DBusMessage *dbusmenu_new_get_layout(const char *service, const char *path) {
	DBusMessage *m = dbus_message_new_method_call(service, path, DBUSMENU_INTERFACE,
		"GetLayout");
	if (!m) return NULL;

	/* GetLayout(parentId = 0, recursionDepth = -1 (everything), []) */
	DBusMessageIter it, arr;
	dbus_int32_t parent = 0, depth = -1;
	dbus_message_iter_init_append(m, &it);
	bool ok = dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &parent) &&
		dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &depth) &&
		dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr) &&
		dbus_message_iter_close_container(&it, &arr);
	if (!ok) {
		dbus_message_unref(m);
		return NULL;
	}
	return m;
}

DBusMessage *dbusmenu_new_clicked_event(const char *service, const char *path,
		int32_t id, uint32_t timestamp) {
	DBusMessage *m = dbus_message_new_method_call(service, path, DBUSMENU_INTERFACE, "Event");
	if (!m) return NULL;

	/* Event(id, "clicked", <int32 0>, timestamp) */
	DBusMessageIter it, var;
	dbus_int32_t v_id = id, zero = 0;
	dbus_uint32_t v_ts = timestamp;
	const char *event = "clicked";
	dbus_message_iter_init_append(m, &it);
	bool ok = dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &v_id) &&
		dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &event) &&
		dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "i", &var) &&
		dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &zero) &&
		dbus_message_iter_close_container(&it, &var) &&
		dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &v_ts);
	if (!ok) {
		dbus_message_unref(m);
		return NULL;
	}
	return m;
}

/* ------------------------------------------------------------------------ */
/* Labels                                                                   */
/* ------------------------------------------------------------------------ */

void dbusmenu_strip_mnemonic(const char *in, char *out, size_t cap) {
	size_t o = 0;
	if (!out || cap == 0) return;
	if (!in) in = "";

	for (size_t i = 0; in[i] != '\0'; i++) {
		char c = in[i];
		if (c == '_') {
			if (in[i + 1] == '_') {
				i++;          /* "__" is a literal underscore */
			} else {
				continue;     /* single "_" marks the mnemonic: drop it */
			}
		}
		if (o + 1 >= cap) break;
		out[o++] = c;
	}

	/* If we ran out of room, do not leave half a UTF-8 sequence behind. */
	if (o + 1 >= cap && o > 0) {
		size_t start = o;
		while (start > 0 && ((unsigned char)out[start - 1] & 0xC0) == 0x80) start--;
		if (start > 0) {
			unsigned char lead = (unsigned char)out[start - 1];
			size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
			if (o - (start - 1) < need) o = start - 1;
		}
	}
	out[o] = '\0';
}

/* ------------------------------------------------------------------------ */
/* Layout parsing                                                           */
/* ------------------------------------------------------------------------ */

static bool parse_node(DBusMessageIter *node, struct tray_menu_item *item, int depth);

/* Apply one entry of the a{sv} property dictionary to item. */
static void apply_property(struct tray_menu_item *item, const char *key, DBusMessageIter *var) {
	char s[256];
	bool b;
	int64_t n;

	if (strcmp(key, "label") == 0) {
		if (curve_dbus_variant_string(var, s, sizeof(s))) {
			dbusmenu_strip_mnemonic(s, item->label, sizeof(item->label));
		}
	} else if (strcmp(key, "enabled") == 0) {
		if (curve_dbus_variant_bool(var, &b)) item->enabled = b;
	} else if (strcmp(key, "visible") == 0) {
		if (curve_dbus_variant_bool(var, &b)) item->visible = b;
	} else if (strcmp(key, "type") == 0) {
		if (curve_dbus_variant_string(var, s, sizeof(s))) {
			item->separator = strcmp(s, "separator") == 0;
		}
	} else if (strcmp(key, "toggle-type") == 0) {
		if (curve_dbus_variant_string(var, s, sizeof(s))) {
			if (strcmp(s, "checkmark") == 0) item->toggle = TRAY_TOGGLE_CHECKMARK;
			else if (strcmp(s, "radio") == 0) item->toggle = TRAY_TOGGLE_RADIO;
			else item->toggle = TRAY_TOGGLE_NONE;
		}
	} else if (strcmp(key, "toggle-state") == 0) {
		if (curve_dbus_variant_int64(var, &n)) {
			item->toggle_state = n == 0 ? 0 : n == 1 ? 1 : -1;
		}
	}
	/* "children-display" = "submenu" needs no field: an item is a submenu
	 * exactly when it has children, which we read from the layout itself. */
}

/* Parse the a{sv} property dictionary of one node. */
static void parse_properties(DBusMessageIter *dict, struct tray_menu_item *item) {
	DBusMessageIter arr;
	dbus_message_iter_recurse(dict, &arr);
	while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
		DBusMessageIter entry;
		const char *key = NULL;
		dbus_message_iter_recurse(&arr, &entry);
		if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
			dbus_message_iter_get_basic(&entry, &key);
			if (dbus_message_iter_next(&entry) && key) apply_property(item, key, &entry);
		}
		dbus_message_iter_next(&arr);
	}
}

/* Parse the "av" children array (each variant holds an (ia{sv}av) node). */
static void parse_children(DBusMessageIter *av, struct tray_menu_item *parent, int depth) {
	DBusMessageIter arr;
	int count = 0;

	/* First pass: count so we can allocate once. */
	dbus_message_iter_recurse(av, &arr);
	while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_VARIANT) {
		count++;
		dbus_message_iter_next(&arr);
	}
	if (count == 0 || depth > DBUSMENU_MAX_DEPTH) return;

	parent->children = calloc((size_t)count, sizeof(*parent->children));
	if (!parent->children) return;

	dbus_message_iter_recurse(av, &arr);
	while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_VARIANT) {
		DBusMessageIter var;
		dbus_message_iter_recurse(&arr, &var);
		struct tray_menu_item *child = &parent->children[parent->n_children];
		if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRUCT &&
				parse_node(&var, child, depth)) {
			parent->n_children++;
		}
		dbus_message_iter_next(&arr);
	}
	if (parent->n_children == 0) {
		free(parent->children);
		parent->children = NULL;
	}
}

/* Parse one (ia{sv}av) node; depth 0 is the root. */
static bool parse_node(DBusMessageIter *node, struct tray_menu_item *item, int depth) {
	DBusMessageIter st;
	dbus_int32_t id = 0;

	memset(item, 0, sizeof(*item));
	item->enabled = true;
	item->visible = true;

	dbus_message_iter_recurse(node, &st);
	if (dbus_message_iter_get_arg_type(&st) != DBUS_TYPE_INT32) return false;
	dbus_message_iter_get_basic(&st, &id);
	item->id = id;

	if (!dbus_message_iter_next(&st) || dbus_message_iter_get_arg_type(&st) != DBUS_TYPE_ARRAY) {
		return false;
	}
	parse_properties(&st, item);

	if (dbus_message_iter_next(&st) && dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY) {
		parse_children(&st, item, depth + 1);
	}
	return true;
}

bool dbusmenu_parse_layout(DBusMessage *reply, struct tray_menu *menu) {
	DBusMessageIter it;
	struct tray_menu_item root;

	if (!reply || !menu || dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN) {
		return false;
	}
	/* u revision, (ia{sv}av) layout */
	if (!dbus_message_iter_init(reply, &it) ||
			dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32 ||
			!dbus_message_iter_next(&it) ||
			dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRUCT) {
		return false;
	}
	if (!parse_node(&it, &root, 0)) return false;

	/* The root node itself is never shown: its children are the menu. */
	menu->items = root.children;
	menu->n_items = root.n_children;
	return true;
}
