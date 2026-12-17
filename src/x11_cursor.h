/* SPDX-License-Identifier: 0BSD */
/*
 * x11_cursor.h - Pure 0BSD C XCB pointy left_ptr cursor loader for curvewm-x11
 * and curve-shell (zero extra dependencies outside core/libxcb):
 *   1. Xcursor "Xcur" ARGB32 upload via XCB Render xcb_render_create_cursor
 *      (keeping backing Pixmap alive until after xcb_render_create_cursor for yserver!)
 *   2. X11 cursor font glyph 68/69 (XC_left_ptr) via xcb_create_glyph_cursor
 *   3. Crisp built-in 16x16 1-bit pointy arrow via xcb_create_cursor
 */
#ifndef CURVE_X11_CURSOR_H
#define CURVE_X11_CURSOR_H

#include "xcursor_file.h"

#include <xcb/render.h>
#include <xcb/xcb.h>

static inline bool curve_x11_find_argb32_pictformat(xcb_connection_t *conn,
		xcb_render_pictformat_t *out_fmt) {
	const xcb_query_extension_reply_t *ext = xcb_get_extension_data(conn, &xcb_render_id);
	if (!ext || !ext->present) return false;

	xcb_render_query_version_reply_t *ver = xcb_render_query_version_reply(
		conn, xcb_render_query_version(conn, 0, 11), NULL);
	if (!ver) return false;
	bool has_create_cursor = (ver->major_version > 0 || ver->minor_version >= 5);
	free(ver);
	if (!has_create_cursor) return false;

	xcb_render_query_pict_formats_reply_t *rep = xcb_render_query_pict_formats_reply(
		conn, xcb_render_query_pict_formats(conn), NULL);
	if (!rep) return false;

	bool found = false;
	xcb_render_pictforminfo_iterator_t it = xcb_render_query_pict_formats_formats_iterator(rep);
	for (; it.rem; xcb_render_pictforminfo_next(&it)) {
		const xcb_render_pictforminfo_t *fi = it.data;
		if (fi->type == XCB_RENDER_PICT_TYPE_DIRECT &&
				fi->depth == 32 &&
				fi->direct.alpha_mask == 0xff && fi->direct.alpha_shift == 24 &&
				fi->direct.red_mask   == 0xff && fi->direct.red_shift   == 16 &&
				fi->direct.green_mask == 0xff && fi->direct.green_shift == 8 &&
				fi->direct.blue_mask  == 0xff && fi->direct.blue_shift  == 0) {
			*out_fmt = fi->id;
			found = true;
			break;
		}
	}
	free(rep);
	return found;
}

static inline xcb_cursor_t curve_x11_create_render_cursor(xcb_connection_t *conn,
		xcb_window_t root, const struct curve_xcur_image *img) {
	xcb_render_pictformat_t fmt = 0;
	if (!img || !img->pixels || !curve_x11_find_argb32_pictformat(conn, &fmt)) {
		return XCB_NONE;
	}

	xcb_pixmap_t pmap = xcb_generate_id(conn);
	xcb_gcontext_t gc = xcb_generate_id(conn);
	xcb_render_picture_t pic = xcb_generate_id(conn);
	xcb_cursor_t cid = xcb_generate_id(conn);

	xcb_generic_error_t *err = xcb_request_check(conn,
		xcb_create_pixmap_checked(conn, 32, pmap, root, img->width, img->height));
	if (err) {
		free(err);
		return XCB_NONE;
	}

	xcb_create_gc(conn, gc, pmap, 0, NULL);
	xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pmap, gc,
		img->width, img->height, 0, 0, 0, 32,
		(uint32_t)((size_t)img->width * (size_t)img->height * 4u),
		(const uint8_t *)img->pixels);
	xcb_render_create_picture(conn, pic, pmap, fmt, 0, NULL);

	/* Keep pmap and pic alive until xcb_render_create_cursor completes! */
	err = xcb_request_check(conn,
		xcb_render_create_cursor_checked(conn, cid, pic, img->xhot, img->yhot));

	xcb_render_free_picture(conn, pic);
	xcb_free_gc(conn, gc);
	xcb_free_pixmap(conn, pmap);

	if (err) {
		free(err);
		return XCB_NONE;
	}
	return cid;
}

static inline xcb_cursor_t curve_x11_create_font_left_ptr(xcb_connection_t *conn) {
	xcb_font_t fid = xcb_generate_id(conn);
	xcb_generic_error_t *err = xcb_request_check(conn,
		xcb_open_font_checked(conn, fid, 6, "cursor"));
	if (err) {
		free(err);
		return XCB_NONE;
	}
	/* XC_left_ptr = 68, mask = 69: crisp white fill + black outline */
	xcb_cursor_t cid = xcb_generate_id(conn);
	err = xcb_request_check(conn,
		xcb_create_glyph_cursor_checked(conn, cid, fid, fid, 68, 69,
			0xffff, 0xffff, 0xffff, 0x0000, 0x0000, 0x0000));
	xcb_close_font(conn, fid);
	if (err) {
		free(err);
		return XCB_NONE;
	}
	return cid;
}

