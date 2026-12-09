/*
 * Remmina - The GTK+ Remote Desktop Client
 * UltraViewer Protocol Plugin - Screen Frame Decoder & Framebuffer
 *
 * Copyright (C) 2026 hmtheboy154 <buingoc67@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "uv_screen.h"
#include "uv_wire.h"
#include <setjmp.h>

cairo_filter_t uv_screen_scale_filter(GdkInterpType quality)
{
    /* Remmina's GdkInterpType values differ from Cairo's filter values. */
    switch (quality) {
    case GDK_INTERP_NEAREST: return CAIRO_FILTER_NEAREST;
    case GDK_INTERP_TILES: return CAIRO_FILTER_GOOD;
    case GDK_INTERP_BILINEAR: return CAIRO_FILTER_BILINEAR;
    case GDK_INTERP_HYPER:
    default: return CAIRO_FILTER_BEST;
    }
}

static inline uint32_t rgb555_to_xrgb8888(uint16_t v)
{
    /* RGB555: bit 0..4 = Blue, bit 5..9 = Green, bit 10..14 = Red (Windows GDI / UltraViewer wire) */
    uint32_t b = (v & 31);
    uint32_t g = (v >> 5) & 31;
    uint32_t r = (v >> 10) & 31;
    uint32_t r8 = (r << 3) | (r >> 2);
    uint32_t g8 = (g << 3) | (g >> 2);
    uint32_t b8 = (b << 3) | (b >> 2);
    return (r8 << 16) | (g8 << 8) | b8;
}

static inline uint16_t xrgb8888_to_rgb555(uint32_t px)
{
    uint16_t r5 = (uint16_t)((px >> 16) & 0xFF) >> 3;
    uint16_t g5 = (uint16_t)((px >> 8) & 0xFF) >> 3;
    uint16_t b5 = (uint16_t)(px & 0xFF) >> 3;
    return (r5 << 10) | (g5 << 5) | b5;
}

static uint8_t *load_screen_dictionary(const char *custom_path, size_t *out_size)
{
    const char *candidates[8];
    int n_cand = 0;

    if (custom_path && *custom_path) {
        candidates[n_cand++] = custom_path;
    }

    char *home_path = g_build_filename(g_get_user_config_dir(), "remmina", "ultraviewer", "8bit.dat", NULL);
    candidates[n_cand++] = "/usr/share/remmina/ultraviewer/8bit.dat";
    candidates[n_cand++] = "/usr/lib/remmina/plugins/8bit.dat";
    candidates[n_cand++] = home_path;
    candidates[n_cand++] = "assets/8bit.dat";
    candidates[n_cand++] = "../assets/8bit.dat";
    candidates[n_cand++] = "../MacViewer/LinuxViewer/assets/8bit.dat";
    candidates[n_cand++] = "../../MacViewer/LinuxViewer/assets/8bit.dat";

    uint8_t *data = NULL;
    gsize length = 0;

    for (int i = 0; i < n_cand; i++) {
        if (g_file_get_contents(candidates[i], (gchar **)&data, &length, NULL)) {
            if (length == 112640) {
                break;
            }
            g_free(data);
            data = NULL;
        }
    }

    g_free(home_path);

    if (data) {
        *out_size = (size_t)length;
    }
    return data;
}

static void free_cached_tile(gpointer data)
{
    if (data) {
        UvCachedTile *tile = (UvCachedTile *)data;
        g_free(tile->pixels);
        g_free(tile);
    }
}

static void mark_damage(UvScreenRenderer *r, int x, int y, int w, int h)
{
    if (!r || w <= 0 || h <= 0) return;
    int x1 = x < 0 ? 0 : x;
    int y1 = y < 0 ? 0 : y;
    int x2 = (x > r->width - w) ? r->width : (x + w);
    int y2 = (y > r->height - h) ? r->height : (y + h);
    if (x1 >= x2 || y1 >= y2) return;

    if (!r->has_damage) {
        r->damage_x1 = x1;
        r->damage_y1 = y1;
        r->damage_x2 = x2;
        r->damage_y2 = y2;
        r->has_damage = true;
    } else {
        if (x1 < r->damage_x1) r->damage_x1 = x1;
        if (y1 < r->damage_y1) r->damage_y1 = y1;
        if (x2 > r->damage_x2) r->damage_x2 = x2;
        if (y2 > r->damage_y2) r->damage_y2 = y2;
    }
}

bool uv_screen_take_damage(UvScreenRenderer *r, int *out_x, int *out_y, int *out_w, int *out_h)
{
    if (!r) return false;
    g_mutex_lock(&r->mutex);
    if (!r->has_damage) {
        g_mutex_unlock(&r->mutex);
        return false;
    }
    if (out_x) *out_x = r->damage_x1;
    if (out_y) *out_y = r->damage_y1;
    if (out_w) *out_w = r->damage_x2 - r->damage_x1;
    if (out_h) *out_h = r->damage_y2 - r->damage_y1;
    r->has_damage = false;
    g_mutex_unlock(&r->mutex);
    return true;
}

