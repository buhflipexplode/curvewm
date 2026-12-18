/* SPDX-License-Identifier: 0BSD */
/*
 * dbusmenu.h - Minimal com.canonical.dbusmenu client used by app_tray.c.
 *
 * StatusNotifierItems publish their context menu as a dbusmenu object (the
 * item's "Menu" property). We only need three calls:
 *
 *   AboutToShow(i id)                     -> b needUpdate   (errors ignored)
 *   GetLayout(i parent, i depth, as props) -> u revision, (ia{sv}av) layout
 *   Event(i id, s eventId, v data, u timestamp)
 *
 * The layout is converted into the plain-C struct tray_menu (tray_menu.h).
 */
#ifndef CURVE_DBUSMENU_H
#define CURVE_DBUSMENU_H

#include <dbus/dbus.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tray_menu.h"

#define DBUSMENU_INTERFACE "com.canonical.dbusmenu"

/* Deepest submenu level we keep (matches tray_menu.stack[]). */
#define DBUSMENU_MAX_DEPTH 8

/* Message builders; the caller sends and unrefs the result (NULL on OOM). */
DBusMessage *dbusmenu_new_about_to_show(const char *service, const char *path, int32_t id);
DBusMessage *dbusmenu_new_get_layout(const char *service, const char *path);
DBusMessage *dbusmenu_new_clicked_event(const char *service, const char *path,
	int32_t id, uint32_t timestamp);

/*
 * Parse a GetLayout reply into menu->items / menu->n_items (the menu must be
 * empty or cleared). The children of the root node (id 0) become the root
 * level. Returns false if the reply is an error or malformed.
 */
bool dbusmenu_parse_layout(DBusMessage *reply, struct tray_menu *menu);

/* "_Open __file" -> "Open _file" (GTK/Qt mnemonic markers removed). */
void dbusmenu_strip_mnemonic(const char *in, char *out, size_t cap);

#endif /* CURVE_DBUSMENU_H */
