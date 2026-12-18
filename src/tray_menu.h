/* SPDX-License-Identifier: 0BSD */
/*
 * tray_menu.h - Plain-C menu tree used for StatusNotifierItem context menus
 * (com.canonical.dbusmenu layouts), plus a small Matte-Dark popup renderer
 * shared by curvewm (Wayland) and curvewm-x11.
 *
 * app_tray.c fills a struct tray_menu from GetLayout; the compositor draws it
 * with tray_menu_render() into an ARGB buffer and hit-tests clicks with
 * tray_menu_hit(). Submenus are shown "in place": clicking a parent row
 * swaps the visible level and adds a "Back" row at the top.
 */
#ifndef CURVE_TRAY_MENU_H
#define CURVE_TRAY_MENU_H

#include <stdbool.h>
#include <stdint.h>

struct curve_fonts;

enum tray_menu_toggle {
	TRAY_TOGGLE_NONE = 0,
	TRAY_TOGGLE_CHECKMARK,
	TRAY_TOGGLE_RADIO,
};

struct tray_menu_item {
	int32_t id;                     /* dbusmenu item id (sent back in Event) */
	char label[128];                /* mnemonic underscores already removed */
	bool enabled;                   /* default true */
	bool visible;                   /* default true */
	bool separator;                 /* "type" == "separator" */
	enum tray_menu_toggle toggle;   /* "toggle-type" */
	int toggle_state;               /* 0 off, 1 on, -1 indeterminate */
	struct tray_menu_item *children;/* submenu items (NULL if none) */
	int n_children;
};

struct tray_menu {
	/* Root level items (children of dbusmenu id 0). Owned by the menu. */
	struct tray_menu_item *items;
	int n_items;

	/* Which item owns this menu (filled by app_tray.c). */
	char service[128];
	char menu_path[256];

	/* Presentation state, owned by tray_menu.c / the compositor.
	 * stack[depth - 1] is the submenu being shown; depth 0 = root level. */
	const struct tray_menu_item *stack[8];
	int depth;
	int hover;                            /* visible row index or -1 */
};

/* Free all items (recursively) and reset the struct. */
void tray_menu_clear(struct tray_menu *menu);

/* Visible rows at the current level (includes the Back row in submenus). */
int tray_menu_row_count(const struct tray_menu *menu);

/* Popup pixel size for the current level. */
void tray_menu_measure(const struct tray_menu *menu, const struct curve_fonts *fonts,
	int *out_w, int *out_h);

/* Render the current level into an ARGB8888 premultiplied buffer of w x h. */
void tray_menu_render(const struct tray_menu *menu, const struct curve_fonts *fonts,
	int theme, uint32_t *pixels, int w, int h);

/* Row index under (x, y) in popup-local pixels, or -1. */
int tray_menu_hit(const struct tray_menu *menu, const struct curve_fonts *fonts, int x, int y);

/*
 * Activate a visible row. Returns:
 *   - the dbusmenu id (>= 0) of a leaf item the caller must send an Event for
 *     (popup should close);
 *   - -1 if the row only navigated (entered a submenu / Back) and the popup
 *     must be re-measured and redrawn;
 *   - -2 if the row is a separator / disabled (ignore).
 */
int tray_menu_activate_row(struct tray_menu *menu, int row);

#endif /* CURVE_TRAY_MENU_H */
