/* SPDX-License-Identifier: 0BSD */
/*
 * curve-brightness.c - 3-tier real display brightness controller for Curve Linux:
 *   1. Laptop sysfs backlight (/sys/class/backlight/ or curve-power-ctl backlight)
 *   2. External desktop monitor VESA DDC/CI VCP 0x10 (Luminance) over /dev/i2c-N
 *      address 0x37 with $XDG_RUNTIME_DIR/curve-ddcci.cache and short timeouts
 *   3. Compositor CRTC gamma LUT fallback via curvewm / curvewm-x11 UNIX IPC
 *
 * Never modifies wallpaper scrim.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "ipc_proto.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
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

#define DDCCI_ADDR          0x37
#define DDCCI_HOST_W        0x6E
#define DDCCI_HOST_R        0x6F
#define DDCCI_SRC_ADDR      0x51
#define DDCCI_VCP_LUMINANCE 0x10
#define PROBE_BUDGET_MS     120

static int clamp_pct(int v) {
	if (v < 5) return 5;
	if (v > 100) return 100;
	return v;
}

static uint64_t now_mono_ms(void) {
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void sleep_ms(int ms) {
	if (ms <= 0) return;
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
	}
}

static void runtime_file_path(char *buf, size_t cap, const char *name) {
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	if (xdg && *xdg) {
		snprintf(buf, cap, "%s/%s", xdg, name);
	} else {
		snprintf(buf, cap, "/tmp/%s-%lu", name, (unsigned long)getuid());
	}
}

/* ================= TIER 1: SYSFS BACKLIGHT ================= */

static bool read_long_file(const char *path, long *out) {
	FILE *fp = fopen(path, "r");
	if (!fp) return false;
	char buf[64];
	bool ok = false;
	if (fgets(buf, sizeof(buf), fp)) {
		char *end = NULL;
		long v = strtol(buf, &end, 10);
		if (end != buf) {
			*out = v;
			ok = true;
		}
	}
	fclose(fp);
	return ok;
}

static bool find_best_sysfs_backlight(char *out_dir, size_t cap,
		long *out_cur, long *out_max) {
	const char *root = getenv("CURVE_BACKLIGHT_SYSFS");
	if (!root || !*root) root = "/sys/class/backlight";

	DIR *dp = opendir(root);
	if (!dp) return false;

	bool found = false;
	int best_rank = -1;
	long best_max = 0, best_cur = 0;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char bdir[512], p_cur[600], p_max[600], p_type[600];
		snprintf(bdir, sizeof(bdir), "%s/%s", root, de->d_name);
		snprintf(p_cur, sizeof(p_cur), "%s/brightness", bdir);
		snprintf(p_max, sizeof(p_max), "%s/max_brightness", bdir);
		snprintf(p_type, sizeof(p_type), "%s/type", bdir);

		long cur = 0, max = 0;
		if (!read_long_file(p_cur, &cur) || !read_long_file(p_max, &max) || max <= 0) {
			continue;
		}
		int rank = 1;
		FILE *tf = fopen(p_type, "r");
		if (tf) {
			char tbuf[32];
			if (fgets(tbuf, sizeof(tbuf), tf)) {
				if (strncmp(tbuf, "raw", 3) == 0) rank = 3;
				else if (strncmp(tbuf, "platform", 8) == 0) rank = 2;
			}
			fclose(tf);
		}
		if (!found || rank > best_rank || (rank == best_rank && max > best_max)) {
			found = true;
			best_rank = rank;
			best_max = max;
			best_cur = cur;
			snprintf(out_dir, cap, "%s", bdir);
		}
	}
	closedir(dp);
	if (found) {
		if (out_cur) *out_cur = best_cur;
		if (out_max) *out_max = best_max;
	}
	return found;
}

static bool sysfs_bright_get(int *out_pct) {
	char bdir[512];
	long cur = 0, max = 0;
	if (!find_best_sysfs_backlight(bdir, sizeof(bdir), &cur, &max)) {
		return false;
	}
	int pct = (int)((cur * 100L + max / 2L) / max);
	*out_pct = clamp_pct(pct);
	return true;
}

