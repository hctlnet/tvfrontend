/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * HbbTV in a renderer of its own (tvf-web, webr.c). The apps start and end with the selected
 * service and its AIT (TS 102 796 6.2.2): the autostart app loads as soon as the picture of the
 * channel is there, with the OIPF replacement as a user script. It becomes visible when it calls
 * show(), its image lies between the live picture and the UI. Keys go to the page according to the
 * app's keyset, the rest to TVF. With the key layout "Standard" all but Red stay with TVF until the
 * viewer has pressed Red. The replacement's messages (keyset, video window, end, ...) arrive via
 * window.webkit.messageHandlers.tvf.
 *
 * Egress (geo/VPN) goes through an HTTP proxy for all of the page's requests,
 * no gateway session. Main thread only.
 */
#pragma once

#include <stddef.h>

#include "cJSON.h"

typedef struct {
    /* 0 = no channel is selected that could have apps (recording, background, ...), 1 = its app only
     * starts with Red, 2 = it starts by itself */
    int (*service)(void);
    int (*shifted)(void); /* 1 = the channel plays with a delay (timeshift) */
    int (*covered)(void); /* 1 = a view of TVF is over the app and has the keys */
    void (*video)(int x, int y, int w, int h); /* live picture into this window (1920x1080), w = 0: full screen */
    void (*closed)(void);                      /* HbbTV closed */
    int (*dvb_ids)(int *onid, int *tsid, int *sid); /* DVB IDs of the live stream, 1 = known */
    /* TV picture behind the app on/off: the page stops it (video/broadcast
     * stop(), setChannel(null), start of a broadcast-independent app via http)
     * or brings it back (bindToCurrentChannel(), setChannel(channel)); returned = it
     * no longer controls the picture (release(), a new page), which then comes back
     * unless the page plays a video first; on close it is on again (closed) */
    void (*broadcast)(int on, int returned);
    int (*broadcast_shown)(void); /* 1 = the TV picture is on the screen */
    void (*step)(int dir);        /* nextChannel()/prevChannel(): change the channel */
    int (*radio)(void);           /* 1 = the channel is a radio channel */
    /* Known events of the channel from now on (video/broadcast programmes, the metadata
     * search): JSON array (malloc) or NULL; fields name, text, long, start, duration, age */
    char *(*programmes)(void);
    /* country the TV is set to (ISO 3166-1 alpha-3), "" = not known */
    void (*country)(char *out, size_t n);
    /* Components of the live stream for video/broadcast getComponents()
     * (OIPF AVComponent): JSON array (malloc) or NULL; fields kind (0 video,
     * 1 audio, 2 subtitles), index, tag (component_tag), enc, lang, ad, hi, ch,
     * sub (subtitle ID for component), active */
    char *(*components)(void);
    /* selectComponent/unselectComponent of the page: audio (index) or
     * subtitles (sub) on/off */
    void (*component)(int kind, int index, const char *sub, int on);
    void (*volume)(int percent); /* sound of the TV picture: 0 (silent) to 100 (as it is) */
    int (*inches)(void);         /* size of the panel (diagonal), 0 = not known */
} hbbweb_actions;

/* Who plays the videos of the pages: WebKit with TVF as its decoder (webmedia.c, protected
 * ones with the TV's Widevine, webdrm.c) or the TV's own player (media.js -> hbbmedia.c,
 * protected ones with PlayReady, hbbdrm.c). Automatic is WebKit, but only if it can play the
 * protected ones too: the bundle needs "media" and "eme", the TV a Widevine library that fits */
typedef enum { HBBWEB_PLAYER_AUTO, HBBWEB_PLAYER_BROWSER, HBBWEB_PLAYER_TV } hbbweb_player;

