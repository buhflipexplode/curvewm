/* SPDX-License-Identifier: 0BSD */
/*
 * test_xembed.c - Stand-alone XEmbed tray manager test harness.
 *
 * Connects to $DISPLAY (expected to be an isolated rootful Xwayland instance
 * started by tests/test_xembed.sh) and exercises xembed_tray in both CAPTURE
 * and NATIVE modes against real xembed_test_client child processes.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/xembed_tray.h"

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
#include <xcb/xcb.h>
#include <xcb/xproto.h>

static const char *g_client_bin = "./xembed_test_client";
static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
	if (cond) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); \
		return false; \
	} \
} while (0)

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct child_proc {
	pid_t pid;
	int out_fd;
	char log[8192];
	size_t log_len;
	xcb_window_t win;
};

static bool spawn_client(struct child_proc *cp, char *const extra_argv[]) {
	memset(cp, 0, sizeof(*cp));
	cp->pid = -1;
	cp->out_fd = -1;

	int pipefd[2];
	if (pipe(pipefd) != 0) return false;

	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);

		char *argv[24];
		int argc = 0;
		argv[argc++] = (char *)g_client_bin;
		if (extra_argv) {
			for (int i = 0; extra_argv[i] && argc < 23; i++) {
				argv[argc++] = extra_argv[i];
			}
		}
		argv[argc] = NULL;
		execv(g_client_bin, argv);
		perror("execv xembed_test_client");
		_exit(127);
	}

	close(pipefd[1]);
	int flags = fcntl(pipefd[0], F_GETFL, 0);
	if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
	cp->pid = pid;
	cp->out_fd = pipefd[0];
	return true;
}

static void drain_child_log(struct child_proc *cp) {
	if (!cp || cp->out_fd < 0) return;
	for (;;) {
		if (cp->log_len + 1 >= sizeof(cp->log)) break;
		ssize_t n = read(cp->out_fd, cp->log + cp->log_len,
			sizeof(cp->log) - 1 - cp->log_len);
		if (n > 0) {
			cp->log_len += (size_t)n;
			cp->log[cp->log_len] = '\0';
			if (cp->win == XCB_NONE) {
				const char *p = strstr(cp->log, "DOCKED win=0x");
				if (p) {
					cp->win = (xcb_window_t)strtoul(p + 13, NULL, 16);
				}
			}
		} else {
			break;
		}
	}
}

static void kill_child(struct child_proc *cp) {
	if (!cp) return;
	if (cp->pid > 0) {
		kill(cp->pid, SIGKILL);
		int st = 0;
		waitpid(cp->pid, &st, 0);
		cp->pid = -1;
	}
	if (cp->out_fd >= 0) {
		drain_child_log(cp);
		close(cp->out_fd);
		cp->out_fd = -1;
	}
}

static void reap_child(struct child_proc *cp) {
	if (!cp) return;
	if (cp->pid > 0) {
		int st = 0;
		if (waitpid(cp->pid, &st, WNOHANG) == cp->pid) {
			cp->pid = -1;
		}
	}
	drain_child_log(cp);
}

struct pump_ctx {
	xcb_connection_t *conn;
	struct xembed_tray *tray;
	int change_count;
};

static void on_tray_change(void *data) {
	struct pump_ctx *ctx = data;
	ctx->change_count++;
}

static void pump_once(struct pump_ctx *ctx, struct child_proc **children,
		int n_children, int timeout_ms) {
	xcb_flush(ctx->conn);
	xcb_generic_event_t *ev;
	while ((ev = xcb_poll_for_event(ctx->conn)) != NULL) {
		xembed_tray_handle_event(ctx->tray, ev);
		free(ev);
	}
	for (int i = 0; i < n_children; i++) {
		reap_child(children[i]);
	}

	struct pollfd pfds[8];
	int nfds = 0;
	pfds[nfds].fd = xcb_get_file_descriptor(ctx->conn);
	pfds[nfds].events = POLLIN;
	nfds++;

	for (int i = 0; i < n_children && nfds < 8; i++) {
		if (children[i] && children[i]->out_fd >= 0) {
			pfds[nfds].fd = children[i]->out_fd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}
	}

	poll(pfds, (nfds_t)nfds, timeout_ms);

	while ((ev = xcb_poll_for_event(ctx->conn)) != NULL) {
		xembed_tray_handle_event(ctx->tray, ev);
		free(ev);
	}
	for (int i = 0; i < n_children; i++) {
		reap_child(children[i]);
	}
}

static bool wait_for_count(struct pump_ctx *ctx, int want,
		struct child_proc **children, int n_children, int timeout_ms) {
	int64_t end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		if (xembed_tray_count(ctx->tray) == want) return true;
		pump_once(ctx, children, n_children, 20);
	}
	return xembed_tray_count(ctx->tray) == want;
}

static bool wait_for_log(struct pump_ctx *ctx, struct child_proc *cp,
		const char *needle, int timeout_ms) {
	int64_t end = now_ms() + timeout_ms;
	struct child_proc *arr[1] = { cp };
	while (now_ms() < end) {
		drain_child_log(cp);
		if (strstr(cp->log, needle) != NULL) return true;
		if (ctx) {
			pump_once(ctx, arr, 1, 20);
		} else {
			struct pollfd pfd = { .fd = cp->out_fd, .events = POLLIN };
			poll(&pfd, 1, 20);
		}
	}
	drain_child_log(cp);
	return strstr(cp->log, needle) != NULL;
}

static bool pixels_match_solid(const uint32_t *px, int w, int h,
		uint32_t expected, int tol) {
	if (!px || w != XEMBED_TRAY_ICON_SIZE || h != XEMBED_TRAY_ICON_SIZE) {
		return false;
	}
	int ea = (int)((expected >> 24) & 0xFFu);
	int er = (int)((expected >> 16) & 0xFFu);
	int eg = (int)((expected >> 8) & 0xFFu);
	int eb = (int)(expected & 0xFFu);
	for (int i = 0; i < w * h; i++) {
		int a = (int)((px[i] >> 24) & 0xFFu);
		int r = (int)((px[i] >> 16) & 0xFFu);
		int g = (int)((px[i] >> 8) & 0xFFu);
		int b = (int)(px[i] & 0xFFu);
		if (abs(a - ea) > tol || abs(r - er) > tol ||
				abs(g - eg) > tol || abs(b - eb) > tol) {
			return false;
		}
	}
	return true;
}

static bool wait_for_pixels(struct pump_ctx *ctx, int idx, uint32_t expected,
		struct child_proc **children, int n_children, int timeout_ms) {
	int64_t end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		int w = 0, h = 0;
		const uint32_t *px = xembed_tray_icon_pixels(ctx->tray, idx, &w, &h);
		if (pixels_match_solid(px, w, h, expected, 1)) return true;
		pump_once(ctx, children, n_children, 20);
	}
	int w = 0, h = 0;
	const uint32_t *px = xembed_tray_icon_pixels(ctx->tray, idx, &w, &h);
	if (px) {
		fprintf(stderr, "  pixel[0]=0x%08x (expected 0x%08x, %dx%d)\n",
			px[0], expected, w, h);
	} else {
		fprintf(stderr, "  pixels=NULL for idx=%d\n", idx);
	}
	return false;
}

static xcb_atom_t intern_atom(xcb_connection_t *conn, const char *name) {
	xcb_intern_atom_reply_t *rep = xcb_intern_atom_reply(
		conn, xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name), NULL);
	if (!rep) return XCB_ATOM_NONE;
	xcb_atom_t a = rep->atom;
	free(rep);
	return a;
}

/* ---------- Test 1: CAPTURE mode full lifecycle ---------- */

