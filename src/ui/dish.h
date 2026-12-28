/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The dish that a positioner on the network turns: where it points and, while
 * it turns, where to. The positioner is the ESP32 DualAxisPositioner; its
 * address is a setting (tvheadend drives it, but does not tell where the dish
 * stands). TVF only reads: GET /api/status and /api/satellites.
 *
 * Two pictures of it: the sky with all satellites (drawn into a box of the
 * server page), and a small one while something waits for the dish: over the
 * live picture (layout "dish") or over the server page and the spectrum
 * (layout "dish_page"). Values of both: title, sub; the box with the id "sky".
 * Main thread only.
 */
#pragma once

#include "skin.h"

typedef struct {
    int known;    /* the positioner answers */
    int failed;   /* it did not at the last request */
    int turning;
    double lon;   /* where the dish points to, degrees east (west is negative) */
    char at[40];  /* the satellite there, "" = none within half a degree */
    int going;    /* the target is known */
    double to_lon;
    char to[40];
    int left_s;   /* seconds left at the speed measured, -1 = not known yet */
} dish_state;

/* addr: "host" or "host:port", "" = there is no positioner */
void dish_init(const char *addr);
int dish_configured(void);
const dish_state *dish_get(void);

/* who wants to know (one bit each): the positioner is asked while anybody does */
enum { DISH_PAGE = 1, DISH_LIVE = 2, DISH_SCAN = 4 };
void dish_watch(int who, int on);

/* the small picture for DISH_LIVE or DISH_SCAN: shown while this is on and the dish turns */
void dish_overlay(int who, int on);

/* "19.2°E" */
void dish_lon_text(double lon, char *out, size_t n);

/* draw the sky into this object of the server page from now on (fetch it again in the built callback) */
void dish_draw_in(skin_view *v, lv_obj_t *obj);
/* called whenever something of dish_get() changed */
void dish_on_change(void (*cb)(void));
