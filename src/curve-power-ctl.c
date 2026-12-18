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
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

static const char *pm_test_env(const char *name) {
	if (geteuid() != getuid()) return NULL;
	if (!getenv("CURVE_PM_TEST_MODE")) return NULL;
	const char *v = getenv(name);
	return (v && *v) ? v : NULL;
}

static bool pid_file_alive(const char *path) {
	char buf[64] = {0};
	if (!read_first_line(path, buf, sizeof(buf))) return false;
	long pid = strtol(buf, NULL, 10);
	if (pid <= 1) return false;
	return (kill((pid_t)pid, 0) == 0 || errno == EPERM);
}

static const char *find_loginctl_bin(void) {
	const char *override = pm_test_env("CURVE_LOGINCTL_BIN");
	if (override) {
		return (access(override, X_OK) == 0) ? override : NULL;
	}
	if (access("/usr/bin/loginctl", X_OK) == 0) return "/usr/bin/loginctl";
	if (access("/bin/loginctl", X_OK) == 0) return "/bin/loginctl";
	return NULL;
}

static bool elogind_running(void) {
	const char *pid_path = pm_test_env("CURVE_ELOGIND_PID_PATH");
	if (!pid_path) pid_path = "/run/elogind.pid";
	const char *seats_path = pm_test_env("CURVE_ELOGIND_SEATS_PATH");
	if (!seats_path) seats_path = "/run/systemd/seats";

	struct stat st;
	if (pid_file_alive(pid_path) || stat(seats_path, &st) == 0) {
		return find_loginctl_bin() != NULL;
	}
	return false;
}

static void sleep_ms(unsigned int ms) {
	struct timespec req, rem;
	req.tv_sec = (time_t)(ms / 1000u);
	req.tv_nsec = (long)(ms % 1000u) * 1000000L;
	while (nanosleep(&req, &rem) < 0 && errno == EINTR) {
		req = rem;
	}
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

static void trim_line(char *s) {
	if (!s) return;
	size_t len = strlen(s);
	while (len > 0 && isspace((unsigned char)s[len - 1])) {
		s[--len] = '\0';
	}
	char *p = s;
	while (*p && isspace((unsigned char)*p)) p++;
	if (p != s) {
		memmove(s, p, strlen(p) + 1);
	}
}

static bool ci_contains_str(const char *hay, const char *needle) {
	if (!hay || !needle || !*needle) return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
				tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nlen) return true;
	}
	return false;
}

/* Return true strictly for pure USB keyboard devices:
 *   - At least one HID Boot Keyboard interface (bInterfaceClass=03, SubClass=01, Protocol=01)
 *   - NO HID Mouse interface (bInterfaceClass=03 & bInterfaceProtocol=02)
 *   - NOT a hub (09), Bluetooth/wireless radio (e0), or product matching Receiver/Mouse/Bluetooth/Hub
 */
static bool usb_device_is_pure_keyboard(const char *usb_root, const char *dev_name) {
	char path[512], buf[256];

	snprintf(path, sizeof(path), "%s/%s/bDeviceClass", usb_root, dev_name);
	if (read_first_line(path, buf, sizeof(buf))) {
		trim_line(buf);
		if (strcasecmp(buf, "09") == 0 || strcasecmp(buf, "e0") == 0) {
			return false;
		}
	}

	snprintf(path, sizeof(path), "%s/%s/product", usb_root, dev_name);
	if (read_first_line(path, buf, sizeof(buf))) {
		if (ci_contains_str(buf, "receiver") ||
				ci_contains_str(buf, "mouse") ||
				ci_contains_str(buf, "bluetooth") ||
				ci_contains_str(buf, "hub")) {
			return false;
		}
	}

	DIR *dp = opendir(usb_root);
	if (!dp) return false;

	bool has_kbd = false;
	bool has_mouse = false;
	bool disqualified = false;
	size_t dlen = strlen(dev_name);
	struct dirent *de;

	while ((de = readdir(dp)) != NULL) {
		if (strncmp(de->d_name, dev_name, dlen) != 0 || de->d_name[dlen] != ':') {
			continue;
		}
		char icls[32] = {0}, isub[32] = {0}, iproto[32] = {0};
		snprintf(path, sizeof(path), "%s/%s/bInterfaceClass", usb_root, de->d_name);
		if (!read_first_line(path, icls, sizeof(icls))) continue;
		snprintf(path, sizeof(path), "%s/%s/bInterfaceSubClass", usb_root, de->d_name);
		(void)read_first_line(path, isub, sizeof(isub));
		snprintf(path, sizeof(path), "%s/%s/bInterfaceProtocol", usb_root, de->d_name);
		(void)read_first_line(path, iproto, sizeof(iproto));
		trim_line(icls);
		trim_line(isub);
		trim_line(iproto);

		if (strcasecmp(icls, "09") == 0 || strcasecmp(icls, "e0") == 0) {
			disqualified = true;
		} else if (strcasecmp(icls, "03") == 0 && strcasecmp(iproto, "02") == 0) {
			has_mouse = true;
		} else if (strcasecmp(icls, "03") == 0 &&
				strcasecmp(isub, "01") == 0 &&
				strcasecmp(iproto, "01") == 0) {
			has_kbd = true;
		}
	}
	closedir(dp);
	return has_kbd && !has_mouse && !disqualified;
}

