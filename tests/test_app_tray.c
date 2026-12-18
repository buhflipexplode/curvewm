/* SPDX-License-Identifier: 0BSD */
/*
 * test_app_tray.c - Headless integration test for app_tray / dbusmenu / tray_icon.
 *
 * Must be executed inside an isolated dbus-run-session (see test_app_tray.sh).
 * Drives app_tray_* through a poll() loop on app_tray_get_fd() while spawning
 * sni_test_client instances in kde, appindicator and passive modes.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "app_tray.h"
#include "dbus_util.h"
#include "dbusmenu.h"
#include "tray_icon.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...) do { \
	g_checks++; \
	if (!(cond)) { \
		g_failures++; \
		fprintf(stderr, "FAIL (%s:%d): ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
	} \
} while (0)

struct harness_state {
	int change_count;
	struct tray_menu *last_menu;
	int last_menu_x, last_menu_y;
	int menu_count;
};

static void on_change(void *data) {
	struct harness_state *hs = data;
	hs->change_count++;
}

static void on_menu(void *data, struct tray_menu *menu, int x, int y) {
	struct harness_state *hs = data;
	hs->last_menu = menu;
	hs->last_menu_x = x;
	hs->last_menu_y = y;
	hs->menu_count++;
}

struct child_proc {
	pid_t pid;
	int out_fd;
	char buf[4096];
	size_t len;
};

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static bool spawn_client(struct child_proc *c, const char *bin, const char *mode) {
	memset(c, 0, sizeof(*c));
	c->out_fd = -1;
	int pfd[2];
	if (pipe(pfd) != 0) return false;

	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return false;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		close(pfd[1]);
		execl(bin, bin, mode, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	c->pid = pid;
	c->out_fd = pfd[0];
	return true;
}

static void stop_client(struct child_proc *c) {
	if (c->pid > 0) {
		kill(c->pid, SIGTERM);
		int status = 0;
		waitpid(c->pid, &status, 0);
		c->pid = 0;
	}
	if (c->out_fd >= 0) {
		close(c->out_fd);
		c->out_fd = -1;
	}
}

static void drain_child(struct child_proc *c) {
	if (!c || c->out_fd < 0) return;
	for (;;) {
		if (c->len + 1 >= sizeof(c->buf)) break;
		ssize_t n = read(c->out_fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
		if (n <= 0) break;
		c->len += (size_t)n;
		c->buf[c->len] = '\0';
	}
}

static void pump_once(struct app_tray *t1, struct app_tray *t2,
		struct child_proc *c1, struct child_proc *c2, struct child_proc *c3, int timeout_ms) {
	struct pollfd fds[5];
	int nfds = 0;
	int idx_t1 = -1, idx_t2 = -1;

	if (t1 && app_tray_get_fd(t1) >= 0) {
		idx_t1 = nfds;
		fds[nfds].fd = app_tray_get_fd(t1);
		fds[nfds].events = POLLIN;
		nfds++;
	}
	if (t2 && app_tray_get_fd(t2) >= 0) {
		idx_t2 = nfds;
		fds[nfds].fd = app_tray_get_fd(t2);
		fds[nfds].events = POLLIN;
		nfds++;
	}
	struct child_proc *cs[3] = { c1, c2, c3 };
	int idx_c[3] = { -1, -1, -1 };
	for (int i = 0; i < 3; i++) {
		if (cs[i] && cs[i]->out_fd >= 0) {
			idx_c[i] = nfds;
			fds[nfds].fd = cs[i]->out_fd;
			fds[nfds].events = POLLIN;
			nfds++;
		}
	}

	poll(fds, (nfds_t)nfds, timeout_ms);
	if (idx_t1 >= 0 && (fds[idx_t1].revents & (POLLIN | POLLHUP | POLLERR))) {
		app_tray_dispatch(t1);
	}
	if (idx_t2 >= 0 && (fds[idx_t2].revents & (POLLIN | POLLHUP | POLLERR))) {
		app_tray_dispatch(t2);
	}
	for (int i = 0; i < 3; i++) {
		if (idx_c[i] >= 0 && (fds[idx_c[i]].revents & POLLIN)) drain_child(cs[i]);
	}
	/* Always dispatch once in case messages were already queued in libdbus. */
	if (t1) app_tray_dispatch(t1);
	if (t2) app_tray_dispatch(t2);
}

static bool wait_for_count(struct app_tray *t, struct child_proc *c1, struct child_proc *c2,
		struct child_proc *c3, int want, int timeout_ms) {
	double end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		if (app_tray_count(t) == want) return true;
		pump_once(t, NULL, c1, c2, c3, 25);
	}
	return app_tray_count(t) == want;
}