bool uv_screen_sync_surface(UvScreenRenderer *r, cairo_surface_t **display_surface,
                            int *out_x, int *out_y, int *out_w, int *out_h)
{
    if (!r || !display_surface) return false;

    g_mutex_lock(&r->mutex);
    if (!r->cairo_surface || !r->main_pixels || r->width <= 0 || r->height <= 0) {
        g_mutex_unlock(&r->mutex);
        return false;
    }

    cairo_surface_t *dst_surf = *display_surface;
    bool full_copy = false;
    if (!dst_surf ||
        cairo_surface_status(dst_surf) != CAIRO_STATUS_SUCCESS ||
        cairo_image_surface_get_width(dst_surf) != r->width ||
        cairo_image_surface_get_height(dst_surf) != r->height) {
        if (dst_surf) {
            cairo_surface_destroy(dst_surf);
        }
        dst_surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, r->width, r->height);
        if (!dst_surf || cairo_surface_status(dst_surf) != CAIRO_STATUS_SUCCESS) {
            if (dst_surf) cairo_surface_destroy(dst_surf);
            *display_surface = NULL;
            g_mutex_unlock(&r->mutex);
            return false;
        }
        *display_surface = dst_surf;
        full_copy = true;
    }

    if (!full_copy && !r->has_damage) {
        g_mutex_unlock(&r->mutex);
        return false;
    }

    int x1 = full_copy ? 0 : r->damage_x1;
    int y1 = full_copy ? 0 : r->damage_y1;
    int x2 = full_copy ? r->width : r->damage_x2;
    int y2 = full_copy ? r->height : r->damage_y2;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > r->width) x2 = r->width;
    if (y2 > r->height) y2 = r->height;

    r->has_damage = false;

    if (x1 >= x2 || y1 >= y2) {
        g_mutex_unlock(&r->mutex);
        return false;
    }

    cairo_surface_flush(dst_surf);
    uint8_t *dst_data = cairo_image_surface_get_data(dst_surf);
    size_t dst_stride = (size_t)cairo_image_surface_get_stride(dst_surf);
    const uint8_t *src_data = (const uint8_t *)r->main_pixels;

    if (dst_data && dst_stride >= (size_t)r->width * 4) {
        if (x1 == 0 && x2 == r->width && dst_stride == r->main_stride) {
            memcpy(dst_data + (size_t)y1 * dst_stride,
                   src_data + (size_t)y1 * r->main_stride,
                   (size_t)(y2 - y1) * dst_stride);
        } else {
            size_t row_bytes = (size_t)(x2 - x1) * 4;
            size_t col_off = (size_t)x1 * 4;
            for (int y = y1; y < y2; y++) {
                memcpy(dst_data + (size_t)y * dst_stride + col_off,
                       src_data + (size_t)y * r->main_stride + col_off,
                       row_bytes);
            }
        }
        cairo_surface_mark_dirty_rectangle(dst_surf, x1, y1, x2 - x1, y2 - y1);
    }

    g_mutex_unlock(&r->mutex);

    if (out_x) *out_x = x1;
    if (out_y) *out_y = y1;
    if (out_w) *out_w = x2 - x1;
    if (out_h) *out_h = y2 - y1;
    return true;
}

UvScreenRenderer *uv_screen_renderer_new(const UvScreenInit *init, const char *custom_dict_path)
{
    if (!init || init->width <= 0 || init->height <= 0 ||
        init->width > UV_MAX_SCREEN_DIM || init->height > UV_MAX_SCREEN_DIM ||
        ((int64_t)init->width * (int64_t)init->height) > UV_MAX_SCREEN_PIXELS) {
        return NULL;
    }

    UvScreenRenderer *r = g_new0(UvScreenRenderer, 1);
    r->width = init->width;
    r->height = init->height;
    r->tile_size = (init->tile_size > 0 && init->tile_size <= 255) ? init->tile_size : 16;
    r->last_frame_number = UV_RESET_FRAME_NUMBER;
    r->virtual_origin_x = init->virtual_origin_x;
    r->virtual_origin_y = init->virtual_origin_y;
    g_strlcpy(r->host_version, init->version, sizeof(r->host_version));

    g_mutex_init(&r->mutex);

    /* Allocate Cairo surface and direct pixel buffer */
    r->cairo_surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, r->width, r->height);
    if (!r->cairo_surface || cairo_surface_status(r->cairo_surface) != CAIRO_STATUS_SUCCESS) {
        if (r->cairo_surface) cairo_surface_destroy(r->cairo_surface);
        g_mutex_clear(&r->mutex);
        g_free(r);
        return NULL;
    }
    r->main_pixels = (uint32_t *)cairo_image_surface_get_data(r->cairo_surface);
    r->main_stride = (size_t)cairo_image_surface_get_stride(r->cairo_surface);
    if (!r->main_pixels || r->main_stride < (size_t)r->width * 4) {
        cairo_surface_destroy(r->cairo_surface);
        g_mutex_clear(&r->mutex);
        g_free(r);
        return NULL;
    }
    memset(r->main_pixels, 0, r->main_stride * (size_t)r->height);

    /* Allocate bottom-up RGB555 temp buffer */
    r->temp_stride = ((size_t)r->width * 2 + 3) & ~3;
    r->temp_pixels = g_malloc0(r->temp_stride * (size_t)r->height);

    /* Tile cache setup */
    r->cache = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, free_cached_tile);
    r->cache_order = g_queue_new();

    /* Load Zstd dictionary and create DCtx */
    r->dict_data = load_screen_dictionary(custom_dict_path, &r->dict_size);
    r->zstd_dctx = ZSTD_createDCtx();
    if (r->dict_data && r->dict_size > 0) {
        ZSTD_DCtx_loadDictionary(r->zstd_dctx, r->dict_data, r->dict_size);
    }

    mark_damage(r, 0, 0, r->width, r->height);
    return r;
}