static bool run_power_ctl_backlight(int pct) {
	const char *helper = "/usr/bin/curve-power-ctl";
	if (access(helper, X_OK) != 0) return false;

	char pct_s[16];
	snprintf(pct_s, sizeof(pct_s), "%d", pct);

	pid_t pid = fork();
	if (pid < 0) return false;
	if (pid == 0) {
		int dn = open("/dev/null", O_RDWR);
		if (dn >= 0) {
			dup2(dn, STDIN_FILENO);
			dup2(dn, STDOUT_FILENO);
			dup2(dn, STDERR_FILENO);
			if (dn > 2) close(dn);
		}
		if (geteuid() == 0) {
			execl(helper, "curve-power-ctl", "backlight", pct_s, (char *)NULL);
		} else {
			execlp("doas", "doas", "-n", helper, "backlight", pct_s, (char *)NULL);
		}
		_exit(127);
	}

	uint64_t deadline = now_mono_ms() + 180;
	int status = 0;
	for (;;) {
		pid_t w = waitpid(pid, &status, WNOHANG);
		if (w == pid) {
			return WIFEXITED(status) && WEXITSTATUS(status) == 0;
		}
		if (w < 0) return false;
		if (now_mono_ms() >= deadline) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			return false;
		}
		sleep_ms(5);
	}
}

static bool sysfs_bright_set(int pct) {
	char bdir[512];
	long cur = 0, max = 0;
	if (!find_best_sysfs_backlight(bdir, sizeof(bdir), &cur, &max)) {
		return false;
	}
	pct = clamp_pct(pct);
	long val = (max * (long)pct + 50L) / 100L;
	if (val < 1) val = 1;
	if (val > max) val = max;

	char p_cur[600];
	snprintf(p_cur, sizeof(p_cur), "%s/brightness", bdir);
	int fd = open(p_cur, O_WRONLY);
	if (fd >= 0) {
		char num[32];
		int len = snprintf(num, sizeof(num), "%ld\n", val);
		ssize_t nw = write(fd, num, (size_t)len);
		close(fd);
		if (nw == len) return true;
	}
	return run_power_ctl_backlight(pct);
}

/* ================= TIER 2: VESA DDC/CI VCP 0x10 OVER /dev/i2c-* ================= */

struct ddcci_cache {
	int bus;       /* -1 if known absent */
	int max_val;   /* typically 100 */
	int last_pct;  /* 5..100 or -1 */
	time_t ts;
};

static bool ddcci_cache_load(struct ddcci_cache *c) {
	char path[512];
	runtime_file_path(path, sizeof(path), "curve-ddcci.cache");
	FILE *fp = fopen(path, "r");
	if (!fp) return false;
	int bus = -2, maxv = 100, pct = -1;
	long long ts = 0;
	int n = fscanf(fp, "bus=%d max=%d pct=%d ts=%lld", &bus, &maxv, &pct, &ts);
	fclose(fp);
	if (n < 4 || bus < -1 || maxv <= 0) return false;
	c->bus = bus;
	c->max_val = maxv;
	c->last_pct = pct;
	c->ts = (time_t)ts;
	return true;
}

static void ddcci_cache_save(int bus, int max_val, int last_pct) {
	char path[512], tmp[540];
	runtime_file_path(path, sizeof(path), "curve-ddcci.cache");
	snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	FILE *fp = fopen(tmp, "w");
	if (!fp) return;
	fprintf(fp, "bus=%d max=%d pct=%d ts=%lld\n",
		bus, max_val > 0 ? max_val : 100, last_pct, (long long)time(NULL));
	if (fclose(fp) == 0) {
		if (rename(tmp, path) != 0) unlink(tmp);
	} else {
		unlink(tmp);
	}
}

static bool is_safe_display_i2c_bus(int bus) {
	char npath[256];
	snprintf(npath, sizeof(npath), "/sys/class/i2c-dev/i2c-%d/name", bus);
	FILE *fp = fopen(npath, "r");
	if (!fp) {
		snprintf(npath, sizeof(npath), "/sys/bus/i2c/devices/i2c-%d/name", bus);
		fp = fopen(npath, "r");
	}
	if (!fp) return true;

	char name[128] = {0};
	if (!fgets(name, sizeof(name), fp)) {
		fclose(fp);
		return true;
	}
	fclose(fp);

	/* Never probe motherboard SMBus / SPD / PMBus controllers */
	for (char *p = name; *p; p++) *p = (char)tolower((unsigned char)*p);
	if (strstr(name, "smbus") || strstr(name, "piix4") ||
			strstr(name, "i801") || strstr(name, "ish") ||
			strstr(name, "synopsys") || strstr(name, "nct")) {
		return false;
	}
	return true;
}

