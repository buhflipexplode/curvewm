/* SPDX-License-Identifier: 0BSD */
/*
 * xembed_worker.c - Background pthread host for Wayland CAPTURE-mode XEmbed.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "xembed_worker.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define XEMBED_MAX_OWNED_WINS (XEMBED_TRAY_MAX_ICONS + 4)

enum xembed_cmd_type {
	XEMBED_CMD_NONE = 0,
	XEMBED_CMD_CLICK,
	XEMBED_CMD_SET_BG,
	XEMBED_CMD_SHUTDOWN,
};

struct xembed_cmd {
	enum xembed_cmd_type type;
	int idx;
	int button;
	int root_x;
	int root_y;
	uint32_t bg_rgb;
};

struct xembed_worker {
	char display_name[64];
	uint32_t init_bg_rgb;

	int notify_pipe[2]; /* worker -> main (non-blocking) */
	int cmd_pipe[2];    /* main -> worker (non-blocking) */

	pthread_t thread;
	bool thread_started;

	pthread_mutex_t lock;
	pthread_cond_t exit_cond;
	bool exited;
	bool force_abort;
	int xcb_fd;

	xcb_atom_t atom_dialog;
	xcb_window_t owned_wins[XEMBED_MAX_OWNED_WINS];
	int n_owned_wins;
	struct xembed_worker_snapshot snap;

	/* Owned exclusively by worker thread: */
	struct xembed_tray *tray;
};

static bool make_nonblock_pipe(int fds[2]) {
	if (pipe(fds) < 0) {
		fds[0] = -1;
		fds[1] = -1;
		return false;
	}
	for (int i = 0; i < 2; i++) {
		int fl = fcntl(fds[i], F_GETFL, 0);
		if (fl >= 0) fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
		fcntl(fds[i], F_SETFD, FD_CLOEXEC);
	}
	return true;
}

static void worker_ping_main(struct xembed_worker *w) {
	if (!w || w->notify_pipe[1] < 0) return;
	uint8_t b = 1;
	ssize_t n;
	do {
		n = write(w->notify_pipe[1], &b, 1);
	} while (n < 0 && errno == EINTR);
}

static void worker_sync_snapshot(struct xembed_worker *w) {
	if (!w) return;
	struct xembed_worker_snapshot next;
	memset(&next, 0, sizeof(next));
	if (w->tray) {
		int cnt = xembed_tray_count(w->tray);
		if (cnt > XEMBED_TRAY_MAX_ICONS) cnt = XEMBED_TRAY_MAX_ICONS;
		next.count = cnt;
		for (int i = 0; i < cnt; i++) {
			int iw = 0, ih = 0;
			const uint32_t *pix = xembed_tray_icon_pixels(w->tray, i, &iw, &ih);
			if (pix && iw == XEMBED_TRAY_ICON_SIZE && ih == XEMBED_TRAY_ICON_SIZE) {
				next.has_pixels[i] = true;
				memcpy(next.pixels[i], pix, sizeof(next.pixels[i]));
			}
		}
	}
	pthread_mutex_lock(&w->lock);
	w->snap = next;
	pthread_mutex_unlock(&w->lock);
	worker_ping_main(w);
}

static void worker_on_change(void *data) {
	struct xembed_worker *w = data;
	worker_sync_snapshot(w);
}

static void worker_on_window(void *data, xcb_window_t win, bool owned) {
	struct xembed_worker *w = data;
	if (!w || win == XCB_NONE) return;
	pthread_mutex_lock(&w->lock);
	if (owned) {
		bool found = false;
		for (int i = 0; i < w->n_owned_wins; i++) {
			if (w->owned_wins[i] == win) {
				found = true;
				break;
			}
		}
		if (!found && w->n_owned_wins < XEMBED_MAX_OWNED_WINS) {
			w->owned_wins[w->n_owned_wins++] = win;
		}
	} else {
		for (int i = 0; i < w->n_owned_wins; i++) {
			if (w->owned_wins[i] == win) {
				w->owned_wins[i] = w->owned_wins[w->n_owned_wins - 1];
				w->n_owned_wins--;
				break;
			}
		}
	}
	pthread_mutex_unlock(&w->lock);
}