void uv_screen_renderer_free(UvScreenRenderer *r)
{
    if (!r) return;

    g_mutex_lock(&r->mutex);
    if (r->zstd_dctx) {
        ZSTD_freeDCtx(r->zstd_dctx);
        r->zstd_dctx = NULL;
    }
    g_free(r->dict_data);
    r->dict_data = NULL;

    if (r->cairo_surface) {
        cairo_surface_destroy(r->cairo_surface);
        r->cairo_surface = NULL;
    }
    g_free(r->temp_pixels);
    r->temp_pixels = NULL;

    if (r->cache) {
        g_hash_table_destroy(r->cache);
        r->cache = NULL;
    }
    if (r->cache_order) {
        g_queue_free(r->cache_order);
        r->cache_order = NULL;
    }
    g_free(r->raw_buf);
    r->raw_buf = NULL;
    r->raw_buf_cap = 0;
    g_free(r->rect_buf);
    r->rect_buf = NULL;
    r->rect_buf_cap = 0;
    g_free(r->atlas_buf);
    r->atlas_buf = NULL;
    r->atlas_buf_cap = 0;
    g_mutex_unlock(&r->mutex);

    g_mutex_clear(&r->mutex);
    g_free(r);
}

bool uv_parse_screen_init(const GArray *parts, UvScreenInit *out_init, char **err_msg)
{
    if (!parts || parts->len < 3 || !out_init) {
        if (err_msg) *err_msg = g_strdup("Screen init message contains too few parts");
        return false;
    }
    memset(out_init, 0, sizeof(*out_init));

    const UvPart *p0 = &g_array_index(parts, UvPart, 0);
    if (p0->len < 1 || p0->data[0] != 0x00) {
        if (err_msg) *err_msg = g_strdup("Invalid screen init command identifier");
        return false;
    }

    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
    const UvPart *p2 = &g_array_index(parts, UvPart, 2);
    if (p1->len < 4 || p2->len < 4) {
        if (err_msg) *err_msg = g_strdup("Screen init missing width or height part");
        return false;
    }

    out_init->width = uv_read_i32_le(p1->data);
    out_init->height = uv_read_i32_le(p2->data);
    out_init->tile_size = 16;

    if (parts->len > 6) {
        const UvPart *p6 = &g_array_index(parts, UvPart, 6);
        if (p6->len > 0) {
            size_t vlen = p6->len < sizeof(out_init->version) - 1 ? p6->len : sizeof(out_init->version) - 1;
            memcpy(out_init->version, p6->data, vlen);
            out_init->version[vlen] = '\0';
        }
    }

    if (parts->len > 9) {
        const UvPart *p9 = &g_array_index(parts, UvPart, 9);
        if (p9->len >= 4) out_init->virtual_origin_x = uv_read_i32_le(p9->data);
    }
    if (parts->len > 10) {
        const UvPart *p10 = &g_array_index(parts, UvPart, 10);
        if (p10->len >= 4) out_init->virtual_origin_y = uv_read_i32_le(p10->data);
    }
    if (parts->len > 14) {
        const UvPart *p14 = &g_array_index(parts, UvPart, 14);
        if (p14->len >= 1 && p14->data[0] > 0) {
            out_init->tile_size = (int)p14->data[0];
        }
    }

    if (out_init->width <= 0 || out_init->height <= 0 ||
        out_init->width > UV_MAX_SCREEN_DIM || out_init->height > UV_MAX_SCREEN_DIM ||
        ((int64_t)out_init->width * out_init->height) > UV_MAX_SCREEN_PIXELS) {
        if (err_msg) *err_msg = g_strdup_printf("Invalid remote screen dimensions: %dx%d", out_init->width, out_init->height);
        return false;
    }

    return true;
}