static int open_ddcci_bus(int bus) {
	if (bus < 0 || !is_safe_display_i2c_bus(bus)) return -1;
	char dev[64];
	snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
	int fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return -1;
	if (ioctl(fd, I2C_SLAVE, DDCCI_ADDR) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static bool ddcci_vcp10_read_bus(int bus, int *out_pct, int *out_max) {
	int fd = open_ddcci_bus(bus);
	if (fd < 0) return false;

	uint8_t tx[5];
	tx[0] = DDCCI_SRC_ADDR;
	tx[1] = 0x82;
	tx[2] = 0x01; /* Get VCP Feature */
	tx[3] = DDCCI_VCP_LUMINANCE;
	tx[4] = DDCCI_HOST_W ^ tx[0] ^ tx[1] ^ tx[2] ^ tx[3];

	if (write(fd, tx, sizeof(tx)) != (ssize_t)sizeof(tx)) {
		close(fd);
		return false;
	}

	/* VESA DDC/CI 1.1 section 4.3: 40ms wait before reading VCP reply */
	sleep_ms(42);

	uint8_t rx[12] = {0};
	ssize_t nr = read(fd, rx, sizeof(rx));
	close(fd);
	if (nr < 11) return false;

	uint8_t plen = rx[1] & 0x7fu;
	if (plen < 8 || (size_t)(2 + plen) >= sizeof(rx)) return false;
	if (rx[2] != 0x02 || rx[3] != 0x00 || rx[4] != DDCCI_VCP_LUMINANCE) {
		return false;
	}

	uint8_t chk_50 = 0x50u;
	uint8_t chk_6f = DDCCI_HOST_R;
	for (uint8_t i = 0; i < (uint8_t)(2 + plen); i++) {
		if (i > 0) chk_50 ^= rx[i];
		else chk_50 ^= 0x00u; /* 0x50 replaces rx[0] in strict DDC/CI host checksum */
		chk_6f ^= rx[i];
	}
	/* Also accept XOR including rx[0] with 0x50 seed for monitor firmware quirks */
	uint8_t chk_50_full = 0x50u;
	for (uint8_t i = 0; i < (uint8_t)(2 + plen); i++) chk_50_full ^= rx[i];

	uint8_t got_chk = rx[2 + plen];
	if (got_chk != chk_50 && got_chk != chk_50_full && got_chk != chk_6f) {
		return false;
	}

	int max_v = ((int)rx[6] << 8) | (int)rx[7];
	int cur_v = ((int)rx[8] << 8) | (int)rx[9];
	if (max_v <= 0 || max_v > 65535) return false;
	if (cur_v < 0) cur_v = 0;
	if (cur_v > max_v) cur_v = max_v;

	int pct = clamp_pct((cur_v * 100 + max_v / 2) / max_v);
	if (out_pct) *out_pct = pct;
	if (out_max) *out_max = max_v;
	return true;
}

static bool ddcci_vcp10_write_bus(int bus, int max_val, int pct) {
	int fd = open_ddcci_bus(bus);
	if (fd < 0) return false;

	if (max_val <= 0 || max_val > 65535) max_val = 100;
	pct = clamp_pct(pct);
	int raw = (max_val * pct + 50) / 100;
	if (raw < 0) raw = 0;
	if (raw > max_val) raw = max_val;

	uint8_t tx[7];
	tx[0] = DDCCI_SRC_ADDR;
	tx[1] = 0x84;
	tx[2] = 0x03; /* Set VCP Feature */
	tx[3] = DDCCI_VCP_LUMINANCE;
	tx[4] = (uint8_t)((raw >> 8) & 0xff);
	tx[5] = (uint8_t)(raw & 0xff);
	tx[6] = DDCCI_HOST_W ^ tx[0] ^ tx[1] ^ tx[2] ^ tx[3] ^ tx[4] ^ tx[5];

	ssize_t nw = write(fd, tx, sizeof(tx));
	close(fd);
	return nw == (ssize_t)sizeof(tx);
}

static bool ddcci_probe_bus(int *out_bus, int *out_pct, int *out_max) {
	DIR *dp = opendir("/dev");
	if (!dp) return false;

	int buses[32];
	int nb = 0;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL && nb < 32) {
		if (strncmp(de->d_name, "i2c-", 4) == 0 && isdigit((unsigned char)de->d_name[4])) {
			buses[nb++] = atoi(de->d_name + 4);
		}
	}
	closedir(dp);

	/* Sort ascending so lower DRM display buses probe first */
	for (int i = 0; i < nb; i++) {
		for (int j = i + 1; j < nb; j++) {
			if (buses[j] < buses[i]) {
				int t = buses[i];
				buses[i] = buses[j];
				buses[j] = t;
			}
		}
	}

	uint64_t deadline = now_mono_ms() + PROBE_BUDGET_MS;
	for (int i = 0; i < nb; i++) {
		if (i > 0 && now_mono_ms() >= deadline) break;
		int pct = 100, max_v = 100;
		if (ddcci_vcp10_read_bus(buses[i], &pct, &max_v)) {
			*out_bus = buses[i];
			*out_pct = pct;
			*out_max = max_v;
			ddcci_cache_save(buses[i], max_v, pct);
			return true;
		}
	}
	ddcci_cache_save(-1, 100, -1);
	return false;
}

static bool ddcci_bright_get(int *out_pct) {
	if (getenv("CURVE_DISABLE_DDCCI")) return false;
	time_t now = time(NULL);
	struct ddcci_cache c;
	if (ddcci_cache_load(&c)) {
		if (c.bus == -1 && now >= c.ts && (now - c.ts) < 60) {
			return false;
		}
		if (c.bus >= 0) {
			if (c.last_pct >= 5 && c.last_pct <= 100 && now >= c.ts && (now - c.ts) < 10) {
				*out_pct = c.last_pct;
				return true;
			}
			int pct = 100, max_v = c.max_val;
			if (ddcci_vcp10_read_bus(c.bus, &pct, &max_v)) {
				*out_pct = pct;
				ddcci_cache_save(c.bus, max_v, pct);
				return true;
			}
		}
	}
	int bus = -1, pct = 100, max_v = 100;
	if (ddcci_probe_bus(&bus, &pct, &max_v)) {
		*out_pct = pct;
		return true;
	}
	return false;
}

static bool ddcci_bright_set(int pct) {
	if (getenv("CURVE_DISABLE_DDCCI")) return false;
	pct = clamp_pct(pct);
	time_t now = time(NULL);
	struct ddcci_cache c;
	if (ddcci_cache_load(&c)) {
		if (c.bus == -1 && now >= c.ts && (now - c.ts) < 60) {
			return false;
		}
		if (c.bus >= 0) {
			if (ddcci_vcp10_write_bus(c.bus, c.max_val, pct)) {
				ddcci_cache_save(c.bus, c.max_val, pct);
				return true;
			}
		}
	}
	int bus = -1, cur_pct = 100, max_v = 100;
	if (ddcci_probe_bus(&bus, &cur_pct, &max_v)) {
		if (ddcci_vcp10_write_bus(bus, max_v, pct)) {
			ddcci_cache_save(bus, max_v, pct);
			return true;
		}
	}
	return false;
}

/* ================= TIER 3: COMPOSITOR GAMMA LUT FALLBACK ================= */

static int connect_wm_ipc(void) {
	const char *env_sock = getenv("CURVEWM_SOCK");
	char wl_path[256], x11_path[256];
	curve_ipc_socket_path(wl_path, sizeof(wl_path), false);
	curve_ipc_socket_path(x11_path, sizeof(x11_path), true);

	bool prefer_x11 = (!getenv("WAYLAND_DISPLAY") && getenv("DISPLAY") != NULL);
	const char *cands[3] = {
		(env_sock && *env_sock) ? env_sock : (prefer_x11 ? x11_path : wl_path),
		prefer_x11 ? wl_path : x11_path,
		NULL
	};
	if (env_sock && *env_sock) {
		cands[1] = prefer_x11 ? x11_path : wl_path;
		cands[2] = prefer_x11 ? wl_path : x11_path;
	}

	for (int i = 0; i < 3 && cands[i]; i++) {
		struct sockaddr_un sa;
		memset(&sa, 0, sizeof(sa));
		if (strlen(cands[i]) >= sizeof(sa.sun_path)) continue;
		int fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0) continue;
		sa.sun_family = AF_UNIX;
		memcpy(sa.sun_path, cands[i], strlen(cands[i]) + 1);
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
			return fd;
		}
		close(fd);
	}
	return -1;
}

