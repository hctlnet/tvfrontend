/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Pictures from outside (logos, EPG images, slides): checked, decoded and made
 * ready for LVGL. Thread-safe (stb, without LVGL), for the fetch threads of the
 * user interface.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* The largest image that is decoded, by what its header says: 8192 on a side and 8 Mi pixels (a
 * 4K frame, 32 MiB as ARGB8888). The functions below treat a larger one as not readable. */
#define IMG_MAX_SIDE 8192
#define IMG_MAX_PIXELS ((uint64_t) 8 << 20)

/* Makes a PNG ready for LVGL's decoder, which has no limits of its own: decodes it once to see
 * whether that works, cuts away a uniformly coloured or transparent border (like sharp trim), scales
 * it down like img_decode() and leaves out everything but the picture. *data (malloc) may be
 * replaced. 1 = ok, 0 = not a PNG (*data unchanged) or not readable: do not give it to LVGL. */
int img_clean_png(uint8_t **data, size_t *len, int max_w, int max_h);

/* JPEG (progressive too) -> pixels for LVGL (ARGB8888, byte order B,G,R,A) in
 * *out (malloc), scaled down by an integer factor to at most max_w x max_h.
 * 1 = ok, 0 = not a JPEG or not readable. */
int img_decode_jpeg(const uint8_t *in, size_t len, int max_w, int max_h, uint8_t **out, int *w, int *h);

/* The same for a JPEG or a PNG (with its transparency). 0 = neither, or not readable. */
int img_decode(const uint8_t *in, size_t len, int max_w, int max_h, uint8_t **out, int *w, int *h);