typedef struct {
    char bundle[256];     /* tvf-web bundle (directory with run.sh) */
    char data_dir[256];   /* cookies, cache, font cache (persistent) */
    char proxy[160];      /* egress for all of the page's requests, "" = direct */
    char polyfill[600];   /* res/hbbtv/polyfill.js: OIPF replacement */
    char dash[256];       /* dash.js for A/V objects when the relay is not running */
    char user_agent[256]; /* with "HbbTV/1.x" (broadcasters' device detection) */
    char media_js[600];   /* res/hbbtv/media.js: the page's <video> -> TVF (hbbmedia.c) */
    char drm_js[600];     /* res/hbbtv/drm.js: OIPF DRM agent -> LG's PlayReady (hbbdrm.c) */
    char ttml_js[600];    /* res/hbbtv/ttml.js: subtitle documents (EBU-TT-D) */
    char labels_js[600];  /* res/hbbtv/labels.js: what there is to see of the page, the texts of its colour keys */
    char media_sock[64];  /* media server for WebKit's player (webmedia.c); "" = it does not run */
    hbbweb_player player;
    int uhd;              /* UHD panel (HEVC up to 2160p): the capabilities name the HEVC
                           * profiles - some apps only offer UHD then */
} hbbweb_cfg;

void hbbweb_init(const hbbweb_cfg *cfg, const hbbweb_actions *a, void (*wake)(void));

/* Another channel or service is selected. rewrites = JSON array [[regex, replacement], ...] (entry
 * per app, hbbtv.c) or NULL. The running app goes on if it is one of the new service, too */
void hbbweb_service(int channel, const char *name, const char *rewrites);

/* Key layout "HbbTV first": the app has its keys as soon as it is visible, not only after Red or while it shows
 * something that needs the arrows and OK, such as a question about cookies */
void hbbweb_set_keys_first(int on);

/* Red, unless hbbweb_key has already passed it on: to the running app, or start one.
 * 0 = there is no HbbTV on this channel */
int hbbweb_open(void);

/* Start the digital teletext of the channel (TS 102 796 5.3.4), or end it. 0 = there is none */
int hbbweb_open_teletext(void);

/* WebKit's last video has ended: the TV picture gets its window in the page again */
void hbbweb_video_back(void);

/* For tests: the apps of a channel without tuning it. json: {"name": of the channel,
 * "ids": [onid, tsid, sid], "apps": its AIT as in sidedata.h local:ttx/hbbtv}. Everything else
 * about the channel (picture, components, programmes) stays that of the tuned one. 0 = not started */
int hbbweb_open_given(int channel, const char *json, const char *rewrites);

/* does the visible app take this key (app_key, according to the keyset)? */
int hbbweb_takes(int key);

/* does Red get to the visible app if it is pressed now? Also through hbbweb_open() */
int hbbweb_takes_red(void);

/* A colour key meant for the visible app alone, never for TVF: with the layout "Standard" also before Red has
 * given it the keys. It is then open as after Red. takes: would the app get it now? 0 = it does not take it */
int hbbweb_takes_color(int key);
int hbbweb_color(int key);

/* the visible app: the address of its page and its name ("" = unknown). 0 = none is visible */
int hbbweb_app(const char **url, const char **name);

/* What that page writes next to its red, green, yellow and blue key (UTF-8), "" = not known. keys: which of them
 * are asked for, bits 0 to 3. TVF only looks at the page while somebody keeps asking: the first answer is empty */
void hbbweb_labels(unsigned keys, char out[4][128]);

/* the app is visible and has the keys (hbbweb_set_keys_first) */
int hbbweb_active(void);

/* ... and the viewer is in it: opened with Red, or it took a key */
int hbbweb_foreground(void);

/* the image of the app is on the screen, be it only the Red hint */
int hbbweb_visible(void);

/* the media of the app may take the decoder from the live picture: not before the app is visible */
int hbbweb_may_play(void);

/* Key (app_key from keys.h): 1 = went to the app or closed HbbTV,
 * 0 = belongs to TVF */
int hbbweb_key(int key);

/* Pointer (ptr_event from keys.h, window coordinates): 1 = went to the page as
 * a mouse (only with keyset.supportsPointer), 0 = TVF decides (click = OK) */
int hbbweb_pointer(int ev, int x, int y);
void hbbweb_pointer_gone(void); /* pointer hidden */

/* Wheel: 1 = HbbTV has it (open: never a channel change), 0 = belongs to TVF */
int hbbweb_wheel(int dir);

void hbbweb_close(const char *why);

/* Another player: applies from the next app */
void hbbweb_set_player(hbbweb_player player);

/* State of media playback to the page (for hbbmedia_actions.update) */
void hbbweb_media_update(int id, const char *state, double time, double dur, int code);

/* Helper messages, start and end of the apps (main loop) */
void hbbweb_poll(void);
