/* SPDX-License-Identifier: 0BSD */
/*
 * curve-power-ctl.c - 0BSD privileged/non-root power, VT-safe suspend/resume,
 * and sysfs backlight helper for Curve Linux.
 *
 * Authorized passwordlessly for :wheel via opendoas:
 *   permit nopass :wheel as root cmd /usr/bin/curve-power-ctl
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "ipc_proto.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/vt.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SELF_BIN "/usr/bin/curve-power-ctl"

static void usage(const char *prog) {
	fprintf(stderr,
		"Usage: %s <poweroff | reboot | suspend | backlight <5..100>>\n",
		prog);
}

static bool write_str_file(const char *path, const char *val) {
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return false;
	size_t len = strlen(val);
	ssize_t nw = write(fd, val, len);
	close(fd);
	return nw == (ssize_t)len;
}

static bool read_first_line(const char *path, char *buf, size_t cap) {
	FILE *fp = fopen(path, "r");
	if (!fp) return false;
	bool ok = (fgets(buf, (int)cap, fp) != NULL);
	fclose(fp);
	if (ok) {
		char *nl = strpbrk(buf, "\r\n");
		if (nl) *nl = '\0';
	}
	return ok;
}

static bool elogind_running(void) {
	struct stat st;
	if (stat("/run/elogind.pid", &st) == 0 || stat("/run/systemd/seats", &st) == 0) {
		return access("/usr/bin/loginctl", X_OK) == 0 ||
			access("/bin/loginctl", X_OK) == 0;
	}
	return false;
}

static int run_wait_argv(char *const argv[]) {
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		execvp(argv[0], argv);
		_exit(127);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Send wake-outputs over UNIX IPC to a specific curvewm/curvewm-x11 socket */
static bool send_wake_to_socket(const char *sock_path) {
	if (!sock_path || !*sock_path) return false;
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	if (strlen(sock_path) >= sizeof(sa.sun_path)) return false;

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return false;
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, sock_path, strlen(sock_path) + 1);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return false;
	}
	(void)send(fd, "wake-outputs\n", 13, MSG_NOSIGNAL);
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	if (poll(&pfd, 1, 200) > 0) {
		char rep[32];
		(void)read(fd, rep, sizeof(rep));
	}
	close(fd);
	return true;
}

static void scan_dir_and_wake_sockets(const char *base_dir) {
	DIR *dp = opendir(base_dir);
	if (!dp) return;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char p1[512];
		snprintf(p1, sizeof(p1), "%s/%s/curvewm.sock", base_dir, de->d_name);
		send_wake_to_socket(p1);
		snprintf(p1, sizeof(p1), "%s/%s/curvewm-x11.sock", base_dir, de->d_name);
		send_wake_to_socket(p1);
	}
	closedir(dp);
}

static void wake_all_compositor_sessions(void) {
	char wl_sock[256], x11_sock[256];
	curve_ipc_socket_path(wl_sock, sizeof(wl_sock), false);
	curve_ipc_socket_path(x11_sock, sizeof(x11_sock), true);
	send_wake_to_socket(wl_sock);
	send_wake_to_socket(x11_sock);

	scan_dir_and_wake_sockets("/run/user");

	DIR *tmp = opendir("/tmp");
	if (tmp) {
		struct dirent *de;
		while ((de = readdir(tmp)) != NULL) {
			if (strncmp(de->d_name, "xdg-runtime-", 12) == 0) {
				char p[512];
				snprintf(p, sizeof(p), "/tmp/%s/curvewm.sock", de->d_name);
				send_wake_to_socket(p);
				snprintf(p, sizeof(p), "/tmp/%s/curvewm-x11.sock", de->d_name);
				send_wake_to_socket(p);
			} else if (strncmp(de->d_name, "curvewm-", 8) == 0) {
				char p[512];
				snprintf(p, sizeof(p), "/tmp/%s", de->d_name);
				send_wake_to_socket(p);
			}
		}
		closedir(tmp);
	}

	if (getenv("WAYLAND_DISPLAY") && access("/usr/lib/curvewm/curve-dpms", X_OK) == 0) {
		char *argv[] = { "/usr/lib/curvewm/curve-dpms", "on", NULL };
		(void)run_wait_argv(argv);
	}
}

/* ================= VT & SUSPEND/RESUME ENGINE ================= */

static int open_console_fd(void) {
	static const char *const devs[] = { "/dev/tty0", "/dev/console", "/dev/tty1", NULL };
	for (int i = 0; devs[i]; i++) {
		int fd = open(devs[i], O_RDWR | O_NOCTTY | O_CLOEXEC);
		if (fd >= 0) return fd;
	}
	return -1;
}

