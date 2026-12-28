/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Which tuner of tvheadend receives which network, as its configuration has
 * it: read from the tree of the hardware, and changed there. A place is
 * whatever keeps a list of networks: a tuner for cable or terrestrial
 * reception, a port of a simple satellite configuration, a position of an
 * advanced one (with a switch, an LNB and maybe a rotor of its own). Needs the
 * admin right. Main thread only.
 */
#pragma once

#include "cJSON.h"

typedef struct {
    char node[40];     /* the object with the list of networks, */
    char param[24];    /* and the name of the list there */
    char satconf[40];  /* of a position: the satellite configuration it belongs to, else "" */
    char kind[16];     /* what it receives: "dvbs", "dvbt" ..., the end of the class of a network */
    char name[96];     /* of the position or port, "" for a tuner */
    char tuner[96];
    int enabled;
    cJSON *nets;       /* the ids of its networks */
    int rotor;         /* a rotor turns the dish for it */
    int slot;          /* the stored place the rotor goes to, -1 = none, or not known yet */
    double lon;        /* and its longitude, NAN = none */
    cJSON *params;     /* of a position: what the server told about it */
} tvhconf_place;

/* err: NULL = done, else as in tvhapi.h, or a text */
typedef void (*tvhconf_cb)(void *user, const char *err);

/* reads the tree (again); cb once everything is there. A load that begins later takes the place of this one: its cb is
 * not called then */
void tvhconf_load(tvhconf_cb cb, void *user);
int tvhconf_loaded(void);
void tvhconf_forget(void);

int tvhconf_count(void);
const tvhconf_place *tvhconf_get(int i);
int tvhconf_has(const tvhconf_place *p, const char *net);
/* does the place fit a network of this class ("dvb_network_dvbs")? */
int tvhconf_fits(const tvhconf_place *p, const char *net_class);

/* the network at this place, or not there any more */
void tvhconf_assign(int i, const char *net, int on, tvhconf_cb cb, void *user);

/* A further position for a dish with a rotor, like an existing one: switch, LNB and rotor with their settings; only the
 * name, the stored place, the longitude and the network are other ones. A position that was given up before is used
 * again. */
void tvhconf_copy(int like, const char *name, const char *net, int slot, double lon, tvhconf_cb cb, void *user);
/* gives a position up: it is switched off, without networks and a name of its own, and tvhconf_copy uses it again */
void tvhconf_free(int i, tvhconf_cb cb, void *user);
