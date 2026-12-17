/* SPDX-License-Identifier: 0BSD */
/*
 * sys_telemetry.c - Non-blocking system telemetry & async MPRIS/volume helper.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "sys_telemetry.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void) {
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static bool read_small_file(const char *path, char *buf, size_t cap) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n <= 0) {
		return false;
	}
	buf[n] = '\0';
	return true;
}

bool sys_parse_proc_stat(const char *buf, uint64_t *total_out, uint64_t *idle_out) {
	if (!buf || strncmp(buf, "cpu ", 4) != 0) {
		return false;
	}
	unsigned long long user = 0, nice = 0, sys = 0, idle = 0;
	unsigned long long iowait = 0, irq = 0, softirq = 0, steal = 0;
	int n = sscanf(buf + 4, "%llu %llu %llu %llu %llu %llu %llu %llu",
		&user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
	if (n < 4) {
		return false;
	}
	*idle_out = (uint64_t)(idle + iowait);
	*total_out = (uint64_t)(user + nice + sys + idle + iowait + irq + softirq + steal);
	return *total_out > 0;
}

int sys_parse_proc_meminfo(const char *buf) {
	if (!buf) {
		return 0;
	}
	uint64_t total = 0, avail = 0, free_kb = 0, buffers = 0, cached = 0;
	bool has_avail = false;
	const char *p = buf;
	while (*p) {
		unsigned long long val = 0;
		if (strncmp(p, "MemTotal:", 9) == 0) {
			if (sscanf(p + 9, "%llu", &val) == 1) total = val;
		} else if (strncmp(p, "MemAvailable:", 13) == 0) {
			if (sscanf(p + 13, "%llu", &val) == 1) {
				avail = val;
				has_avail = true;
			}
		} else if (strncmp(p, "MemFree:", 8) == 0) {
			if (sscanf(p + 8, "%llu", &val) == 1) free_kb = val;
		} else if (strncmp(p, "Buffers:", 8) == 0) {
			if (sscanf(p + 8, "%llu", &val) == 1) buffers = val;
		} else if (strncmp(p, "Cached:", 7) == 0) {
			if (sscanf(p + 7, "%llu", &val) == 1) cached = val;
		}
		const char *nl = strchr(p, '\n');
		if (!nl) break;
		p = nl + 1;
	}
	if (total == 0) {
		return 0;
	}
	if (!has_avail) {
		avail = free_kb + buffers + cached;
	}
	if (avail > total) {
		avail = total;
	}
	uint64_t used = total - avail;
	int pct = (int)((used * 100ull + total / 2ull) / total);
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	return pct;
}

bool sys_parse_proc_net_dev(const char *buf, uint64_t *rx_out, uint64_t *tx_out) {
	if (!buf) {
		return false;
	}
	uint64_t rx_sum = 0, tx_sum = 0;
	bool any = false;
	const char *p = buf;
	while (*p) {
		const char *nl = strchr(p, '\n');
		const char *colon = strchr(p, ':');
		if (colon && (!nl || colon < nl)) {
			/* Extract interface name */
			const char *s = p;
			while (s < colon && isspace((unsigned char)*s)) s++;
			size_t nlen = (size_t)(colon - s);
			if (!(nlen == 2 && strncmp(s, "lo", 2) == 0)) {
				unsigned long long rbytes = 0, rpkt = 0, rerr = 0, rdrop = 0;
				unsigned long long rfifo = 0, rframe = 0, rcomp = 0, rmulti = 0;
				unsigned long long tbytes = 0;
				if (sscanf(colon + 1,
						"%llu %llu %llu %llu %llu %llu %llu %llu %llu",
						&rbytes, &rpkt, &rerr, &rdrop,
						&rfifo, &rframe, &rcomp, &rmulti, &tbytes) == 9) {
					rx_sum += rbytes;
					tx_sum += tbytes;
					any = true;
				}
			}
		}
		if (!nl) break;
		p = nl + 1;
	}
	*rx_out = rx_sum;
	*tx_out = tx_sum;
	return any;
}

void sys_parse_media_line(const char *line, enum curve_media_state *state,
		char *artist, size_t artist_len, char *title, size_t title_len) {
	*state = CURVE_MEDIA_NONE;
	if (artist && artist_len > 0) artist[0] = '\0';
	if (title && title_len > 0) title[0] = '\0';
	if (!line || !*line) {
		return;
	}

	const char *t1 = strchr(line, '\t');
	size_t slen = t1 ? (size_t)(t1 - line) : strlen(line);
	if (slen == 7 && strncmp(line, "Playing", 7) == 0) {
		*state = CURVE_MEDIA_PLAYING;
	} else if (slen == 6 && strncmp(line, "Paused", 6) == 0) {
		*state = CURVE_MEDIA_PAUSED;
	} else {
		return;
	}
	if (!t1) {
		return;
	}
	const char *a_start = t1 + 1;
	const char *t2 = strchr(a_start, '\t');
	size_t alen = t2 ? (size_t)(t2 - a_start) : strcspn(a_start, "\r\n");
	if (artist && artist_len > 1) {
		if (alen >= artist_len) alen = artist_len - 1;
		memcpy(artist, a_start, alen);
		artist[alen] = '\0';
	}
	if (t2 && title && title_len > 1) {
		const char *ti_start = t2 + 1;
		size_t tilen = strcspn(ti_start, "\r\n");
		if (tilen >= title_len) tilen = title_len - 1;
		memcpy(title, ti_start, tilen);
		title[tilen] = '\0';
	}
}