static int detect_active_vt(int tty_fd) {
	if (tty_fd >= 0) {
		struct vt_stat vts;
		memset(&vts, 0, sizeof(vts));
		if (ioctl(tty_fd, VT_GETSTATE, &vts) == 0 && vts.v_active >= 1 && vts.v_active <= 63) {
			return (int)vts.v_active;
		}
	}
	char buf[64] = {0};
	if (read_first_line("/sys/class/tty/tty0/active", buf, sizeof(buf))) {
		const char *p = buf;
		if (strncmp(p, "tty", 3) == 0) p += 3;
		int vt = atoi(p);
		if (vt >= 1 && vt <= 63) return vt;
	}
	return -1;
}

static void on_vt_alarm(int sig) {
	(void)sig;
}

static void switch_to_vt_bounded(int tty_fd, int vt) {
	if (tty_fd < 0 || vt < 1 || vt > 63) return;
	if (ioctl(tty_fd, VT_ACTIVATE, vt) != 0) return;

	struct sigaction sa, old_sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_vt_alarm;
	sigaction(SIGALRM, &sa, &old_sa);
	alarm(2);
	(void)ioctl(tty_fd, VT_WAITACTIVE, vt);
	alarm(0);
	sigaction(SIGALRM, &old_sa, NULL);
}

static int do_suspend_root(void) {
	sync();

	int tty_fd = open_console_fd();
	int orig_vt = detect_active_vt(tty_fd);
	bool has_nvidia = (access("/proc/driver/nvidia/suspend", W_OK) == 0);
	bool switched_vt = false;
	bool nvidia_suspended = false;

	if (has_nvidia) {
		if (orig_vt > 0 && orig_vt != 7) {
			switch_to_vt_bounded(tty_fd, 7);
			switched_vt = true;
		}
		if (write_str_file("/proc/driver/nvidia/suspend", "suspend\n")) {
			nvidia_suspended = true;
		}
	}

	bool ok = false;
	if (getenv("CURVE_PM_DRYRUN")) {
		ok = true;
	} else {
		char states[128] = {0};
		const char *target = "mem\n";
		if (read_first_line("/sys/power/state", states, sizeof(states))) {
			if (strstr(states, "mem") == NULL && strstr(states, "freeze") != NULL) {
				target = "freeze\n";
			}
		}
		ok = write_str_file("/sys/power/state", target);
	}

	/* Always restore NVIDIA GPU, unblank fbcon, restore GUI VT, and wake outputs */
	if (nvidia_suspended) {
		(void)write_str_file("/proc/driver/nvidia/suspend", "resume\n");
	}
	(void)write_str_file("/sys/class/graphics/fb0/blank", "0\n");

	if (switched_vt && orig_vt > 0) {
		switch_to_vt_bounded(tty_fd, orig_vt);
	} else if (tty_fd >= 0 && orig_vt > 0) {
		/* Re-assert active GUI VT so seatd/DRM master receives immediate wakeup */
		(void)ioctl(tty_fd, VT_ACTIVATE, orig_vt);
	}
	if (tty_fd >= 0) close(tty_fd);

	wake_all_compositor_sessions();
	return ok ? 0 : 1;
}

static int do_backlight_root(const char *arg) {
	if (!arg || !*arg) return 1;
	int pct = atoi(arg);
	if (pct < 5) pct = 5;
	if (pct > 100) pct = 100;

	const char *root = getenv("CURVE_BACKLIGHT_SYSFS");
	if (!root || !*root) root = "/sys/class/backlight";
	DIR *dp = opendir(root);
	if (!dp) return 1;

	bool any = false;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char p_max[512], p_cur[512], mbuf[64];
		snprintf(p_max, sizeof(p_max), "%s/%s/max_brightness", root, de->d_name);
		snprintf(p_cur, sizeof(p_cur), "%s/%s/brightness", root, de->d_name);
		if (!read_first_line(p_max, mbuf, sizeof(mbuf))) continue;
		long max_v = strtol(mbuf, NULL, 10);
		if (max_v <= 0) continue;
		long val = (max_v * (long)pct + 50L) / 100L;
		if (val < 1) val = 1;
		if (val > max_v) val = max_v;

		char vbuf[32];
		snprintf(vbuf, sizeof(vbuf), "%ld\n", val);
		if (write_str_file(p_cur, vbuf)) {
			any = true;
		}
	}
	closedir(dp);
	return any ? 0 : 1;
}