static void rect_buffer_copy(UvScreenRenderer *r, const uint8_t *source,
                             int sw, int sh, int64_t x, int64_t y)
{
    if (sw <= 0 || sh <= 0) return;
    int64_t mw = r->width;
    int64_t mh = r->height;

    if (x >= mw || y >= mh || x <= -sw || y <= -sh) return;

    int sx = (x < 0) ? (int)(-x) : 0;
    int sy = (y < 0) ? (int)(-y) : 0;
    int dx = (x > 0) ? (int)x : 0;
    int dy = (y > 0) ? (int)y : 0;

    int cw = (sw - sx < r->width - dx) ? (sw - sx) : (r->width - dx);
    int ch = (sh - sy < r->height - dy) ? (sh - sy) : (r->height - dy);
    if (cw <= 0 || ch <= 0) return;

    size_t copy_bytes = (size_t)cw * 2;
    size_t src_stride = (size_t)sw * 2;

    for (int row = 0; row < ch; row++) {
        size_t s_off = (size_t)(sy + row) * src_stride + (size_t)sx * 2;
        /* Bottom-up destination: row (dy + row) maps to (height - 1 - (dy + row)) */
        size_t d_row = (size_t)(r->height - 1 - (dy + row));
        size_t d_off = d_row * r->temp_stride + (size_t)dx * 2;
        memcpy(r->temp_pixels + d_off, source + s_off, copy_bytes);
    }
}

static void temp_to_main(UvScreenRenderer *r, int64_t temp_x, int64_t temp_y, const UvRect *rect)
{
    int64_t mw = r->width;
    int64_t mh = r->height;
    int64_t rx = rect->x;
    int64_t ry = rect->y;
    int64_t rw = rect->width;
    int64_t rh = rect->height;

    int64_t left = 0;
    if (-temp_x > left) left = -temp_x;
    if (-rx > left) left = -rx;

    int64_t top = 0;
    if (-temp_y > top) top = -temp_y;
    if (-ry > top) top = -ry;

    int64_t right = rw;
    if (mw - temp_x < right) right = mw - temp_x;
    if (mw - rx < right) right = mw - rx;

    int64_t bottom = rh;
    if (mh - temp_y < bottom) bottom = mh - temp_y;
    if (mh - ry < bottom) bottom = mh - ry;

    if (left >= right || top >= bottom) return;

    int sx = (int)(temp_x + left);
    int sy = (int)(temp_y + top);
    int dx = (int)(rx + left);
    int dy = (int)(ry + top);
    int w = (int)(right - left);
    int h = (int)(bottom - top);

    for (int row = 0; row < h; row++) {
        size_t s_row = (size_t)(r->height - 1 - (sy + row));
        const uint16_t *src = (const uint16_t *)(r->temp_pixels + s_row * r->temp_stride) + sx;
        uint32_t *dst = r->main_pixels + (size_t)(dy + row) * (r->main_stride / 4) + dx;
        for (int col = 0; col < w; col++) {
            dst[col] = rgb555_to_xrgb8888(src[col]);
        }
    }
    mark_damage(r, dx, dy, w, h);
}

static void main_to_temp(UvScreenRenderer *r, const UvRect *rect, int64_t temp_x, int64_t temp_y)
{
    int64_t mw = r->width;
    int64_t mh = r->height;
    int64_t rx = rect->x;
    int64_t ry = rect->y;
    int64_t rw = rect->width;
    int64_t rh = rect->height;

    int64_t left = 0;
    if (-rx > left) left = -rx;
    if (-temp_x > left) left = -temp_x;

    int64_t top = 0;
    if (-ry > top) top = -ry;
    if (-temp_y > top) top = -temp_y;

    int64_t right = rw;
    if (mw - rx < right) right = mw - rx;
    if (mw - temp_x < right) right = mw - temp_x;

    int64_t bottom = rh;
    if (mh - ry < bottom) bottom = mh - ry;
    if (mh - temp_y < bottom) bottom = mh - temp_y;

    if (left >= right || top >= bottom) return;

    int sx = (int)(rx + left);
    int sy = (int)(ry + top);
    int dx = (int)(temp_x + left);
    int dy = (int)(temp_y + top);
    int w = (int)(right - left);
    int h = (int)(bottom - top);

    for (int row = 0; row < h; row++) {
        const uint32_t *src = r->main_pixels + (size_t)(sy + row) * (r->main_stride / 4) + sx;
        size_t d_row = (size_t)(r->height - 1 - (dy + row));
        uint16_t *dst = (uint16_t *)(r->temp_pixels + d_row * r->temp_stride) + dx;
        for (int col = 0; col < w; col++) {
            dst[col] = xrgb8888_to_rgb555(src[col]);
        }
    }
}

static bool is_rect_inside_screen(const UvScreenRenderer *r, const UvRect *rect)
{
    return rect->x >= 0 && rect->y >= 0 &&
           rect->width > 0 && rect->height > 0 &&
           rect->width <= r->width && rect->height <= r->height &&
           rect->x <= r->width - rect->width &&
           rect->y <= r->height - rect->height;
}