static bool test_capture_mode(void) {
	printf("[test] CAPTURE mode: dock, pixel capture, clicks, kill, unmap, xembed_info, contention\n");
	int scr = 0;
	xcb_connection_t *conn = xcb_connect(NULL, &scr);
	CHECK(!xcb_connection_has_error(conn), "connect failed");

	struct pump_ctx ctx = { .conn = conn, .tray = NULL, .change_count = 0 };
	ctx.tray = xembed_tray_create(conn, scr, XEMBED_MODE_CAPTURE,
		0x1e1e2eu, on_tray_change, &ctx);
	CHECK(ctx.tray != NULL, "xembed_tray_create CAPTURE failed");
	CHECK(xembed_tray_count(ctx.tray) == 0, "initial count != 0");

	/* Second manager on another connection MUST fail while selection is live. */
	int scr2 = 0;
	xcb_connection_t *conn2 = xcb_connect(NULL, &scr2);
	CHECK(!xcb_connection_has_error(conn2), "second connect failed");
	struct xembed_tray *dup = xembed_tray_create(conn2, scr2,
		XEMBED_MODE_CAPTURE, 0x000000u, NULL, NULL);
	CHECK(dup == NULL, "second manager stole live selection!");
	xcb_disconnect(conn2);

	/* Spawn two icons of different colours (one 24-bit root visual, one 32-bit tray visual). */
	struct child_proc c1, c2;
	char *args1[] = { "-c", "e83040", NULL };
	char *args2[] = { "-c", "20c860", "-v", NULL };
	CHECK(spawn_client(&c1, args1), "spawn c1 failed");
	CHECK(spawn_client(&c2, args2), "spawn c2 failed");

	struct child_proc *both[2] = { &c1, &c2 };
	CHECK(wait_for_count(&ctx, 2, both, 2, 4000),
		"expected 2 docked icons, got %d", xembed_tray_count(ctx.tray));
	CHECK(wait_for_log(&ctx, &c1, "XEMBED msg=0", 2000), "c1 did not receive XEMBED_EMBEDDED_NOTIFY");
	CHECK(wait_for_log(&ctx, &c2, "XEMBED msg=0", 2000), "c2 did not receive XEMBED_EMBEDDED_NOTIFY");

	CHECK(c1.win != XCB_NONE && xembed_tray_owns_window(ctx.tray, c1.win),
		"owns_window false for c1");
	CHECK(c2.win != XCB_NONE && xembed_tray_owns_window(ctx.tray, c2.win),
		"owns_window false for c2");

	/* Identify which docked index corresponds to c1 vs c2 (dock order can race). */
	int idx_red = -1, idx_green = -1;
	int64_t end = now_ms() + 4000;
	while (now_ms() < end && (idx_red < 0 || idx_green < 0)) {
		pump_once(&ctx, both, 2, 20);
		for (int i = 0; i < 2; i++) {
			int w = 0, h = 0;
			const uint32_t *px = xembed_tray_icon_pixels(ctx.tray, i, &w, &h);
			if (pixels_match_solid(px, w, h, 0xFFE83040u, 1)) idx_red = i;
			if (pixels_match_solid(px, w, h, 0xFF20C860u, 1)) idx_green = i;
		}
	}
	CHECK(idx_red >= 0 && idx_green >= 0 && idx_red != idx_green,
		"captured pixels did not match red/green (idx_red=%d idx_green=%d)",
		idx_red, idx_green);

	/* Forward button 1 click to red icon (c1) and button 3 click to green icon (c2). */
	xembed_tray_click(ctx.tray, idx_red, 1, 420, 19);
	xembed_tray_click(ctx.tray, idx_green, 3, 510, 21);

	CHECK(wait_for_log(&ctx, &c1, "EnterNotify event=(9,9) root=(420,19) same_screen=1", 2000),
		"c1 missing EnterNotify:\n%s", c1.log);
	CHECK(wait_for_log(&ctx, &c1, "ButtonPress button=1 event=(9,9) root=(420,19) state=0x0 same_screen=1", 2000),
		"c1 missing ButtonPress 1:\n%s", c1.log);
	CHECK(wait_for_log(&ctx, &c1, "ButtonRelease button=1 event=(9,9) root=(420,19) state=0x100 same_screen=1", 2000),
		"c1 missing ButtonRelease 1:\n%s", c1.log);

	CHECK(wait_for_log(&ctx, &c2, "ButtonPress button=3 event=(9,9) root=(510,21) state=0x0 same_screen=1", 2000),
		"c2 missing ButtonPress 3:\n%s", c2.log);
	CHECK(wait_for_log(&ctx, &c2, "ButtonRelease button=3 event=(9,9) root=(510,21) state=0x400 same_screen=1", 2000),
		"c2 missing ButtonRelease 3:\n%s", c2.log);

	/* Balloon opcodes (BEGIN_MESSAGE=1, CANCEL_MESSAGE=2) must be ignored cleanly. */
	xcb_atom_t atom_sel = intern_atom(conn, "_NET_SYSTEM_TRAY_S0");
	xcb_atom_t atom_op  = intern_atom(conn, "_NET_SYSTEM_TRAY_OPCODE");
	xcb_get_selection_owner_reply_t *sr = xcb_get_selection_owner_reply(
		conn, xcb_get_selection_owner(conn, atom_sel), NULL);
	CHECK(sr && sr->owner != XCB_NONE && xembed_tray_owns_window(ctx.tray, sr->owner),
		"selection owner missing or not owned");
	xcb_window_t sel_owner = sr->owner;
	free(sr);

	for (uint32_t op = 1; op <= 2; op++) {
		xcb_client_message_event_t cm;
		memset(&cm, 0, sizeof(cm));
		cm.response_type = XCB_CLIENT_MESSAGE;
		cm.format = 32;
		cm.window = sel_owner;
		cm.type = atom_op;
		cm.data.data32[1] = op;
		xcb_send_event(conn, 0, sel_owner, XCB_EVENT_MASK_NO_EVENT, (const char *)&cm);
	}
	pump_once(&ctx, both, 2, 50);
	CHECK(xembed_tray_count(ctx.tray) == 2, "balloon opcode altered icon count");

	/* Kill c1 -> count must drop to 1 immediately. */
	int changes_before = ctx.change_count;
	kill_child(&c1);
	struct child_proc *one[1] = { &c2 };
	CHECK(wait_for_count(&ctx, 1, one, 1, 2000),
		"count did not drop to 1 after killing c1 (got %d)", xembed_tray_count(ctx.tray));
	CHECK(ctx.change_count > changes_before, "on_change did not fire after kill");

	/* Semi-transparent 32-bit ARGB client (straight alpha 0x80ff0000 -> premul 0x80800000). */
	struct child_proc c_alpha;
	char *args_alpha[] = { "-c", "80ff0000", "-v", NULL };
	CHECK(spawn_client(&c_alpha, args_alpha), "spawn c_alpha failed");
	struct child_proc *two_a[2] = { &c2, &c_alpha };
	CHECK(wait_for_count(&ctx, 2, two_a, 2, 3000), "c_alpha did not dock");
	CHECK(wait_for_pixels(&ctx, 1, 0x80800000u, two_a, 2, 3000),
		"32-bit premultiplication mismatch");
	kill_child(&c_alpha);
	CHECK(wait_for_count(&ctx, 1, one, 1, 2000), "c_alpha not removed after kill");

	/* Client that unmaps itself after 0.15s -> must be removed. */
	struct child_proc c_unmap;
	char *args_unmap[] = { "-c", "3366ff", "-u", "0.15", "-e", "2.0", NULL };
	CHECK(spawn_client(&c_unmap, args_unmap), "spawn c_unmap failed");
	struct child_proc *two_u[2] = { &c2, &c_unmap };
	CHECK(wait_for_count(&ctx, 2, two_u, 2, 3000), "c_unmap did not dock");
	CHECK(wait_for_log(&ctx, &c_unmap, "UNMAPPED", 2000), "c_unmap did not unmap");
	CHECK(wait_for_count(&ctx, 1, two_u, 2, 2000),
		"icon not removed after self-unmap (count=%d)", xembed_tray_count(ctx.tray));
	kill_child(&c_unmap);

	/* Client that clears XEMBED_MAPPED in _XEMBED_INFO -> must be removed. */
	struct child_proc c_xinfo;
	char *args_xinfo[] = { "-c", "aa44cc", "-x", "0.15", "-e", "2.0", NULL };
	CHECK(spawn_client(&c_xinfo, args_xinfo), "spawn c_xinfo failed");
	struct child_proc *two_x[2] = { &c2, &c_xinfo };
	CHECK(wait_for_count(&ctx, 2, two_x, 2, 3000), "c_xinfo did not dock");
	CHECK(wait_for_log(&ctx, &c_xinfo, "CLEARED_XEMBED_MAPPED", 2000),
		"c_xinfo did not clear _XEMBED_INFO");
	CHECK(wait_for_count(&ctx, 1, two_x, 2, 2000),
		"icon not removed after clearing XEMBED_MAPPED (count=%d)",
		xembed_tray_count(ctx.tray));
	kill_child(&c_xinfo);

	/* Client with missing _XEMBED_INFO + dynamic Damage redraw to second colour. */
	struct child_proc c_dyn;
	char *args_dyn[] = { "-c", "102030", "-r", "f0e010", "-N", NULL };
	CHECK(spawn_client(&c_dyn, args_dyn), "spawn c_dyn failed");
	struct child_proc *two_d[2] = { &c2, &c_dyn };
	CHECK(wait_for_count(&ctx, 2, two_d, 2, 3000),
		"client with missing _XEMBED_INFO did not dock/map");
	CHECK(wait_for_log(&ctx, &c_dyn, "REPAINTED", 2000), "c_dyn did not repaint");
	CHECK(wait_for_pixels(&ctx, 1, 0xFFF0E010u, two_d, 2, 3000),
		"DamageNotify did not capture repainted colour");

	/* ReparentNotify-away: another window adopts c_dyn -> removed immediately
	 * and stays parented to other_parent (not hijacked back to root). */
	xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
	xcb_window_t other_parent = xcb_generate_id(conn);
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, other_parent, screen->root,
		0, 0, 32, 32, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
		0, NULL);
	xcb_reparent_window(conn, c_dyn.win, other_parent, 0, 0);
	xcb_flush(conn);
	CHECK(wait_for_count(&ctx, 1, two_d, 2, 2000),
		"icon not removed after ReparentNotify-away");
	xcb_query_tree_reply_t *qt_away = xcb_query_tree_reply(
		conn, xcb_query_tree(conn, c_dyn.win), NULL);
	CHECK(qt_away && qt_away->parent == other_parent,
		"ReparentNotify-away hijacked icon away from new parent");
	free(qt_away);
	kill_child(&c_dyn);
	xcb_destroy_window(conn, other_parent);

	/* Destroy manager: surviving c2 must be reparented back to root and selection released. */
	xcb_window_t c2_win = c2.win;
	xembed_tray_destroy(ctx.tray);
	ctx.tray = NULL;

	xcb_query_tree_reply_t *qt = xcb_query_tree_reply(
		conn, xcb_query_tree(conn, c2_win), NULL);
	CHECK(qt && qt->parent == screen->root,
		"surviving icon not reparented back to root on destroy");
	free(qt);

	xcb_get_selection_owner_reply_t *sr2 = xcb_get_selection_owner_reply(
		conn, xcb_get_selection_owner(conn, atom_sel), NULL);
	CHECK(sr2 && sr2->owner == XCB_NONE, "selection not released on destroy");
	free(sr2);

	kill_child(&c2);
	xcb_disconnect(conn);
	printf("[pass] CAPTURE mode\n");
	return true;
}

