/* SPDX-License-Identifier: 0BSD */
/*
 * notif_state.h - Notification Pill state shared with curve-shell.
 *
 * curve-shell owns the notification history and atomically rewrites
 * $XDG_RUNTIME_DIR/curve-notifications.state (write .tmp + rename) with
 * plain "key=value" lines:
 *
 *     unread=3
 *     dnd=0
 *     total=12
 *
 * curvewm / curvewm-x11 only read it. A missing file means unread=0, dnd=0.
 * Changes are noticed through inotify on $XDG_RUNTIME_DIR (IN_MOVED_TO /
 * IN_CLOSE_WRITE / IN_DELETE), through the "notif-changed" WM IPC line that
 * curve-shell sends, and through a cheap re-read on the 1-2 s bar tick.
 */
#ifndef CURVE_NOTIF_STATE_H
#define CURVE_NOTIF_STATE_H

#include <stdbool.h>
#include <stddef.h>

#define CURVE_NOTIF_STATE_NAME "curve-notifications.state"

struct notif_state {
	int unread;
	bool dnd;
	int total;
};

struct notif_watch {
	int inotify_fd;          /* -1 if inotify is unavailable */
	int wd;
	char dir[512];
	char path[600];
	struct notif_state cur;
};

/* Parse "unread=N / dnd=0|1 / total=M" text. Unknown keys are ignored.
 * Returns true if at least one known key was found. */
bool notif_state_parse(const char *text, struct notif_state *out);

/* Read and parse the file; a missing/unreadable file yields all zeros. */
void notif_state_read_file(const char *path, struct notif_state *out);

/* Resolve the state path into buf ($XDG_RUNTIME_DIR, else /tmp). */
void notif_state_path(char *buf, size_t cap);

void notif_watch_init(struct notif_watch *w);
void notif_watch_fini(struct notif_watch *w);

/* inotify fd to poll for POLLIN, or -1. */
int notif_watch_fd(const struct notif_watch *w);

/* Drain inotify events; re-read on a matching name. True if state changed. */
bool notif_watch_dispatch(struct notif_watch *w);

/* Unconditionally re-read the file. True if state changed. */
bool notif_watch_refresh(struct notif_watch *w);

/* Fallback used only when the curve-shell binary is missing: flip dnd in the
 * state file ourselves (atomic write) so right-click still does something. */
bool notif_state_toggle_dnd_file(const char *path);

#endif /* CURVE_NOTIF_STATE_H */