static uint8_t *extract_temp_rect(UvScreenRenderer *r, const UvRect *rect, size_t *out_len)
{
    if (!r || !rect || !out_len || !is_rect_inside_screen(r, rect)) {
        return NULL;
    }

    int w = (int)rect->width;
    int h = (int)rect->height;
    size_t size = (size_t)w * (size_t)h * 2;
    uint8_t *buf = g_try_malloc(size);
    if (!buf) {
        return NULL;
    }

    for (int row = 0; row < h; row++) {
        size_t s_row = (size_t)(r->height - 1 - (rect->y + row));
        const uint8_t *src = r->temp_pixels + s_row * r->temp_stride + (size_t)rect->x * 2;
        memcpy(buf + (size_t)row * ((size_t)w * 2), src, (size_t)w * 2);
    }

    *out_len = size;
    return buf;
}

/* JPEG Decompressor Helper */
typedef struct {
    int width;
    int height;
    uint32_t *pixels;
} UvAtlas;

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
} UvJpegErrorMgr;

static void uv_jpeg_error_exit(j_common_ptr cinfo)
{
    UvJpegErrorMgr *err = (UvJpegErrorMgr *)cinfo->err;
    longjmp(err->setjmp_buffer, 1);
}

static bool decode_jpeg_atlas(UvScreenRenderer *r, const uint8_t *data, size_t len, UvAtlas *atlas)
{
    if (!r || !data || !atlas || len < 2 || data[0] != 0xFF || data[1] != 0xD8) return false;

    struct jpeg_decompress_struct cinfo;
    UvJpegErrorMgr jerr;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = uv_jpeg_error_exit;
    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

#if defined(JCS_EXTENSIONS) && (G_BYTE_ORDER == G_LITTLE_ENDIAN)
    cinfo.out_color_space = JCS_EXT_BGRX;
#else
    cinfo.out_color_space = JCS_RGB;
#endif
    jpeg_calc_output_dimensions(&cinfo);

    /* UltraViewer packs JPEG tiles into narrow, tall atlases whose height
     * routinely exceeds UV_MAX_SCREEN_DIM (e.g. 32x19904 on 1080p/HiDPI hosts).
     * Allow JPEG's full 16-bit dimension range while bounding total pixels. */
    if (cinfo.output_width == 0 || cinfo.output_height == 0 ||
        cinfo.output_width > UV_MAX_ATLAS_DIM || cinfo.output_height > UV_MAX_ATLAS_DIM ||
        (uint64_t)cinfo.output_width * (uint64_t)cinfo.output_height > UV_MAX_SCREEN_PIXELS) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    size_t needed_pixels = (size_t)w * (size_t)h;
    if (needed_pixels > r->atlas_buf_cap) {
        uint32_t *resized = g_try_realloc(r->atlas_buf, needed_pixels * sizeof(uint32_t));
        if (!resized) {
            jpeg_destroy_decompress(&cinfo);
            return false;
        }
        r->atlas_buf = resized;
        r->atlas_buf_cap = needed_pixels;
    }
    uint32_t *pixels = r->atlas_buf;

    jpeg_start_decompress(&cinfo);

#if defined(JCS_EXTENSIONS) && (G_BYTE_ORDER == G_LITTLE_ENDIAN)
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row_ptrs[16];
        JDIMENSION count = 0;
        while (count < 16 && cinfo.output_scanline + count < cinfo.output_height) {
            row_ptrs[count] = (JSAMPROW)(pixels + (size_t)(cinfo.output_scanline + count) * (size_t)w);
            count++;
        }
        if (jpeg_read_scanlines(&cinfo, row_ptrs, count) == 0) {
            jpeg_destroy_decompress(&cinfo);
            return false;
        }
    }
#else
    JSAMPARRAY row_buf = (*cinfo.mem->alloc_sarray)((j_common_ptr)&cinfo, JPOOL_IMAGE, (JDIMENSION)w * 3, 1);

    while (cinfo.output_scanline < cinfo.output_height) {
        int y = (int)cinfo.output_scanline;
        if (jpeg_read_scanlines(&cinfo, row_buf, 1) == 0) {
            jpeg_destroy_decompress(&cinfo);
            return false;
        }
        const uint8_t *src = row_buf[0];
        uint32_t *dst = pixels + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            uint32_t cr = src[x * 3];
            uint32_t cg = src[x * 3 + 1];
            uint32_t cb = src[x * 3 + 2];
            dst[x] = (cr << 16) | (cg << 8) | cb;
        }
    }
#endif

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    atlas->width = w;
    atlas->height = h;
    atlas->pixels = pixels;
    return true;
}

