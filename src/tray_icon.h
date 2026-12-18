/* SPDX-License-Identifier: 0BSD */
/*
 * tray_icon.h - Icon helpers for the StatusNotifierItem tray (app_tray.c).
 *
 * Everything here produces square "size x size" buffers of premultiplied
 * ARGB8888 pixels in host byte order (0xAARRGGBB), the format the bar blits.
 *
 *   - tray_icon_from_pixmaps(): pick the best entry of an SNI IconPixmap
 *     list (raw ARGB32 in network byte order) and scale it.
 *   - tray_icon_cache_lookup(): resolve an SNI IconName (absolute path, the
 *     item's IconThemePath, a few system icon themes, /usr/share/pixmaps),
 *     decode the PNG with stb_image and cache the result by name.
 *
 * SVG and XPM files are not decoded: lookups that only find those return
 * false and the bar draws a letter badge instead.
 */
#ifndef CURVE_TRAY_ICON_H
#define CURVE_TRAY_ICON_H

#include <stdbool.h>
#include <stdint.h>

/* One entry of an SNI "IconPixmap" property, signature (iiay). */
struct tray_pixmap {
	int w, h;
	const uint8_t *data;   /* w * h * 4 bytes: A, R, G, B per pixel */
	int len;               /* number of bytes available in data */
};

/*
 * Choose the best pixmap (smallest with both sides >= size, else the largest)
 * and scale it into out[size * size]. Returns false if no entry is usable.
 */
bool tray_icon_from_pixmaps(const struct tray_pixmap *pm, int n, int size, uint32_t *out);

/*
 * Fit a premultiplied ARGB image (src_w x src_h) into out[size * size],
 * keeping the aspect ratio and centring it. Downscaling uses an exact
 * area-weighted box filter, upscaling uses bilinear interpolation.
 */
void tray_icon_scale(const uint32_t *src, int src_w, int src_h, int size, uint32_t *out);

/* Decode a PNG file and scale it into out[size * size]. */
bool tray_icon_load_png(const char *path, int size, uint32_t *out);

/* Cache of decoded themed icons, keyed by (IconName, IconThemePath). */
struct tray_icon_cache;

struct tray_icon_cache *tray_icon_cache_create(int size);
void tray_icon_cache_destroy(struct tray_icon_cache *cache);

/*
 * Resolve an icon name (or absolute path) to pixels, copying them into
 * out[size * size]. theme_path may be NULL or "". Returns false when no PNG
 * could be found; misses are remembered for a few seconds so a broken name
 * does not cause a storm of stat() calls.
 */
bool tray_icon_cache_lookup(struct tray_icon_cache *cache, const char *name,
	const char *theme_path, uint32_t *out);

#endif /* CURVE_TRAY_ICON_H */
