/* SPDX-License-Identifier: 0BSD */
/*
 * sys_telemetry.h - Non-blocking 2s system telemetry (/proc, /sys, statvfs),
 * network/volume state, and async MPRIS media status reader.
 */
#ifndef CURVE_SYS_TELEMETRY_H
#define CURVE_SYS_TELEMETRY_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

enum curve_net_kind {
	CURVE_NET_NONE = 0,
	CURVE_NET_WIFI,
	CURVE_NET_ETH,
};

enum curve_media_state {
	CURVE_MEDIA_NONE = 0,
	CURVE_MEDIA_PLAYING,
	CURVE_MEDIA_PAUSED,
};

struct curve_telemetry_data {
	int cpu_pct;          /* 0..100 */
	int ram_pct;          /* 0..100 */
	int disk_pct;         /* 0..100 */
	int gpu_pct;          /* 0..100 */
	bool gpu_avail;
	double net_rx_mbs;    /* MB/s */
	double net_tx_mbs;    /* MB/s */
	enum curve_net_kind net_kind;

	int vol_pct;          /* 0..100 */
	bool vol_muted;

	enum curve_media_state media_state;
	char media_artist[96];
	char media_title[128];
};

struct curve_telemetry {
	struct curve_telemetry_data data;

	/* Previous samples for delta computation */
	uint64_t prev_cpu_total;
	uint64_t prev_cpu_idle;
	bool has_prev_cpu;

	uint64_t prev_net_rx;
	uint64_t prev_net_tx;
	uint64_t prev_net_ms;
	bool has_prev_net;

	/* Async helper child state (never blocks compositor event loop) */
	int helper_fd;
	pid_t helper_pid;
	char helper_buf[512];
	size_t helper_len;
};

void sys_telemetry_init(struct curve_telemetry *t);
void sys_telemetry_fini(struct curve_telemetry *t);

/* Poll /proc, /sys, statvfs immediately, drain/kick async helper. Returns true if changed. */
bool sys_telemetry_poll(struct curve_telemetry *t);

/* Drain async helper pipe non-blockingly; returns true if media/vol updated. */
bool sys_telemetry_drain_async(struct curve_telemetry *t);

/* Pure parser helpers (unit-tested in bmake check) */
bool sys_parse_proc_stat(const char *buf, uint64_t *total_out, uint64_t *idle_out);
int sys_parse_proc_meminfo(const char *buf);
bool sys_parse_proc_net_dev(const char *buf, uint64_t *rx_out, uint64_t *tx_out);
void sys_parse_media_line(const char *line, enum curve_media_state *state,
	char *artist, size_t artist_len, char *title, size_t title_len);
bool sys_parse_vol_line(const char *line, int *vol_pct, bool *muted);

#endif /* CURVE_SYS_TELEMETRY_H */
