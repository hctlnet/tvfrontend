/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The pages of "Reception and scan" (server.h) that set something up:
 *
 *   network     a new network of tvheadend, or the settings of one; deleting it
 *   tuners      which tuner, port or position receives a network
 *   places      the stored places of the positioner (dish.h): turn the dish
 *               there, adjust and store them, delete them
 *   satellite   a new one in one go: the dish is turned to a longitude and
 *               adjusted, then the place is stored, a network made, and a
 *               position of a tuner set up like an existing one
 *
 * server.c shows them as one of its views: it asks for the rows and the texts
 * and hands the keys over. What deletes something asks twice; the first answer
 * of the second question is to leave it. Main thread only.
 */
#pragma once

#include "skin.h"

#include <stddef.h>

/* v: the view of the page, it has the keyboard; keyboard: the layout of the TV's own one, may be NULL */
void setup_init(skin_view *v, void (*keyboard)(char *out, size_t n));

/* open one of the pages (server_setup() is called for it) */
void setup_new_network(void);
void setup_network(const char *uuid);
void setup_places(void);

/* ---- for server.c ---- */

typedef struct {
    char path[256], count[48], d[3][320], msg[256];
    const char *head[5];
    const char *ok, *red, *green, *yellow, *blue;
    int dish; /* the picture of the dish in place of the rows */
} setup_frame;

void setup_fill(void);                                 /* the rows, with server_row() */
void setup_texts(const char *row, setup_frame *f);     /* row: the id of the selected one, "" = none */
int setup_key(int key, const char *row);               /* app_key; 1 = consumed */
int setup_pointer(int ev, int x, int y);               /* 1 = consumed: the keyboard is open */
void setup_dish_changed(void);
int setup_turning(void);                               /* the dish is being adjusted: the picture has to stay readable */
void setup_pause(int on);
void setup_closed(void);                               /* another view, or the page is closed */