static void *xembed_worker_main(void *arg) {
	struct xembed_worker *w = arg;
	int xscr = 0;
	xcb_connection_t *conn = xcb_connect(w->display_name, &xscr);
	if (!conn || xcb_connection_has_error(conn)) {
		if (conn) xcb_disconnect(conn);
		pthread_mutex_lock(&w->lock);
		w->exited = true;
		pthread_cond_broadcast(&w->exit_cond);
		pthread_mutex_unlock(&w->lock);
		worker_ping_main(w);
		return NULL;
	}

	int xfd = xcb_get_file_descriptor(conn);
	pthread_mutex_lock(&w->lock);
	w->xcb_fd = xfd;
	bool abort_now = w->force_abort;
	pthread_mutex_unlock(&w->lock);

	if (abort_now) {
		pthread_mutex_lock(&w->lock);
		w->xcb_fd = -1;
		w->exited = true;
		pthread_cond_broadcast(&w->exit_cond);
		pthread_mutex_unlock(&w->lock);
		xcb_disconnect(conn);
		worker_ping_main(w);
		return NULL;
	}

	/* Intern _NET_WM_WINDOW_TYPE_DIALOG off the main Wayland loop thread. */
	const char *aname = "_NET_WM_WINDOW_TYPE_DIALOG";
	xcb_intern_atom_cookie_t dck =
		xcb_intern_atom(conn, 0, (uint16_t)strlen(aname), aname);
	xcb_intern_atom_reply_t *drep = xcb_intern_atom_reply(conn, dck, NULL);
	if (drep) {
		pthread_mutex_lock(&w->lock);
		w->atom_dialog = drep->atom;
		pthread_mutex_unlock(&w->lock);
		free(drep);
		worker_ping_main(w);
	}

	if (!xcb_connection_has_error(conn)) {
		w->tray = xembed_tray_create_with_hook(conn, xscr,
			XEMBED_MODE_CAPTURE, w->init_bg_rgb,
			worker_on_change, worker_on_window, w);
		if (w->tray) {
			worker_sync_snapshot(w);
		}
	}

	bool running = (w->tray != NULL && xfd >= 0 && !xcb_connection_has_error(conn));
	while (running) {
		/* Drain any already-buffered XCB events before sleeping in poll(). */
		xcb_generic_event_t *ev;
		while ((ev = xcb_poll_for_event(conn)) != NULL) {
			xembed_tray_handle_event(w->tray, ev);
			free(ev);
		}
		if (xcb_connection_has_error(conn)) {
			break;
		}

		struct pollfd pfds[2];
		pfds[0].fd = xfd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		pfds[1].fd = w->cmd_pipe[0];
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;

		int pr = poll(pfds, 2, -1);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}

		if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			struct xembed_cmd cmd;
			for (;;) {
				ssize_t n = read(w->cmd_pipe[0], &cmd, sizeof(cmd));
				if (n == (ssize_t)sizeof(cmd)) {
					if (cmd.type == XEMBED_CMD_SHUTDOWN) {
						running = false;
						break;
					} else if (cmd.type == XEMBED_CMD_CLICK) {
						xembed_tray_click(w->tray, cmd.idx, cmd.button,
							cmd.root_x, cmd.root_y);
					} else if (cmd.type == XEMBED_CMD_SET_BG) {
						xembed_tray_set_bg(w->tray, cmd.bg_rgb);
					}
				} else if (n == 0) {
					running = false;
					break;
				} else {
					if (errno == EINTR) continue;
					if (errno == EAGAIN || errno == EWOULDBLOCK) break;
					running = false;
					break;
				}
			}
			if (!running) break;
		}

		if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
			break;
		}
		if (pfds[0].revents & POLLIN) {
			while ((ev = xcb_poll_for_event(conn)) != NULL) {
				xembed_tray_handle_event(w->tray, ev);
				free(ev);
			}
			if (xcb_connection_has_error(conn)) {
				break;
			}
		}
	}

	pthread_mutex_lock(&w->lock);
	bool aborted = w->force_abort;
	pthread_mutex_unlock(&w->lock);

	if (w->tray) {
		if (!aborted && !xcb_connection_has_error(conn)) {
			xembed_tray_destroy(w->tray);
		} else {
			/* Connection is dead or force-aborted; free struct without blocking XCB replies. */
			free(w->tray);
		}
		w->tray = NULL;
	}

	pthread_mutex_lock(&w->lock);
	w->xcb_fd = -1;
	w->n_owned_wins = 0;
	memset(&w->snap, 0, sizeof(w->snap));
	w->exited = true;
	pthread_cond_broadcast(&w->exit_cond);
	pthread_mutex_unlock(&w->lock);

	xcb_disconnect(conn);
	worker_ping_main(w);
	return NULL;
}

struct xembed_worker *xembed_worker_start(const char *display_name, uint32_t bg_rgb) {
	if (!display_name || !display_name[0]) return NULL;
	struct xembed_worker *w = calloc(1, sizeof(*w));
	if (!w) return NULL;

	snprintf(w->display_name, sizeof(w->display_name), "%s", display_name);
	w->init_bg_rgb = bg_rgb & 0x00FFFFFFu;
	w->notify_pipe[0] = -1;
	w->notify_pipe[1] = -1;
	w->cmd_pipe[0] = -1;
	w->cmd_pipe[1] = -1;
	w->xcb_fd = -1;

	if (!make_nonblock_pipe(w->notify_pipe) || !make_nonblock_pipe(w->cmd_pipe)) {
		if (w->notify_pipe[0] >= 0) close(w->notify_pipe[0]);
		if (w->notify_pipe[1] >= 0) close(w->notify_pipe[1]);
		if (w->cmd_pipe[0] >= 0) close(w->cmd_pipe[0]);
		if (w->cmd_pipe[1] >= 0) close(w->cmd_pipe[1]);
		free(w);
		return NULL;
	}

	pthread_mutex_init(&w->lock, NULL);
	pthread_condattr_t cattr;
	pthread_condattr_init(&cattr);
	pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	pthread_cond_init(&w->exit_cond, &cattr);
	pthread_condattr_destroy(&cattr);