static void sanitize_usb_wakeup_sources(const char *usb_root) {
	DIR *dp = opendir(usb_root);
	if (!dp) return;

	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] == '.' || strchr(de->d_name, ':') != NULL) {
			continue;
		}
		char wpath[512], cur[64];
		snprintf(wpath, sizeof(wpath), "%s/%s/power/wakeup", usb_root, de->d_name);
		if (!read_first_line(wpath, cur, sizeof(cur))) {
			continue;
		}
		trim_line(cur);
		bool keep = usb_device_is_pure_keyboard(usb_root, de->d_name);
		if (keep) {
			if (strcmp(cur, "enabled") != 0) {
				(void)write_str_file(wpath, "enabled\n");
			}
		} else {
			if (strcmp(cur, "enabled") == 0) {
				(void)write_str_file(wpath, "disabled\n");
			}
		}
	}
	closedir(dp);
}

/* Return true iff pci_bdf is an XHCI/USB controller (PCI class 0x0c03*) that currently
 * has at least one child USB device with power/wakeup == enabled. */
static bool pci_is_usb_ctrl_with_enabled_child(const char *pci_root,
		const char *usb_root, const char *bdf) {
	if (!bdf || !*bdf) return false;

	char cpath[512], cls[64];
	snprintf(cpath, sizeof(cpath), "%s/%s/class", pci_root, bdf);
	if (!read_first_line(cpath, cls, sizeof(cls))) {
		return false;
	}
	trim_line(cls);
	if (strncasecmp(cls, "0x0c03", 6) != 0) {
		return false;
	}

	char pdir[512], pci_rp[PATH_MAX];
	snprintf(pdir, sizeof(pdir), "%s/%s", pci_root, bdf);
	bool have_pci_rp = (realpath(pdir, pci_rp) != NULL);
	size_t pci_rplen = have_pci_rp ? strlen(pci_rp) : 0;

	char needle[96];
	snprintf(needle, sizeof(needle), "/%s/", bdf);

	DIR *dp = opendir(usb_root);
	if (!dp) return false;

	bool found = false;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] == '.' || strchr(de->d_name, ':') != NULL) {
			continue;
		}
		char wpath[512], wstate[64];
		snprintf(wpath, sizeof(wpath), "%s/%s/power/wakeup", usb_root, de->d_name);
		if (!read_first_line(wpath, wstate, sizeof(wstate))) {
			continue;
		}
		trim_line(wstate);
		if (strcmp(wstate, "enabled") != 0) {
			continue;
		}

		char udir[512], usb_rp[PATH_MAX];
		snprintf(udir, sizeof(udir), "%s/%s", usb_root, de->d_name);
		if (realpath(udir, usb_rp) != NULL) {
			if ((have_pci_rp && strncmp(usb_rp, pci_rp, pci_rplen) == 0 &&
					usb_rp[pci_rplen] == '/') ||
					strstr(usb_rp, needle) != NULL) {
				found = true;
				break;
			}
		}
	}
	closedir(dp);
	return found;
}