static bool wait_for_log(struct app_tray *t, struct child_proc *c, const char *needle,
		int timeout_ms) {
	double end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		drain_child(c);
		if (strstr(c->buf, needle) != NULL) return true;
		pump_once(t, NULL, c, NULL, NULL, 25);
	}
	drain_child(c);
	return strstr(c->buf, needle) != NULL;
}

static int find_item_idx(const struct app_tray *t, const char *id) {
	int n = app_tray_count(t);
	for (int i = 0; i < n; i++) {
		struct app_tray_item_view v;
		if (app_tray_item(t, i, &v) && strcmp(v.id, id) == 0) return i;
	}
	return -1;
}

static bool pixel_close(uint32_t px, uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
	int da = (int)((px >> 24) & 0xFF) - (int)a;
	int dr = (int)((px >> 16) & 0xFF) - (int)r;
	int dg = (int)((px >> 8) & 0xFF) - (int)g;
	int db = (int)(px & 0xFF) - (int)b;
	return da >= -2 && da <= 2 && dr >= -2 && dr <= 2 && dg >= -2 && dg <= 2 && db >= -2 && db <= 2;
}

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s /path/to/sni_test_client\n", argv[0]);
		return 2;
	}
	const char *client_bin = argv[1];

	/* 0. Unit check mnemonic stripping. */
	char stripped[64];
	dbusmenu_strip_mnemonic("_Open __file", stripped, sizeof(stripped));
	CHECK(strcmp(stripped, "Open _file") == 0, "mnemonic strip got '%s'", stripped);

	struct harness_state hs;
	memset(&hs, 0, sizeof(hs));
	struct app_tray_callbacks cb = {
		.on_change = on_change,
		.on_menu = on_menu,
		.data = &hs,
	};

	struct app_tray *t = app_tray_create(&cb);
	CHECK(t != NULL, "app_tray_create failed");
	CHECK(app_tray_get_fd(t) >= 0, "app_tray_get_fd returned %d", app_tray_get_fd(t));
	CHECK(app_tray_count(t) == 0, "initial count expected 0, got %d", app_tray_count(t));

	struct child_proc c_kde = {0}, c_app = {0}, c_pas = {0};
	c_kde.out_fd = c_app.out_fd = c_pas.out_fd = -1;

	/* 1. Start KDE item (well-known bus name + 22x22 green / 16x16 red IconPixmap). */
	CHECK(spawn_client(&c_kde, client_bin, "kde"), "spawn kde failed");
	CHECK(wait_for_count(t, &c_kde, NULL, NULL, 1, 3000), "kde item did not appear");
	int kde_idx = find_item_idx(t, "kde-test");
	CHECK(kde_idx >= 0, "kde-test item missing");
	if (kde_idx >= 0) {
		struct app_tray_item_view v;
		CHECK(app_tray_item(t, kde_idx, &v), "app_tray_item(kde) failed");
		CHECK(strcmp(v.title, "KDE Test") == 0, "kde title '%s'", v.title);
		CHECK(v.status == APP_TRAY_ACTIVE, "kde status %d", v.status);
		CHECK(v.icon != NULL && v.icon_w == 18 && v.icon_h == 18, "kde icon missing");
		if (v.icon) {
			uint32_t mid = v.icon[9 * 18 + 9];
			CHECK(pixel_close(mid, 0xFF, 0x20, 0xA0, 0x40),
				"kde icon expected green 22x22 pixmap, got 0x%08X", mid);
		}
	}

	/* 2. Start AppIndicator item (object-path registration + PNG via IconThemePath). */
	CHECK(spawn_client(&c_app, client_bin, "appindicator"), "spawn appindicator failed");
	CHECK(wait_for_count(t, &c_kde, &c_app, NULL, 2, 3000), "appindicator item did not appear");
	int app_idx = find_item_idx(t, "appindicator-test");
	CHECK(app_idx >= 0, "appindicator-test item missing");
	if (app_idx >= 0) {
		struct app_tray_item_view v;
		CHECK(app_tray_item(t, app_idx, &v), "app_tray_item(appindicator) failed");
		CHECK(v.icon != NULL && v.icon_w == 18 && v.icon_h == 18, "appindicator icon missing");
		if (v.icon) {
			uint32_t mid = v.icon[9 * 18 + 9];
			CHECK(pixel_close(mid, 0xFF, 0xF0, 0x80, 0x10),
				"appindicator icon expected orange PNG, got 0x%08X", mid);
		}
	}

	/* 3. Start Passive item (must stay hidden and must not trigger on_change). */
	int changes_before_passive = hs.change_count;
	CHECK(spawn_client(&c_pas, client_bin, "passive"), "spawn passive failed");
	CHECK(wait_for_log(t, &c_pas, "READY passive", 3000), "passive client not ready");
	for (int i = 0; i < 6; i++) pump_once(t, NULL, &c_kde, &c_app, &c_pas, 25);
	CHECK(app_tray_count(t) == 2, "passive item should be hidden, count=%d", app_tray_count(t));
	CHECK(hs.change_count == changes_before_passive,
		"on_change fired for hidden passive item (%d -> %d)",
		changes_before_passive, hs.change_count);

	/* 4. SIGUSR1 on passive flips Status -> Active via NewStatus (fdo iface). */
	kill(c_pas.pid, SIGUSR1);
	CHECK(wait_for_count(t, &c_kde, &c_app, &c_pas, 3, 3000), "passive item did not become active");
	int pas_idx = find_item_idx(t, "passive-test");
	CHECK(pas_idx >= 0, "passive-test missing after NewStatus(Active)");
	if (pas_idx >= 0) {
		struct app_tray_item_view v;
		CHECK(app_tray_item(t, pas_idx, &v), "app_tray_item(passive) failed");
		CHECK(v.icon == NULL && v.icon_w == 0 && v.icon_h == 0,
			"expected NULL icon for missing/non-PNG icon");
	}

	/* 5. SIGUSR1 on kde updates IconPixmap to blue via NewIcon. */
	int changes_before_icon = hs.change_count;
	kill(c_kde.pid, SIGUSR1);
	double end = now_ms() + 3000;
	while (now_ms() < end && hs.change_count == changes_before_icon) {
		pump_once(t, NULL, &c_kde, &c_app, &c_pas, 25);
	}
	CHECK(hs.change_count > changes_before_icon, "NewIcon did not fire on_change");
	kde_idx = find_item_idx(t, "kde-test");
	if (kde_idx >= 0) {
		struct app_tray_item_view v;
		app_tray_item(t, kde_idx, &v);
		uint32_t mid = v.icon ? v.icon[9 * 18 + 9] : 0;
		CHECK(pixel_close(mid, 0xFF, 0x20, 0x60, 0xF0),
			"kde icon expected blue after NewIcon, got 0x%08X", mid);
	}

	/* 6. Right-click KDE item -> dbusmenu GetLayout parsed + Event click. */
	int prev_menus = hs.menu_count;
	app_tray_context_menu(t, kde_idx, 123, 45);
	end = now_ms() + 3000;
	while (now_ms() < end && hs.menu_count == prev_menus) {
		pump_once(t, NULL, &c_kde, &c_app, &c_pas, 25);
	}
	CHECK(hs.menu_count == prev_menus + 1 && hs.last_menu != NULL, "kde menu did not load");
	if (hs.last_menu) {
		struct tray_menu *m = hs.last_menu;
		CHECK(hs.last_menu_x == 123 && hs.last_menu_y == 45, "menu coords mismatch");
		CHECK(m->n_items == 5, "expected 5 root menu items, got %d", m->n_items);
		if (m->n_items == 5) {
			CHECK(m->items[0].id == 10 && strcmp(m->items[0].label, "Settings") == 0,
				"item[0] id=%d label='%s'", m->items[0].id, m->items[0].label);
			CHECK(m->items[0].n_children == 2, "submenu children=%d", m->items[0].n_children);
			if (m->items[0].n_children == 2) {
				CHECK(m->items[0].children[0].id == 11 &&
					strcmp(m->items[0].children[0].label, "Auto_Start") == 0,
					"sub[0] id=%d label='%s'",
					m->items[0].children[0].id, m->items[0].children[0].label);
				CHECK(m->items[0].children[1].id == 12 &&
					strcmp(m->items[0].children[1].label, "Sub Item") == 0,
					"sub[1] id=%d label='%s'",
					m->items[0].children[1].id, m->items[0].children[1].label);
			}
			CHECK(m->items[1].id == 20 && m->items[1].separator, "item[1] not separator");
			CHECK(m->items[2].id == 30 && strcmp(m->items[2].label, "Mute") == 0 &&
				m->items[2].toggle == TRAY_TOGGLE_CHECKMARK && m->items[2].toggle_state == 1,
				"item[2] checkmark mismatch");
			CHECK(m->items[3].id == 40 && !m->items[3].enabled, "item[3] should be disabled");
			CHECK(m->items[4].id == 50 && strcmp(m->items[4].label, "Quit") == 0 &&
				m->items[4].enabled, "item[4] Quit mismatch");
		}
		app_tray_menu_clicked(t, m, 11);
		CHECK(wait_for_log(t, &c_kde, "EVENT 11 clicked", 3000),
			"kde client did not receive EVENT 11 clicked");
		app_tray_menu_close(t, m);
		hs.last_menu = NULL;
	}

	/* 7. Activate, SecondaryActivate and Scroll on KDE item. */
	app_tray_activate(t, kde_idx, 100, 200);
	CHECK(wait_for_log(t, &c_kde, "ACTIVATE 100 200", 3000), "missing ACTIVATE");
	app_tray_secondary_activate(t, kde_idx, 101, 201);
	CHECK(wait_for_log(t, &c_kde, "SECONDARY_ACTIVATE 101 201", 3000),
		"missing SECONDARY_ACTIVATE");
	app_tray_scroll(t, kde_idx, 120, true);
	CHECK(wait_for_log(t, &c_kde, "SCROLL 120 vertical", 3000), "missing vertical SCROLL");
	app_tray_scroll(t, kde_idx, -60, false);
	CHECK(wait_for_log(t, &c_kde, "SCROLL -60 horizontal", 3000), "missing horizontal SCROLL");

	/* 7b. Activate returning UnknownMethod falls back to opening the dbusmenu. */
	prev_menus = hs.menu_count;
	app_tray_activate(t, kde_idx, 999, 999);
	end = now_ms() + 3000;
	while (now_ms() < end && hs.menu_count == prev_menus) {
		pump_once(t, NULL, &c_kde, &c_app, &c_pas, 25);
	}
	CHECK(hs.menu_count == prev_menus + 1 && hs.last_menu != NULL,
		"Activate UnknownMethod did not fall back to menu");
	if (hs.last_menu) {
		CHECK(hs.last_menu_x == 999 && hs.last_menu_y == 999, "fallback menu coords");
		app_tray_menu_close(t, hs.last_menu);
		hs.last_menu = NULL;
	}

	/* 8. Left-click on ItemIsMenu item opens menu (even with AboutToShow error). */
	app_idx = find_item_idx(t, "appindicator-test");
	prev_menus = hs.menu_count;
	app_tray_activate(t, app_idx, 300, 400);
	end = now_ms() + 3000;
	while (now_ms() < end && hs.menu_count == prev_menus) {
		pump_once(t, NULL, &c_kde, &c_app, &c_pas, 25);
	}
	CHECK(hs.menu_count == prev_menus + 1 && hs.last_menu != NULL,
		"ItemIsMenu left-click did not open menu");
	if (hs.last_menu) {
		CHECK(hs.last_menu_x == 300 && hs.last_menu_y == 400, "appindicator menu coords");
		CHECK(hs.last_menu->n_items == 1 && hs.last_menu->items[0].id == 101 &&
			strcmp(hs.last_menu->items[0].label, "Open App") == 0,
			"appindicator menu item mismatch");
		app_tray_menu_clicked(t, hs.last_menu, 101);
		CHECK(wait_for_log(t, &c_app, "EVENT 101 clicked", 3000),
			"appindicator did not receive EVENT 101");
		app_tray_menu_close(t, hs.last_menu);
		hs.last_menu = NULL;
	}

	/* 9. ContextMenu fallback on item without dbusmenu (passive-test). */
	pas_idx = find_item_idx(t, "passive-test");
	app_tray_context_menu(t, pas_idx, 50, 60);
	CHECK(wait_for_log(t, &c_pas, "CONTEXT_MENU 50 60", 3000), "missing CONTEXT_MENU");

	/* 10. Host-only fallback mode: second app_tray reads RegisteredStatusNotifierItems. */
	struct harness_state hs2;
	memset(&hs2, 0, sizeof(hs2));
	struct app_tray_callbacks cb2 = { .on_change = on_change, .data = &hs2 };
	struct app_tray *t2 = app_tray_create(&cb2);
	CHECK(t2 != NULL && app_tray_get_fd(t2) >= 0, "host-only app_tray_create failed");
	end = now_ms() + 3000;
	while (now_ms() < end && app_tray_count(t2) < 3) {
		pump_once(t, t2, &c_kde, &c_app, &c_pas, 25);
	}
	CHECK(app_tray_count(t2) == 3, "host-only mode saw %d items (expected 3)",
		app_tray_count(t2));
	app_tray_destroy(t2);

	/* 10b. Verify watcher Introspect XML and Properties.GetAll over D-Bus. */
	{
		DBusConnection *probe = curve_dbus_open_session();
		CHECK(probe != NULL, "probe session connect failed");
		if (probe) {
			DBusMessage *m = dbus_message_new_method_call(
				"org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
				"org.freedesktop.DBus.Introspectable", "Introspect");
			DBusPendingCall *pc = NULL;
			dbus_connection_send_with_reply(probe, m, &pc, 2000);
			dbus_connection_flush(probe);
			dbus_message_unref(m);
			end = now_ms() + 2000;
			while (pc && !dbus_pending_call_get_completed(pc) && now_ms() < end) {
				pump_once(t, NULL, NULL, NULL, NULL, 10);
				dbus_connection_read_write_dispatch(probe, 10);
			}
			DBusMessage *r = pc ? dbus_pending_call_steal_reply(pc) : NULL;
			if (pc) dbus_pending_call_unref(pc);
			const char *xml = NULL;
			CHECK(r && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
				dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &xml,
					DBUS_TYPE_INVALID) &&
				xml && strstr(xml, "org.kde.StatusNotifierWatcher") != NULL &&
				strstr(xml, "org.freedesktop.StatusNotifierWatcher") != NULL,
				"watcher Introspect XML missing expected interfaces");
			if (r) dbus_message_unref(r);

			const char *wiface = "org.kde.StatusNotifierWatcher";
			m = dbus_message_new_method_call(wiface, "/StatusNotifierWatcher",
				"org.freedesktop.DBus.Properties", "GetAll");
			dbus_message_append_args(m, DBUS_TYPE_STRING, &wiface, DBUS_TYPE_INVALID);
			pc = NULL;
			dbus_connection_send_with_reply(probe, m, &pc, 2000);
			dbus_connection_flush(probe);
			dbus_message_unref(m);
			end = now_ms() + 2000;
			while (pc && !dbus_pending_call_get_completed(pc) && now_ms() < end) {
				pump_once(t, NULL, NULL, NULL, NULL, 10);
				dbus_connection_read_write_dispatch(probe, 10);
			}
			r = pc ? dbus_pending_call_steal_reply(pc) : NULL;
			if (pc) dbus_pending_call_unref(pc);
			bool saw_host = false, saw_proto = false, saw_items = false;
			if (r && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN) {
				DBusMessageIter it, dict;
				if (dbus_message_iter_init(r, &it) &&
						dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
					dbus_message_iter_recurse(&it, &dict);
					while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
						DBusMessageIter ent;
						const char *k = NULL;
						dbus_message_iter_recurse(&dict, &ent);
						dbus_message_iter_get_basic(&ent, &k);
						dbus_message_iter_next(&ent);
						if (k && strcmp(k, "IsStatusNotifierHostRegistered") == 0) {
							bool b = false;
							saw_host = curve_dbus_variant_bool(&ent, &b) && b;
						} else if (k && strcmp(k, "ProtocolVersion") == 0) {
							int64_t v = -1;
							saw_proto = curve_dbus_variant_int64(&ent, &v) && v == 0;
						} else if (k && strcmp(k, "RegisteredStatusNotifierItems") == 0) {
							saw_items = true;
						}
						dbus_message_iter_next(&dict);
					}
				}
			}
			if (r) dbus_message_unref(r);
			CHECK(saw_host && saw_proto && saw_items,
				"watcher GetAll failed (host=%d proto=%d items=%d)",
				saw_host, saw_proto, saw_items);
			curve_dbus_close(probe);
		}
	}

	/* 10c. System theme / pixmaps icon lookup sanity check. */
	{
		struct tray_icon_cache *ic = tray_icon_cache_create(APP_TRAY_ICON_SIZE);
		uint32_t px[APP_TRAY_ICON_SIZE * APP_TRAY_ICON_SIZE];
		CHECK(ic != NULL, "tray_icon_cache_create failed");
		if (ic && access("/usr/share/pixmaps/htop.png", R_OK) == 0) {
			CHECK(tray_icon_cache_lookup(ic, "htop", NULL, px),
				"expected htop.png lookup from /usr/share/pixmaps");
		}
		if (ic) {
			CHECK(!tray_icon_cache_lookup(ic, "does-not-exist-xyz", NULL, px),
				"missing icon should return false");
			tray_icon_cache_destroy(ic);
		}
	}

	/* 11. Client exits remove items immediately via NameOwnerChanged. */
	stop_client(&c_app);
	CHECK(wait_for_count(t, &c_kde, NULL, &c_pas, 2, 3000),
		"appindicator exit did not remove item (count=%d)", app_tray_count(t));

	stop_client(&c_kde);
	stop_client(&c_pas);
	CHECK(wait_for_count(t, NULL, NULL, NULL, 0, 3000),
		"remaining exits did not drop count to 0 (count=%d)", app_tray_count(t));

	app_tray_destroy(t);

	printf("test_app_tray: %d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
