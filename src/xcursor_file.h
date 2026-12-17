/* SPDX-License-Identifier: 0BSD */
/*
 * xcursor_file.h - Pure 0BSD C Xcursor ("Xcur") binary parser and 16x16 1-bit
 * pointy arrow fallback geometry (zero external dependencies beyond libc).
 */
#ifndef CURVE_XCURSOR_FILE_H
#define CURVE_XCURSOR_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CURVE_XCUR_MAGIC      0x72756358u /* "Xcur" little-endian */
#define CURVE_XCUR_IMAGE_TYPE 0xfffd0002u

struct curve_xcur_image {
	uint16_t width;
	uint16_t height;
	uint16_t xhot;
	uint16_t yhot;
	uint32_t *pixels; /* premultiplied ARGB32 (0xAARRGGBB), malloc-owned */
};

static inline uint32_t curve_xcur_le32(const uint8_t *p) {
	return (uint32_t)p[0] |
		((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) |
		((uint32_t)p[3] << 24);
}

static inline void curve_xcur_image_free(struct curve_xcur_image *img) {
	if (!img) return;
	free(img->pixels);
	memset(img, 0, sizeof(*img));
}

/* Parse an Xcur memory buffer and extract the first frame of the nominal size
 * closest to target_size (e.g. 24). */
static inline bool curve_xcur_parse_bytes(const uint8_t *buf, size_t len,
		int target_size, struct curve_xcur_image *out) {
	if (!buf || !out || len < 28) return false;
	memset(out, 0, sizeof(*out));
	if (target_size < 12) target_size = 24;
	if (target_size > 128) target_size = 128;

	if (curve_xcur_le32(buf + 0) != CURVE_XCUR_MAGIC) return false;
	uint32_t hdr_sz = curve_xcur_le32(buf + 4);
	uint32_t ntoc = curve_xcur_le32(buf + 12);
	if (hdr_sz < 16 || hdr_sz > len || ntoc == 0 || ntoc > 4096) return false;
	if ((size_t)hdr_sz + (size_t)ntoc * 12u > len) return false;

	uint32_t best_pos = 0;
	int best_dist = 0x7fffffff;
	bool found = false;

	for (uint32_t i = 0; i < ntoc; i++) {
		const uint8_t *te = buf + hdr_sz + (size_t)i * 12u;
		uint32_t ctype = curve_xcur_le32(te + 0);
		uint32_t csub  = curve_xcur_le32(te + 4);
		uint32_t cpos  = curve_xcur_le32(te + 8);
		if (ctype != CURVE_XCUR_IMAGE_TYPE) continue;
		if (cpos < 16 || (size_t)cpos + 36u > len) continue;
		int dist = abs((int)csub - target_size);
		if (!found || dist < best_dist) {
			best_dist = dist;
			best_pos = cpos;
			found = true;
		}
	}
	if (!found) return false;

	const uint8_t *ch = buf + best_pos;
	uint32_t ch_sz = curve_xcur_le32(ch + 0);
	uint32_t ch_ty = curve_xcur_le32(ch + 4);
	uint32_t w     = curve_xcur_le32(ch + 16);
	uint32_t h     = curve_xcur_le32(ch + 20);
	uint32_t xhot  = curve_xcur_le32(ch + 24);
	uint32_t yhot  = curve_xcur_le32(ch + 28);

	if (ch_ty != CURVE_XCUR_IMAGE_TYPE || ch_sz < 36 || w == 0 || h == 0 ||
			w > 256 || h > 256) {
		return false;
	}
	size_t px_off = (size_t)best_pos + (size_t)ch_sz;
	size_t px_cnt = (size_t)w * (size_t)h;
	if (px_off > len || px_cnt * 4u > len - px_off) return false;

	uint32_t *px = malloc(px_cnt * sizeof(uint32_t));
	if (!px) return false;
	const uint8_t *src = buf + px_off;
	for (size_t i = 0; i < px_cnt; i++) {
		px[i] = curve_xcur_le32(src + i * 4u);
	}

	out->width  = (uint16_t)w;
	out->height = (uint16_t)h;
	out->xhot   = (uint16_t)(xhot < w ? xhot : 0);
	out->yhot   = (uint16_t)(yhot < h ? yhot : 0);
	out->pixels = px;
	return true;
}

static inline bool curve_xcur_load_path(const char *path, int target_size,
		struct curve_xcur_image *out) {
	if (!path || !*path || !out) return false;
	FILE *fp = fopen(path, "rb");
	if (!fp) return false;
	if (fseek(fp, 0, SEEK_END) != 0) {
		fclose(fp);
		return false;
	}
	long fsz = ftell(fp);
	if (fsz < 64 || fsz > 4 * 1024 * 1024) {
		fclose(fp);
		return false;
	}
	if (fseek(fp, 0, SEEK_SET) != 0) {
		fclose(fp);
		return false;
	}
	uint8_t *buf = malloc((size_t)fsz);
	if (!buf) {
		fclose(fp);
		return false;
	}
	size_t nread = fread(buf, 1, (size_t)fsz, fp);
	fclose(fp);
	bool ok = (nread == (size_t)fsz) &&
		curve_xcur_parse_bytes(buf, nread, target_size, out);
	free(buf);
	return ok;
}

static inline bool curve_xcur_theme_name_safe(const char *s) {
	if (!s || !*s || strlen(s) > 64) return false;
	if (strchr(s, '/') != NULL || strstr(s, "..") != NULL) return false;
	return true;
}

static inline int curve_xcur_env_size(void) {
	const char *s = getenv("XCURSOR_SIZE");
	if (!s || !*s) return 24;
	int v = atoi(s);
	if (v < 12) v = 24;
	if (v > 128) v = 128;
	return v;
}

static inline const char *curve_xcur_env_theme(void) {
	const char *t = getenv("XCURSOR_THEME");
	return curve_xcur_theme_name_safe(t) ? t : "Adwaita";
}

/* Search standard Xcursor theme paths for left_ptr (or default). */
static inline bool curve_xcur_load_left_ptr(struct curve_xcur_image *out) {
	if (!out) return false;
	const char *theme = curve_xcur_env_theme();
	int sz = curve_xcur_env_size();
	const char *home = getenv("HOME");
	const char *xdg_data = getenv("XDG_DATA_HOME");

	char cands[10][512];
	int n = 0;
	if (xdg_data && xdg_data[0] == '/') {
		snprintf(cands[n++], sizeof(cands[0]), "%s/icons/%s/cursors/left_ptr", xdg_data, theme);
		snprintf(cands[n++], sizeof(cands[0]), "%s/icons/%s/cursors/default", xdg_data, theme);
	} else if (home && home[0] == '/') {
		snprintf(cands[n++], sizeof(cands[0]), "%s/.local/share/icons/%s/cursors/left_ptr", home, theme);
		snprintf(cands[n++], sizeof(cands[0]), "%s/.icons/%s/cursors/left_ptr", home, theme);
	}
	snprintf(cands[n++], sizeof(cands[0]), "/usr/share/icons/%s/cursors/left_ptr", theme);
	snprintf(cands[n++], sizeof(cands[0]), "/usr/share/icons/%s/cursors/default", theme);
	if (strcmp(theme, "Adwaita") != 0) {
		snprintf(cands[n++], sizeof(cands[0]), "/usr/share/icons/Adwaita/cursors/left_ptr");
		snprintf(cands[n++], sizeof(cands[0]), "/usr/share/icons/Adwaita/cursors/default");
	}
	snprintf(cands[n++], sizeof(cands[0]), "/usr/share/icons/default/cursors/left_ptr");
	snprintf(cands[n++], sizeof(cands[0]), "/usr/share/icons/default/cursors/default");

	for (int i = 0; i < n; i++) {
		if (curve_xcur_load_path(cands[i], sz, out)) {
			return true;
		}
	}
	return false;
}

/* Crisp 16x16 1-bit left_ptr pointy arrow rows (bit 15 = x=0 .. bit 0 = x=15).
 * Hotspot at (1, 1): 1px dark outline around white arrow body + stem. */
static const uint16_t CURVE_ARROW16_FILL[16] = {
	0x0000u, /* ................ */
	0x4000u, /* .X.............. */
	0x6000u, /* .XX............. */
	0x7000u, /* .XXX............ */
	0x7800u, /* .XXXX........... */
	0x7c00u, /* .XXXXX.......... */
	0x7e00u, /* .XXXXXX......... */
	0x7f00u, /* .XXXXXXX........ */
	0x7f80u, /* .XXXXXXXX....... */
	0x7c00u, /* .XXXXX.......... */
	0x6c00u, /* .XX.XX.......... */
	0x4600u, /* .X...XX......... */
	0x0600u, /* .....XX......... */
	0x0300u, /* ......XX........ */
	0x0300u, /* ......XX........ */
	0x0000u, /* ................ */
};

static const uint16_t CURVE_ARROW16_MASK[16] = {
	0xc000u, /* XX.............. */
	0xe000u, /* XXX............. */
	0xf000u, /* XXXX............ */
	0xf800u, /* XXXXX........... */
	0xfc00u, /* XXXXXX.......... */
	0xfe00u, /* XXXXXXX......... */
	0xff00u, /* XXXXXXXX........ */
	0xff80u, /* XXXXXXXXX....... */
	0xffc0u, /* XXXXXXXXXX...... */
	0xffc0u, /* XXXXXXXXXX...... */
	0xfe00u, /* XXXXXXX......... */
	0xef00u, /* XXX.XXXX........ */
	0x4f00u, /* .X..XXXX........ */
	0x0780u, /* .....XXXX....... */
	0x0780u, /* .....XXXX....... */
	0x0300u, /* ......XX........ */
};

#endif /* CURVE_XCURSOR_FILE_H */