static void sanitize_wakeup_sources(void) {
	const char *usb_root = getenv("CURVE_USB_SYSFS");
	if (!usb_root || !*usb_root) usb_root = "/sys/bus/usb/devices";
	const char *pci_root = getenv("CURVE_PCI_SYSFS");
	if (!pci_root || !*pci_root) pci_root = "/sys/bus/pci/devices";
	const char *acpi_path = getenv("CURVE_ACPI_WAKEUP");
	if (!acpi_path || !*acpi_path) acpi_path = "/proc/acpi/wakeup";
	const char *toggle_log = getenv("CURVE_ACPI_TOGGLE_LOG");

	/* 1. Sanitize USB wakeup sources first so only pure USB keyboards remain enabled */
	sanitize_usb_wakeup_sources(usb_root);

	/* 2. Sanitize PCI sysfs power/wakeup attributes */
	DIR *pdp = opendir(pci_root);
	if (pdp) {
		struct dirent *de;
		while ((de = readdir(pdp)) != NULL) {
			if (de->d_name[0] == '.') continue;
			char wpath[512], cur[64];
			snprintf(wpath, sizeof(wpath), "%s/%s/power/wakeup", pci_root, de->d_name);
			if (!read_first_line(wpath, cur, sizeof(cur))) continue;
			trim_line(cur);
			bool keep = pci_is_usb_ctrl_with_enabled_child(pci_root, usb_root, de->d_name);
			if (!keep && strcmp(cur, "enabled") == 0) {
				(void)write_str_file(wpath, "disabled\n");
			} else if (keep && strcmp(cur, "disabled") == 0) {
				(void)write_str_file(wpath, "enabled\n");
			}
		}
		closedir(pdp);
	}

	/* 3. Sanitize /proc/acpi/wakeup: disable *enabled pci:... entries unless USB ctrl with enabled kbd child.
	 * Never disable non-PCI entries (PWRB, SLPB, LID0, etc.). */
	FILE *fp = fopen(acpi_path, "r");
	if (!fp) return;

	char to_disable[128][16];
	int n_disable = 0;
	char keep_names[64][16];
	int n_keep = 0;
	char line[256];

	while (fgets(line, sizeof(line), fp) != NULL) {
		char dev[16] = {0}, sstate[16] = {0}, status[32] = {0}, sysnode[128] = {0};
		int nf = sscanf(line, "%15s %15s %31s %127s", dev, sstate, status, sysnode);
		if (nf < 3 || strcmp(dev, "Device") == 0) {
			continue;
		}
		if (strcmp(status, "*enabled") != 0) {
			continue;
		}
		if (nf < 4 || strncmp(sysnode, "pci:", 4) != 0) {
			/* Non-PCI ACPI wake source (e.g. PWRB / SLPB) -> preserve */
			continue;
		}
		const char *bdf = sysnode + 4;
		if (pci_is_usb_ctrl_with_enabled_child(pci_root, usb_root, bdf)) {
			if (n_keep < 64) {
				snprintf(keep_names[n_keep++], sizeof(keep_names[0]), "%s", dev);
			}
		} else if (n_disable < 128) {
			bool dup = false;
			for (int i = 0; i < n_disable; i++) {
				if (strcmp(to_disable[i], dev) == 0) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				snprintf(to_disable[n_disable++], sizeof(to_disable[0]), "%s", dev);
			}
		}
	}
	fclose(fp);

	for (int i = 0; i < n_disable; i++) {
		bool shared_with_keep = false;
		for (int k = 0; k < n_keep; k++) {
			if (strcmp(to_disable[i], keep_names[k]) == 0) {
				shared_with_keep = true;
				break;
			}
		}
		if (shared_with_keep) continue;

		char msg[24];
		snprintf(msg, sizeof(msg), "%s\n", to_disable[i]);
		(void)write_str_file(acpi_path, msg);
		if (toggle_log && *toggle_log) {
			int lfd = open(toggle_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
			if (lfd >= 0) {
				(void)write(lfd, msg, strlen(msg));
				close(lfd);
			}
		}
	}
}

static int do_suspend_root(void) {
	if (getenv("CURVE_PM_DRYRUN")) {
		sanitize_wakeup_sources();
		return 0;
	}
	const bool test_mode = (pm_test_env("CURVE_POWER_STATE_PATH") != NULL);
	if (!test_mode) {
		sync();
	}
	sanitize_wakeup_sources();

	/*
	 * 1. When elogind is active, delegate S3 suspend exclusively to loginctl suspend.
	 *    elogind invokes /usr/lib/elogind/system-sleep/nvidia -> /usr/bin/nvidia-sleep.sh,
	 *    which performs atomic VT 63 switch + seatd drmDropMaster settle + GPU suspend/resume.
	 *    curve-power-ctl must NEVER write /proc/driver/nvidia/suspend behind elogind's back.
	 */
	if (elogind_running()) {
		const char *lbin = find_loginctl_bin();
		if (lbin) {
			char *largv[] = { (char *)lbin, "suspend", NULL };
			if (run_wait_argv(largv) == 0) {
				if (!test_mode) {
					wake_all_compositor_sessions();
				}
				return 0;
			}
		}
	}

	/*
	 * 2. Non-elogind direct fallback path:
	 *    - If NVIDIA suspend proc interface is present, delegate VT switch + GPU suspend/resume
	 *      strictly to /usr/bin/nvidia-sleep.sh (never writing /proc/driver/nvidia/suspend raw).
	 *      Abort S3 entry immediately if nvidia-sleep.sh suspend fails.
	 *    - On non-NVIDIA KMS systems, switch to VT 63 and settle 300ms so seatd delivers
	 *      disable_seat (drmDropMaster) before writing /sys/power/state.
	 */
	const char *nv_proc = pm_test_env("CURVE_NVIDIA_SUSPEND_PROC");
	if (!nv_proc) nv_proc = "/proc/driver/nvidia/suspend";
	const char *nv_sleep_sh = pm_test_env("CURVE_NVIDIA_SLEEP_SH");
	if (!nv_sleep_sh) nv_sleep_sh = "/usr/bin/nvidia-sleep.sh";
	const char *power_state_path = pm_test_env("CURVE_POWER_STATE_PATH");
	if (!power_state_path) power_state_path = "/sys/power/state";
	const char *fb0_blank_path = pm_test_env("CURVE_FB0_BLANK_PATH");
	if (!fb0_blank_path) fb0_blank_path = "/sys/class/graphics/fb0/blank";

	char states[128] = {0};
	const char *target = "mem\n";
	if (read_first_line(power_state_path, states, sizeof(states))) {
		if (strstr(states, "mem") == NULL && strstr(states, "freeze") != NULL) {
			target = "freeze\n";
		}
	}

	if (access(nv_proc, F_OK) == 0) {
		if (access(nv_sleep_sh, X_OK) != 0) {
			fprintf(stderr,
				"curve-power-ctl: missing executable %s; aborting NVIDIA suspend\n",
				nv_sleep_sh);
			return 1;
		}
		char *sargv[] = { (char *)nv_sleep_sh, "suspend", NULL };
		if (run_wait_argv(sargv) != 0) {
			fprintf(stderr,
				"curve-power-ctl: %s suspend failed; aborting S3 entry\n",
				nv_sleep_sh);
			return 1;
		}
		bool ok = write_str_file(power_state_path, target);
		char *rargv[] = { (char *)nv_sleep_sh, "resume", NULL };
		(void)run_wait_argv(rargv);
		(void)write_str_file(fb0_blank_path, "0\n");
		if (!test_mode) {
			wake_all_compositor_sessions();
		}
		return ok ? 0 : 1;
	}

	int tty_fd = test_mode ? -1 : open_console_fd();
	int orig_vt = (tty_fd >= 0) ? detect_active_vt(tty_fd) : -1;
	bool switched_vt = false;
	if (orig_vt > 0 && orig_vt != 63) {
		switch_to_vt_bounded(tty_fd, 63);
		sleep_ms(300);
		switched_vt = true;
	}

	bool ok = write_str_file(power_state_path, target);
	(void)write_str_file(fb0_blank_path, "0\n");

	if (switched_vt && orig_vt > 0) {
		switch_to_vt_bounded(tty_fd, orig_vt);
		sleep_ms(100);
	} else if (tty_fd >= 0 && orig_vt > 0) {
		(void)ioctl(tty_fd, VT_ACTIVATE, orig_vt);
	}
	if (tty_fd >= 0) close(tty_fd);

	if (!test_mode) {
		wake_all_compositor_sessions();
	}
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
	signal(SIGPIPE, SIG_IGN);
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
		if (geteuid() == 0 || getenv("CURVE_PM_DRYRUN") != NULL ||
				pm_test_env("CURVE_POWER_STATE_PATH") != NULL) {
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
