/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Settings page (red long in live TV): the basic settings of TVF, stored in
 * the preferences file. The keys start in the list of the sections; Right or OK
 * goes into one, Back returns. Choice items cycle with OK/Left/Right, text items
 * open an on-screen keyboard, numbers a pad (digits also from the remote).
 * "Save" writes the changed values and asks the app to restart (most settings
 * apply at start).
 * Main thread only.
 */
#pragma once

#include "cJSON.h"

#include <stddef.h>

typedef struct {
    /* saved: restart TVF so the settings apply */
    void (*restart)(void);
    /* value in effect for a prefs key (stored or default), "" = off/unset */
    void (*current)(const char *key, char *out, size_t n);
    /* search the network for tvh servers: the result comes with
     * settings_servers; NULL = no search row */
    void (*find)(void);
    /* the guide in view (or gone again) while its size or its time span is
     * chosen; grid: the time grid, else now and next. NULL = not there */
    void (*guide)(int on, int grid);
    /* language of the TV's own keyboard, "" = not known; NULL = not there */
    void (*keyboard)(char *out, size_t n);
    /* open the page for reception and scan (server.h), over this one; NULL = not there */
    void (*reception)(void);
} settings_actions;

/* a tvh server found in the network */
typedef struct {
    char label[128]; /* "Tvheadend - server.local (192.0.2.10)" */
    char host[64];   /* address for tvh.host */
    int http_port, htsp_port;
} settings_server;

/* the looks stored (skins, size of the lists, time span of the guide) take effect: at the start, and when the page
 * closes, which shows a choice at once */
void settings_looks_apply(void);
void settings_init(const settings_actions *a);

void settings_open(void);
/* open at the row of the prefs key (NULL: the first row, "tvh.find": the
 * server search) with a note above the list (NULL = none) */
void settings_open_at(const char *key, const char *note);
/* result of the search (act.find): the first server goes into address and
 * ports, left/right in the search row picks another one. Also before
 * opening (servers found at start) */
void settings_servers(const settings_server *s, int n);
void settings_close(void);
int settings_visible(void);
/* the page that act.reception opened is closed: this one is in view again */
void settings_return(void);
int settings_looking(void); /* the guide is in view for a choice (act.guide): it stays open */

/* ---- the choices of the page for a remote (kodi.h) ----
 * Without what has to be typed: addresses, ports and logins, with which TVF could lose its server or the remote.
 * settings_get: {language, restart, sections: [{name, settings: [{key, name, value, live, options: [{value, name}]}]}]},
 * the names in the language lang (NULL or unknown: that of TVF).
 * settings_set: stores values ({key: value}), all or none of them: 0 = stored, -1 = not, err says why. Those that are
 * live take effect at once. settings_restart_due: another one that was stored waits for the next start of TVF */
cJSON *settings_get(const char *lang);
int settings_set(const cJSON *values, char *err, size_t n);
int settings_restart_due(void);

/* keys (app_key from keys.h); open: consumes everything, also repeats of
 * the arrow keys */
int settings_key(int key);
/* what is typed on a real keyboard (osk_typed), NULL = nothing; 1 = a text is being entered here */
int settings_type(const char *s);
int settings_pointer(int ev, int x, int y);
void settings_wheel(int dir);