static inline void curve_x11_pack_bitmap16(const xcb_setup_t *setup,
		const uint16_t rows[16], uint8_t *out, int row_bytes) {
	bool msb_first = (setup && setup->bitmap_format_bit_order == XCB_IMAGE_ORDER_MSB_FIRST);
	memset(out, 0, (size_t)row_bytes * 16u);
	for (int y = 0; y < 16; y++) {
		uint16_t r = rows[y];
		uint8_t *dst = out + y * row_bytes;
		for (int x = 0; x < 16; x++) {
			if ((r & (uint16_t)(0x8000u >> x)) != 0) {
				int byte_idx = x >> 3;
				int bit_idx = msb_first ? (7 - (x & 7)) : (x & 7);
				dst[byte_idx] |= (uint8_t)(1u << bit_idx);
			}
		}
	}
}

static inline xcb_cursor_t curve_x11_create_bitmap_left_ptr(xcb_connection_t *conn,
		xcb_window_t root) {
	const xcb_setup_t *setup = xcb_get_setup(conn);
	int pad_bits = setup ? (int)setup->bitmap_format_scanline_pad : 32;
	if (pad_bits < 8 || pad_bits > 64) pad_bits = 32;
	int row_bytes = ((16 + pad_bits - 1) / pad_bits) * (pad_bits / 8);
	if (row_bytes < 2 || row_bytes > 8) row_bytes = 4;

	uint8_t src_bits[16 * 8];
	uint8_t msk_bits[16 * 8];
	curve_x11_pack_bitmap16(setup, CURVE_ARROW16_FILL, src_bits, row_bytes);
	curve_x11_pack_bitmap16(setup, CURVE_ARROW16_MASK, msk_bits, row_bytes);

	xcb_pixmap_t sp = xcb_generate_id(conn);
	xcb_pixmap_t mp = xcb_generate_id(conn);
	xcb_gcontext_t gc = xcb_generate_id(conn);
	xcb_cursor_t cid = xcb_generate_id(conn);

	xcb_generic_error_t *err = xcb_request_check(conn,
		xcb_create_pixmap_checked(conn, 1, sp, root, 16, 16));
	if (err) {
		free(err);
		return XCB_NONE;
	}
	err = xcb_request_check(conn,
		xcb_create_pixmap_checked(conn, 1, mp, root, 16, 16));
	if (err) {
		free(err);
		xcb_free_pixmap(conn, sp);
		return XCB_NONE;
	}

	uint32_t gc_vals[2] = { 1u, 0u };
	xcb_create_gc(conn, gc, sp, XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, gc_vals);
	xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, sp, gc, 16, 16, 0, 0, 0, 1,
		(uint32_t)(row_bytes * 16), src_bits);
	xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, mp, gc, 16, 16, 0, 0, 0, 1,
		(uint32_t)(row_bytes * 16), msk_bits);

	err = xcb_request_check(conn,
		xcb_create_cursor_checked(conn, cid, sp, mp,
			0xffff, 0xffff, 0xffff, 0x0000, 0x0000, 0x0000, 1, 1));

	xcb_free_gc(conn, gc);
	xcb_free_pixmap(conn, sp);
	xcb_free_pixmap(conn, mp);
	if (err) {
		free(err);
		return XCB_NONE;
	}
	return cid;
}

/* Load left_ptr cursor via Xcur+XRender -> XC_left_ptr glyph 68 -> 16x16 1-bit arrow. */
static inline xcb_cursor_t curve_x11_load_left_ptr_cursor(xcb_connection_t *conn,
		xcb_window_t root) {
	if (!conn || root == XCB_NONE) return XCB_NONE;

	struct curve_xcur_image img;
	if (curve_xcur_load_left_ptr(&img)) {
		xcb_cursor_t rc = curve_x11_create_render_cursor(conn, root, &img);
		curve_xcur_image_free(&img);
		if (rc != XCB_NONE) return rc;
	}

	xcb_cursor_t fc = curve_x11_create_font_left_ptr(conn);
	if (fc != XCB_NONE) return fc;

	return curve_x11_create_bitmap_left_ptr(conn, root);
}

static inline void curve_x11_apply_window_cursor(xcb_connection_t *conn,
		xcb_window_t win, xcb_cursor_t cursor) {
	if (!conn || win == XCB_NONE || cursor == XCB_NONE) return;
	uint32_t val = cursor;
	xcb_change_window_attributes(conn, win, XCB_CW_CURSOR, &val);
}

/* Publish Xcursor.theme and Xcursor.size on root RESOURCE_MANAGER for X11 toolkits. */
static inline void curve_x11_publish_cursor_resources(xcb_connection_t *conn,
		xcb_window_t root) {
	if (!conn || root == XCB_NONE) return;
	const char *theme = curve_xcur_env_theme();
	int sz = curve_xcur_env_size();
	char res[256];
	int n = snprintf(res, sizeof(res),
		"Xcursor.theme:\t%s\n"
		"Xcursor.size:\t%d\n"
		"Xcursor.theme_core:\ttrue\n",
		theme, sz);
	if (n > 0 && (size_t)n < sizeof(res)) {
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root,
			XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 8, (uint32_t)n, res);
	}
}

#endif /* CURVE_X11_CURSOR_H */