/* ---------- Test 2: Pre-started clients dock after MANAGER broadcast ---------- */

static bool test_prestarted_clients(void) {
	printf("[test] Pre-started clients docking via MANAGER broadcast\n");
	struct child_proc c1, c2;
	char *args1[] = { "-c", "1188ee", "-v", NULL };
	char *args2[] = { "-c", "eeaa11", NULL };
	CHECK(spawn_client(&c1, args1), "spawn pre c1 failed");
	CHECK(spawn_client(&c2, args2), "spawn pre c2 failed");

	/* Wait until both clients are definitely listening on root before creating tray. */
	CHECK(wait_for_log(NULL, &c1, "WAITING_MANAGER", 2000), "c1 not waiting");
	CHECK(wait_for_log(NULL, &c2, "WAITING_MANAGER", 2000), "c2 not waiting");

	int scr = 0;
	xcb_connection_t *conn = xcb_connect(NULL, &scr);
	CHECK(!xcb_connection_has_error(conn), "connect failed");

	struct pump_ctx ctx = { .conn = conn, .tray = NULL, .change_count = 0 };
	ctx.tray = xembed_tray_create(conn, scr, XEMBED_MODE_CAPTURE,
		0x222222u, on_tray_change, &ctx);
	CHECK(ctx.tray != NULL, "create manager after pre-started clients failed");

	struct child_proc *both[2] = { &c1, &c2 };
	CHECK(wait_for_count(&ctx, 2, both, 2, 4000),
		"pre-started clients did not dock after MANAGER (count=%d)",
		xembed_tray_count(ctx.tray));

	/* Also verify SelectionClear drops all icons cleanly. */
	int scr_steal = 0;
	xcb_connection_t *steal_conn = xcb_connect(NULL, &scr_steal);
	xcb_screen_t *s_scr = xcb_setup_roots_iterator(xcb_get_setup(steal_conn)).data;
	xcb_window_t stealer = xcb_generate_id(steal_conn);
	xcb_create_window(steal_conn, XCB_COPY_FROM_PARENT, stealer, s_scr->root,
		0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
	xcb_atom_t atom_sel = intern_atom(steal_conn, "_NET_SYSTEM_TRAY_S0");
	xcb_set_selection_owner(steal_conn, stealer, atom_sel, XCB_CURRENT_TIME);
	xcb_flush(steal_conn);

	CHECK(wait_for_count(&ctx, 0, both, 2, 2000),
		"SelectionClear did not drop all icons (count=%d)", xembed_tray_count(ctx.tray));

	xcb_destroy_window(steal_conn, stealer);
	xcb_flush(steal_conn);
	xcb_disconnect(steal_conn);

	xembed_tray_destroy(ctx.tray);
	kill_child(&c1);
	kill_child(&c2);
	xcb_disconnect(conn);
	printf("[pass] Pre-started clients + SelectionClear\n");
	return true;
}

/* ---------- Test 3: NATIVE mode placement, geometry, hide_all, set_bg ---------- */

static bool test_native_mode(void) {
	printf("[test] NATIVE mode: root visual, xembed_tray_place geometry/parent, hide_all\n");
	int scr = 0;
	xcb_connection_t *conn = xcb_connect(NULL, &scr);
	CHECK(!xcb_connection_has_error(conn), "connect failed");

	xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;

	/* Create a parent bar window (simulating curvewm-x11's bar). */
	xcb_window_t bar = xcb_generate_id(conn);
	uint32_t bar_vals[2] = { 0x1e1e2eu, XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY };
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, bar, screen->root,
		0, 0, 640, 38, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
		XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, bar_vals);
	xcb_map_window(conn, bar);
	xcb_flush(conn);

	struct pump_ctx ctx = { .conn = conn, .tray = NULL, .change_count = 0 };
	ctx.tray = xembed_tray_create(conn, scr, XEMBED_MODE_NATIVE,
		0x1e1e2eu, on_tray_change, &ctx);
	CHECK(ctx.tray != NULL, "xembed_tray_create NATIVE failed");

	/* Verify _NET_SYSTEM_TRAY_VISUAL equals root_visual in NATIVE mode. */
	xcb_atom_t atom_sel = intern_atom(conn, "_NET_SYSTEM_TRAY_S0");
	xcb_atom_t atom_vis = intern_atom(conn, "_NET_SYSTEM_TRAY_VISUAL");
	xcb_get_selection_owner_reply_t *sr = xcb_get_selection_owner_reply(
		conn, xcb_get_selection_owner(conn, atom_sel), NULL);
	CHECK(sr && sr->owner != XCB_NONE, "NATIVE selection owner missing");
	xcb_get_property_reply_t *vr = xcb_get_property_reply(
		conn, xcb_get_property(conn, 0, sr->owner, atom_vis, XCB_ATOM_VISUALID, 0, 1),
		NULL);
	CHECK(vr && xcb_get_property_value_length(vr) == 4 &&
		*(const xcb_visualid_t *)xcb_get_property_value(vr) == screen->root_visual,
		"NATIVE mode did not advertise root_visual");
	free(vr);
	free(sr);

	struct child_proc c1;
	char *args1[] = { "-c", "ff8800", "-v", NULL };
	CHECK(spawn_client(&c1, args1), "spawn native c1 failed");
	struct child_proc *one[1] = { &c1 };
	CHECK(wait_for_count(&ctx, 1, one, 1, 3000), "native c1 did not dock");
	CHECK(wait_for_log(&ctx, &c1, "DOCKED win=0x", 2000), "c1 missing DOCKED log");

	/* Pixels must always be NULL in NATIVE mode. */
	int w = 99, h = 99;
	CHECK(xembed_tray_icon_pixels(ctx.tray, 0, &w, &h) == NULL && w == 0 && h == 0,
		"NATIVE mode returned non-NULL pixels");

	/* Place icon inside bar at (120, 10) with size 18x18. */
	xembed_tray_place(ctx.tray, 0, bar, 120, 10, 18);
	for (int i = 0; i < 10; i++) pump_once(&ctx, one, 1, 15);

	CHECK(xembed_tray_count(ctx.tray) == 1,
		"reparent during xembed_tray_place spuriously dropped icon");

	xcb_query_tree_reply_t *qt = xcb_query_tree_reply(
		conn, xcb_query_tree(conn, c1.win), NULL);
	CHECK(qt && qt->parent == bar,
		"icon parent mismatch after place (got 0x%x, expected bar 0x%x)",
		qt ? qt->parent : 0, bar);
	free(qt);

	xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(
		conn, xcb_get_geometry(conn, c1.win), NULL);
	CHECK(gr && gr->x == 120 && gr->y == 10 && gr->width == 18 && gr->height == 18,
		"icon geometry mismatch after place (%d,%d %ux%u)",
		gr ? gr->x : -1, gr ? gr->y : -1,
		gr ? gr->width : 0, gr ? gr->height : 0);
	free(gr);

	xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(
		conn, xcb_get_window_attributes(conn, c1.win), NULL);
	CHECK(ar && ar->map_state == XCB_MAP_STATE_VIEWABLE,
		"icon not viewable after place (map_state=%u)", ar ? ar->map_state : 99);
	free(ar);

	/* hide_all must unmap without dropping the icon (ignore_unmap counter). */
	xembed_tray_hide_all(ctx.tray);
	for (int i = 0; i < 10; i++) pump_once(&ctx, one, 1, 15);

	CHECK(xembed_tray_count(ctx.tray) == 1,
		"hide_all spuriously removed icon (count=%d)", xembed_tray_count(ctx.tray));
	ar = xcb_get_window_attributes_reply(
		conn, xcb_get_window_attributes(conn, c1.win), NULL);
	CHECK(ar && ar->map_state == XCB_MAP_STATE_UNMAPPED,
		"icon still mapped after hide_all");
	free(ar);

	/* set_bg + re-place at a new coordinate -> viewable again at (240, 9). */
	xembed_tray_set_bg(ctx.tray, 0xf4f1eau);
	xembed_tray_place(ctx.tray, 0, bar, 240, 9, 18);
	for (int i = 0; i < 10; i++) pump_once(&ctx, one, 1, 15);

	gr = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, c1.win), NULL);
	CHECK(gr && gr->x == 240 && gr->y == 9 && gr->width == 18 && gr->height == 18,
		"icon geometry mismatch after re-place");
	free(gr);
	ar = xcb_get_window_attributes_reply(
		conn, xcb_get_window_attributes(conn, c1.win), NULL);
	CHECK(ar && ar->map_state == XCB_MAP_STATE_VIEWABLE,
		"icon not viewable after re-place");
	free(ar);

	/* Kill client -> removed immediately. */
	kill_child(&c1);
	CHECK(wait_for_count(&ctx, 0, one, 1, 2000),
		"native icon not removed after kill");

	xembed_tray_destroy(ctx.tray);
	xcb_destroy_window(conn, bar);
	xcb_flush(conn);
	xcb_disconnect(conn);
	printf("[pass] NATIVE mode\n");
	return true;
}

int main(int argc, char **argv) {
	if (argc > 1 && argv[1][0] != '\0') {
		g_client_bin = argv[1];
	} else if (getenv("XEMBED_TEST_CLIENT")) {
		g_client_bin = getenv("XEMBED_TEST_CLIENT");
	}
	signal(SIGPIPE, SIG_IGN);

	bool ok = true;
	if (!test_capture_mode()) ok = false;
	if (!test_prestarted_clients()) ok = false;
	if (!test_native_mode()) ok = false;

	printf("xembed test summary: %d checks passed, %d failed\n", g_pass, g_fail);
	return (ok && g_fail == 0) ? 0 : 1;
}
