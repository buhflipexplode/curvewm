/* SPDX-License-Identifier: 0BSD */
/*
 * xembed_test_client.c - Minimal xcb XEmbed system-tray icon test client.
 *
 * Connects to $DISPLAY, locates _NET_SYSTEM_TRAY_S<screen> (waiting for a
 * MANAGER ClientMessage on root if absent), creates an icon window (optionally
 * using the tray's advertised _NET_SYSTEM_TRAY_VISUAL), sets _XEMBED_INFO
 * (version 0, XEMBED_MAPPED), sends SYSTEM_TRAY_REQUEST_DOCK, paints a solid
 * colour square on Expose, and logs ButtonPress / ButtonRelease to stdout.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xproto.h>

#define SYSTEM_TRAY_REQUEST_DOCK 0
#define XEMBED_PROTOCOL_VERSION  0
#define XEMBED_MAPPED            (1u << 0)

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
	(void)sig;
	g_stop = 1;
}

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static xcb_atom_t intern_atom(xcb_connection_t *conn, const char *name) {
	xcb_intern_atom_reply_t *rep = xcb_intern_atom_reply(
		conn, xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name), NULL);
	if (!rep) return XCB_ATOM_NONE;
	xcb_atom_t a = rep->atom;
	free(rep);
	return a;
}

static uint8_t visual_depth(xcb_screen_t *screen, xcb_visualid_t vis) {
	xcb_depth_iterator_t dit = xcb_screen_allowed_depths_iterator(screen);
	for (; dit.rem > 0; xcb_depth_next(&dit)) {
		xcb_visualtype_iterator_t vit = xcb_depth_visuals_iterator(dit.data);
		for (; vit.rem > 0; xcb_visualtype_next(&vit)) {
			if (vit.data->visual_id == vis) return dit.data->depth;
		}
	}
	return 0;
}

static xcb_visualid_t query_tray_visual(xcb_connection_t *conn,
		xcb_window_t owner, xcb_atom_t atom_visual) {
	xcb_get_property_reply_t *rep = xcb_get_property_reply(
		conn,
		xcb_get_property(conn, 0, owner, atom_visual, XCB_ATOM_VISUALID, 0, 1),
		NULL);
	if (!rep) return 0;
	xcb_visualid_t vis = 0;
	if (rep->format == 32 && xcb_get_property_value_length(rep) >= 4) {
		vis = *(const xcb_visualid_t *)xcb_get_property_value(rep);
	}
	free(rep);
	return vis;
}

static void paint_solid(xcb_connection_t *conn, xcb_window_t win,
		xcb_gcontext_t gc, uint16_t w, uint16_t h) {
	xcb_rectangle_t rect = { 0, 0, w ? w : 18, h ? h : 18 };
	xcb_poly_fill_rectangle(conn, win, gc, 1, &rect);
	xcb_flush(conn);
}

static void usage(const char *argv0) {
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -c <RRGGBB|AARRGGBB>   solid fill colour in hex (default: ff2233)\n"
		"  -r <RRGGBB|AARRGGBB>   repaint with second colour after 0.15s\n"
		"  -v                     use _NET_SYSTEM_TRAY_VISUAL advertised by tray\n"
		"  -N                     omit _XEMBED_INFO property (test default-mapped)\n"
		"  -u <seconds>           unmap self after N seconds\n"
		"  -x <seconds>           clear XEMBED_MAPPED in _XEMBED_INFO after N seconds\n"
		"  -e <seconds>           exit after N seconds\n"
		"  -w <seconds>           max wait for MANAGER (default: 10)\n",
		argv0);
}

int main(int argc, char **argv) {
	uint32_t color = 0xFFFF2233u;
	bool color_has_alpha = false;
	bool has_repaint_color = false;
	uint32_t repaint_color = 0;
	bool use_tray_visual = false;
	bool omit_xembed_info = false;
	double unmap_after_s = -1.0;
	double clear_xembed_after_s = -1.0;
	double exit_after_s = -1.0;
	double wait_manager_s = 10.0;

	for (int i = 1; i < argc; i++) {
		if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--color") == 0) && i + 1 < argc) {
			const char *s = argv[++i];
			if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
			if (s[0] == '#') s++;
			size_t len = strlen(s);
			color = (uint32_t)strtoul(s, NULL, 16);
			color_has_alpha = (len > 6);
			if (!color_has_alpha) color |= 0xFF000000u;
		} else if ((strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--repaint") == 0) && i + 1 < argc) {
			const char *s = argv[++i];
			if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
			if (s[0] == '#') s++;
			size_t len = strlen(s);
			repaint_color = (uint32_t)strtoul(s, NULL, 16);
			if (len <= 6) repaint_color |= 0xFF000000u;
			has_repaint_color = true;
		} else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--tray-visual") == 0) {
			use_tray_visual = true;
		} else if (strcmp(argv[i], "-N") == 0 || strcmp(argv[i], "--no-xembed-info") == 0) {
			omit_xembed_info = true;
		} else if ((strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "--unmap-after") == 0) && i + 1 < argc) {
			unmap_after_s = strtod(argv[++i], NULL);
		} else if ((strcmp(argv[i], "-x") == 0 || strcmp(argv[i], "--clear-xembed-after") == 0) && i + 1 < argc) {
			clear_xembed_after_s = strtod(argv[++i], NULL);
		} else if ((strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--exit-after") == 0) && i + 1 < argc) {
			exit_after_s = strtod(argv[++i], NULL);
		} else if ((strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--wait") == 0) && i + 1 < argc) {
			wait_manager_s = strtod(argv[++i], NULL);
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	int screen_num = 0;
	xcb_connection_t *conn = xcb_connect(NULL, &screen_num);
	if (xcb_connection_has_error(conn)) {
		fprintf(stderr, "xembed_test_client: failed to connect to X display\n");
		xcb_disconnect(conn);
		return 1;
	}

	xcb_screen_t *screen = NULL;
	xcb_screen_iterator_t sit = xcb_setup_roots_iterator(xcb_get_setup(conn));
	for (int i = 0; sit.rem > 0; i++, xcb_screen_next(&sit)) {
		if (i == screen_num) {
			screen = sit.data;
			break;
		}
	}
	if (!screen) {
		fprintf(stderr, "xembed_test_client: screen %d not found\n", screen_num);
		xcb_disconnect(conn);
		return 1;
	}

	char sel_name[64];
	snprintf(sel_name, sizeof(sel_name), "_NET_SYSTEM_TRAY_S%d", screen_num);
	xcb_atom_t atom_sel    = intern_atom(conn, sel_name);
	xcb_atom_t atom_opcode = intern_atom(conn, "_NET_SYSTEM_TRAY_OPCODE");
	xcb_atom_t atom_visual = intern_atom(conn, "_NET_SYSTEM_TRAY_VISUAL");
	xcb_atom_t atom_mgr    = intern_atom(conn, "MANAGER");
	xcb_atom_t atom_xembed = intern_atom(conn, "_XEMBED");
	xcb_atom_t atom_xinfo  = intern_atom(conn, "_XEMBED_INFO");

	/* Listen for MANAGER ClientMessages on root BEFORE querying owner to avoid races. */
	uint32_t root_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	xcb_change_window_attributes(conn, screen->root, XCB_CW_EVENT_MASK, &root_mask);
	xcb_flush(conn);

	xcb_window_t owner = XCB_NONE;
	xcb_get_selection_owner_reply_t *own_rep = xcb_get_selection_owner_reply(
		conn, xcb_get_selection_owner(conn, atom_sel), NULL);
	if (own_rep) {
		owner = own_rep->owner;
		free(own_rep);
	}

	int xfd = xcb_get_file_descriptor(conn);
	if (owner == XCB_NONE) {
		printf("WAITING_MANAGER\n");
		fflush(stdout);

		int64_t deadline = now_ms() + (int64_t)(wait_manager_s * 1000.0);
		while (!g_stop && owner == XCB_NONE) {
			xcb_generic_event_t *ev;
			while ((ev = xcb_poll_for_event(conn)) != NULL) {
				if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
					xcb_client_message_event_t *cm = (xcb_client_message_event_t *)ev;
					if (cm->type == atom_mgr && cm->data.data32[1] == atom_sel) {
						owner = (xcb_window_t)cm->data.data32[2];
					}
				}
				free(ev);
			}
			if (owner != XCB_NONE) break;
			if (xcb_connection_has_error(conn)) break;

			int64_t rem = deadline - now_ms();
			if (rem <= 0) break;
			struct pollfd pfd = { .fd = xfd, .events = POLLIN };
			poll(&pfd, 1, (int)(rem > 100 ? 100 : rem));
		}
	}

	if (owner == XCB_NONE) {
		fprintf(stderr, "xembed_test_client: no tray manager found\n");
		xcb_disconnect(conn);
		return 1;
	}

	/* Choose visual: advertised _NET_SYSTEM_TRAY_VISUAL when -v is set, else root visual. */
	xcb_visualid_t vis = screen->root_visual;
	uint8_t depth = screen->root_depth;
	xcb_colormap_t cmap = screen->default_colormap;
	xcb_colormap_t owned_cmap = XCB_NONE;

	if (use_tray_visual) {
		xcb_visualid_t tvis = query_tray_visual(conn, owner, atom_visual);
		uint8_t tdepth = tvis ? visual_depth(screen, tvis) : 0;
		if (tvis != 0 && tdepth != 0) {
			vis = tvis;
			depth = tdepth;
			if (vis != screen->root_visual) {
				owned_cmap = xcb_generate_id(conn);
				xcb_create_colormap(conn, XCB_COLORMAP_ALLOC_NONE,
					owned_cmap, screen->root, vis);
				cmap = owned_cmap;
			}
		}
	}

	uint32_t pixel = (depth == 32) ? color : (color & 0x00FFFFFFu);

	xcb_window_t win = xcb_generate_id(conn);
	uint32_t win_vals[4] = {
		pixel,
		0, /* border_pixel (required for depth != root_depth) */
		XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
		XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_BUTTON_PRESS |
		XCB_EVENT_MASK_BUTTON_RELEASE,
		cmap
	};
	xcb_create_window(conn, depth, win, screen->root,
		0, 0, 18, 18, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, vis,
		XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
		XCB_CW_EVENT_MASK | XCB_CW_COLORMAP,
		win_vals);

	if (!omit_xembed_info) {
		uint32_t xinfo[2] = { XEMBED_PROTOCOL_VERSION, XEMBED_MAPPED };
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
			atom_xinfo, atom_xinfo, 32, 2, xinfo);
	}

	xcb_gcontext_t gc = xcb_generate_id(conn);
	xcb_create_gc(conn, gc, win, XCB_GC_FOREGROUND, &pixel);

	/* Send SYSTEM_TRAY_REQUEST_DOCK to the tray manager's selection window. */
	xcb_client_message_event_t dock;
	memset(&dock, 0, sizeof(dock));
	dock.response_type = XCB_CLIENT_MESSAGE;
	dock.format = 32;
	dock.window = owner;
	dock.type = atom_opcode;
	dock.data.data32[0] = XCB_CURRENT_TIME;
	dock.data.data32[1] = SYSTEM_TRAY_REQUEST_DOCK;
	dock.data.data32[2] = win;
	xcb_send_event(conn, 0, owner, XCB_EVENT_MASK_NO_EVENT, (const char *)&dock);
	xcb_flush(conn);

	printf("DOCKED win=0x%x owner=0x%x visual=0x%x depth=%u\n",
		win, owner, vis, depth);
	fflush(stdout);

	int64_t start_ms = now_ms();
	bool did_unmap = false;
	bool did_clear_xembed = false;
	bool did_repaint = false;
	uint16_t cur_w = 18;
	uint16_t cur_h = 18;

	while (!g_stop && !xcb_connection_has_error(conn)) {
		xcb_generic_event_t *ev;
		while ((ev = xcb_poll_for_event(conn)) != NULL) {
			uint8_t et = ev->response_type & ~0x80u;
			switch (et) {
			case XCB_EXPOSE:
				paint_solid(conn, win, gc, cur_w, cur_h);
				break;
			case XCB_CONFIGURE_NOTIFY: {
				xcb_configure_notify_event_t *ce = (xcb_configure_notify_event_t *)ev;
				if (ce->window == win) {
					cur_w = ce->width;
					cur_h = ce->height;
					paint_solid(conn, win, gc, cur_w, cur_h);
				}
				break;
			}
			case XCB_MAP_NOTIFY: {
				xcb_map_notify_event_t *me = (xcb_map_notify_event_t *)ev;
				if (me->window == win) {
					paint_solid(conn, win, gc, cur_w, cur_h);
				}
				break;
			}
			case XCB_CLIENT_MESSAGE: {
				xcb_client_message_event_t *cm = (xcb_client_message_event_t *)ev;
				if (cm->type == atom_xembed) {
					printf("XEMBED msg=%u embedder=0x%x ver=%u\n",
						cm->data.data32[1], cm->data.data32[3], cm->data.data32[4]);
					fflush(stdout);
				}
				break;
			}
			case XCB_ENTER_NOTIFY: {
				xcb_enter_notify_event_t *ee = (xcb_enter_notify_event_t *)ev;
				printf("EnterNotify event=(%d,%d) root=(%d,%d) same_screen=%u\n",
					ee->event_x, ee->event_y, ee->root_x, ee->root_y,
					(unsigned)(ee->same_screen_focus & 1u));
				fflush(stdout);
				break;
			}
			case XCB_BUTTON_PRESS: {
				xcb_button_press_event_t *bp = (xcb_button_press_event_t *)ev;
				printf("ButtonPress button=%u event=(%d,%d) root=(%d,%d) state=0x%x same_screen=%u\n",
					bp->detail, bp->event_x, bp->event_y,
					bp->root_x, bp->root_y, bp->state, bp->same_screen);
				fflush(stdout);
				break;
			}
			case XCB_BUTTON_RELEASE: {
				xcb_button_release_event_t *br = (xcb_button_release_event_t *)ev;
				printf("ButtonRelease button=%u event=(%d,%d) root=(%d,%d) state=0x%x same_screen=%u\n",
					br->detail, br->event_x, br->event_y,
					br->root_x, br->root_y, br->state, br->same_screen);
				fflush(stdout);
				break;
			}
			default:
				break;
			}
			free(ev);
		}

		int64_t elapsed = now_ms() - start_ms;
		if (has_repaint_color && !did_repaint && elapsed >= 150) {
			did_repaint = true;
			uint32_t rpx = (depth == 32) ? repaint_color : (repaint_color & 0x00FFFFFFu);
			xcb_change_gc(conn, gc, XCB_GC_FOREGROUND, &rpx);
			paint_solid(conn, win, gc, cur_w, cur_h);
			printf("REPAINTED\n");
			fflush(stdout);
		}
		if (unmap_after_s >= 0.0 && !did_unmap &&
				elapsed >= (int64_t)(unmap_after_s * 1000.0)) {
			did_unmap = true;
			xcb_unmap_window(conn, win);
			xcb_flush(conn);
			printf("UNMAPPED\n");
			fflush(stdout);
		}
		if (clear_xembed_after_s >= 0.0 && !did_clear_xembed &&
				elapsed >= (int64_t)(clear_xembed_after_s * 1000.0)) {
			did_clear_xembed = true;
			uint32_t cleared[2] = { XEMBED_PROTOCOL_VERSION, 0 };
			xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
				atom_xinfo, atom_xinfo, 32, 2, cleared);
			xcb_flush(conn);
			printf("CLEARED_XEMBED_MAPPED\n");
			fflush(stdout);
		}
		if (exit_after_s >= 0.0 &&
				elapsed >= (int64_t)(exit_after_s * 1000.0)) {
			break;
		}

		struct pollfd pfd = { .fd = xfd, .events = POLLIN };
		poll(&pfd, 1, 20);
	}

	xcb_free_gc(conn, gc);
	xcb_destroy_window(conn, win);
	if (owned_cmap != XCB_NONE) xcb_free_colormap(conn, owned_cmap);
	xcb_flush(conn);
	xcb_disconnect(conn);
	return 0;
}