bool sys_parse_vol_line(const char *line, int *vol_pct, bool *muted) {
	if (!line || !*line) {
		return false;
	}
	int pct = 0;
	char state[32] = {0};
	if (sscanf(line, "%d %31s", &pct, state) >= 1) {
		if (pct < 0) pct = 0;
		if (pct > 150) pct = 150;
		*vol_pct = pct;
		*muted = (strcmp(state, "muted") == 0);
		return true;
	}
	return false;
}

static enum curve_net_kind probe_net_kind(void) {
	DIR *dir = opendir("/sys/class/net");
	if (!dir) {
		return CURVE_NET_NONE;
	}
	enum curve_net_kind best = CURVE_NET_NONE;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.' || strcmp(de->d_name, "lo") == 0) {
			continue;
		}
		char path[320];
		char state[32];
		snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", de->d_name);
		if (!read_small_file(path, state, sizeof(state))) {
			continue;
		}
		if (strncmp(state, "up", 2) != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", de->d_name);
		struct stat st;
		if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
			best = CURVE_NET_WIFI;
			break;
		}
		if (best == CURVE_NET_NONE) {
			best = CURVE_NET_ETH;
		}
	}
	closedir(dir);
	return best;
}

static bool probe_gpu_busy(int *gpu_pct) {
	DIR *dir = opendir("/sys/class/drm");
	if (!dir) {
		return false;
	}
	bool found = false;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "card", 4) != 0 || strchr(de->d_name, '-') != NULL) {
			continue;
		}
		char path[320];
		char buf[32];
		snprintf(path, sizeof(path), "/sys/class/drm/%s/device/gpu_busy_percent", de->d_name);
		if (read_small_file(path, buf, sizeof(buf))) {
			int v = atoi(buf);
			if (v < 0) v = 0;
			if (v > 100) v = 100;
			*gpu_pct = v;
			found = true;
			break;
		}
	}
	closedir(dir);
	return found;
}

static void start_async_helper(struct curve_telemetry *t) {
	if (t->helper_fd >= 0 || t->helper_pid > 0) {
		return;
	}
	const char *hk = "/usr/bin/curve-hotkey";
	if (access(hk, X_OK) != 0) {
		hk = "/usr/lib/curvewm/curve-hotkey";
		if (access(hk, X_OK) != 0) {
			return;
		}
	}
	int pipefd[2];
	if (pipe(pipefd) != 0) {
		return;
	}
	int flags = fcntl(pipefd[0], F_GETFL, 0);
	if (flags >= 0) {
		fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
	}
	fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
	fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return;
	}
	if (pid == 0) {
		dup2(pipefd[1], STDOUT_FILENO);
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		close(pipefd[0]);
		close(pipefd[1]);
		signal(SIGCHLD, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		char cmd[256];
		snprintf(cmd, sizeof(cmd),
			"printf 'V:'; %s vol-get 2>/dev/null || echo '50 unmuted'; "
			"printf 'M:'; %s media-status 2>/dev/null || echo 'None'",
			hk, hk);
		execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(pipefd[1]);
	t->helper_fd = pipefd[0];
	t->helper_pid = pid;
	t->helper_len = 0;
	t->helper_buf[0] = '\0';
}

bool sys_telemetry_drain_async(struct curve_telemetry *t) {
	if (!t || t->helper_fd < 0) {
		return false;
	}
	bool eof = false;
	for (;;) {
		if (t->helper_len + 1 >= sizeof(t->helper_buf)) {
			eof = true;
			break;
		}
		ssize_t n = read(t->helper_fd, t->helper_buf + t->helper_len,
			sizeof(t->helper_buf) - 1 - t->helper_len);
		if (n > 0) {
			t->helper_len += (size_t)n;
			t->helper_buf[t->helper_len] = '\0';
		} else if (n == 0) {
			eof = true;
			break;
		} else {
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				break;
			}
			eof = true;
			break;
		}
	}

	if (!eof) {
		return false;
	}

	close(t->helper_fd);
	t->helper_fd = -1;
	if (t->helper_pid > 0) {
		waitpid(t->helper_pid, NULL, WNOHANG);
		t->helper_pid = 0;
	}

	struct curve_telemetry_data prev = t->data;
	char *p = t->helper_buf;
	while (*p) {
		char *nl = strchr(p, '\n');
		if (nl) *nl = '\0';
		if (strncmp(p, "V:", 2) == 0) {
			sys_parse_vol_line(p + 2, &t->data.vol_pct, &t->data.vol_muted);
		} else if (strncmp(p, "M:", 2) == 0) {
			sys_parse_media_line(p + 2, &t->data.media_state,
				t->data.media_artist, sizeof(t->data.media_artist),
				t->data.media_title, sizeof(t->data.media_title));
		}
		if (!nl) break;
		p = nl + 1;
	}
	return memcmp(&prev, &t->data, sizeof(prev)) != 0;
}

