/* SPDX-License-Identifier: 0BSD */
/*
 * curve-dpms - Toggle Wayland output power (DPMS) via zwlr_output_power_manager_v1.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#include "wlr-output-power-management-unstable-v1-client-protocol.h"

#define MAX_OUTPUTS 16

struct dpms_state {
	struct zwlr_output_power_manager_v1 *power_mgr;
	struct wl_output *outputs[MAX_OUTPUTS];
	size_t n_outputs;
	int failed;
};

static void power_handle_mode(void *data,
		struct zwlr_output_power_v1 *power, uint32_t mode) {
	(void)data;
	(void)power;
	(void)mode;
}

static void power_handle_failed(void *data,
		struct zwlr_output_power_v1 *power) {
	struct dpms_state *st = data;
	(void)power;
	st->failed = 1;
}

static const struct zwlr_output_power_v1_listener power_listener = {
	.mode = power_handle_mode,
	.failed = power_handle_failed,
};

static void registry_global(void *data, struct wl_registry *reg,
		uint32_t name, const char *interface, uint32_t version) {
	struct dpms_state *st = data;
	if (strcmp(interface, zwlr_output_power_manager_v1_interface.name) == 0) {
		st->power_mgr = wl_registry_bind(reg, name,
			&zwlr_output_power_manager_v1_interface, 1);
	} else if (strcmp(interface, wl_output_interface.name) == 0 &&
			st->n_outputs < MAX_OUTPUTS) {
		uint32_t bind_ver = version < 4 ? version : 4;
		st->outputs[st->n_outputs++] = wl_registry_bind(reg, name,
			&wl_output_interface, bind_ver);
	}
}

static void registry_global_remove(void *data, struct wl_registry *reg,
		uint32_t name) {
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

int main(int argc, char **argv) {
	enum zwlr_output_power_v1_mode mode;
	if (argc != 2) {
		fprintf(stderr, "Usage: curve-dpms {on|off}\n");
		return 1;
	}
	if (strcmp(argv[1], "on") == 0) {
		mode = ZWLR_OUTPUT_POWER_V1_MODE_ON;
	} else if (strcmp(argv[1], "off") == 0) {
		mode = ZWLR_OUTPUT_POWER_V1_MODE_OFF;
	} else if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		printf("Usage: curve-dpms {on|off}\n");
		return 0;
	} else {
		fprintf(stderr, "Usage: curve-dpms {on|off}\n");
		return 1;
	}

	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy) {
		fprintf(stderr, "curve-dpms: failed to connect to Wayland display\n");
		return 1;
	}

	struct dpms_state st;
	memset(&st, 0, sizeof(st));
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &registry_listener, &st);
	wl_display_roundtrip(dpy);

	if (!st.power_mgr) {
		fprintf(stderr, "curve-dpms: compositor does not advertise zwlr_output_power_manager_v1\n");
		wl_registry_destroy(reg);
		wl_display_disconnect(dpy);
		return 1;
	}

	struct zwlr_output_power_v1 *powers[MAX_OUTPUTS];
	for (size_t i = 0; i < st.n_outputs; i++) {
		powers[i] = zwlr_output_power_manager_v1_get_output_power(
			st.power_mgr, st.outputs[i]);
		zwlr_output_power_v1_add_listener(powers[i], &power_listener, &st);
		zwlr_output_power_v1_set_mode(powers[i], mode);
	}
	wl_display_roundtrip(dpy);

	for (size_t i = 0; i < st.n_outputs; i++) {
		zwlr_output_power_v1_destroy(powers[i]);
		wl_output_destroy(st.outputs[i]);
	}
	zwlr_output_power_manager_v1_destroy(st.power_mgr);
	wl_registry_destroy(reg);
	wl_display_disconnect(dpy);
	return st.failed ? 1 : 0;
}