static int do_power_root(bool is_reboot) {
	sync();
	if (is_reboot) {
		if (access("/usr/sbin/reboot", X_OK) == 0) {
			execl("/usr/sbin/reboot", "reboot", (char *)NULL);
		}
		if (access("/sbin/reboot", X_OK) == 0) {
			execl("/sbin/reboot", "reboot", (char *)NULL);
		}
		if (access("/usr/sbin/runit-init", X_OK) == 0) {
			execl("/usr/sbin/runit-init", "runit-init", "6", (char *)NULL);
		}
		if (access("/sbin/runit-init", X_OK) == 0) {
			execl("/sbin/runit-init", "runit-init", "6", (char *)NULL);
		}
		if (access("/usr/bin/curio", X_OK) == 0) {
			execl("/usr/bin/curio", "curio", "reboot", "-f", (char *)NULL);
		}
	} else {
		if (access("/usr/sbin/poweroff", X_OK) == 0) {
			execl("/usr/sbin/poweroff", "poweroff", (char *)NULL);
		}
		if (access("/sbin/poweroff", X_OK) == 0) {
			execl("/sbin/poweroff", "poweroff", (char *)NULL);
		}
		if (access("/usr/sbin/runit-init", X_OK) == 0) {
			execl("/usr/sbin/runit-init", "runit-init", "0", (char *)NULL);
		}
		if (access("/sbin/runit-init", X_OK) == 0) {
			execl("/sbin/runit-init", "runit-init", "0", (char *)NULL);
		}
		if (access("/usr/bin/curio", X_OK) == 0) {
			execl("/usr/bin/curio", "curio", "poweroff", "-f", (char *)NULL);
		}
	}
	fprintf(stderr, "curve-power-ctl: failed to execute %s: %s\n",
		is_reboot ? "reboot" : "poweroff", strerror(errno));
	return 1;
}

static int escalate_nonroot(const char *self, const char *act, const char *arg2) {
	const char *target = (access(SELF_BIN, X_OK) == 0) ? SELF_BIN : self;
	char *doas_argv[6] = { "doas", "-n", (char *)target, (char *)act, (char *)arg2, NULL };
	int rc = run_wait_argv(doas_argv);
	if (rc == 0) return 0;

	if (strcmp(act, "poweroff") == 0 || strcmp(act, "reboot") == 0) {
		char sbin_cmd[64];
		snprintf(sbin_cmd, sizeof(sbin_cmd), "/usr/sbin/%s", act);
		char *d2[4] = { "doas", "-n", sbin_cmd, NULL };
		if (run_wait_argv(d2) == 0) return 0;
	}

	if (elogind_running() &&
			(strcmp(act, "poweroff") == 0 ||
			 strcmp(act, "reboot") == 0 ||
			 strcmp(act, "suspend") == 0)) {
		char *largv[3] = { "loginctl", (char *)act, NULL };
		if (run_wait_argv(largv) == 0) return 0;
	}

	char *sudo_argv[6] = { "sudo", "-n", (char *)target, (char *)act, (char *)arg2, NULL };
	if (run_wait_argv(sudo_argv) == 0) return 0;

	fprintf(stderr, "curve-power-ctl: permission denied for %s (check /etc/doas.conf :wheel rule)\n", act);
	return 1;
}

int main(int argc, char *argv[]) {
	if (argc < 2) {
		usage(argv[0]);
		return 1;
	}
	const char *act = argv[1];
	if (strcmp(act, "-h") == 0 || strcmp(act, "--help") == 0) {
		usage(argv[0]);
		return 0;
	}

	if (strcmp(act, "backlight") == 0) {
		if (argc < 3) {
			usage(argv[0]);
			return 1;
		}
		if (do_backlight_root(argv[2]) == 0) {
			return 0;
		}
		if (geteuid() != 0) {
			return escalate_nonroot(argv[0], "backlight", argv[2]);
		}
		return 1;
	}

	if (strcmp(act, "suspend") == 0) {
		if (geteuid() == 0) {
			return do_suspend_root();
		}
		int rc = escalate_nonroot(argv[0], "suspend", NULL);
		/* Immediately wake user's compositor outputs upon resume */
		wake_all_compositor_sessions();
		return rc;
	}

	if (strcmp(act, "poweroff") == 0) {
		if (geteuid() == 0) {
			return do_power_root(false);
		}
		return escalate_nonroot(argv[0], "poweroff", NULL);
	}

	if (strcmp(act, "reboot") == 0) {
		if (geteuid() == 0) {
			return do_power_root(true);
		}
		return escalate_nonroot(argv[0], "reboot", NULL);
	}

	usage(argv[0]);
	return 1;
}
