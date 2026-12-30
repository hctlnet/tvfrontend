/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "imgtrim.h"
#include "platform.h"

#include <stdlib.h>
#include <string.h>

/* How large the packed part of a picture may become while it is being decoded (set by load()). It
 * can unpack to a thousand times the size of the file, whatever the header says about the picture. */
PER_THREAD(size_t, t_unpack_max, 0);

static void *unpack_realloc(void *p, size_t n) { return n <= MINE(t_unpack_max) ? realloc(p, n) : NULL; }

/* stb as a static copy: gcc reports unused functions only at the end of the file */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG /* EPG images: progressive too (LVGL's TJPGD only baseline) */
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_MALLOC(n) malloc(n)
#define STBI_REALLOC(p, n) unpack_realloc(p, n)
#define STBI_FREE(p) free(p)
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"
#pragma GCC diagnostic pop

#define TRIM_TOL 10 /* deviation per channel that still counts as border (sharp: 10) */

static const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

/* The size the header of a PNG or JPEG says, read without decoding. 0 = neither, or no header
 * that can be read. A file of a few kilobytes can say an image of gigabytes, and slides come from
 * the broadcast, logos and EPG images from the net. */
static int img_dims(const uint8_t *in, size_t len, uint32_t *w, uint32_t *h) {
    int png = len >= 24 && !memcmp(in, png_sig, 8);
    if (png && !memcmp(in + 12, "IHDR", 4)) {
        /* the first chunk: its length, "IHDR", width, height */
        *w = (uint32_t) in[16] << 24 | (uint32_t) in[17] << 16 | (uint32_t) in[18] << 8 | in[19];
        *h = (uint32_t) in[20] << 24 | (uint32_t) in[21] << 16 | (uint32_t) in[22] << 8 | in[23];
        return 1;
    }
    /* a JPEG, or a PNG that begins with another chunk (stb reads Apple's variant): as stb sees it */
    if ((png || (len >= 4 && in[0] == 0xFF && in[1] == 0xD8 && in[2] == 0xFF)) && len <= INT32_MAX) {
        int x = 0, y = 0, n = 0;
        if (!stbi_info_from_memory(in, (int) len, &x, &y, &n) || x < 0 || y < 0) return 0;
        *w = (uint32_t) x;
        *h = (uint32_t) y;
        return 1;
    }
    return 0;
}

static int fits(uint32_t w, uint32_t h) {
    return w > 0 && h > 0 && w <= IMG_MAX_SIDE && h <= IMG_MAX_SIDE && (uint64_t) w * h <= IMG_MAX_PIXELS;
}

/* The pixels (R, G, B, A) of a PNG or JPEG of a size that is decoded, to be freed with
 * stbi_image_free(); NULL = not one, too large or not readable. The only place that decodes. */
static uint8_t *load(const uint8_t *in, size_t len, int *w, int *h) {
    uint32_t iw = 0, ih = 0;
    int n = 0;
    if (!img_dims(in, len, &iw, &ih) || !fits(iw, ih)) return NULL;
    /* at most 8 bytes per pixel and one more per row; an interlaced picture has more rows, and stb
     * doubles its buffer when it is too small */
    MINE(t_unpack_max) = 2 * ((size_t) iw * ih * 8 + (size_t) ih * 16) + (64 << 10);
    return stbi_load_from_memory(in, (int) len, w, h, &n, 4);
}

static size_t be32(const uint8_t *p) {
    return (size_t) p[0] << 24 | (size_t) p[1] << 16 | (size_t) p[2] << 8 | p[3];
}

/* Only keeps the chunks that make up the picture and returns the new size. LVGL's decoder unpacks
 * texts and colour profiles although nobody asks for them, and these can hold any amount of data as
 * well. 0 = the file is not suitable for that decoder:
 * - 16 bits per channel: it writes them into a buffer made for 8 (LVGL 9.5.0), beyond its end
 * - another first chunk, as in Apple's variant
 * - a wrong checksum, which stb does not look at */
static size_t strip_png(uint8_t *d, size_t len) {
    enum { FIRST, END = 4, OTHER };
    static const char keep[OTHER][5] = {"IHDR", "PLTE", "tRNS", "IDAT", "IEND"};
    if (memcmp(d + 12, keep[FIRST], 4) || d[24] > 8) return 0;
    for (size_t in = 8, out = 8, n; len - in >= 12; in += n) {
        n = be32(d + in);
        if (n > len - in - 12) break;
        uint8_t *type = d + in + 4;
        int i = 0;
        while (i < OTHER && memcmp(type, keep[i], 4)) i++;
        if (i < OTHER && stbiw__crc32(type, (int) n + 4) != be32(type + 4 + n)) break;
        n += 12;
        if (i == OTHER) continue;
        memmove(d + out, d + in, n);
        out += n;
        if (i == END) return out;
    }
    return 0;
}

