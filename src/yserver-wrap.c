/* SPDX-License-Identifier: 0BSD */
/*
 * yserver-wrap - Minimal audited setuid-root launcher for yserver on Curve Linux.
 *
 * Standalone yserver manages DRM master and Linux VT ioctls (KDSKBMODE,
 * KDSETMODE, VT_SETMODE) directly without libseat. This helper allows members
 * of group "seat" or "video" (or root) to start /usr/bin/yserver with a
 * strictly validated argument list and sanitized environment.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define YSERVER_BIN "/usr/bin/yserver"
#define MAX_ARGS 64
#define MAX_ENV  16

static volatile sig_atomic_t g_term_sig = 0;

static void on_signal(int sig) {
	g_term_sig = sig;
}

static bool caller_in_group(const char *group_name) {
	struct group *gr = getgrnam(group_name);
	if (!gr) {
		return false;
	}
	if (getgid() == gr->gr_gid) {
		return true;
	}
	int ngroups = getgroups(0, NULL);
	if (ngroups <= 0 || ngroups > 1024) {
		return false;
	}
	gid_t *groups = calloc((size_t)ngroups, sizeof(gid_t));
	if (!groups) {
		return false;
	}
	bool found = false;
	int n = getgroups(ngroups, groups);
	for (int i = 0; i < n; i++) {
		if (groups[i] == gr->gr_gid) {
			found = true;
			break;
		}
	}
	free(groups);
	return found;
}

static bool is_digits(const char *s, size_t max_len) {
	if (!s || !*s) {
		return false;
	}
	size_t n = 0;
	for (; s[n]; n++) {
		if (n >= max_len || !isdigit((unsigned char)s[n])) {
			return false;
		}
	}
	return true;
}

static bool is_safe_drm_list(const char *s) {
	if (!s || !*s || strlen(s) > 256) {
		return false;
	}
	const char *p = s;
	while (*p) {
		if (strncmp(p, "/dev/dri/card", 13) != 0) {
			return false;
		}
		p += 13;
		if (!isdigit((unsigned char)*p)) {
			return false;
		}
		while (isdigit((unsigned char)*p)) {
			p++;
		}
		if (*p == ',') {
			p++;
			if (!*p) {
				return false;
			}
		} else if (*p != '\0') {
			return false;
		}
	}
	return true;
}

static bool is_safe_token(const char *s, size_t max_len, const char *extra) {
	if (!s || !*s) {
		return false;
	}
	size_t n = 0;
	for (; s[n]; n++) {
		unsigned char c = (unsigned char)s[n];
		if (n >= max_len) {
			return false;
		}
		if (!isalnum(c) && !strchr(extra, (int)c)) {
			return false;
		}
	}
	return true;
}

static bool fd_is_open(int fd) {
	return fd >= 3 && fd <= 32 && fcntl(fd, F_GETFD) != -1;
}

static bool valid_user_auth_file(const char *path, uid_t ruid) {
	if (!path || path[0] != '/' || strstr(path, "..") != NULL) {
		return false;
	}
	struct stat st;
	if (lstat(path, &st) != 0) {
		return false;
	}
	if (!S_ISREG(st.st_mode)) {
		return false;
	}
	if (ruid != 0 && st.st_uid != ruid) {
		return false;
	}
	return true;
}

int main(int argc, char *argv[]) {
	uid_t ruid = getuid();

	if (ruid != 0 && !caller_in_group("seat") && !caller_in_group("video")) {
		fprintf(stderr, "yserver-wrap: caller must be root or in group seat or video\n");
		return 1;
	}

	char *yargv[MAX_ARGS];
	int yargc = 0;
	yargv[yargc++] = YSERVER_BIN;

	int ctrl_fd = -1;
	bool expect_vrr_arg = false;

	for (int i = 1; i < argc; i++) {
		char *a = argv[i];
		if (yargc >= MAX_ARGS - 2) {
			fprintf(stderr, "yserver-wrap: too many arguments\n");
			return 2;
		}

		if (expect_vrr_arg) {
			expect_vrr_arg = false;
			if (strcmp(a, "all") == 0 || strcmp(a, "auto") == 0 || strcmp(a, "off") == 0) {
				yargv[yargc++] = a;
				continue;
			}
		}

		if (strcmp(a, "-ctrlfd") == 0) {
			if (i + 1 >= argc || !is_digits(argv[i + 1], 2)) {
				fprintf(stderr, "yserver-wrap: invalid -ctrlfd\n");
				return 2;
			}
			ctrl_fd = atoi(argv[++i]);
			if (!fd_is_open(ctrl_fd)) {
				fprintf(stderr, "yserver-wrap: -ctrlfd %d is not open\n", ctrl_fd);
				return 2;
			}
			continue;
		}

		if (a[0] == ':' && is_digits(a + 1, 4)) {
			yargv[yargc++] = a;
		} else if (strncmp(a, "vt", 2) == 0 && is_digits(a + 2, 2)) {
			int vt = atoi(a + 2);
			if (vt < 1 || vt > 63) {
				fprintf(stderr, "yserver-wrap: invalid VT %s\n", a);
				return 2;
			}
			yargv[yargc++] = a;
		} else if (strcmp(a, "-displayfd") == 0) {
			if (i + 1 >= argc || !is_digits(argv[i + 1], 2)) {
				fprintf(stderr, "yserver-wrap: invalid -displayfd\n");
				return 2;
			}
			int dfd = atoi(argv[i + 1]);
			if (!fd_is_open(dfd)) {
				fprintf(stderr, "yserver-wrap: -displayfd %d is not open\n", dfd);
				return 2;
			}
			yargv[yargc++] = a;
			yargv[yargc++] = argv[++i];
		} else if (strcmp(a, "-nolisten") == 0) {
			if (i + 1 >= argc ||
			    (strcmp(argv[i + 1], "tcp") != 0 && strcmp(argv[i + 1], "local") != 0)) {
				fprintf(stderr, "yserver-wrap: invalid -nolisten argument\n");
				return 2;
			}
			yargv[yargc++] = a;
			yargv[yargc++] = argv[++i];
		} else if (strcmp(a, "-auth") == 0) {
			if (i + 1 >= argc || !valid_user_auth_file(argv[i + 1], ruid)) {
				fprintf(stderr, "yserver-wrap: invalid -auth file\n");
				return 2;
			}
			yargv[yargc++] = a;
			yargv[yargc++] = argv[++i];
		} else if (strcmp(a, "-dpi") == 0) {
			if (i + 1 >= argc || !is_digits(argv[i + 1], 4)) {
				fprintf(stderr, "yserver-wrap: invalid -dpi\n");
				return 2;
			}
			yargv[yargc++] = a;
			yargv[yargc++] = argv[++i];
		} else if (strcmp(a, "--headless") == 0 ||
		           strcmp(a, "-once") == 0 ||
		           strcmp(a, "-reset") == 0 ||
		           strcmp(a, "-terminate") == 0 ||
		           strcmp(a, "-verbose") == 0 ||
		           strcmp(a, "--version") == 0 ||
		           strcmp(a, "-version") == 0 ||
		           strcmp(a, "--vrr=all") == 0 ||
		           strcmp(a, "--vrr=auto") == 0 ||
		           strcmp(a, "--vrr=off") == 0) {
			yargv[yargc++] = a;
		} else if (strcmp(a, "--vrr") == 0) {
			yargv[yargc++] = a;
			expect_vrr_arg = true;
		} else {
			fprintf(stderr, "yserver-wrap: disallowed argument '%s'\n", a);
			return 2;
		}
	}
	yargv[yargc] = NULL;

	/* Build strict allowlist environment (no LD_*, VK_*, MESA_*, etc.). */
	char *yenvp[MAX_ENV];
	char env_home[256], env_user[128], env_xdg[128], env_sw[64];
	char env_drm[300], env_log[160], env_term[96];
	int yenvc = 0;

	yenvp[yenvc++] = "PATH=/usr/bin:/usr/sbin";

	struct passwd *pw = getpwuid(ruid);
	if (pw) {
		if (pw->pw_dir && pw->pw_dir[0] == '/') {
			snprintf(env_home, sizeof(env_home), "HOME=%s", pw->pw_dir);
			yenvp[yenvc++] = env_home;
		}
		if (pw->pw_name && pw->pw_name[0]) {
			snprintf(env_user, sizeof(env_user), "USER=%s", pw->pw_name);
			yenvp[yenvc++] = env_user;
		}
	}

	const char *v = getenv("YSERVER_ALLOW_SOFTWARE_VULKAN");
	if (v && (strcmp(v, "0") == 0 || strcmp(v, "1") == 0)) {
		snprintf(env_sw, sizeof(env_sw), "YSERVER_ALLOW_SOFTWARE_VULKAN=%s", v);
		yenvp[yenvc++] = env_sw;
	}

	v = getenv("YSERVER_DRM_DEVICE");
	if (v && is_safe_drm_list(v)) {
		snprintf(env_drm, sizeof(env_drm), "YSERVER_DRM_DEVICE=%s", v);
		yenvp[yenvc++] = env_drm;
	}

	v = getenv("XDG_RUNTIME_DIR");
	if (v) {
		char exp1[64], exp2[64];
		snprintf(exp1, sizeof(exp1), "/run/user/%lu", (unsigned long)ruid);
		snprintf(exp2, sizeof(exp2), "/tmp/xdg-runtime-%lu", (unsigned long)ruid);
		if (strcmp(v, exp1) == 0 || strcmp(v, exp2) == 0) {
			snprintf(env_xdg, sizeof(env_xdg), "XDG_RUNTIME_DIR=%s", v);
			yenvp[yenvc++] = env_xdg;
		}
	}

	v = getenv("RUST_LOG");
	if (v && is_safe_token(v, 128, "_,=:-")) {
		snprintf(env_log, sizeof(env_log), "RUST_LOG=%s", v);
		yenvp[yenvc++] = env_log;
	}

	v = getenv("TERM");
	if (v && is_safe_token(v, 64, "_.+-")) {
		snprintf(env_term, sizeof(env_term), "TERM=%s", v);
		yenvp[yenvc++] = env_term;
	}

	yenvp[yenvc] = NULL;

	if (setgid(0) != 0 || setuid(0) != 0) {
		perror("yserver-wrap: setuid/setgid");
		return 1;
	}

	/* Ensure /tmp/.X11-unix exists with world-writable sticky mode 1777 so
	 * running yserver as root does not leave a 0755 dir blocking rootless
	 * user X servers later. */
	{
		struct stat xst;
		if (lstat("/tmp/.X11-unix", &xst) != 0) {
			if (mkdir("/tmp/.X11-unix", 01777) == 0) {
				(void)chmod("/tmp/.X11-unix", 01777);
			}
		} else if (S_ISDIR(xst.st_mode) && !S_ISLNK(xst.st_mode) && xst.st_uid == 0) {
			(void)chmod("/tmp/.X11-unix", 01777);
		}
	}

	if (ctrl_fd < 0) {
		execve(YSERVER_BIN, yargv, yenvp);
		perror("yserver-wrap: execve");
		return 127;
	}

	/* Ensure wrapper is notified if parent dies unexpectedly. */
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	pid_t child = fork();
	if (child < 0) {
		perror("yserver-wrap: fork");
		return 1;
	}
	if (child == 0) {
		close(ctrl_fd);
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		execve(YSERVER_BIN, yargv, yenvp);
		perror("yserver-wrap: execve");
		_exit(127);
	}

	struct pollfd pfd;
	pfd.fd = ctrl_fd;
	pfd.events = POLLIN | POLLHUP | POLLERR;

	int status = 0;
	for (;;) {
		pid_t w = waitpid(child, &status, WNOHANG);
		if (w == child) {
			if (WIFEXITED(status)) {
				return WEXITSTATUS(status);
			}
			if (WIFSIGNALED(status)) {
				return 128 + WTERMSIG(status);
			}
			return 0;
		}
		if (g_term_sig) {
			break;
		}
		int pr = poll(&pfd, 1, 100);
		if (pr > 0) {
			if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
				break;
			}
			if (pfd.revents & POLLIN) {
				char buf[16];
				ssize_t n = read(ctrl_fd, buf, sizeof(buf));
				if (n <= 0) {
					break;
				}
			}
		}
	}

	/* Control channel closed or signal received: stop yserver cleanly. */
	kill(child, SIGTERM);
	for (int i = 0; i < 30; i++) {
		if (waitpid(child, &status, WNOHANG) == child) {
			return 0;
		}
		struct timespec ts = { 0, 100000000L };
		nanosleep(&ts, NULL);
	}
	kill(child, SIGKILL);
	(void)waitpid(child, &status, 0);
	return 0;
}
