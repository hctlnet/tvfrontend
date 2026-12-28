/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The dish that a positioner on the network turns: where it points and, while
 * it turns, where to. The positioner is the ESP32 DualAxisPositioner; its
 * address is a setting (tvheadend drives it, but does not tell where the dish
 * stands). TVF reads GET /api/status and /api/satellites; with the commands
 * below it also turns the dish and changes the stored places, which the pages
 * of setup.c do after a question.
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
    int x, y;     /* the counts of the two axes (more: east, north) */
    int uncertain; /* the counts may not match the dish: it has to be realigned */
} dish_state;

/* addr: "host" or "host:port", "" = there is no positioner */
void dish_init(const char *addr);
int dish_configured(void);
const dish_state *dish_get(void);

/* who wants to know (one bit each): the positioner is asked while anybody does */
enum { DISH_PAGE = 1, DISH_LIVE = 2, DISH_SCAN = 4, DISH_ADJUST = 8 };
void dish_watch(int who, int on);

/* the small picture for DISH_LIVE or DISH_SCAN: shown while this is on and the dish turns */
void dish_overlay(int who, int on);

/* "19.2°E" */
void dish_lon_text(double lon, char *out, size_t n);

/* draw the sky into this object of the server page from now on (fetch it again in the built callback) */
void dish_draw_in(skin_view *v, lv_obj_t *obj);
/* called whenever something of dish_get() changed */
void dish_on_change(void (*cb)(void));

/* ---- the stored places ---- */

#define DISH_SLOTS 256
#define DISH_NAME_MAX 15 /* bytes of a name the positioner keeps */

typedef struct {
    int slot;
    char name[40];
    double lon; /* NAN = none */
    int x, y;
    int hv, lr; /* the angles of the polariser, -1 = not told */
} dish_place;

/* as last asked for, by their number; *list may change with every answer */
int dish_places(const dish_place **list);
int dish_places_read(void); /* they are those of the positioner now: a number that is not there is free */
void dish_reload(void); /* asks for them again, once a page looks at the dish */
const dish_place *dish_place_of(int slot);

/* ---- commands ----
 * err: NULL = done, else why not (a text for the screen) */
typedef void (*dish_cb)(void *user, const char *err);
void dish_goto_slot(int slot, dish_cb cb, void *user);
void dish_goto_lon(double lon, dish_cb cb, void *user);
void dish_stop(dish_cb cb, void *user);
/* where the last dish_goto_... led: 0 = it still turns, 1 = it is there, -1 = it stopped somewhere else */
int dish_arrived(void);

/* By hand, in steps: more east and more north (-1, 0, 1 each) of so many counts. Steps that come faster than the dish
 * turns add up. */
void dish_step(int east, int north, dish_cb cb, void *user);
int dish_step_size(void);
void dish_step_next(void); /* another size */

/* Stores a place: a new one, or over the one there is. lon NAN: it keeps the longitude it has. at: where (its counts and
 * angles are taken), NULL = where the dish stands now */
void dish_store(int slot, const char *name, double lon, const dish_place *at, dish_cb cb, void *user);
void dish_delete(int slot, dish_cb cb, void *user);
