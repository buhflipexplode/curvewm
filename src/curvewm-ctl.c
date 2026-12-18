/* SPDX-License-Identifier: 0BSD */
/*
 * curvewm-ctl.c - UNIX IPC control client for curvewm (Wayland) and curvewm-x11.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "ipc_proto.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void usage(const char *prog) {
	fprintf(stderr,
		"Usage: %s [-s socket] <command> [args...]\n"
		"Commands:\n"
		"  status [--json|--kv]\n"
		"  list-windows\n"
		"  cursor-pos\n"
		"  bar-info\n"
		"  subscribe\n"
		"  ws <1..10|next|prev>\n"
		"  move-ws <1..10|next|prev>\n"
		"  layout <master-stack|gapless|floating|cycle>\n"
		"  focus <next|prev|master|id <id>|app <app_id>>\n"
		"  focus-window <id>\n"
		"  minimize-window <id> [toggle|on|off]\n"
		"  close-window <id>\n"
		"  maximize [toggle|on|off]\n"
		"  minimize [toggle|on|off]\n"
		"  fullscreen [toggle|on|off]\n"
		"  close\n"
		"  float-resize\n"
		"  wallpaper <path>\n"
		"  brightness <5..100|+N|-N>\n"
		"  scrim <0..100>\n"
		"  theme <dark|light|toggle>\n"
		"  wake-outputs\n",
		prog);
}

static int try_connect(const char *path) {
	if (!path || !*path) return -1;
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	if (strlen(path) >= sizeof(sa.sun_path)) return -1;
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, path, strlen(path) + 1);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int connect_auto(const char *override_sock) {
	if (override_sock && *override_sock) {
		return try_connect(override_sock);
	}
	const char *env_sock = getenv("CURVEWM_SOCK");
	if (env_sock && *env_sock) {
		int fd = try_connect(env_sock);
		if (fd >= 0) return fd;
	}
	char wl_path[256], x11_path[256];
	curve_ipc_socket_path(wl_path, sizeof(wl_path), false);
	curve_ipc_socket_path(x11_path, sizeof(x11_path), true);

	bool prefer_x11 = (!getenv("WAYLAND_DISPLAY") && getenv("DISPLAY") != NULL);
	const char *first = prefer_x11 ? x11_path : wl_path;
	const char *second = prefer_x11 ? wl_path : x11_path;

	int fd = try_connect(first);
	if (fd >= 0) return fd;
	return try_connect(second);
}

static bool write_all(int fd, const char *buf, size_t len) {
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		off += (size_t)n;
	}
	return true;
}

int main(int argc, char *argv[]) {
	signal(SIGPIPE, SIG_IGN);
	const char *sock_override = NULL;
	static const struct option long_opts[] = {
		{ "socket", required_argument, NULL, 's' },
		{ "help",   no_argument,       NULL, 'h' },
		{ NULL,     0,                 NULL, 0   },
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "+s:h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			sock_override = optarg;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}
	if (optind >= argc) {
		usage(argv[0]);
		return 1;
	}

	const char *cmd = argv[optind];
	bool is_subscribe = (strcmp(cmd, "subscribe") == 0);
	bool is_status_kv = false;
	bool is_status_json = false;
	bool is_single_line_query = (strcmp(cmd, "cursor-pos") == 0);

	char wire[2048];
	if (strcmp(cmd, "status") == 0) {
		if (optind + 1 < argc &&
				(strcmp(argv[optind + 1], "--json") == 0 ||
				 strcmp(argv[optind + 1], "json") == 0)) {
			is_status_json = true;
			snprintf(wire, sizeof(wire), "status json\n");
		} else {
			is_status_kv = true;
			snprintf(wire, sizeof(wire), "status\n");
		}
	} else if (strcmp(cmd, "bar-info") == 0) {
		is_status_kv = true;
		snprintf(wire, sizeof(wire), "bar-info\n");
	} else if (strcmp(cmd, "list-windows") == 0) {
		is_status_kv = true;
		snprintf(wire, sizeof(wire), "list-windows\n");
	} else if (strcmp(cmd, "wallpaper") == 0 && optind + 1 < argc) {
		/* Resolve relative wallpaper paths against caller's CWD before sending */
		char resolved[PATH_MAX];
		const char *arg = argv[optind + 1];
		if (arg[0] == '~' && (arg[1] == '/' || arg[1] == '\0')) {
			const char *home = getenv("HOME");
			if (home && *home) {
				snprintf(resolved, sizeof(resolved), "%s%s", home, arg + 1);
				arg = resolved;
			}
		} else if (arg[0] != '/') {
			char *rp = realpath(arg, resolved);
			if (rp) arg = rp;
		}
		int n = snprintf(wire, sizeof(wire), "wallpaper %s\n", arg);
		if (n < 0 || (size_t)n >= sizeof(wire)) {
			fprintf(stderr, "curvewm-ctl: wallpaper path too long\n");
			return 1;
		}
	} else {
		size_t off = 0;
		for (int i = optind; i < argc; i++) {
			int n = snprintf(wire + off, sizeof(wire) - off, "%s%s",
				i > optind ? " " : "", argv[i]);
			if (n < 0 || off + (size_t)n + 2 >= sizeof(wire)) {
				fprintf(stderr, "curvewm-ctl: command too long\n");
				return 1;
			}
			off += (size_t)n;
		}
		wire[off++] = '\n';
		wire[off] = '\0';
	}

	int fd = connect_auto(sock_override);
	if (fd < 0) {
		fprintf(stderr, "curvewm-ctl: cannot connect to curvewm socket\n");
		return 1;
	}
	if (!write_all(fd, wire, strlen(wire))) {
		fprintf(stderr, "curvewm-ctl: write failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	FILE *fp = fdopen(fd, "r");
	if (!fp) {
		close(fd);
		return 1;
	}

	char line[8192];
	if (is_subscribe) {
		while (fgets(line, sizeof(line), fp)) {
			fputs(line, stdout);
			fflush(stdout);
		}
		fclose(fp);
		return 0;
	}

	if (is_status_kv) {
		bool got_end = false;
		bool got_any = false;
		while (fgets(line, sizeof(line), fp)) {
			if (strcmp(line, "END\n") == 0 || strcmp(line, "END\r\n") == 0) {
				got_end = true;
				break;
			}
			fputs(line, stdout);
			got_any = true;
		}
		fclose(fp);
		return (got_any || got_end) ? 0 : 1;
	}

	if (is_status_json) {
		bool got = (fgets(line, sizeof(line), fp) != NULL);
		if (got) {
			fputs(line, stdout);
		}
		fclose(fp);
		return got ? 0 : 1;
	}

	if (is_single_line_query) {
		bool got = (fgets(line, sizeof(line), fp) != NULL);
		fclose(fp);
		if (got && strncmp(line, "OK", 2) == 0) {
			fputs(line, stdout);
			return 0;
		}
		if (got) fputs(line, stderr);
		return 1;
	}

	/* Mutating command: expect OK or ERR ... */
	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return 1;
	}
	fclose(fp);
	if (strncmp(line, "OK", 2) == 0) {
		return 0;
	}
	fputs(line, stderr);
	return 1;
}
