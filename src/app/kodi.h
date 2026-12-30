/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Kodi JSON-RPC in TVF (for Kore and Home Assistant): HTTP (POST/GET
 * /jsonrpc, GET /image/... = logos and event images from the tvh image cache)
 * and TCP (JSON-RPC and the notifications Player.OnPlay/OnStop/OnPause/
 * OnResume). Kore sees TVF as a Kodi with channel list, EPG, recordings and
 * timers (from tvsrc/tvrec) and controls zapping, recordings, pause/seeking
 * and the keys; Home Assistant switches channels e.g. with Player.Open
 * {"item":{"channelid":<channel number>}}.
 *
 * A network thread accepts requests and writes replies; evaluation happens
 * in the main thread (kodi_poll).
 */
#pragma once

#include "cJSON.h"

#include <stddef.h>

/* a sound track or a subtitle, as the yellow selection lists them */
typedef struct {
    char name[96];
    char lang[4], codec[8]; /* "" = unknown; subtitles have no codec */
    int channels;           /* 0 = unknown */
    int http;               /* only over HTTP: with it no timeshift, teletext, subtitles and HbbTV */
} kodi_track;

/* the HbbTV app that is on the screen */
typedef struct {
    char url[1024]; /* of its page, without query and fragment */
    char title[96]; /* "" = unknown */
    /* what a key does if it comes now, one bit per kodi_key_group: goes to the page, or TVF acts on it */
    unsigned page, tvf;
    unsigned colors; /* the colour keys that the page takes from app_key */
    char label[4][128]; /* what the page writes next to them, "" = unknown */
} kodi_hbbtv;

/* the teletext that is on the screen */
typedef struct {
    char page[4];
    struct {
        char page[4];    /* where the key leads, "" = the broadcaster has set no page: TVF's own meaning */
        char label[128]; /* "" = unknown */
    } key[4];            /* red, green, yellow, blue */
} kodi_teletext;
/* do the settings that are stored need a restart of TVF: no, at its next start, it starts again now */
enum kodi_restart { KODI_RESTART_NO, KODI_RESTART_DUE, KODI_RESTART_NOW };

enum kodi_key_group {
    KODI_RED,
    KODI_GREEN,
    KODI_YELLOW,
    KODI_BLUE,
    KODI_NAVIGATION, /* the arrows, OK and Back */
    KODI_NUMERIC,
    KODI_INFO,
    KODI_VCR, /* the player keys */
    KODI_KEY_GROUPS
};

/* KODI_VOLUME_STEP: one step, value > 0 up; KODI_MUTE: value 1 on, 0 off */
enum kodi_volume { KODI_VOLUME, KODI_VOLUME_STEP, KODI_MUTE };

typedef struct {
    int (*channel)(void);     /* current channel, 0 = none */
    int (*live_paused)(void); /* live paused (timeshift) */
    void (*tune)(int num);
    void (*step)(int dir); /* channel +1 / -1 */
    void (*stop)(void);    /* end playback (recording: back to live) */
    void (*key)(int app_key); /* key as if from the remote control */
    void (*request)(void);    /* a request from Kore arrived (including the polling every few s) */
    void (*front)(void);      /* zapping/recording from Kore: bring TVF to the foreground */
    /* sound tracks (subs 0) or subtitles (subs 1) to choose from; *current = the chosen one, -1 = none */
    int (*tracks)(int subs, kodi_track *out, int max, int *current);
    int (*choose)(int subs, int i); /* one of them, subtitles: -1 = off. 0 = there is no such */
    int (*hbbtv)(kodi_hbbtv *out);  /* 0 = no app is on the screen */
    void (*app_key)(int key);       /* a colour key for the page of the app, never for TVF */
    int (*teletext)(kodi_teletext *out); /* 0 = it is not open */
    void (*teletext_key)(void);    /* open teletext, or close it */
    cJSON *(*settings)(const char *lang); /* the choices of the settings page (settings_get) */
    /* store some; restart: TVF may start again for them. Returns a kodi_restart, or -1 with the reason in err */
    int (*set)(const cJSON *values, int restart, char *err, size_t n);
    /* the volume of the device, 0 to 100, -1 = it does not tell one, and then set_volume is not called. Both NULL: the same */
    int (*volume)(int *muted);
    void (*set_volume)(int what, int value); /* a kodi_volume */
} kodi_actions;

typedef struct {
    char name[64];          /* name in Kore */
    int http_port, tcp_port; /* 0 = off */
    /* login like Kodi (HTTP Basic), "" = none. TCP (no login with Kodi)
     * only from addresses that have logged in via HTTP (remembered in prefs
     * "kore.trusted", expires with new credentials) */
    char kore_user[64], kore_pass[64];
    /* image proxy: only this tvh's image cache, with its credentials */
    char tvh_host[64];
    int tvh_http_port;
    char user[64], pass[64];
} kodi_cfg;

/* wake: wakes the main thread (then kodi_poll). 0 = running */
int kodi_start(const kodi_cfg *c, const kodi_actions *a, void (*wake)(void));

/* answer requests, report playback changes (main loop) */
void kodi_poll(void);

/* ends the connections and gives the ports back, for a new start in the same process */
void kodi_quit(void);
