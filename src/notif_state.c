/* SPDX-License-Identifier: 0BSD */
/*
 * notif_state.c - Notification Pill state shared with curve-shell
 * (see notif_state.h for the file format).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "notif_state.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

bool notif_state_parse(const char *text, struct notif_state *out) {
	struct notif_state st = { 0, false, 0 };
	bool found = false;
	const char *p = text ? text : "";

	while (*p) {
		const char *eol = strchr(p, '\n');
		size_t len = eol ? (size_t)(eol - p) : strlen(p);
		char line[128];
		if (len >= sizeof(line)) len = sizeof(line) - 1;
		memcpy(line, p, len);
		line[len] = '\0';

		char *eq = strchr(line, '=');
		if (eq) {
			*eq = '\0';
			long v = strtol(eq + 1, NULL, 10);
			if (v < 0) v = 0;
			if (v > 99999) v = 99999;
			if (strcmp(line, "unread") == 0) {
				st.unread = (int)v;
				found = true;
			} else if (strcmp(line, "dnd") == 0) {
				st.dnd = (v != 0);
				found = true;
			} else if (strcmp(line, "total") == 0) {
				st.total = (int)v;
				found = true;
			}
		}
		if (!eol) break;
		p = eol + 1;
	}
	*out = st;
	return found;
}

void notif_state_read_file(const char *path, struct notif_state *out) {
	char buf[512];
	out->unread = 0;
	out->dnd = false;
	out->total = 0;

	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return;
	buf[n] = '\0';
	notif_state_parse(buf, out);
}

static void runtime_dir(char *buf, size_t cap) {
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	snprintf(buf, cap, "%s", (xdg && *xdg) ? xdg : "/tmp");
}

void notif_state_path(char *buf, size_t cap) {
	char dir[512];
	runtime_dir(dir, sizeof(dir));
	snprintf(buf, cap, "%s/%s", dir, CURVE_NOTIF_STATE_NAME);
}

void notif_watch_init(struct notif_watch *w) {
	memset(w, 0, sizeof(*w));
	w->inotify_fd = -1;
	w->wd = -1;
	runtime_dir(w->dir, sizeof(w->dir));
	snprintf(w->path, sizeof(w->path), "%s/%s", w->dir, CURVE_NOTIF_STATE_NAME);

	w->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (w->inotify_fd >= 0) {
		/* Watch the directory: curve-shell replaces the file with rename(). */
		w->wd = inotify_add_watch(w->inotify_fd, w->dir,
			IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE | IN_CREATE);
		if (w->wd < 0) {
			close(w->inotify_fd);
			w->inotify_fd = -1;
		}
	}
	notif_state_read_file(w->path, &w->cur);
}

void notif_watch_fini(struct notif_watch *w) {
	if (w->inotify_fd >= 0) close(w->inotify_fd);
	w->inotify_fd = -1;
	w->wd = -1;
}

int notif_watch_fd(const struct notif_watch *w) {
	return w ? w->inotify_fd : -1;
}

bool notif_watch_refresh(struct notif_watch *w) {
	struct notif_state st;
	notif_state_read_file(w->path, &st);
	bool changed = (st.unread != w->cur.unread || st.dnd != w->cur.dnd ||
		st.total != w->cur.total);
	w->cur = st;
	return changed;
}

bool notif_watch_dispatch(struct notif_watch *w) {
	if (!w || w->inotify_fd < 0) return false;

	/* inotify events are variable length; keep the buffer aligned. */
	_Alignas(struct inotify_event) char buf[4096];
	bool ours = false;
	for (;;) {
		ssize_t n = read(w->inotify_fd, buf, sizeof(buf));
		if (n <= 0) break;
		for (char *p = buf; p < buf + n;) {
			struct inotify_event *ev = (struct inotify_event *)p;
			if (ev->len > 0 && strcmp(ev->name, CURVE_NOTIF_STATE_NAME) == 0) {
				ours = true;
			}
			if (ev->mask & IN_Q_OVERFLOW) ours = true;
			p += sizeof(struct inotify_event) + ev->len;
		}
	}
	return ours ? notif_watch_refresh(w) : false;
}

bool notif_state_toggle_dnd_file(const char *path) {
	struct notif_state st;
	notif_state_read_file(path, &st);
	st.dnd = !st.dnd;

	char tmp[700];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *fp = fopen(tmp, "w");
	if (!fp) return false;
	fprintf(fp, "unread=%d\ndnd=%d\ntotal=%d\n", st.unread, st.dnd ? 1 : 0, st.total);
	if (fclose(fp) != 0) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}