	if (pthread_create(&w->thread, NULL, xembed_worker_main, w) != 0) {
		pthread_cond_destroy(&w->exit_cond);
		pthread_mutex_destroy(&w->lock);
		close(w->notify_pipe[0]);
		close(w->notify_pipe[1]);
		close(w->cmd_pipe[0]);
		close(w->cmd_pipe[1]);
		free(w);
		return NULL;
	}
	w->thread_started = true;
	return w;
}

static void send_cmd_nonblock(struct xembed_worker *w, const struct xembed_cmd *cmd) {
	if (!w || w->cmd_pipe[1] < 0) return;
	ssize_t n;
	do {
		n = write(w->cmd_pipe[1], cmd, sizeof(*cmd));
	} while (n < 0 && errno == EINTR);
}

void xembed_worker_stop(struct xembed_worker *w) {
	if (!w) return;

	if (w->thread_started) {
		struct xembed_cmd cmd;
		memset(&cmd, 0, sizeof(cmd));
		cmd.type = XEMBED_CMD_SHUTDOWN;
		send_cmd_nonblock(w, &cmd);
		if (w->cmd_pipe[1] >= 0) {
			close(w->cmd_pipe[1]);
			w->cmd_pipe[1] = -1;
		}

		/* Wait briefly for clean XCB release, then force-abort socket if Xwayland is blocked. */
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		ts.tv_nsec += 150000000L; /* 150ms */
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec += 1;
			ts.tv_nsec -= 1000000000L;
		}

		pthread_mutex_lock(&w->lock);
		while (!w->exited) {
			int rc = pthread_cond_timedwait(&w->exit_cond, &w->lock, &ts);
			if (rc == ETIMEDOUT) break;
		}
		if (!w->exited) {
			w->force_abort = true;
			if (w->xcb_fd >= 0) {
				shutdown(w->xcb_fd, SHUT_RDWR);
			}
		}
		pthread_mutex_unlock(&w->lock);

		pthread_join(w->thread, NULL);
		w->thread_started = false;
	}

	if (w->cmd_pipe[0] >= 0) close(w->cmd_pipe[0]);
	if (w->cmd_pipe[1] >= 0) close(w->cmd_pipe[1]);
	if (w->notify_pipe[0] >= 0) close(w->notify_pipe[0]);
	if (w->notify_pipe[1] >= 0) close(w->notify_pipe[1]);
	pthread_cond_destroy(&w->exit_cond);
	pthread_mutex_destroy(&w->lock);
	free(w);
}

int xembed_worker_notify_fd(const struct xembed_worker *w) {
	return w ? w->notify_pipe[0] : -1;
}

bool xembed_worker_drain_notify(struct xembed_worker *w) {
	if (!w || w->notify_pipe[0] < 0) return false;
	uint8_t buf[64];
	for (;;) {
		ssize_t n = read(w->notify_pipe[0], buf, sizeof(buf));
		if (n > 0) continue;
		if (n < 0 && errno == EINTR) continue;
		break;
	}
	pthread_mutex_lock(&w->lock);
	bool alive = !w->exited;
	pthread_mutex_unlock(&w->lock);
	return alive;
}

xcb_atom_t xembed_worker_dialog_atom(struct xembed_worker *w) {
	if (!w) return XCB_ATOM_NONE;
	pthread_mutex_lock(&w->lock);
	xcb_atom_t a = w->atom_dialog;
	pthread_mutex_unlock(&w->lock);
	return a;
}

bool xembed_worker_owns_window(struct xembed_worker *w, xcb_window_t win) {
	if (!w || win == XCB_NONE) return false;
	pthread_mutex_lock(&w->lock);
	bool found = false;
	for (int i = 0; i < w->n_owned_wins; i++) {
		if (w->owned_wins[i] == win) {
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&w->lock);
	return found;
}

int xembed_worker_count(struct xembed_worker *w) {
	if (!w) return 0;
	pthread_mutex_lock(&w->lock);
	int c = w->snap.count;
	pthread_mutex_unlock(&w->lock);
	return c;
}

int xembed_worker_snapshot(struct xembed_worker *w, struct xembed_worker_snapshot *out) {
	if (!out) return 0;
	memset(out, 0, sizeof(*out));
	if (!w) return 0;
	pthread_mutex_lock(&w->lock);
	*out = w->snap;
	pthread_mutex_unlock(&w->lock);
	return out->count;
}

void xembed_worker_click(struct xembed_worker *w, int idx, int button,
		int root_x, int root_y) {
	if (!w) return;
	struct xembed_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.type = XEMBED_CMD_CLICK;
	cmd.idx = idx;
	cmd.button = button;
	cmd.root_x = root_x;
	cmd.root_y = root_y;
	send_cmd_nonblock(w, &cmd);
}

void xembed_worker_set_bg(struct xembed_worker *w, uint32_t bg_rgb) {
	if (!w) return;
	struct xembed_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.type = XEMBED_CMD_SET_BG;
	cmd.bg_rgb = bg_rgb & 0x00FFFFFFu;
	send_cmd_nonblock(w, &cmd);
}
