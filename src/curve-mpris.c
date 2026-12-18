/* SPDX-License-Identifier: 0BSD */
/*
 * curve-mpris - Small CLI for native MPRIS2 status and playback control.
 *
 * Commands:
 *   status              Print "Playing|Paused|Stopped|None\tartist\ttitle"
 *   list                Print one "bus_name\tstatus\tartist\ttitle" line per player
 *   play-pause          Toggle play/pause on the active (or paused) player
 *   next                Skip to the next track
 *   prev | previous     Go to the previous track
 *   -h | --help         Show usage
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpris_dbus.h"

#include <stdio.h>
#include <string.h>

#define READY_TIMEOUT_MS 700

static const char *status_name(enum mpris_status st) {
	switch (st) {
	case MPRIS_STATUS_PLAYING: return "Playing";
	case MPRIS_STATUS_PAUSED:  return "Paused";
	default:                   return "Stopped";
	}
}

/* Print a TSV field, replacing tabs and newlines with spaces. */
static void print_field(const char *s) {
	if (!s) return;
	for (; *s; s++) {
		int c = (unsigned char)*s;
		if (c == '\t' || c == '\r' || c == '\n') c = ' ';
		putchar(c);
	}
}

static void usage(FILE *out) {
	fputs("Usage: curve-mpris {status|list|play-pause|next|prev|previous|-h}\n", out);
}

int main(int argc, char **argv) {
	if (argc < 2) {
		usage(stderr);
		return 1;
	}

	const char *cmd = argv[1];
	if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
		usage(stdout);
		return 0;
	}

	bool is_status = strcmp(cmd, "status") == 0;
	bool is_list = strcmp(cmd, "list") == 0;
	bool is_play_pause = strcmp(cmd, "play-pause") == 0;
	bool is_next = strcmp(cmd, "next") == 0;
	bool is_prev = strcmp(cmd, "prev") == 0 || strcmp(cmd, "previous") == 0;

	if (!is_status && !is_list && !is_play_pause && !is_next && !is_prev) {
		usage(stderr);
		return 1;
	}

	struct mpris *m = mpris_create(NULL, NULL);
	if (!m) return 1;
	mpris_wait_ready(m, READY_TIMEOUT_MS);

	int rc = 0;
	if (is_status) {
		struct mpris_now_playing np;
		mpris_get_now_playing(m, &np);
		if (np.status == MPRIS_STATUS_PLAYING || np.status == MPRIS_STATUS_PAUSED) {
			fputs(status_name(np.status), stdout);
			putchar('\t');
			print_field(np.artist);
			putchar('\t');
			print_field(np.title);
			putchar('\n');
		} else {
			fputs("None\t\t\n", stdout);
		}
	} else if (is_list) {
		int n = mpris_player_count(m);
		for (int i = 0; i < n; i++) {
			struct mpris_now_playing np;
			if (!mpris_player_info(m, i, &np)) continue;
			print_field(np.bus_name);
			putchar('\t');
			fputs(status_name(np.status), stdout);
			putchar('\t');
			print_field(np.artist);
			putchar('\t');
			print_field(np.title);
			putchar('\n');
		}
	} else if (is_play_pause) {
		rc = mpris_play_pause(m) ? 0 : 1;
	} else if (is_next) {
		rc = mpris_next(m) ? 0 : 1;
	} else if (is_prev) {
		rc = mpris_previous(m) ? 0 : 1;
	}

	mpris_destroy(m);
	return rc;
}