bool uv_screen_apply_frame(UvScreenRenderer *r, const GArray *parts, char **err_msg)
{
    if (!r || !parts || parts->len <= 10) {
        if (err_msg) *err_msg = g_strdup("Screen frame message missing required parts");
        return false;
    }

    const UvPart *p0 = &g_array_index(parts, UvPart, 0);
    if (p0->len < 1 || p0->data[0] != 0x01) {
        if (err_msg) *err_msg = g_strdup("Invalid screen frame command ID");
        return false;
    }

    /* Frame sequence validation */
    const UvPart *p4 = &g_array_index(parts, UvPart, 4);
    if (p4->len < 4) {
        if (err_msg) *err_msg = g_strdup("Missing frame sequence number");
        return false;
    }
    int32_t frame_num = uv_read_i32_le(p4->data);
    if (r->last_frame_number == UV_RESET_FRAME_NUMBER) {
        r->last_frame_number = frame_num - 1;
    }
    int32_t expected = r->last_frame_number + 1;
    if (frame_num != expected) {
        /* On sequence jump or resolution switch, resynchronize to avoid stalling stream */
        r->last_frame_number = frame_num - 1;
    }

    /* Part 1: Main rectangles */
    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
    if (p1->len % 8 != 0) {
        if (err_msg) *err_msg = g_strdup("Malformed main rectangles part");
        return false;
    }
    size_t n_main = p1->len / 8;
    if (n_main > r->rect_buf_cap) {
        UvRect *resized = g_try_realloc(r->rect_buf, n_main * sizeof(UvRect));
        if (!resized) {
            if (err_msg) *err_msg = g_strdup("Out of memory allocating main rectangles");
            return false;
        }
        r->rect_buf = resized;
        r->rect_buf_cap = n_main;
    }
    UvRect *main_rects = r->rect_buf;
    size_t total_decompressed_bytes = 0;

    for (size_t i = 0; i < n_main; i++) {
        const uint8_t *rec = p1->data + i * 8;
        main_rects[i].x = uv_read_u16_le(rec);
        main_rects[i].y = uv_read_u16_le(rec + 2);
        main_rects[i].width = uv_read_u16_le(rec + 4);
        main_rects[i].height = uv_read_u16_le(rec + 6);
        size_t rect_bytes = (size_t)main_rects[i].width * (size_t)main_rects[i].height * 2;
        if (rect_bytes > UV_MAX_ZSTD_OUTPUT || total_decompressed_bytes > UV_MAX_ZSTD_OUTPUT - rect_bytes) {
            if (err_msg) *err_msg = g_strdup("Screen frame decompressed size exceeds limit");
            return false;
        }
        total_decompressed_bytes += rect_bytes;
    }

    /* Part 2: Zstd compressed pixels */
    const UvPart *p2 = &g_array_index(parts, UvPart, 2);
    uint8_t *raw_pixels = NULL;

    if (total_decompressed_bytes > 0) {
        if (!r->dict_data) {
            if (err_msg) *err_msg = g_strdup("8bit.dat dictionary required for screen decompression");
            return false;
        }

        if (total_decompressed_bytes > r->raw_buf_cap) {
            uint8_t *resized = g_try_realloc(r->raw_buf, total_decompressed_bytes);
            if (!resized) {
                if (err_msg) *err_msg = g_strdup("Out of memory allocating screen decompression buffer");
                return false;
            }
            r->raw_buf = resized;
            r->raw_buf_cap = total_decompressed_bytes;
        }
        raw_pixels = r->raw_buf;
        ZSTD_DCtx_reset(r->zstd_dctx, ZSTD_reset_session_only);

        ZSTD_inBuffer in_buf = { p2->data, p2->len, 0 };
        ZSTD_outBuffer out_buf = { raw_pixels, total_decompressed_bytes, 0 };

        size_t ret = ZSTD_decompressStream(r->zstd_dctx, &out_buf, &in_buf);
        if (ZSTD_isError(ret) || out_buf.pos != total_decompressed_bytes) {
            if (err_msg) *err_msg = g_strdup("Zstandard decompression length mismatch or error");
            return false;
        }
    }

    /* Decode JPEG atlas before acquiring r->mutex so display redraws are not
     * stalled during JPEG decompression and corrupt atlases fail atomically
     * before mutating main_pixels or poisoning the tile cache. */
    const UvPart *p7 = &g_array_index(parts, UvPart, 7);
    const UvPart *p8 = &g_array_index(parts, UvPart, 8);
    UvAtlas atlas = { 0, 0, NULL };
    bool has_atlas = false;
    if (p7->len > 0 && p8->len % 8 == 0 && p8->len > 0) {
        if (!decode_jpeg_atlas(r, p7->data, p7->len, &atlas)) {
            if (err_msg) *err_msg = g_strdup("Failed to decode JPEG tile atlas");
            return false;
        }
        has_atlas = true;
    }

    g_mutex_lock(&r->mutex);

    /* 1. Scroll */
    const UvPart *p6 = &g_array_index(parts, UvPart, 6);
    if (p6->len >= 10 && (p6->len - 10) % 8 == 0) {
        int16_t v_delta = uv_read_i16_le(p6->data);
        UvRect capture;
        capture.x = uv_read_i16_le(p6->data + 2);
        capture.y = uv_read_i16_le(p6->data + 4);
        capture.width = uv_read_i16_le(p6->data + 6);
        capture.height = uv_read_i16_le(p6->data + 8);

        main_to_temp(r, &capture, capture.x, capture.y - v_delta);

        size_t n_copyback = (p6->len - 10) / 8;
        for (size_t i = 0; i < n_copyback; i++) {
            const uint8_t *rec = p6->data + 10 + i * 8;
            UvRect cb;
            cb.x = uv_read_i16_le(rec);
            cb.y = uv_read_i16_le(rec + 2);
            cb.width = uv_read_i16_le(rec + 4);
            cb.height = uv_read_i16_le(rec + 6);
            temp_to_main(r, cb.x, cb.y, &cb);
        }
    }

    /* 2. Cache references (write to temp) */
    const UvPart *p9 = &g_array_index(parts, UvPart, 9);
    if (p9->len % 8 == 0) {
        size_t n_refs = p9->len / 8;
        for (size_t i = 0; i < n_refs; i++) {
            const uint8_t *rec = p9->data + i * 8;
            int16_t x = uv_read_i16_le(rec);
            int16_t y = uv_read_i16_le(rec + 2);
            int32_t hash = uv_read_i32_le(rec + 4);

            UvCachedTile *tile = g_hash_table_lookup(r->cache, GINT_TO_POINTER(hash));
            if (tile) {
                rect_buffer_copy(r, tile->pixels, tile->width, tile->height, x, y);
                g_queue_remove(r->cache_order, GINT_TO_POINTER(hash));
                g_queue_push_tail(r->cache_order, GINT_TO_POINTER(hash));
            }
        }
    }

    /* 3. Copy-from-temporary rectangles */
    const UvPart *p5 = &g_array_index(parts, UvPart, 5);
    if (p5->len % 8 == 0) {
        size_t n_copy = p5->len / 8;
        for (size_t i = 0; i < n_copy; i++) {
            const uint8_t *rec = p5->data + i * 8;
            UvRect rect;
            rect.x = uv_read_i16_le(rec);
            rect.y = uv_read_i16_le(rec + 2);
            rect.width = uv_read_i16_le(rec + 4);
            rect.height = uv_read_i16_le(rec + 6);
            temp_to_main(r, rect.x, rect.y, &rect);
        }
    }

    /* 4. JPEG atlas tiles */
    if (has_atlas) {
        size_t n_aux = p8->len / 8;
        int64_t sy_col = 0;
        size_t col = 0;
        int tile_sz = r->tile_size > 0 ? r->tile_size : 16;
        size_t tiles_processed = 0;
        const size_t max_tiles = (size_t)UV_MAX_SCREEN_PIXELS / 16 + 4096;

        for (size_t i = 0; i < n_aux && tiles_processed < max_tiles; i++) {
            const uint8_t *rec = p8->data + i * 8;
            int ax = uv_read_i16_le(rec);
            int ay = uv_read_i16_le(rec + 2);
            int aw = uv_read_i16_le(rec + 4);
            int ah = uv_read_i16_le(rec + 6);
            if (aw <= 0 || ah <= 0) continue;

            for (int tx = 0; tx < aw && tiles_processed < max_tiles; tx += tile_sz) {
                for (int ty = 0; ty < ah && tiles_processed < max_tiles; ty += tile_sz) {
                    tiles_processed++;
                    int cw = (aw - tx < tile_sz) ? (aw - tx) : tile_sz;
                    int ch = (ah - ty < tile_sz) ? (ah - ty) : tile_sz;

                    if (sy_col > (int64_t)atlas.height - ch) {
                        col++;
                        sy_col = 0;
                    }
                    int64_t sx64 = (int64_t)col * (int64_t)tile_sz;

                    int dest_x = ax + tx;
                    int dest_y = ay + ty;

                    int clip_left = (dest_x < 0) ? -dest_x : 0;
                    int clip_top = (dest_y < 0) ? -dest_y : 0;
                    int dst_x = dest_x + clip_left;
                    int dst_y = dest_y + clip_top;
                    int copy_w = cw - clip_left;
                    if (dst_x < r->width && copy_w > r->width - dst_x) {
                        copy_w = r->width - dst_x;
                    }

                    if (copy_w > 0 && dst_x >= 0 && dst_x < r->width &&
                        dst_y >= 0 && dst_y < r->height &&
                        cw <= atlas.width && ch <= atlas.height &&
                        sx64 >= 0 && sx64 <= (int64_t)atlas.width - cw &&
                        sy_col >= 0 && sy_col <= (int64_t)atlas.height - ch) {
                        int sx_col = (int)sx64;
                        int painted_rows = 0;
                        for (int row = clip_top; row < ch; row++) {
                            int out_y = dest_y + row;
                            int64_t s_row = (int64_t)atlas.height - 1 - sy_col - row;
                            if (out_y >= 0 && out_y < r->height &&
                                s_row >= 0 && s_row < atlas.height) {
                                const uint32_t *src_line = atlas.pixels +
                                    (size_t)s_row * (size_t)atlas.width +
                                    (size_t)(sx_col + clip_left);
                                uint32_t *dst_line = r->main_pixels +
                                    (size_t)out_y * (r->main_stride / 4) +
                                    (size_t)dst_x;
                                memcpy(dst_line, src_line, (size_t)copy_w * 4);
                                painted_rows++;
                            }
                        }
                        if (painted_rows > 0) {
                            mark_damage(r, dst_x, dst_y, copy_w, painted_rows);
                        }
                    }
                    sy_col += ch;
                }
            }
        }
    }

    /* 5. Main raw rectangles */
    size_t raw_offset = 0;
    for (size_t i = 0; i < n_main; i++) {
        size_t n_bytes = (size_t)main_rects[i].width * (size_t)main_rects[i].height * 2;
        rect_buffer_copy(r, raw_pixels + raw_offset, (int)main_rects[i].width, (int)main_rects[i].height, 0, 0);
        temp_to_main(r, 0, 0, &main_rects[i]);
        raw_offset += n_bytes;
    }

    /* 6. Cache additions */
    const UvPart *p10 = &g_array_index(parts, UvPart, 10);
    if (p10->len % 12 == 0) {
        size_t n_adds = p10->len / 12;
        for (size_t i = 0; i < n_adds; i++) {
            const uint8_t *rec = p10->data + i * 12;
            UvRect rect;
            rect.x = uv_read_i16_le(rec);
            rect.y = uv_read_i16_le(rec + 2);
            rect.width = uv_read_i16_le(rec + 4);
            rect.height = uv_read_i16_le(rec + 6);
            int32_t hash = uv_read_i32_le(rec + 8);

            if (!is_rect_inside_screen(r, &rect)) {
                continue;
            }

            main_to_temp(r, &rect, rect.x, rect.y);

            if (!g_hash_table_contains(r->cache, GINT_TO_POINTER(hash))) {
                size_t tile_len = (size_t)rect.width * (size_t)rect.height * 2;
                if (tile_len > UV_MAX_CACHE_BYTES) {
                    continue;
                }
                /* Preserve native Windows trim timing: do NOT evict down to
                 * UV_MAX_CACHE_ENTRIES (1000) inside this loop, otherwise a
                 * hash evicted early in the batch could be re-inserted later
                 * in the same Part 10 and desynchronize the LRU cache from
                 * the host. Only enforce the 64 MiB safety budget mid-loop. */
                while (!g_queue_is_empty(r->cache_order) &&
                       (r->cache_bytes + tile_len > UV_MAX_CACHE_BYTES ||
                        g_queue_get_length(r->cache_order) >= 65536)) {
                    gpointer oldest_hash = g_queue_pop_head(r->cache_order);
                    UvCachedTile *old_tile = g_hash_table_lookup(r->cache, oldest_hash);
                    if (old_tile) {
                        size_t old_len = (size_t)old_tile->width * (size_t)old_tile->height * 2;
                        r->cache_bytes = (r->cache_bytes >= old_len) ? (r->cache_bytes - old_len) : 0;
                        g_hash_table_remove(r->cache, oldest_hash);
                    }
                }

                uint8_t *tile_pixels = extract_temp_rect(r, &rect, &tile_len);
                if (!tile_pixels) {
                    continue;
                }
                UvCachedTile *tile = g_new0(UvCachedTile, 1);
                tile->width = (int)rect.width;
                tile->height = (int)rect.height;
                tile->pixels = tile_pixels;

                g_hash_table_insert(r->cache, GINT_TO_POINTER(hash), tile);
                g_queue_push_tail(r->cache_order, GINT_TO_POINTER(hash));
                r->cache_bytes += tile_len;
            }
        }
    }

    /* Evict oldest cache entries if limit exceeded */
    while (!g_queue_is_empty(r->cache_order) &&
           (g_queue_get_length(r->cache_order) > UV_MAX_CACHE_ENTRIES ||
            r->cache_bytes > UV_MAX_CACHE_BYTES)) {
        gpointer oldest_hash = g_queue_pop_head(r->cache_order);
        UvCachedTile *tile = g_hash_table_lookup(r->cache, oldest_hash);
        if (tile) {
            size_t old_len = (size_t)tile->width * (size_t)tile->height * 2;
            r->cache_bytes = (r->cache_bytes >= old_len) ? (r->cache_bytes - old_len) : 0;
            g_hash_table_remove(r->cache, oldest_hash);
        }
    }

    r->last_frame_number = frame_num;
    cairo_surface_mark_dirty(r->cairo_surface);

    g_mutex_unlock(&r->mutex);
    return true;
}

bool uv_screen_set_tile_size(UvScreenRenderer *r, const GArray *parts)
{
    if (!r || !parts || parts->len < 2) return false;
    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
    if (p1->len < 1 || p1->data[0] == 0) return false;

    g_mutex_lock(&r->mutex);
    r->tile_size = (int)p1->data[0];
    g_mutex_unlock(&r->mutex);
    return true;
}