void sys_telemetry_init(struct curve_telemetry *t) {
	memset(t, 0, sizeof(*t));
	t->helper_fd = -1;
	t->data.vol_pct = 50;
	t->data.vol_muted = false;
	sys_telemetry_poll(t);
}

void sys_telemetry_fini(struct curve_telemetry *t) {
	if (!t) {
		return;
	}
	if (t->helper_fd >= 0) {
		close(t->helper_fd);
		t->helper_fd = -1;
	}
	if (t->helper_pid > 0) {
		kill(t->helper_pid, SIGTERM);
		waitpid(t->helper_pid, NULL, WNOHANG);
		t->helper_pid = 0;
	}
}

bool sys_telemetry_poll(struct curve_telemetry *t) {
	if (!t) {
		return false;
	}
	struct curve_telemetry_data prev = t->data;
	char buf[4096];

	/* CPU % */
	if (read_small_file("/proc/stat", buf, sizeof(buf))) {
		uint64_t total = 0, idle = 0;
		if (sys_parse_proc_stat(buf, &total, &idle)) {
			if (t->has_prev_cpu && total > t->prev_cpu_total) {
				uint64_t dt = total - t->prev_cpu_total;
				uint64_t di = idle >= t->prev_cpu_idle ? (idle - t->prev_cpu_idle) : 0;
				uint64_t busy = dt > di ? (dt - di) : 0;
				int pct = (int)((busy * 100ull + dt / 2ull) / dt);
				if (pct < 0) pct = 0;
				if (pct > 100) pct = 100;
				t->data.cpu_pct = pct;
			}
			t->prev_cpu_total = total;
			t->prev_cpu_idle = idle;
			t->has_prev_cpu = true;
		}
	}

	/* RAM % */
	if (read_small_file("/proc/meminfo", buf, sizeof(buf))) {
		t->data.ram_pct = sys_parse_proc_meminfo(buf);
	}

	/* Disk % */
	struct statvfs vfs;
	if (statvfs("/", &vfs) == 0 && vfs.f_blocks > 0) {
		uint64_t total_b = (uint64_t)vfs.f_blocks;
		uint64_t avail_b = (uint64_t)vfs.f_bavail;
		uint64_t used_b = total_b > avail_b ? (total_b - avail_b) : 0;
		int pct = (int)((used_b * 100ull + total_b / 2ull) / total_b);
		if (pct < 0) pct = 0;
		if (pct > 100) pct = 100;
		t->data.disk_pct = pct;
	}

	/* GPU % (optional) */
	t->data.gpu_avail = probe_gpu_busy(&t->data.gpu_pct);

	/* Network RX/TX MB/s & active interface kind */
	if (read_small_file("/proc/net/dev", buf, sizeof(buf))) {
		uint64_t rx = 0, tx = 0;
		uint64_t tms = now_ms();
		if (sys_parse_proc_net_dev(buf, &rx, &tx)) {
			if (t->has_prev_net && tms > t->prev_net_ms) {
				double dt_s = (double)(tms - t->prev_net_ms) / 1000.0;
				double drx = rx >= t->prev_net_rx ? (double)(rx - t->prev_net_rx) : 0.0;
				double dtx = tx >= t->prev_net_tx ? (double)(tx - t->prev_net_tx) : 0.0;
				t->data.net_rx_mbs = (drx / (1024.0 * 1024.0)) / dt_s;
				t->data.net_tx_mbs = (dtx / (1024.0 * 1024.0)) / dt_s;
			}
			t->prev_net_rx = rx;
			t->prev_net_tx = tx;
			t->prev_net_ms = tms;
			t->has_prev_net = true;
		}
	}
	t->data.net_kind = probe_net_kind();

	/* Drain any finished async helper and schedule next one */
	bool async_changed = sys_telemetry_drain_async(t);
	if (t->helper_pid > 0) {
		int status = 0;
		if (waitpid(t->helper_pid, &status, WNOHANG) > 0) {
			t->helper_pid = 0;
			async_changed |= sys_telemetry_drain_async(t);
		}
	}
	if (t->helper_fd < 0 && t->helper_pid == 0) {
		start_async_helper(t);
	}

	return async_changed || (memcmp(&prev, &t->data, sizeof(prev)) != 0);
}