/* w x h pixels, row by row `stride` pixels apart, scaled down by an integer factor until they fit
 * into max_w x max_h: *w x *h pixels, to be freed by the caller. NULL = out of memory. */
static uint8_t *shrink(const uint8_t *px, int stride, int *w, int *h, int max_w, int max_h) {
    int f = 1;
    while (*w / f > max_w || *h / f > max_h) f++;
    int ow = *w / f, oh = *h / f;
    uint8_t *o = ow > 0 && oh > 0 ? malloc((size_t) ow * (size_t) oh * 4) : NULL;
    if (!o) return NULL;
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            /* the average over f x f; transparent pixels do not count for the colour */
            uint64_t c[3] = {0}, a = 0;
            for (int dy = 0; dy < f; dy++) {
                const uint8_t *p = px + ((size_t) (y * f + dy) * (size_t) stride + (size_t) x * f) * 4;
                for (int dx = 0; dx < f; dx++, p += 4) {
                    for (int i = 0; i < 3; i++) c[i] += (uint64_t) p[i] * p[3];
                    a += p[3];
                }
            }
            uint8_t *q = o + ((size_t) y * (size_t) ow + (size_t) x) * 4;
            for (int i = 0; i < 3; i++) q[i] = (uint8_t) (a ? c[i] / a : 0);
            q[3] = (uint8_t) (a / (uint64_t) (f * f));
        }
    *w = ow;
    *h = oh;
    return o;
}

int img_clean_png(uint8_t **data, size_t *len, int max_w, int max_h) {
    const uint8_t *in = *data;
    if (!in || *len < 33 || *len > 16u << 20 || memcmp(in, png_sig, 8) != 0) return 0;
    int w = 0, h = 0;
    uint8_t *px = load(in, *len, &w, &h);
    if (!px) return 0;
    /* reference: top left pixel; if it is transparent, only alpha counts */
    const uint8_t bg[4] = {px[0], px[1], px[2], px[3]};
    int clear = bg[3] <= TRIM_TOL;
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t) y * (size_t) w * 4;
        for (int x = 0; x < w; x++) {
            const uint8_t *q = row + (size_t) x * 4;
            int edge = clear ? q[3] <= TRIM_TOL
                             : abs(q[0] - bg[0]) <= TRIM_TOL && abs(q[1] - bg[1]) <= TRIM_TOL &&
                                   abs(q[2] - bg[2]) <= TRIM_TOL && abs(q[3] - bg[3]) <= TRIM_TOL;
            if (edge) continue;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    }
    if (x1 < x0 || y1 < y0) x0 = y0 = 0, x1 = w - 1, y1 = h - 1; /* nothing but border */
    int cw = x1 - x0 + 1, ch = y1 - y0 + 1, n = 0;
    size_t left = cw == w && ch == h && w <= max_w && h <= max_h ? strip_png(*data, *len) : 0;
    if (!left) { /* written anew */
        const uint8_t *start = px + ((size_t) y0 * (size_t) w + (size_t) x0) * 4;
        uint8_t *small = cw > max_w || ch > max_h ? shrink(start, w, &cw, &ch, max_w, max_h) : NULL;
        unsigned char *png = small ? stbi_write_png_to_mem(small, cw * 4, cw, ch, 4, &n)
                                   : stbi_write_png_to_mem(start, w * 4, cw, ch, 4, &n);
        free(small);
        if (png && n > 0) {
            free(*data);
            *data = png; /* STBIW_MALLOC = malloc */
            left = (size_t) n;
        } else {
            free(png);
        }
    }
    stbi_image_free(px);
    if (left) *len = left;
    return left > 0;
}

int img_decode_jpeg(const uint8_t *in, size_t len, int max_w, int max_h, uint8_t **out, int *w, int *h) {
    *out = NULL;
    *w = *h = 0;
    if (!in || len < 4 || in[0] != 0xFF || in[1] != 0xD8 || in[2] != 0xFF) return 0;
    return img_decode(in, len, max_w, max_h, out, w, h);
}

int img_decode(const uint8_t *in, size_t len, int max_w, int max_h, uint8_t **out, int *w, int *h) {
    *out = NULL;
    *w = *h = 0;
    if (!in || len < 8 || len > 16u << 20) return 0;
    int iw = 0, ih = 0;
    uint8_t *px = load(in, len, &iw, &ih);
    if (!px) return 0;
    uint8_t *o = shrink(px, iw, &iw, &ih, max_w, max_h);
    stbi_image_free(px);
    if (!o) return 0;
    for (size_t i = 0; i < (size_t) iw * (size_t) ih; i++) { /* LVGL ARGB8888 in memory: B, G, R, A */
        uint8_t r = o[i * 4];
        o[i * 4] = o[i * 4 + 2];
        o[i * 4 + 2] = r;
    }
    *out = o;
    *w = iw;
    *h = ih;
    return 1;
}
