/* SPDX-License-Identifier: 0BSD */
/*
 * tray_icon.c - Icon loading and scaling for the StatusNotifierItem tray.
 * See tray_icon.h for the overview.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "tray_icon.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * stb_image: ui_draw.c already compiles a (non-PNG) copy with external
 * linkage, so ours is a private, PNG-only, all-static instance.
 */
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* Largest source image we are willing to process (per side). */
#define MAX_SOURCE_SIDE 1024

/* How long a failed name lookup is remembered before we search again. */
#define MISS_RETRY_SECONDS 5.0

/* Maximum number of cached names; the oldest entry is recycled when full. */
#define CACHE_SLOTS 64

/* ------------------------------------------------------------------------ */
/* Pixel helpers                                                            */
/* ------------------------------------------------------------------------ */

/* Pack straight (non-premultiplied) channels into premultiplied 0xAARRGGBB. */
static uint32_t premultiply(unsigned a, unsigned r, unsigned g, unsigned b) {
	if (a == 0) return 0;
	if (a < 255) {
		r = (r * a + 127) / 255;
		g = (g * a + 127) / 255;
		b = (b * a + 127) / 255;
	}
	return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static unsigned channel(uint32_t px, int shift) {
	return (px >> shift) & 0xFFu;
}

static uint32_t pack_rounded(const double acc[4]) {
	uint32_t out = 0;
	for (int c = 0; c < 4; c++) {
		double v = acc[c] + 0.5;
		if (v < 0.0) v = 0.0;
		if (v > 255.0) v = 255.0;
		out |= (uint32_t)v << (24 - 8 * c);   /* c: 0=A 1=R 2=G 3=B */
	}
	/* Premultiplied invariant: no colour channel may exceed alpha. */
	unsigned a = channel(out, 24);
	unsigned r = channel(out, 16), g = channel(out, 8), b = channel(out, 0);
	if (r > a) r = a;
	if (g > a) g = a;
	if (b > a) b = a;
	return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/* ------------------------------------------------------------------------ */
/* Scaling                                                                  */
/* ------------------------------------------------------------------------ */

/*
 * Area-weighted box filter: every destination pixel is the exact average of
 * the source area it covers (partial source pixels are weighted by overlap).
 */
static void box_downscale(const uint32_t *src, int sw, int sh,
		uint32_t *dst, int dw, int dh, int stride) {
	double fx = (double)sw / dw, fy = (double)sh / dh;
	for (int dy = 0; dy < dh; dy++) {
		double y0 = dy * fy, y1 = (dy + 1) * fy;
		for (int dx = 0; dx < dw; dx++) {
			double x0 = dx * fx, x1 = (dx + 1) * fx;
			double acc[4] = { 0, 0, 0, 0 }, area = 0.0;
			for (int sy = (int)y0; sy < sh && sy < y1; sy++) {
				double wy = fmin(y1, sy + 1.0) - fmax(y0, (double)sy);
				if (wy <= 0.0) continue;
				for (int sx = (int)x0; sx < sw && sx < x1; sx++) {
					double wx = fmin(x1, sx + 1.0) - fmax(x0, (double)sx);
					if (wx <= 0.0) continue;
					uint32_t px = src[sy * sw + sx];
					double w = wx * wy;
					acc[0] += w * channel(px, 24);
					acc[1] += w * channel(px, 16);
					acc[2] += w * channel(px, 8);
					acc[3] += w * channel(px, 0);
					area += w;
				}
			}
			if (area > 0.0) {
				for (int c = 0; c < 4; c++) acc[c] /= area;
			}
			dst[dy * stride + dx] = pack_rounded(acc);
		}
	}
}

/* Classic bilinear interpolation between the four nearest source pixels. */
static void bilinear_upscale(const uint32_t *src, int sw, int sh,
		uint32_t *dst, int dw, int dh, int stride) {
	for (int dy = 0; dy < dh; dy++) {
		double sy = (dy + 0.5) * sh / dh - 0.5;
		if (sy < 0.0) sy = 0.0;
		int y0 = (int)sy;
		int y1 = y0 + 1 < sh ? y0 + 1 : y0;
		double ty = sy - y0;
		for (int dx = 0; dx < dw; dx++) {
			double sx = (dx + 0.5) * sw / dw - 0.5;
			if (sx < 0.0) sx = 0.0;
			int x0 = (int)sx;
			int x1 = x0 + 1 < sw ? x0 + 1 : x0;
			double tx = sx - x0;
			uint32_t p00 = src[y0 * sw + x0], p01 = src[y0 * sw + x1];
			uint32_t p10 = src[y1 * sw + x0], p11 = src[y1 * sw + x1];
			double acc[4];
			for (int c = 0; c < 4; c++) {
				int shift = 24 - 8 * c;
				double top = channel(p00, shift) * (1.0 - tx) + channel(p01, shift) * tx;
				double bot = channel(p10, shift) * (1.0 - tx) + channel(p11, shift) * tx;
				acc[c] = top * (1.0 - ty) + bot * ty;
			}
			dst[dy * stride + dx] = pack_rounded(acc);
		}
	}
}

void tray_icon_scale(const uint32_t *src, int src_w, int src_h, int size, uint32_t *out) {
	memset(out, 0, (size_t)size * (size_t)size * sizeof(*out));
	if (!src || src_w <= 0 || src_h <= 0 || size <= 0) return;

	/* Fit inside size x size, keeping the aspect ratio. */
	int dw = size, dh = size;
	if (src_w > src_h) {
		dh = (int)lround((double)size * src_h / src_w);
	} else if (src_h > src_w) {
		dw = (int)lround((double)size * src_w / src_h);
	}
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	uint32_t *dst = out + ((size - dh) / 2) * size + (size - dw) / 2;

	if (dw == src_w && dh == src_h) {
		for (int y = 0; y < dh; y++) {
			memcpy(dst + y * size, src + y * src_w, (size_t)dw * sizeof(*out));
		}
	} else if (dw < src_w || dh < src_h) {
		box_downscale(src, src_w, src_h, dst, dw, dh, size);
	} else {
		bilinear_upscale(src, src_w, src_h, dst, dw, dh, size);
	}
}

/* ------------------------------------------------------------------------ */
/* IconPixmap                                                               */
/* ------------------------------------------------------------------------ */

static bool pixmap_usable(const struct tray_pixmap *p) {
	if (!p->data || p->w <= 0 || p->h <= 0) return false;
	if (p->w > MAX_SOURCE_SIDE || p->h > MAX_SOURCE_SIDE) return false;
	return (long)p->w * p->h * 4 <= (long)p->len;
}

bool tray_icon_from_pixmaps(const struct tray_pixmap *pm, int n, int size, uint32_t *out) {
	/* Best entry: the smallest one that is at least size x size; if all are
	 * smaller, the largest one (least upscaling). */
	int best = -1;
	bool best_big = false;
	for (int i = 0; i < n; i++) {
		if (!pixmap_usable(&pm[i])) continue;
		bool big = pm[i].w >= size && pm[i].h >= size;
		long area = (long)pm[i].w * pm[i].h;
		if (best < 0) {
			best = i;
			best_big = big;
			continue;
		}
		long best_area = (long)pm[best].w * pm[best].h;
		if (big && (!best_big || area < best_area)) {
			best = i;
			best_big = true;
		} else if (!big && !best_big && area > best_area) {
			best = i;
		}
	}
	if (best < 0) return false;

	/* Network byte order A,R,G,B (straight alpha) -> premultiplied host. */
	const struct tray_pixmap *p = &pm[best];
	size_t count = (size_t)p->w * (size_t)p->h;
	uint32_t *argb = malloc(count * sizeof(*argb));
	if (!argb) return false;
	for (size_t i = 0; i < count; i++) {
		const uint8_t *b = p->data + i * 4;
		argb[i] = premultiply(b[0], b[1], b[2], b[3]);
	}
	tray_icon_scale(argb, p->w, p->h, size, out);
	free(argb);
	return true;
}

/* ------------------------------------------------------------------------ */
/* PNG files                                                                */
/* ------------------------------------------------------------------------ */

bool tray_icon_load_png(const char *path, int size, uint32_t *out) {
	int w = 0, h = 0, comp = 0;
	unsigned char *rgba = stbi_load(path, &w, &h, &comp, 4);
	if (!rgba) return false;
	if (w <= 0 || h <= 0 || w > MAX_SOURCE_SIDE || h > MAX_SOURCE_SIDE) {
		stbi_image_free(rgba);
		return false;
	}
	size_t count = (size_t)w * (size_t)h;
	uint32_t *argb = malloc(count * sizeof(*argb));
	if (!argb) {
		stbi_image_free(rgba);
		return false;
	}
	for (size_t i = 0; i < count; i++) {
		const unsigned char *p = rgba + i * 4;   /* R, G, B, A */
		argb[i] = premultiply(p[3], p[0], p[1], p[2]);
	}
	stbi_image_free(rgba);
	tray_icon_scale(argb, w, h, size, out);
	free(argb);
	return true;
}

/* ------------------------------------------------------------------------ */
/* Icon name -> file lookup                                                 */
/* ------------------------------------------------------------------------ */

/* Preferred sizes: closest to the 18 px slot first, then larger ones. */
static const int k_sizes[] = { 22, 24, 16, 32, 48, 64, 128, 256 };
/* hicolor on Curve uses "NxN@2", other themes "NxN@2x". */
static const char *const k_scale_suffixes[] = { "", "@2x", "@2" };
static const char *const k_contexts[] = {
	"apps", "status", "panel", "devices", "places", "mimetypes",
	"actions", "categories", "legacy",
};
static const char *const k_system_themes[] = {
	"/usr/share/icons/Frost",
	"/usr/share/icons/hicolor",
	"/usr/share/icons/Adwaita",
};

static bool is_dir(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_file(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* Look for <root>/<size>x<size>[@2x]/<context>/<base>.png. */
static bool search_theme_dir(const char *root, const char *base, char *out, size_t cap) {
	char dir[1024];
	if (!root || !*root || !is_dir(root)) return false;
	for (size_t s = 0; s < sizeof(k_sizes) / sizeof(k_sizes[0]); s++) {
		for (size_t x = 0; x < sizeof(k_scale_suffixes) / sizeof(k_scale_suffixes[0]); x++) {
			snprintf(dir, sizeof(dir), "%s/%dx%d%s", root, k_sizes[s], k_sizes[s],
				k_scale_suffixes[x]);
			if (!is_dir(dir)) continue;
			for (size_t c = 0; c < sizeof(k_contexts) / sizeof(k_contexts[0]); c++) {
				snprintf(out, cap, "%s/%s/%s.png", dir, k_contexts[c], base);
				if (is_file(out)) return true;
			}
		}
	}
	return false;
}

/* <dir>/<base>.png */
static bool search_flat_dir(const char *dir, const char *base, char *out, size_t cap) {
	if (!dir || !*dir) return false;
	snprintf(out, cap, "%s/%s.png", dir, base);
	return is_file(out);
}

static bool has_suffix(const char *s, const char *suffix) {
	size_t ls = strlen(s), lx = strlen(suffix);
	return ls >= lx && strcmp(s + ls - lx, suffix) == 0;
}

/*
 * Find a PNG for an SNI IconName. Writes the path into out and returns true
 * on success. Names may carry an extension ("foo.png"), which is stripped.
 */
static bool find_icon_file(const char *name, const char *theme_path, char *out, size_t cap) {
	if (!name || !*name) return false;

	if (name[0] == '/') {
		snprintf(out, cap, "%s", name);
		return is_file(out);
	}
	/* Names never contain directories; refuse anything that tries. */
	if (strchr(name, '/')) return false;

	char base[256];
	snprintf(base, sizeof(base), "%s", name);
	if (has_suffix(base, ".png") || has_suffix(base, ".svg") || has_suffix(base, ".xpm")) {
		base[strlen(base) - 4] = '\0';
	}

	if (theme_path && *theme_path) {
		char sub[1024];
		if (search_flat_dir(theme_path, base, out, cap)) return true;
		if (search_theme_dir(theme_path, base, out, cap)) return true;
		snprintf(sub, sizeof(sub), "%s/hicolor", theme_path);
		if (search_theme_dir(sub, base, out, cap)) return true;
	}
	for (size_t i = 0; i < sizeof(k_system_themes) / sizeof(k_system_themes[0]); i++) {
		if (search_theme_dir(k_system_themes[i], base, out, cap)) return true;
	}
	const char *home = getenv("HOME");
	if (home && *home) {
		char user[1024];
		snprintf(user, sizeof(user), "%s/.local/share/icons/hicolor", home);
		if (search_theme_dir(user, base, out, cap)) return true;
	}
	return search_flat_dir("/usr/share/pixmaps", base, out, cap);
}

/* ------------------------------------------------------------------------ */
/* Cache                                                                    */
/* ------------------------------------------------------------------------ */

struct cache_entry {
	bool used;
	char name[256];
	char theme_path[512];
	bool found;
	char file[1024];          /* resolved file when found */
	struct timespec mtime;    /* its modification time when decoded */
	off_t file_size;
	double miss_time;         /* monotonic seconds of the failed lookup */
	uint32_t *pixels;         /* size * size, when found */
};

struct tray_icon_cache {
	int size;
	int next_victim;
	struct cache_entry slots[CACHE_SLOTS];
};

static double now_seconds(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

struct tray_icon_cache *tray_icon_cache_create(int size) {
	struct tray_icon_cache *c = calloc(1, sizeof(*c));
	if (c) c->size = size;
	return c;
}

void tray_icon_cache_destroy(struct tray_icon_cache *cache) {
	if (!cache) return;
	for (int i = 0; i < CACHE_SLOTS; i++) free(cache->slots[i].pixels);
	free(cache);
}

/* Fill an entry by searching and decoding. */
static void cache_fill(struct tray_icon_cache *c, struct cache_entry *e) {
	struct stat st;
	e->found = false;
	e->miss_time = now_seconds();
	if (!find_icon_file(e->name, e->theme_path, e->file, sizeof(e->file))) return;
	if (stat(e->file, &st) != 0) return;
	if (!e->pixels) {
		e->pixels = malloc((size_t)c->size * (size_t)c->size * sizeof(uint32_t));
		if (!e->pixels) return;
	}
	if (!tray_icon_load_png(e->file, c->size, e->pixels)) return;
	e->mtime = st.st_mtim;
	e->file_size = st.st_size;
	e->found = true;
}

/* True if the decoded file was modified (or removed) since we read it. */
static bool cache_entry_stale(const struct cache_entry *e) {
	struct stat st;
	if (stat(e->file, &st) != 0) return true;
	return st.st_mtim.tv_sec != e->mtime.tv_sec || st.st_mtim.tv_nsec != e->mtime.tv_nsec ||
		st.st_size != e->file_size;
}

bool tray_icon_cache_lookup(struct tray_icon_cache *cache, const char *name,
		const char *theme_path, uint32_t *out) {
	if (!cache || !name || !*name) return false;
	if (!theme_path) theme_path = "";
	if (strlen(name) >= sizeof(cache->slots[0].name) ||
			strlen(theme_path) >= sizeof(cache->slots[0].theme_path)) {
		return false;
	}

	struct cache_entry *e = NULL;
	for (int i = 0; i < CACHE_SLOTS; i++) {
		struct cache_entry *s = &cache->slots[i];
		if (s->used && strcmp(s->name, name) == 0 && strcmp(s->theme_path, theme_path) == 0) {
			e = s;
			break;
		}
	}

	if (e) {
		bool refill = e->found ? cache_entry_stale(e)
			: now_seconds() - e->miss_time >= MISS_RETRY_SECONDS;
		if (refill) cache_fill(cache, e);
	} else {
		/* Take a free slot, or recycle the oldest one (round robin). */
		for (int i = 0; i < CACHE_SLOTS && !e; i++) {
			if (!cache->slots[i].used) e = &cache->slots[i];
		}
		if (!e) {
			e = &cache->slots[cache->next_victim];
			cache->next_victim = (cache->next_victim + 1) % CACHE_SLOTS;
		}
		e->used = true;
		snprintf(e->name, sizeof(e->name), "%s", name);
		snprintf(e->theme_path, sizeof(e->theme_path), "%s", theme_path);
		cache_fill(cache, e);
	}

	if (!e->found) return false;
	memcpy(out, e->pixels, (size_t)cache->size * (size_t)cache->size * sizeof(*out));
	return true;
}
