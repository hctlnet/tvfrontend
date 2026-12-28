/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Reception and scan (full screen, opened from the settings): what one would
 * otherwise open tvheadend's web interface for. On the left the areas, only
 * those this server can do:
 *
 *   Tuners          what they receive, how well, and who uses them; one of them
 *                   large with its C/N and level over the last minutes
 *   Networks        network -> transponders -> services, scans of each, and a
 *                   satellite finder: a tuner held on a transponder
 *   Blind scan      a satellite network -> spectrum.c (our tvheadend fork, Neumo)
 *   LNB alignment   two reference carriers of a satellite (our tvheadend fork)
 *   Dish            where the dish points to (dish.c)
 *
 * Everything is asked over tvheadend's JSON API (tvhapi.h) and needs its admin
 * right. What takes a tuner or turns the dish asks first and tells who
 * receives at the moment. Main thread only.
 */
#pragma once

#include "choice.h"

#include <stddef.h>

typedef struct {
    void (*play)(const char *service_id, const char *name);        /* leaves the page and plays the service */
    void (*add_channel)(const char *service_id, const char *name); /* makes a channel of it */
    void (*closed)(void);                                          /* the page is gone; NULL = nobody asks */
    int (*live_on)(void);                                          /* the live picture of this TV takes a tuner; NULL = no */
    void (*live_hold)(int hold);                                   /* stop it (1), or let it go on (0) */
} server_actions;

void server_init(const server_actions *a);
void server_open(void);
void server_close(void);
/* TVF is in the background: nothing is asked for, and a tuner held for the signal or the live view is let go */
void server_pause(int on);
int server_visible(void);
/* a measurement is on the screen (live view, turning dish): no screen protection meanwhile */
int server_measuring(void);

/* app_key; 1 = consumed (open: all keys) */
int server_key(int key);
int server_pointer(int ev, int x, int y);
void server_wheel(int dir);
/* a line at the top until the next key (also what came of play/add_channel) */
void server_note(const char *text);

/* ---- for spectrum.c ---- */

/* the page itself makes room for the spectrum (0), or is there again */
void server_front(int on);

/* a question before something takes a tuner or turns the dish: title, a text ("" = none) with who receives at the
 * moment (asked for first), and the answers to choose from; "Cancel" is added. The first `takes` of them take a tuner:
 * for these TVF gives up its own live picture until the page is closed. cb gets the index of the answer, it is not
 * called for Cancel */
void server_ask(const char *title, const char *text, const char *const *answers, int n, int takes, choice_cb cb,
                void *user);
/* the satellite finder: a tuner on this transponder, C/N and level large and over time */
void server_show_signal(const char *mux_uuid, const char *mux_name);
/* the services of a transponder */
void server_show_services(const char *mux_uuid, const char *name);
/* "14.5 dB" of 0.01 dB */
void server_db_text(int centi_db, char *out, size_t n);
