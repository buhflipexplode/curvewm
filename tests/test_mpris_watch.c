/* SPDX-License-Identifier: 0BSD */
/*
 * test_mpris_watch.c - Watcher exercising mpris_create / on_change /
 * mpris_get_fd / mpris_dispatch / mpris_tick / mpris_get_now_playing.
 *
 * Prints one line to stdout on every on_change callback:
 *   CHANGE visible=<0|1> status=<Playing|Paused|Stopped> bus=<...> artist=<...> title=<...> count=<n>
 * Exits cleanly on SIGTERM / SIGINT or after optional timeout_sec argv[1].
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpris_dbus.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
	(void)sig;
	g_stop = 1;
}

static const char *status_str(enum mpris_status st) {
	switch (st) {
	case MPRIS_STATUS_PLAYING: return "Playing";
	case MPRIS_STATUS_PAUSED:  return "Paused";
	default:                   return "Stopped";
	}
}

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct watch_ctx {
	struct mpris *m;
};

static void on_change(void *data) {
	struct watch_ctx *ctx = data;
	struct mpris_now_playing np;
	bool vis = mpris_get_now_playing(ctx->m, &np);
	printf("CHANGE visible=%d status=%s bus=%s artist=%s title=%s count=%d\n",
		vis ? 1 : 0, status_str(np.status), np.bus_name, np.artist, np.title,
		mpris_player_count(ctx->m));
	fflush(stdout);
}

int main(int argc, char **argv) {
	int max_sec = 30;
	if (argc > 1) max_sec = atoi(argv[1]);
	if (max_sec <= 0) max_sec = 30;

	setvbuf(stdout, NULL, _IOLBF, 0);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	struct watch_ctx ctx = { .m = NULL };
	ctx.m = mpris_create(on_change, &ctx);
	if (!ctx.m) {
		fprintf(stderr, "mpris_create failed\n");
		return 1;
	}

	puts("READY");
	fflush(stdout);

	long long deadline = now_ms() + (long long)max_sec * 1000;
	long long last_tick = now_ms();

	while (!g_stop && now_ms() < deadline) {
		int fd = mpris_get_fd(ctx.m);
		int wait_ms = 200;
		long long left = deadline - now_ms();
		if (left < wait_ms) wait_ms = (int)(left > 0 ? left : 0);

		if (fd >= 0) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			int r = poll(&pfd, 1, wait_ms);
			if (r > 0) mpris_dispatch(ctx.m);
		} else {
			struct pollfd dummy = { .fd = -1, .events = 0 };
			poll(&dummy, 0, wait_ms);
		}

		long long now = now_ms();
		if (now - last_tick >= 1000) {
			mpris_tick(ctx.m);
			last_tick = now;
		}
	}

	mpris_destroy(ctx.m);
	return 0;
}
