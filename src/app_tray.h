/* SPDX-License-Identifier: 0BSD */
/*
 * app_tray.h - StatusNotifierItem / AppIndicator tray for the curvewm bar.
 *
 * This module is both the StatusNotifierWatcher (org.kde.* and
 * org.freedesktop.* names on /StatusNotifierWatcher) and the
 * StatusNotifierHost. Applications (KDE SNI, Electron/Chromium, Ayatana
 * AppIndicator, nm-applet, Telegram, Discord, OBS, Steam...) register their
 * items with us; we fetch each item's icon/title/status and keep them
 * current via the NewIcon / NewStatus / NewAttentionIcon / NewTitle signals.
 *
 * Only libdbus-1 and stb_image.h are used. Icons are delivered as 18x18
 * premultiplied ARGB8888 pixels ready to blit into the bar.
 *
 * XEmbed tray icons are handled separately by xembed_tray.c.
 */
#ifndef CURVE_APP_TRAY_H
#define CURVE_APP_TRAY_H

#include <stdbool.h>
#include <stdint.h>

#include "tray_menu.h"

#define APP_TRAY_ICON_SIZE 18
#define APP_TRAY_MAX_ITEMS 32

enum app_tray_status {
	APP_TRAY_PASSIVE = 0,   /* hidden from the bar */
	APP_TRAY_ACTIVE,
	APP_TRAY_ATTENTION,     /* NeedsAttention: show AttentionIcon if any */
};

struct app_tray_item_view {
	const char *id;          /* "Id" property (may be "") */
	const char *title;       /* "Title" property (may be "") */
	enum app_tray_status status;
	/* 18x18 premultiplied ARGB, or NULL when no usable icon was found
	 * (e.g. only an .svg exists): the bar then draws a letter badge. */
	const uint32_t *icon;
	int icon_w, icon_h;
};

struct app_tray;

/*
 * on_change(data): item list, icons or status changed -> redraw the bar.
 * on_menu(data, menu, x, y): a context menu finished loading after
 *   app_tray_context_menu(); the compositor should show it at root (x, y)
 *   and keep the pointer until it calls app_tray_menu_close(). The menu is
 *   owned by app_tray and stays valid until app_tray_menu_close().
 */
struct app_tray_callbacks {
	void (*on_change)(void *data);
	void (*on_menu)(void *data, struct tray_menu *menu, int x, int y);
	void *data;
};

struct app_tray *app_tray_create(const struct app_tray_callbacks *cb);
void app_tray_destroy(struct app_tray *t);

/* Session-bus fd to poll for POLLIN (-1 while not connected). May change
 * after app_tray_tick() reconnects. */
int app_tray_get_fd(const struct app_tray *t);
void app_tray_dispatch(struct app_tray *t);   /* fd readable; never blocks */
void app_tray_tick(struct app_tray *t);       /* ~1 Hz: reconnect + pump */

/* Visible items (Status != Passive) in registration order. */
int app_tray_count(const struct app_tray *t);
bool app_tray_item(const struct app_tray *t, int idx, struct app_tray_item_view *out);

/* Interactions on visible item idx; (x, y) are root/global coordinates. */
void app_tray_activate(struct app_tray *t, int idx, int x, int y);           /* left   */
void app_tray_secondary_activate(struct app_tray *t, int idx, int x, int y); /* middle */
void app_tray_context_menu(struct app_tray *t, int idx, int x, int y);       /* right  */
void app_tray_scroll(struct app_tray *t, int idx, int delta, bool vertical);

/* The popup sent us a leaf item: send dbusmenu Event(id, "clicked"). */
void app_tray_menu_clicked(struct app_tray *t, struct tray_menu *menu, int32_t item_id);
/* Popup closed (with or without a click): release the menu. */
void app_tray_menu_close(struct app_tray *t, struct tray_menu *menu);

#endif /* CURVE_APP_TRAY_H */