static int state_file_get(void) {
	char path[512];
	runtime_file_path(path, sizeof(path), "curve-brightness.state");
	long v = 100;
	if (read_long_file(path, &v)) {
		return clamp_pct((int)v);
	}
	return 100;
}

static void state_file_set(int pct) {
	char path[512];
	runtime_file_path(path, sizeof(path), "curve-brightness.state");
	FILE *fp = fopen(path, "w");
	if (fp) {
		fprintf(fp, "%d\n", clamp_pct(pct));
		fclose(fp);
	}
}

static int gamma_bright_get(void) {
	int fd = connect_wm_ipc();
	if (fd < 0) {
		return state_file_get();
	}
	(void)send(fd, "status\n", 7, MSG_NOSIGNAL);
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int pct = 100;
	bool got = false;
	if (poll(&pfd, 1, 150) > 0) {
		FILE *fp = fdopen(fd, "r");
		if (fp) {
			char line[1024];
			while (fgets(line, sizeof(line), fp)) {
				if (strcmp(line, "END\n") == 0) break;
				if (strncmp(line, "brightness=", 11) == 0) {
					pct = clamp_pct(atoi(line + 11));
					got = true;
					break;
				}
			}
			fclose(fp);
			fd = -1;
		}
	}
	if (fd >= 0) close(fd);
	return got ? pct : state_file_get();
}

static bool gamma_bright_set(int pct) {
	pct = clamp_pct(pct);
	state_file_set(pct);
	int fd = connect_wm_ipc();
	if (fd < 0) {
		return true;
	}
	char cmd[64];
	int len = snprintf(cmd, sizeof(cmd), "brightness %d\n", pct);
	(void)send(fd, cmd, (size_t)len, MSG_NOSIGNAL);
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	bool ok = false;
	if (poll(&pfd, 1, 150) > 0) {
		char rep[64] = {0};
		if (read(fd, rep, sizeof(rep) - 1) > 0 && strncmp(rep, "OK", 2) == 0) {
			ok = true;
		}
	}
	close(fd);
	return ok;
}

static void get_any_brightness(int *out_pct, const char **out_tier) {
	int pct = 100;
	if (sysfs_bright_get(&pct)) {
		*out_pct = pct;
		*out_tier = "sysfs";
		return;
	}
	if (ddcci_bright_get(&pct)) {
		*out_pct = pct;
		*out_tier = "ddcci";
		return;
	}
	*out_pct = gamma_bright_get();
	*out_tier = "gamma";
}

static bool set_any_brightness(int pct) {
	pct = clamp_pct(pct);
	if (sysfs_bright_set(pct)) {
		return true;
	}
	if (ddcci_bright_set(pct)) {
		return true;
	}
	return gamma_bright_set(pct);
}

static void usage(const char *prog) {
	fprintf(stderr,
		"Usage: %s [get | set <5..100> | up [step] | down [step] | -h]\n"
		"3-tier real monitor brightness controller (sysfs -> DDC/CI VCP 0x10 -> CRTC gamma).\n",
		prog);
}

int main(int argc, char *argv[]) {
	signal(SIGPIPE, SIG_IGN);
	const char *cmd = (argc >= 2) ? argv[1] : "get";
	if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
		usage(argv[0]);
		return 0;
	}

	if (strcmp(cmd, "get") == 0) {
		int pct = 100;
		const char *tier = "gamma";
		get_any_brightness(&pct, &tier);
		printf("%d %s\n", pct, tier);
		return 0;
	}

	if (strcmp(cmd, "set") == 0) {
		if (argc < 3) {
			usage(argv[0]);
			return 1;
		}
		int pct = clamp_pct(atoi(argv[2]));
		return set_any_brightness(pct) ? 0 : 1;
	}

	if (strcmp(cmd, "up") == 0 || strcmp(cmd, "down") == 0) {
		int step = (argc >= 3) ? atoi(argv[2]) : 5;
		if (step < 1) step = 5;
		if (step > 50) step = 50;
		int cur = 100;
		const char *tier = "gamma";
		get_any_brightness(&cur, &tier);
		int next = (strcmp(cmd, "up") == 0) ? (cur + step) : (cur - step);
		return set_any_brightness(clamp_pct(next)) ? 0 : 1;
	}

	usage(argv[0]);
	return 1;
}
