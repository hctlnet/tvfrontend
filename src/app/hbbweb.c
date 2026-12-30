/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hbbweb.h"
#include "i18n.h"

#include "cdm.h"
#include "egress.h"
#include "fetch.h"
#include "hbbdrm.h"
#include "hbbmedia.h"
#include "keys.h"
#include "log.h"
#include "osd.h"
#include "relay.h"
#include "sidedata.h"
#include "ui_sdl.h"
#include "webmedia.h"
#include "webr.h"

#include <SDL.h>
#include <regex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define PAGE_W 1280 /* HbbTV pages are built for 1280x720 */
#define PAGE_H 720
#define SCREEN_W 1920 /* TVF's window: pointer coordinates */
#define SCREEN_H 1080
#define PICTURE_MS 2000 /* an app of the channel waits this long for the picture of it to be there first */
#define SHORT_LIFE_MS 10000 /* an app that ends itself within this time, */
#define SHORT_LIVES 3       /* this often in a row, is not started again by itself */
#define HIDDEN_MS 1500 /* a video that is not over this long after hide() goes on */
#define SCRIPT_MS 100 /* pages set their keyset several times in a row */
#define LABELS_MS 1000      /* how often to look at the labels of the colour keys */
#define LABELS_ASK_MS 10000 /* and for how long after somebody has asked for them */
#define LABELS_LATE_MS 3000 /* without an answer the old ones are no longer true */
#define SHOWS_MS 400        /* how often to look whether there is anything to see of an app that asks for the arrows */
#define SHOWS_GONE_MS 2000  /* the viewer is no longer in it after nothing for so long: another page may be loading */
#define BLANK_MS 1000 /* the page of the app that has ended is gone after this long, reported or not */
#define LOAD_MS 30000 /* an app of which nothing is there after this long does not come any more */
#define AIT_MS 5000   /* no AIT this long after Red: there is none (TS 102 809 repeats it every 500 ms) */

static hbbweb_cfg cfg;
static hbbweb_actions act;

/* The selected service. Its apps start and end with it and with its AIT (TS 102 796 6.2.2.2, 6.2.2.3) */
static struct {
    int on;
    int channel;
    char name[96];
    char *rewrites; /* JSON array (hbbtv.c) or NULL */
    uint32_t at;    /* selected at this time */
    cJSON *ait;     /* apps of the AIT (sidedata.h), NULL = not known yet; those that did not load are marked "failed" */
    int serial, asked; /* of that AIT, of the one asked for */
    int check;      /* the service or its AIT is new, or the app has ended: go through the AIT */
    int moved;      /* the running app comes from the service before */
    cJSON *held;    /* ... its messages about the TV picture and the channel, until it goes on here */
    uint32_t wanted; /* Red was pressed then, before the AIT was there, 0 = not */
    int teletext;    /* ... what is wanted is the digital teletext, not Red */
    int early;       /* ... and the autostart app has not been there yet: Red is meant for it */
    int short_lives;
    int given;      /* AIT of a channel that is not tuned (hbbweb_open_given) */
    int ids[3];     /* ... its onid, tsid, sid */
} V;

#define URL_MAX 4096

/* What belongs to the app and not to its page */
typedef struct {
    int n;           /* number of this start: the messages of its pages carry it */
    char url[URL_MAX];
    char name[96];
    int org, id;     /* -1 = none (started by its web address) */
    int bound;       /* to the service: ends with it */
    int shift;       /* may run in timeshift */
    int teletext;    /* it is the digital teletext (5.3.4) */
    int independent; /* broadcast-independent (6.2.2.6): no access to the channel */
    int activated;   /* may use digits and player keys (10.2.2.1) */
    int keyset, keyset_set;
    int shown;       /* its show() and hide() */
    int says;        /* it has called one of them */
    int paused;      /* the last of Play and Pause that went to it was Pause */
    int loaded;      /* its first page has loaded */
    int gone;        /* has ended itself while the app that it has started was still loading */
    uint32_t at;
} hbb_app;

static struct {
    int running;  /* an app is loading or running: app */
    int loaded;   /* it has shown a page, otherwise it is still loading */
    int starting; /* another one is loading in its place: next */
    hbb_app app, next;
    int user;     /* the viewer is in it: 1 = opened with Red, or it took a key, 2 = only as long as it asks (asks) */
    int red;      /* Red was pressed while it was loading: it gets the key after that */
    uint32_t hidden_at; /* it has hidden itself, and its video may still run */
    int gen;      /* counter for late replies */
    uint32_t script_at; /* the next page of the app has to know a new keyset or visibility */
    int bc_wait;      /* the page waits for the TV picture (polyfill.js __tvfBC) */
    char *components, *programmes; /* as the page has got them (JSON text), NULL = with its script */
    uint32_t lists_at;             /* time of the next comparison */
    int focus;        /* the page has the input focus, -1 = not known */
    int pointer;      /* page is operated by pointer (keyset.supportsPointer) */
    char page[URL_MAX]; /* address of its page, once that has loaded */
    struct {            /* the labels of its colour keys (hbbweb_labels) */
        char text[4][128];
        unsigned keys;       /* which ones are wanted */
        uint32_t until;      /* somebody asks for them until then, 0 = nobody */
        uint32_t next;       /* time of the next look */
        uint32_t sent;       /* the page owes an answer since then, 0 = it does not */
        int script;          /* the page has got labels.js */
    } labels;
    struct {               /* is there anything to see of an app that asks for the arrows? */
        int on;
        uint32_t next, sent; /* as for the labels */
        uint32_t seen;       /* the last time that there was */
    } shows;
    double ptr_x, ptr_y; /* last pointer position in the page, < 0 unknown */
    int fresh;        /* the image is one of this app */
    int layer;        /* image is placed in the UI */
    int load;         /* number of the current load (webr_load) */
    uint32_t blank_at; /* an app has ended then, and its page may still be there with its video, 0 = not */
    int vrect[4];     /* last reported video window (skip repetitions) */
    int lowered;      /* the app has turned the sound of the TV picture down by so much, 0 to 100 */
} S;

static int g_first; /* key layout "HbbTV first": the app has its keys as soon as it is visible */

/* The window of the TV picture belongs to a video of the page as long as WebKit plays one */
static void apply_video(void) {
    if (S.app.shown && !V.moved && !webmedia_active()) act.video(S.vrect[0], S.vrect[1], S.vrect[2], S.vrect[3]);
}

/* Sound of the TV picture, for as long as the app has it (TS 102 796 10.2.12) */
static void volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (100 - percent == S.lowered) return;
    S.lowered = 100 - percent;
    mt_log("[hbbweb] sound of the TV picture at %d %%", percent);
    if (act.volume) act.volume(percent);
}

/* Move the live picture only on change (the replacement reports continuously) */
static void video(int x, int y, int w, int h) {
    if (S.vrect[0] == x && S.vrect[1] == y && S.vrect[2] == w && S.vrect[3] == h) return;
    S.vrect[0] = x;
    S.vrect[1] = y;
    S.vrect[2] = w;
    S.vrect[3] = h;
    mt_log("[hbbweb] video window %d,%d %dx%d", x, y, w, h);
    apply_video();
}

static char *g_polyfill; /* res/hbbtv/polyfill.js: OIPF replacement */
static char *g_media_js; /* res/hbbtv/media.js */
static char *g_drm_js;   /* res/hbbtv/drm.js */
static char *g_ttml_js;  /* res/hbbtv/ttml.js: subtitle documents */
static char *g_labels_js; /* res/hbbtv/labels.js: labels of the colour keys */
static int g_drm_used;   /* page has used the DRM agent or DRM data */
static int g_hole;       /* renderer punches the video hole itself (features: video-hole) */
static int g_can_media;  /* renderer can do media itself (features: media, WebKit patch 0009) */
static int g_can_eme;    /* renderer can do EME via TVF's CDM host (features: eme, libocdm in the bundle) */
static int g_eme;        /* ... and the TV has a Widevine library for it */
static int g_native;     /* WebKit plays: tvf-web --media, data to webmedia.c, media.js only in selective mode */

/* Before each app, because a Widevine library that did not open counts as missing from
 * then on (cdm_supported). The renderer has to start anew for the other player */
static void choose_player(void) {
    g_eme = g_can_eme && cdm_supported("com.widevine.alpha");
    int native = g_can_media && cfg.media_sock[0] &&
                 (cfg.player == HBBWEB_PLAYER_BROWSER || (cfg.player == HBBWEB_PLAYER_AUTO && g_eme));
    if (native == g_native) return;
    g_native = native;
    webr_set_media(native ? cfg.media_sock : NULL);
    mt_log("[hbbweb] videos: %s", native ? "WebKit" : "the TV's player");
    webr_stop();
}

static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : NULL;
}

static double jnum(const cJSON *o, const char *k, double def) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : def;
}

/* TVF key -> DOM keyCode (TS 102 796 table 12), 0 = none for applications */
static int dom_code(int key) {
    if (KEY_IS_DIGIT(key)) return 48 + (key - KEY_DIGIT0);
    switch (key) {
    case KEY_UP: return 38;
    case KEY_DOWN: return 40;
    case KEY_LEFT: return 37;
    case KEY_RIGHT: return 39;
    case KEY_OK: return 13;
    case KEY_BACK: return 461;
    case KEY_RED: return 403;
    case KEY_GREEN: return 404;
    case KEY_YELLOW: return 405;
    case KEY_BLUE: return 406;
    case KEY_PLAY: return 415;
    case KEY_PAUSE: return 19;
    case KEY_PLAYPAUSE: return S.app.paused ? 415 : 19;
    case KEY_STOP: return 413;
    case KEY_REWIND: return 412;
    case KEY_FFWD: return 417;
    default: return 0;
    }
}

/* OIPF keyset: RED 0x1, GREEN 0x2, YELLOW 0x4, BLUE 0x8, NAVIGATION 0x10,
 * VCR 0x20, SCROLL 0x40, INFO 0x80, NUMERIC 0x100, ALPHA 0x200, OTHER 0x400. Those of dom_code() are
 * ALL_KEYS, before the viewer has pressed one of them for the app EARLY_KEYS (TS 102 796 10.2.2.1) */
#define ALL_KEYS 0x13F
#define DIGIT_KEYS 0x100
#define ARROW_KEYS 0x10 /* with OK and Back */
#define EARLY_KEYS 0x1F

static int key_mask(int k) {
    if (k == 403) return 0x1;
    if (k == 404) return 0x2;
    if (k == 405) return 0x4;
    if (k == 406) return 0x8;
    if ((k >= 37 && k <= 40) || k == 13 || k == 461) return 0x10;
    if (k == 415 || k == 19 || k == 413 || k == 417 || k == 412) return 0x20;
    return 0x100;
}

/* Keys until the app has set its keyset. A broadcast-independent one gets all of them (OIPF DAE
 * 7.2.5). For an app of the channel the DAE says none, but there are apps that wait for keys and
 * never ask for any, and TS 102 796 10.2.2.1 allows more keys than the app has asked for: all of them
 * once the viewer is in it, before that only Red (otherwise it would take digits, OK and arrows from TVF).
 * The digits stay with TVF until it has been opened with Red */
static int keyset(void) {
    int all = !S.app.activated ? EARLY_KEYS : S.user == 2 ? ALL_KEYS & ~DIGIT_KEYS : ALL_KEYS;
    return all & (S.app.keyset_set ? S.app.keyset : S.app.independent || S.user ? ALL_KEYS : 0x1);
}

static int wants(int k) { return (keyset() & key_mask(k)) != 0; }

/* visible, and its keys are its own: with the key layout "Standard" only once the viewer has
 * opened it with Red */
static int has_keys(void) { return S.running && S.app.shown && !V.moved && (S.user || g_first); }

/* "Standard", not opened with Red: the app has asked for the arrows, OK and Back */
static int wants_arrows(void) {
    return !g_first && S.user != 1 && S.running && S.app.shown && !V.moved && S.app.keyset_set && S.app.keyset & ARROW_KEYS;
}

/* ... and there is something of it to see, such as a question about cookies: then it gets them at once, and
 * TVF has them again when that is over. There are apps that ask for them with nothing on the screen */
static int asks(void) { return wants_arrows() && S.shows.on; }

static int takes(int k) { return k && wants(k) && (has_keys() || (key_mask(k) == ARROW_KEYS && asks())); }

/* The app has the focus while it can get keys (10.2.2.1): its window gets the events for that */
static void update_focus(void) {
    int on = (has_keys() || asks()) && !act.covered();
    if (on == S.focus || !webr_ready()) return;
    S.focus = on;
    webr_focus(on);
}

/* ---------------- Image ---------------- */

static void show_layer(int on) {
    if (on == S.layer) return;
    S.layer = on;
    ui_set_layer(on ? webr_texture() : NULL);
}

/* the app is visible, or its image is a new one */
static void show_app(void) {
    if (!S.running || !S.app.shown || !S.fresh || V.moved) return;
    if (S.layer) {
        ui_compose();
        return;
    }
    show_layer(1);
    if (S.user) osd_hide();
}

static void on_frame(void) {
    if (S.running && webr_texture()) S.fresh = 1;
    show_app();
}

/* ---------------- End ---------------- */

/* otherwise override/CustomData keep applying to the next app */
static void drm_off(void) {
    if (!g_drm_used) return;
    g_drm_used = 0;
    hbbmedia_drm(0);
    hbbdrm_reset();
    hbbdrm_unload();
}

void hbbweb_close(const char *why) {
    if (!S.running) return;
    mt_log("[hbbweb] closed (%s)", why ? why : "-");
    S.running = S.loaded = S.starting = S.user = S.red = 0;
    S.app.shown = 0;
    S.script_at = S.hidden_at = 0;
    S.bc_wait = S.pointer = 0;
    S.gen++;
    V.moved = 0;
    cJSON_Delete(V.held);
    V.held = NULL;
    V.check = 1;
    hbbmedia_stop_all();
    egress_set_channel(NULL);
    drm_off();
    show_layer(0);
    if (webr_running()) {
        webr_visible(0); /* its pages get their visibilitychange (6.2.2.11) */
        webr_clear_user_scripts();
        S.load = webr_load("about:blank", NULL, NULL);
        S.blank_at = SDL_GetTicks() | 1;
    }
    /* the TV picture comes back now, and the next app waits for it as after a channel change */
    if (!act.broadcast_shown()) V.at = SDL_GetTicks();
    memset(S.vrect, 0, sizeof(S.vrect));
    act.video(0, 0, 0, 0);
    volume(100);
    act.closed();
}

int hbbweb_active(void) { return has_keys(); }

int hbbweb_visible(void) { return S.layer; }

int hbbweb_foreground(void) { return has_keys() && S.user; }

int hbbweb_may_play(void) { return S.running && S.app.shown && !V.moved; }

void hbbweb_set_keys_first(int on) {
    g_first = on;
    if (S.user == 2) S.user = 1;
}

/* ---------------- Loading ---------------- */

/* Rewrite the entry point per broadcaster: [[regex, replacement]], first match wins,
 * $1..$9 in the replacement */
static void entry(const char *url, char *out, size_t n) {
    snprintf(out, n, "%s", url);
    cJSON *list = V.rewrites ? cJSON_Parse(V.rewrites) : NULL;
    const cJSON *r;
    cJSON_ArrayForEach(r, list) {
        const cJSON *re = cJSON_GetArrayItem(r, 0), *to = cJSON_GetArrayItem(r, 1);
        if (!cJSON_IsString(re) || !cJSON_IsString(to)) continue;
        regex_t rx;
        if (regcomp(&rx, re->valuestring, REG_EXTENDED) != 0) continue;
        regmatch_t m[10];
        if (regexec(&rx, url, 10, m, 0) == 0) {
            /* replace the match, the rest of the address stays */
            size_t o = 0;
            for (regoff_t i = 0; i < m[0].rm_so && o + 1 < n; i++) out[o++] = url[i];
            for (const char *p = to->valuestring; *p && o + 1 < n; p++) {
                if (p[0] == '$' && p[1] >= '1' && p[1] <= '9') {
                    regmatch_t g = m[p[1] - '0'];
                    for (regoff_t i = g.rm_so; g.rm_so >= 0 && i < g.rm_eo && o + 1 < n; i++) out[o++] = url[i];
                    p++;
                } else {
                    out[o++] = *p;
                }
            }
            for (const char *p = url + m[0].rm_eo; *p && o + 1 < n; p++) out[o++] = *p;
            out[o] = 0;
            regfree(&rx);
            mt_log("[hbbweb] entry %s -> %s", url, out);
            break;
        }
        regfree(&rx);
    }
    cJSON_Delete(list);
}

static int jtrue(const cJSON *o, const char *k) { return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, k)); }

static cJSON *ait_find(int org, int id) {
    cJSON *a;
    cJSON_ArrayForEach(a, V.ait) {
        if ((int) jnum(a, "org", -2) == org && (int) jnum(a, "app", -2) == id) return a;
    }
    return NULL;
}

/* can be started: AUTOSTART or PRESENT (TS 102 796 7.2.3.1), over HTTP, for this kind of terminal, and in
 * timeshift only if it is made for it */
static int startable(const cJSON *a) {
    const char *url = jstr(a, "url");
    int control = (int) jnum(a, "control", 0);
    return (control == 1 || control == 2) && url && url[0] && !jtrue(a, "unsupported") && !jtrue(a, "failed") && (!act.shifted() || jtrue(a, "timeshift"));
}

/* the app with this control code (1 = autostart, 2 = present) that has the highest priority */
static cJSON *pick(int control, int teletext) {
    cJSON *a, *best = NULL;
    cJSON_ArrayForEach(a, V.ait) {
        if ((int) jnum(a, "control", 0) != control || !startable(a) || jtrue(a, "teletext") != teletext) continue;
        if (!best || jnum(a, "priority", 0) > jnum(best, "priority", 0)) best = a;
    }
    return best;
}

/* "de" -> "deu" (ISO 639-2/T, as HbbTV/OIPF expects), unknown -> "eng" */
static const char *iso639_2(const char *lang) {
    static const char *m[][2] = {{"de", "deu"}, {"en", "eng"}, {"fr", "fra"}, {"es", "spa"}, {"it", "ita"},
                                 {"nl", "nld"}, {"pl", "pol"}, {"pt", "por"}, {"tr", "tur"}, {"ru", "rus"},
                                 {"cs", "ces"}, {"hu", "hun"}, {"da", "dan"}, {"sv", "swe"}, {"fi", "fin"}};
    for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++)
        if (lang && !strcmp(lang, m[i][0])) return m[i][1];
    return "eng";
}

/* one of the lists that TVF keeps up to date in the page, NULL = none */
static cJSON *list_json(char *(*get)(void)) {
    char *s = get ? get() : NULL;
    cJSON *a = s ? cJSON_Parse(s) : NULL;
    free(s);
    if (cJSON_IsArray(a)) return a;
    cJSON_Delete(a);
    return NULL;
}

/* The channel as the replacement knows it: polyfill.js __HBBTV_FWD.channel and __tvfChannel */
static cJSON *channel_json(void) {
    cJSON *ch = cJSON_CreateObject();
    cJSON_AddStringToObject(ch, "name", V.name);
    cJSON_AddNumberToObject(ch, "number", V.channel);
    if (act.radio && act.radio()) cJSON_AddTrueToObject(ch, "radio");
    int onid = V.ids[0], tsid = V.ids[1], sid = V.ids[2];
    if (V.given || (act.dvb_ids && act.dvb_ids(&onid, &tsid, &sid))) {
        /* broadcaster apps pick their content by these */
        cJSON_AddNumberToObject(ch, "onid", onid);
        cJSON_AddNumberToObject(ch, "tsid", tsid);
        cJSON_AddNumberToObject(ch, "sid", sid);
    }
    /* audio/subtitle components with component tag (getComponents) */
    cJSON *comps = V.given ? NULL : list_json(act.components);
    cJSON *progs = V.given ? NULL : list_json(act.programmes);
    if (comps) cJSON_AddItemToObject(ch, "components", comps);
    if (progs) cJSON_AddItemToObject(ch, "programmes", progs);
    cJSON *ait = cJSON_AddArrayToObject(ch, "ait");
    const cJSON *a;
    cJSON_ArrayForEach(a, V.ait) {
        if (!startable(a)) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "org", jnum(a, "org", 0));
        cJSON_AddNumberToObject(o, "app", jnum(a, "app", 0));
        cJSON_AddItemToArray(ait, o);
    }
    return ch;
}

/* User script for the pages of this app: the channel for the replacement, the replacement
 * itself, media.js and drm.js */
static char *user_script(const hbb_app *app) {
    cJSON *fwd = cJSON_CreateObject();
    cJSON_AddNumberToObject(fwd, "app", app->n);
    cJSON_AddBoolToObject(fwd, "activated", app->activated);
    cJSON_AddBoolToObject(fwd, "independent", app->independent);
    if (app->keyset_set) cJSON_AddNumberToObject(fwd, "keyset", app->keyset);
    cJSON_AddBoolToObject(fwd, "visible", app->shown);
    /* dash.js for the replacement's A/V objects: served by the relay
     * (main.c registers it there), otherwise the configured address */
    char dash[sizeof(cfg.dash)];
    if (relay_port()) snprintf(dash, sizeof(dash), "http://127.0.0.1:%d/f/hbbtv-dash.js", relay_port());
    else snprintf(dash, sizeof(dash), "%s", cfg.dash);
    if (dash[0]) cJSON_AddStringToObject(fwd, "dash", dash);
    if (g_hole) cJSON_AddTrueToObject(fwd, "hole"); /* media.js: hole via the tvf-hole attribute */
    if (g_native && g_eme) cJSON_AddTrueToObject(fwd, "eme"); /* drm.js: capabilities */
    if (g_native && cdm_supported("com.microsoft.playready")) cJSON_AddTrueToObject(fwd, "playready"); /* its DRM agent */
    /* WebKit plays itself: media.js does not rewire anything globally, only A/V objects
     * after a PlayReady initiator of the DRM agent (drm.js) - only LG's pipeline
     * with the DRM client (hbbmedia.c) can handle those */
    if (g_native) cJSON_AddTrueToObject(fwd, "selective");
    /* the speeds of A/V objects: polyfill.js takes the closest one */
    if (g_native && webmedia_has_rates()) {
        static const double speeds[] = {0.5, 1, 1.5, 2, 4};
        cJSON_AddItemToObject(fwd, "speeds", cJSON_CreateDoubleArray(speeds, sizeof(speeds) / sizeof(speeds[0])));
    }
    /* HEVC/UHD in the capabilities on a UHD panel: WebKit's sinks and LG's own
     * pipeline (media.js, webOS 4) both decode HEVC up to 2160p */
    if (cfg.uhd) cJSON_AddTrueToObject(fwd, "uhd");
    /* preferred UI/audio/subtitle language of the OIPF configuration object
     * (ISO 639-2) follows TVF's UI language */
    cJSON_AddStringToObject(fwd, "lang", iso639_2(i18n_lang()));
    cJSON_AddStringToObject(fwd, "lang47", i18n_lang());
    cJSON_AddItemToObject(fwd, "channel", channel_json());
    char country[8] = "";
    if (act.country) act.country(country, sizeof(country));
    if (country[0]) cJSON_AddStringToObject(fwd, "country", country);
    if (act.inches && act.inches() > 0) cJSON_AddNumberToObject(fwd, "inches", act.inches());
    char *fj = cJSON_PrintUnformatted(fwd);
    cJSON_Delete(fwd);
    /* WebKit plays itself: media.js only in selective mode (see above); otherwise
     * the replacement's A/V objects use a real <video> with dash.js (MSE) */
    const char *media_js = g_media_js;
    size_t n = strlen(fj ? fj : "{}") + (g_polyfill ? strlen(g_polyfill) : 0) +
               (media_js ? strlen(media_js) : 0) + (g_drm_js ? strlen(g_drm_js) : 0) +
               (g_ttml_js ? strlen(g_ttml_js) : 0) + 64;
    char *s = malloc(n);
    if (s)
        snprintf(s, n, "window.__HBBTV_FWD = %s;\n%s\n%s\n%s\n%s", fj ? fj : "{}", media_js ? media_js : "",
                 g_ttml_js ? g_ttml_js : "", g_polyfill ? g_polyfill : "", g_drm_js ? g_drm_js : "");
    free(fj);
    return s;
}

/* the user script applies to the pages that load from now on */
static void set_user_script(void) {
    S.script_at = 0;
    char *us = user_script(S.starting ? &S.next : &S.app);
    webr_clear_user_scripts();
    if (us) webr_user_script(us);
    free(us);
}

static void script_later(void) {
    if (!S.script_at) S.script_at = (SDL_GetTicks() + SCRIPT_MS) | 1;
}

/* the app has got a key or was not started by the terminal itself */
static void activate(void) {
    if (S.app.activated) return;
    S.app.activated = 1;
    set_user_script();
}

/* A new page has got the lists with its script, but they may have changed since that was made: update_lists()
 * passes them on again, and the page looks whether they are different */
static void new_lists(void) {
    free(S.components);
    free(S.programmes);
    S.components = S.programmes = NULL;
    S.lists_at = SDL_GetTicks();
}

static void set_independent(int on) {
    if (S.app.independent == on) return;
    S.app.independent = on;
    mt_log("[hbbweb] the app is broadcast-%s now", on ? "independent" : "related");
    set_user_script();
    if (!on) V.check = 1; /* from now on the AIT decides about it */
}

/* Load the app a of the AIT, or one by its web address (a = NULL), which is then broadcast-independent.
 * An app that is running stays until the first page of the new one is there (6.2.2.11) */
static void start_app(const char *url, const cJSON *a, int activated) {
    static int n;
    hbb_app *x = S.running ? &S.next : &S.app;
    memset(x, 0, sizeof(*x));
    x->n = ++n;
    entry(url, x->url, sizeof(x->url));
    const char *name = a ? jstr(a, "name") : NULL;
    snprintf(x->name, sizeof(x->name), "%s", name && name[0] ? name : V.name);
    x->org = a ? (int) jnum(a, "org", -1) : -1;
    x->id = a ? (int) jnum(a, "app", -1) : -1;
    x->bound = a && jtrue(a, "bound");
    x->shift = a && jtrue(a, "timeshift");
    x->teletext = a && jtrue(a, "teletext");
    x->independent = x->shown = !a; /* one of the channel becomes visible with its show() (6.2.2.11) */
    x->activated = activated;
    x->at = SDL_GetTicks();
    if (S.running) S.starting = 1;
    else {
        S.running = 1;
        S.loaded = S.pointer = S.bc_wait = S.fresh = 0;
        S.focus = -1;
        S.ptr_x = S.ptr_y = -1;
        egress_set_channel(V.name); /* channel rule applies to page and videos from now on */
        /* also while the app has not called show(): it has to draw, and an invisible
         * page gets no requestAnimationFrame() */
        webr_visible(1);
    }
    if (!g_polyfill) mt_log("[hbbweb] without OIPF replacement (%s missing)", cfg.polyfill);
    set_user_script();
    /* Egress: the relay decides per host (egress.c: the channel's tvh tag,
     * then the setting - rules, direct or the fixed proxy); the fixed
     * proxy directly only without the relay */
    char px[200] = "";
    if (relay_port()) snprintf(px, sizeof(px), "http://127.0.0.1:%d", relay_port());
    else if (cfg.proxy[0]) snprintf(px, sizeof(px), "%s", cfg.proxy);
    S.load = webr_load(x->url, cfg.user_agent, px);
    mt_log("[hbbweb] loading %s (proxy %s)", x->url, px[0] ? px : "direct");
}

/* the first page of the app that was loading in place of the running one is there */
static void take_over(void) {
    mt_log("[hbbweb] the new app replaces the one before");
    S.app = S.next;
    S.starting = S.loaded = S.pointer = S.bc_wait = S.fresh = S.red = 0;
    S.hidden_at = 0;
    S.gen++;
    hbbmedia_stop_all();
    drm_off();
    memset(S.vrect, 0, sizeof(S.vrect));
    act.video(0, 0, 0, 0);
    volume(100);
    show_layer(0);
    webr_visible(1);
    /* with a broadcast-independent app no channel is selected: no TV picture (6.2.2.6) */
    if (S.app.independent && act.broadcast) act.broadcast(0, 0);
}

/* The autostart app starts anew when the running one ends (6.2.2.3), but not one that does nothing but
 * end, or start others that do not load */
static void count_life(int failed) {
    if (!S.user && (failed || SDL_GetTicks() - S.app.at < SHORT_LIFE_MS)) V.short_lives++;
    else V.short_lives = 0;
}

/* The page could not be loaded, or its process is gone. page_left: the page before is still there */
static void failed(const char *message, const char *why, int page_left) {
    if (!S.running) return;
    if (S.starting && page_left && !S.app.gone) {
        mt_log("[hbbweb] the new app does not load (%s), the one before goes on", why);
        S.starting = 0;
        set_user_script();
        webr_eval("window.__tvfLoadError&&__tvfLoadError()");
        return;
    }
    if (page_left && !S.starting && S.app.loaded) { /* a later page of the app: it is still on the one before */
        mt_log("[hbbweb] a page of the app does not load (%s)", why);
        if (S.user) osd_message(message, 3000, 1);
        return;
    }
    /* the next one of the AIT has its turn */
    const hbb_app *x = S.starting ? &S.next : &S.app;
    cJSON *a = ait_find(x->org, x->id);
    if (a && !jtrue(a, "failed")) cJSON_AddTrueToObject(a, "failed");
    if (S.starting || x->org < 0) count_life(S.starting);
    if ((S.user || S.red) && !S.starting) osd_message(message, 3000, 1); /* no message about the others (6.2.2.5.3) */
    hbbweb_close(why);
}

/* ---------------- The service and its AIT ---------------- */

#define AIT_URL "local:ttx/hbbtv" /* AIT from the HTSP subscription (sidedata.c) */

static void on_ait(void *user, int status, const char *body, size_t len) {
    (void) len;
    if ((int) (intptr_t) user != V.asked || V.given) return;
    cJSON *j = status == 200 && body ? cJSON_Parse(body) : NULL;
    cJSON *apps = cJSON_DetachItemFromObjectCaseSensitive(j, "apps");
    cJSON_Delete(j);
    if (!cJSON_IsArray(apps)) { /* it has just changed again */
        cJSON_Delete(apps);
        return;
    }
    cJSON_Delete(V.ait);
    V.ait = apps;
    V.serial = V.asked;
    V.check = 1;
    V.short_lives = 0;
    mt_log("[hbbweb] AIT of channel %d (%s): %d apps", V.channel, V.name, cJSON_GetArraySize(V.ait));
    if (S.running && !V.moved && !S.app.independent) script_later();
}

void hbbweb_service(int channel, const char *name, const char *rewrites) {
    /* the app goes on if the new service has it, too. It cannot while it plays a video or while another one
     * is loading: there is only one decoder, and it belongs to the new picture */
    if (S.running && (S.starting || !S.loaded || S.app.independent || S.app.bound || V.given || hbbmedia_active() ||
                      webmedia_active()))
        hbbweb_close("channel change");
    cJSON_Delete(V.ait);
    cJSON_Delete(V.held);
    free(V.rewrites);
    memset(&V, 0, sizeof(V));
    V.on = V.check = 1;
    V.channel = channel;
    snprintf(V.name, sizeof(V.name), "%s", name ? name : "");
    V.rewrites = rewrites ? strdup(rewrites) : NULL;
    V.at = SDL_GetTicks();
    if (!S.running) return;
    V.moved = 1;
    S.user = S.red = S.bc_wait = 0;
    show_layer(0);
    act.video(0, 0, 0, 0);
    webr_eval("window.__tvfMoved&&__tvfMoved()");
}

static void on_msg(const cJSON *m);

/* the running app is one of the new service, too: it gets the new channel */
static void moved(void) {
    V.moved = 0;
    mt_log("[hbbweb] the app goes on on channel %d (%s)", V.channel, V.name);
    egress_set_channel(V.name);
    cJSON *ch = channel_json();
    char *cs = cJSON_PrintUnformatted(ch);
    cJSON_Delete(ch);
    size_t n = (cs ? strlen(cs) : 0) + 64;
    char *js = cs ? malloc(n) : NULL;
    if (js) {
        snprintf(js, n, "window.__tvfChannel&&__tvfChannel(%s)", cs);
        webr_eval(js);
    }
    free(js);
    free(cs);
    S.bc_wait = 1;
    set_user_script();
    new_lists();
    apply_video();
    show_app();
    cJSON *held = V.held;
    V.held = NULL;
    const cJSON *m;
    cJSON_ArrayForEach(m, held) on_msg(m);
    cJSON_Delete(held);
    if (V.wanted && S.running) { /* Red was pressed meanwhile */
        V.wanted = 0;
        hbbweb_open();
    }
}

/* The apps of the service, as in the flow charts of TS 102 796 6.2.2.2 (another service) and 6.2.2.3
 * (another AIT, the end of the app) */
static void lifecycle(void) {
    static int before;
    uint32_t now = SDL_GetTicks();
    int may = V.on && cfg.bundle[0] ? act.service() : 0;
    if (may != before) {
        if (!before && V.at + PICTURE_MS < now) V.at = now; /* its picture starts anew */
        before = may;
        V.check = 1;
    }
    if (!may) {
        if (S.running) hbbweb_close("no channel selected");
        V.wanted = 0;
        return;
    }
    static int shifted;
    if (act.shifted() != shifted) {
        shifted = !shifted;
        V.check = 1;
    }
    if (shifted && S.running && !S.starting && !S.app.independent && !S.app.shift)
        hbbweb_close("not made for timeshift"); /* 6.2.2.4 */
    int serial = V.given ? 0 : sidedata_ait_serial();
    if (serial && serial != V.asked) {
        V.asked = serial;
        fetch_get(AIT_URL, on_ait, (void *) (intptr_t) serial);
    }
    if (V.moved && (int32_t) (now - V.at) > 10000) hbbweb_close("no signal");
    if (V.wanted && !V.serial && (int32_t) (now - V.wanted) > AIT_MS) {
        V.wanted = 0;
        osd_message(_("No HbbTV for this channel"), 3000, 0);
    }
    if (S.running && !S.starting && !S.loaded && !S.app.loaded && !S.app.says && (int32_t) (now - S.app.at) > LOAD_MS)
        failed(_("HbbTV page not reachable"), "no answer", 0);
    if (!V.check || !V.serial || S.starting) return;
    int onid, tsid, sid, ids = V.given || act.dvb_ids(&onid, &tsid, &sid);
    if (S.running) {
        if (!S.app.independent) {
            const cJSON *a = ait_find(S.app.org, S.app.id);
            const char *url = a ? jstr(a, "url") : NULL;
            if (!url || !url[0]) hbbweb_close("not signalled");
            else if ((int) jnum(a, "control", 0) == 4) hbbweb_close("signalled to end");
            else if (V.moved && may == 1 && !V.wanted) hbbweb_close("TVF's own radio screen");
            else if (V.moved) {
                if (!ids) return; /* on their way */
                S.app.bound = jtrue(a, "bound");
                S.app.shift = jtrue(a, "timeshift");
                moved();
            }
        }
        if (S.running) {
            V.check = 0;
            return;
        }
    }
    /* first the picture of the channel, then its app: it does not come if the channel is scrambled */
    if ((!act.broadcast_shown() || !ids) && (int32_t) (now - V.at) < PICTURE_MS) return;
    /* another page to load at once would replace about:blank, and the last one would stay until it is there */
    if (S.blank_at && (int32_t) (now - S.blank_at) < BLANK_MS) return;
    S.blank_at = 0;
    const cJSON *a = may == 2 && V.short_lives < SHORT_LIVES ? pick(1, 0) : NULL;
    if (V.wanted && !(a = pick(1, V.teletext))) a = pick(2, V.teletext);
    if (!a) {
        mt_log("[hbbweb] channel %d (%s): no app to start", V.channel, V.name);
        if (V.wanted) osd_message(_("No HbbTV for this channel"), 3000, 0);
        V.check = V.wanted = 0;
        return;
    }
    choose_player();
    if (webr_start(cfg.bundle, cfg.data_dir, PAGE_W, PAGE_H) != 0) {
        if (V.wanted) osd_message(_("HbbTV renderer missing"), 3000, 1);
        V.check = V.wanted = 0;
        return;
    }
    if (!webr_ready()) return;
    int wanted = V.wanted != 0, autostart = (int) jnum(a, "control", 0) == 1;
    S.red = wanted && V.early && autostart; /* it gets the key once it can, and only then the others */
    S.user = wanted && !S.red;
    V.check = V.wanted = 0;
    mt_log("[hbbweb] start on channel %d (%s)%s", V.channel, V.name, wanted ? " with red" : "");
    start_app(jstr(a, "url"), a, S.user || !autostart);
    if (wanted) {
        char msg[160];
        snprintf(msg, sizeof(msg), "HbbTV: %s", S.app.name);
        osd_message(msg, 2500, 0);
    }
}

int hbbweb_open(void) {
    int early = !V.short_lives;
    if (!cfg.bundle[0] || !V.on) return 0;
    if (V.wanted || (S.running && !S.loaded)) {
        if (S.running && !S.app.activated) S.red = 1;
        else if (S.running) S.user = 1;
        osd_message(_("HbbTV is loading"), 2000, 0);
        return 1;
    }
    if (V.moved) { /* for the app of the new channel. Whether that is this one is not known yet */
        V.wanted = SDL_GetTicks() | 1;
        return 1;
    }
    if (S.running) {
        int first = S.user != 1;
        S.user = 1;
        S.red = 0;
        /* there are apps that never call show(). Now somebody wants to see it */
        if (!S.app.shown && !S.app.says) {
            S.app.shown = 1;
            script_later();
            apply_video();
            show_app();
        }
        if (wants(403)) { /* also to a hidden one, without the focus: red is its only way back */
            mt_log("[hbbweb] red to the app");
            activate();
            update_focus();
            webr_key(403);
            return 1;
        }
        if (S.app.shown) {
            osd_message(first && wants(13) ? _("The arrows, OK and Back now belong to HbbTV")
                                           : _("The page does not take red now. Close HbbTV: hold red"), 3000, 0);
            return 1;
        }
        /* neither visible nor waiting for Red: a new instance (TS 102 796 6.2.4) */
        hbbweb_close("a new one is wanted");
        early = 0;
    }
    cJSON *a;
    int later = 0;
    cJSON_ArrayForEach(a, V.ait) {
        cJSON_DeleteItemFromObjectCaseSensitive(a, "failed");
        int control = (int) jnum(a, "control", 0);
        later |= (control == 1 || control == 2) && jstr(a, "url") && jstr(a, "url")[0];
    }
    if (V.serial && !pick(1, 0) && !pick(2, 0)) {
        if (!later || !act.shifted()) return 0;
        osd_message(_("The HbbTV of this channel does not run in timeshift"), 3000, 0);
        return 1;
    }
    V.wanted = SDL_GetTicks() | 1;
    V.teletext = 0;
    V.early = early;
    V.check = 1;
    V.short_lives = 0;
    return 1;
}

int hbbweb_open_teletext(void) {
    if (S.running && S.app.teletext) { /* the key ends it, too (5.3.4) */
        hbbweb_close("teletext closed");
        return 1;
    }
    if (!cfg.bundle[0] || !V.serial || (!pick(1, 1) && !pick(2, 1))) return 0;
    hbbweb_close("teletext");
    V.wanted = SDL_GetTicks() | 1;
    V.teletext = V.check = 1;
    V.early = 0;
    return 1;
}

int hbbweb_open_given(int channel, const char *json, const char *rewrites) {
    cJSON *j = cJSON_Parse(json);
    cJSON *apps = cJSON_DetachItemFromObjectCaseSensitive(j, "apps");
    int ok = cfg.bundle[0] && cJSON_IsArray(apps);
    if (ok) {
        hbbweb_close("new");
        hbbweb_service(channel, jstr(j, "name"), rewrites);
        const cJSON *ids = cJSON_GetObjectItemCaseSensitive(j, "ids");
        for (int i = 0; i < 3; i++) {
            const cJSON *n = cJSON_GetArrayItem(ids, i);
            V.ids[i] = cJSON_IsNumber(n) ? n->valueint : 0;
        }
        V.given = V.serial = 1;
        V.ait = apps;
    } else {
        cJSON_Delete(apps);
    }
    cJSON_Delete(j);
    return ok;
}

/* ---------------- Keys ---------------- */

int hbbweb_takes(int key) {
    return takes(dom_code(key));
}

int hbbweb_takes_red(void) { return S.loaded && hbbweb_visible() && wants(403); }

int hbbweb_app(const char **url, const char **name) {
    if (!S.running || !hbbweb_visible()) return 0;
    *url = S.page;
    *name = S.app.name;
    return 1;
}

void hbbweb_labels(unsigned keys, char out[4][128]) {
    uint32_t now = SDL_GetTicks();
    if (!S.labels.until) S.labels.next = now;
    S.labels.until = (now + LABELS_ASK_MS) | 1;
    S.labels.keys = keys;
    for (int i = 0; i < 4; i++) snprintf(out[i], 128, "%s", keys >> i & 1 ? S.labels.text[i] : "");
}

static void labels_reset(void) { memset(&S.labels, 0, sizeof(S.labels)); }

/* a function of labels.js: its result comes as the message hbbtv-<what> */
static int look(const char *what, const char *call) {
    size_t n = strlen(g_labels_js) + 512;
    char *js = malloc(n);
    if (!js) return 0;
    snprintf(js, n,
             "%s;(function(){var t=performance.now(),r=null;try{r=%s}catch(e){}"
             "window.top.webkit.messageHandlers.tvf.postMessage({type:'hbbtv-%s',app:%d,%s:r,ms:performance.now()-t});})()",
             S.labels.script ? "" : g_labels_js, call, what, S.app.n, what);
    webr_eval(js);
    free(js);
    S.labels.script = 1;
    return 1;
}

/* when to look again: at most a twentieth of the page's time */
static uint32_t look_again(double ms, uint32_t every) {
    return SDL_GetTicks() + (ms > 0 && ms < 1000 ? every > ms * 20 ? every : (uint32_t) (ms * 20) : every * 20);
}

static void shows_poll(void) {
    uint32_t now = SDL_GetTicks();
    int asked = wants_arrows();
    if (!asked) {
        S.shows.on = 0;
        S.shows.next = S.shows.sent = 0;
    } else if (S.shows.sent && (int32_t) (now - S.shows.sent) > LABELS_LATE_MS) {
        S.shows.on = 0;
        S.shows.sent = 0;
    } else if (!S.shows.sent && (int32_t) (now - S.shows.next) >= 0 && g_labels_js && S.loaded && webr_running()) {
        if (look("shows", "window.__tvfShows()")) S.shows.sent = now | 1;
    }
    if (S.user != 2) return;
    /* what it opens may play a video with nothing else to see, or still be loading */
    if (S.shows.on || S.starting || !S.loaded || hbbmedia_active() || webmedia_active()) S.shows.seen = now;
    else if (!asked || (int32_t) (now - S.shows.seen) > SHOWS_GONE_MS) {
        S.user = 0;
        mt_log("[hbbweb] the arrows, OK and Back belong to TVF again");
    }
}

static void shows_result(const cJSON *m) {
    double ms = jnum(m, "ms", 0);
    int on = jtrue(m, "shows");
    if (!S.shows.sent) return;
    S.shows.sent = 0;
    S.shows.next = look_again(ms, SHOWS_MS);
    if (on != S.shows.on) mt_log("[hbbweb] the app asks for the arrows, and there is %s to see (%.0f ms)", on ? "something" : "nothing", ms);
    S.shows.on = on;
}

static void labels_poll(void) {
    uint32_t now = SDL_GetTicks();
    if (!S.labels.until) return;
    if ((int32_t) (now - S.labels.until) >= 0) { /* what is on the screen may be another page by the next time */
        int script = S.labels.script;
        labels_reset();
        S.labels.script = script;
        return;
    }
    if (S.labels.sent && (int32_t) (now - S.labels.sent) > LABELS_LATE_MS) {
        memset(S.labels.text, 0, sizeof(S.labels.text));
        S.labels.sent = 0;
    }
    if (S.labels.sent || !S.labels.keys || (int32_t) (now - S.labels.next) < 0 || !g_labels_js || !S.running || !S.loaded ||
        !webr_running())
        return;
    char call[48];
    snprintf(call, sizeof(call), "window.__tvfLabels(%u)", S.labels.keys);
    if (look("labels", call)) S.labels.sent = now | 1;
}

static void labels_result(const cJSON *m) {
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(m, "labels");
    double ms = jnum(m, "ms", 0);
    int changed = 0;
    if (!S.labels.sent) return;
    S.labels.sent = 0;
    S.labels.next = look_again(ms, LABELS_MS);
    for (int i = 0; i < 4; i++) {
        const cJSON *t = cJSON_GetArrayItem(l, i);
        const char *s = cJSON_IsString(t) && strlen(t->valuestring) < sizeof(S.labels.text[i]) ? t->valuestring : "";
        if (strcmp(s, S.labels.text[i])) changed = 1;
        snprintf(S.labels.text[i], sizeof(S.labels.text[i]), "%s", s);
    }
    if (changed)
        mt_log("[hbbweb] labels of the colour keys: '%s', '%s', '%s', '%s' (%.0f ms)", S.labels.text[0], S.labels.text[1],
               S.labels.text[2], S.labels.text[3], ms);
}

int hbbweb_takes_color(int key) {
    if (key == KEY_RED) return hbbweb_takes_red();
    return S.running && S.loaded && S.app.shown && !V.moved && hbbweb_visible() && wants(dom_code(key));
}

int hbbweb_color(int key) {
    if (!hbbweb_takes_color(key)) return 0;
    if (key == KEY_RED && !has_keys()) return hbbweb_open();
    S.user = 1;
    update_focus();
    return hbbweb_key(key);
}

int hbbweb_key(int key) {
    if (key == KEY_EXIT && S.running && S.app.shown && !V.moved) { /* always the terminal's (table 12) */
        hbbweb_close("Exit");
        return 1;
    }
    int vk = dom_code(key);
    if (takes(vk)) {
        if (!has_keys()) {
            int banner = osd_visible();
            osd_hide();
            if (banner && (vk == 13 || vk == 461)) return 1; /* it has covered the question: nobody has read that yet */
            S.user = 2;
            S.shows.seen = SDL_GetTicks();
            update_focus();
        } else if (S.user != 2 || vk == 403) S.user = 1; /* from now on as if opened with Red */
        V.short_lives = 0;
        if (vk == 19 || vk == 415 || vk == 413) S.app.paused = vk == 19;
        activate();
        webr_key(vk);
        return 1;
    }
    if (S.user && vk == 413) { /* back to TV: Stop alone would quit TVF */
        hbbweb_close("Stop");
        return 1;
    }
    return 0; /* not in the keyset: belongs to the TV */
}

/* Pointer (window coordinates): only to pages that announce pointer control
 * (keyset.supportsPointer, OIPF DAE 7.2.5.2) - as real mouse events, and only once
 * the app has got a key (TS 102 796 10.2.2.2).
 * Otherwise 0: then the click counts as OK (main.c) */
int hbbweb_pointer(int ev, int x, int y) {
    if (!has_keys() || !S.pointer || !S.app.activated) return 0;
    S.ptr_x = x * (double) PAGE_W / SCREEN_W;
    S.ptr_y = y * (double) PAGE_H / SCREEN_H;
    if (ev != PTR_MOVE && !S.user) S.user = 1;
    webr_pointer(ev == PTR_DOWN ? "down" : ev == PTR_UP ? "up" : "move", S.ptr_x, S.ptr_y);
    return 1;
}

/* Pointer hidden: end the page's hover */
void hbbweb_pointer_gone(void) {
    if (!S.running || !S.pointer || S.ptr_x < 0) return;
    S.ptr_x = S.ptr_y = -1;
    webr_pointer("leave", -1, -1);
}

/* Wheel with HbbTV open: never a channel change. Pages with pointer control
 * get it as a mouse wheel at the pointer position, otherwise it is up/down as in
 * TVF's lists - if the app has requested the arrow keys, otherwise nothing. The app
 * that the viewer is not in, and that does not want the arrows, leaves it to TVF */
int hbbweb_wheel(int dir) {
    if (!has_keys()) return 0;
    if (S.pointer && S.app.activated) {
        webr_scroll(dir, S.ptr_x >= 0 ? S.ptr_x : PAGE_W / 2.0, S.ptr_y >= 0 ? S.ptr_y : PAGE_H / 2.0);
        return 1;
    }
    int vk = dir > 0 ? 38 : 40;
    if (!wants(vk)) return S.user != 0;
    if (!S.user) S.user = 1;
    activate();
    webr_key(vk);
    return 1;
}

/* ---------------- Page messages (OIPF replacement) ---------------- */

static void launch_dvb(const char *url) {
    unsigned org = 0, id = 0;
    int n = 0;
    static const char base_url[] = "dvb://current.ait/";
    if (strncasecmp(url, base_url, sizeof(base_url) - 1) != 0 ||
        sscanf(url + sizeof(base_url) - 1, "%x.%x%n", &org, &id, &n) < 2) {
        mt_log("[hbbweb] %s: unknown", url);
        webr_eval("window.__tvfLoadError&&__tvfLoadError()");
        return;
    }
    n += (int) sizeof(base_url) - 1;
    const char *rest = url + n;
    const cJSON *hit = ait_find((int) org, (int) id);
    if (!hit || !startable(hit)) { /* the AIT has changed since the page has loaded */
        mt_log("[hbbweb] %s not in AIT", url);
        webr_eval("window.__tvfLoadError&&__tvfLoadError()");
        return;
    }
    /* append query/fragment of the DVB address */
    char target[URL_MAX];
    const char *base = jstr(hit, "url");
    if (rest[0] == '?' && strchr(base, '?')) snprintf(target, sizeof(target), "%s&%s", base, rest + 1);
    else if (rest[0] == '?' && strchr(base, '#')) {
        const char *hash = strchr(base, '#');
        snprintf(target, sizeof(target), "%.*s%s%s", (int) (hash - base), base, rest, hash);
    } else {
        snprintf(target, sizeof(target), "%s%s", base, rest);
    }
    mt_log("[hbbweb] %s -> %s", url, target);
    start_app(target, hit, 1);
}

/* Position of a page element (1280x720 view) -> video window 1920x1080 */
static void video_from(const cJSON *r) {
    double vw = jnum(r, "vw", 0), x = jnum(r, "x", 0), y = jnum(r, "y", 0), w = jnum(r, "w", 0), h = jnum(r, "h", 0);
    if (vw <= 0 || w <= 0 || w >= vw * 0.95) video(0, 0, 0, 0);
    else {
        double k = 1920.0 / vw;
        video((int) (x * k + 0.5), (int) (y * k + 0.5), (int) (w * k + 0.5), (int) (h * k + 0.5));
    }
}

/* The page's <video>/<audio> (media.js) */
static void on_media(const cJSON *m) {
    const char *op = jstr(m, "op");
    int id = (int) jnum(m, "id", 0);
    if (!op) return;
    if (!strcmp(op, "play")) {
        const char *u = jstr(m, "url");
        char lu[MT_URL];
        mt_log("[hbbweb] media: element %d plays %s", id, mt_log_url(u, lu));
        if (u) hbbmedia_play(id, u, jstr(m, "mime"), jnum(m, "time", 0));
        video_from(cJSON_GetObjectItemCaseSensitive(m, "rect"));
    } else if (!strcmp(op, "resume")) {
        mt_log("[hbbweb] media: element %d resume", id);
        hbbmedia_resume(id);
    } else if (!strcmp(op, "pause")) {
        mt_log("[hbbweb] media: element %d pause", id);
        hbbmedia_pause(id);
    } else if (!strcmp(op, "seek")) {
        mt_log("[hbbweb] media: element %d seek %.3f s", id, jnum(m, "time", 0));
        hbbmedia_seek(id, jnum(m, "time", 0));
    } else if (!strcmp(op, "stop")) {
        mt_log("[hbbweb] media: element %d stop", id);
        hbbmedia_stop(id);
    } else if (!strcmp(op, "rect")) {
        if (hbbmedia_active()) video_from(cJSON_GetObjectItemCaseSensitive(m, "rect"));
    }
}

/* Playback state to the page (hbbmedia -> media.js) */
void hbbweb_media_update(int id, const char *state, double time, double dur, int code) {
    if (!S.running || !webr_running()) return;
    char js[256];
    int o = snprintf(js, sizeof(js), "window.__tvfMedia&&__tvfMedia.update(%d,{", id);
    if (state) o += snprintf(js + o, sizeof(js) - (size_t) o, "state:'%s',code:%d,", state, code);
    if (time >= 0) o += snprintf(js + o, sizeof(js) - (size_t) o, "time:%.3f,", time);
    if (dur > 0) o += snprintf(js + o, sizeof(js) - (size_t) o, "duration:%.3f,", dur);
    snprintf(js + o, sizeof(js) - (size_t) o, "})");
    webr_eval(js);
}

/* ---------------- DRM (drm.js, dash.js replacement) ---------------- */

typedef struct {
    int gen;
    char id[24];
} drm_ctx;

static void drm_result(void *user, int code, const char *result_msg) {
    drm_ctx *c = user;
    if (c->gen == S.gen && S.running && webr_running()) {
        cJSON *a = cJSON_CreateString(c->id), *r = cJSON_CreateString(result_msg ? result_msg : "");
        char *as = cJSON_PrintUnformatted(a), *rs = cJSON_PrintUnformatted(r);
        size_t n = (as ? strlen(as) : 0) + (rs ? strlen(rs) : 0) + 96;
        char *js = malloc(n);
        if (js && as && rs) {
            snprintf(js, n, "window.__tvfDrm&&__tvfDrm.result(%s,%d,%s)", as, code, rs);
            webr_eval(js);
        }
        free(js);
        free(as);
        free(rs);
        cJSON_Delete(a);
        cJSON_Delete(r);
    }
    mt_log("[hbbweb] DRM message %s -> %d", c->id, code);
    free(c);
}

static void drm_rights(int state, const char *content_id) {
    mt_log("[hbbweb] DRM rights: state %d", state);
    if (!S.running || !webr_running()) return;
    cJSON *ci = cJSON_CreateString(content_id ? content_id : "");
    char *cs = cJSON_PrintUnformatted(ci);
    char js[512];
    snprintf(js, sizeof(js), "window.__tvfDrm&&__tvfDrm.rights(%d,%s,'')", state, cs ? cs : "''");
    webr_eval(js);
    free(cs);
    cJSON_Delete(ci);
}

/* The page's licence URL as an override on the DRM client (applies to the following
 * requests of the playback) */
static void drm_override(const char *la_url) {
    char x[2600];
    /* XML: escape & < > in the URL */
    char esc[2048];
    size_t o = 0;
    for (const char *p = la_url; *p && o + 6 < sizeof(esc); p++) {
        if (*p == '&') o += (size_t) snprintf(esc + o, sizeof(esc) - o, "&amp;");
        else if (*p == '<') o += (size_t) snprintf(esc + o, sizeof(esc) - o, "&lt;");
        else if (*p == '>') o += (size_t) snprintf(esc + o, sizeof(esc) - o, "&gt;");
        else esc[o++] = *p;
    }
    esc[o] = 0;
    snprintf(x, sizeof(x),
             "<PlayReadyInitiator xmlns=\"http://schemas.microsoft.com/DRM/2007/03/protocols/\">"
             "<LicenseServerUriOverride><LA_URL>%s</LA_URL></LicenseServerUriOverride></PlayReadyInitiator>",
             esc);
    hbbdrm_send(HBBDRM_INITIATOR, x, HBBDRM_PLAYREADY, NULL, NULL);
}

static void on_drm(const cJSON *m) {
    const char *op = jstr(m, "op");
    if (!op) return;
    g_drm_used = 1;
    hbbmedia_drm(1); /* subsequent playbacks with the PlayReady client */
    if (!strcmp(op, "send")) {
        drm_ctx *c = calloc(1, sizeof(*c));
        if (!c) return;
        c->gen = S.gen;
        snprintf(c->id, sizeof(c->id), "%s", jstr(m, "id") ? jstr(m, "id") : "");
        const char *msg = jstr(m, "msg");
        mt_log("[hbbweb] DRM agent: %s (%zu bytes)", jstr(m, "msgType") ? jstr(m, "msgType") : "", msg ? strlen(msg) : 0);
        hbbdrm_send(jstr(m, "msgType"), msg, jstr(m, "systemId"), drm_result, c);
    } else if (!strcmp(op, "protection")) {
        /* dash.js setProtectionData: {"com.microsoft.playready": {serverURL, httpRequestHeaders}} */
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(m, "data"), *pr = NULL, *k;
        cJSON_ArrayForEach(k, d) {
            if (k->string && strstr(k->string, "playready")) pr = k;
        }
        const char *url = pr ? (jstr(pr, "serverURL") ? jstr(pr, "serverURL") : jstr(pr, "laURL")) : NULL;
        const cJSON *hd = pr ? cJSON_GetObjectItemCaseSensitive(pr, "httpRequestHeaders") : NULL;
        char lu[MT_URL];
        mt_log("[hbbweb] page DRM data: PlayReady %s%s", mt_log_url(url, lu),
               cJSON_GetArraySize(hd) ? " (with headers - not supported)" : "");
        if (url) drm_override(url);
    }
}

/* video/broadcast of the page: the TV picture on or off */
static void on_broadcast(const cJSON *m) {
    int on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "on"));
    const char *why = jstr(m, "why") ? jstr(m, "why") : "-";
    int returned = !strcmp(why, "release") || !strcmp(why, "new page"), tuned = !strcmp(why, "setChannel");
    mt_log("[hbbweb] page %s the TV picture (%s)", returned ? "returns" : on ? "shows" : "stops", why);
    /* an app that has not come from an AIT ends when it selects a channel (TS 102 796 6.2.2.6) */
    if (tuned && S.app.org < 0) {
        hbbweb_close("app selects the channel");
        return;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "independent"))) set_independent(1);
    else if (tuned) set_independent(0);
    else if (S.app.independent) return; /* the script of the page did not know yet */
    if (act.broadcast) act.broadcast(on, returned);
    S.bc_wait = on && !returned;
}

static void on_msg(const cJSON *m) {
    const char *type = jstr(m, "type");
    if (!type || !S.running) return;
    /* each message carries the number of the app (user_script) */
    int n = (int) jnum(m, "app", 0);
    if (S.starting && n == S.next.n && !strcmp(type, "hbbtv-page")) take_over();
    if (n != S.app.n) return; /* it has ended */
    /* about the app that this one has just started */
    if (jtrue(m, "other")) {
        int show = !strcmp(type, "hbbtv-show");
        if (S.starting && (show || !strcmp(type, "hbbtv-hide"))) {
            S.next.shown = show;
            S.next.says = 1;
        }
        return;
    }
    /* What it wants from the channel has to wait until it is certain that it goes on on the new one */
    if (V.moved && (!strcmp(type, "tvf-media") || !strcmp(type, "hbbtv-launch") || !strcmp(type, "hbbtv-broadcast") ||
                    !strcmp(type, "hbbtv-step") || !strcmp(type, "hbbtv-component") || !strcmp(type, "hbbtv-volume"))) {
        if (!V.held) V.held = cJSON_CreateArray();
        cJSON_AddItemToArray(V.held, cJSON_Duplicate(m, 1));
        return;
    }
    if (!strcmp(type, "tvf-media")) {
        on_media(m);
        return;
    }
    if (!strcmp(type, "tvf-drm")) {
        on_drm(m);
        return;
    }
    if (!strcmp(type, "hbbtv-launch")) {
        const char *u = jstr(m, "url");
        if (S.user == 2) S.user = 1; /* what the viewer has opened from it is opened */
        if (u && strlen(u) >= URL_MAX) webr_eval("window.__tvfLoadError&&__tvfLoadError()");
        else if (u && !strncasecmp(u, "dvb:", 4)) launch_dvb(u);
        else if (u && (!strncasecmp(u, "http:", 5) || !strncasecmp(u, "https:", 6))) start_app(u, NULL, 1);
    } else if (!strcmp(type, "hbbtv-broadcast")) {
        on_broadcast(m);
    } else if (!strcmp(type, "hbbtv-step") && !S.app.independent) {
        int dir = (int) jnum(m, "dir", 0);
        mt_log("[hbbweb] page changes the channel (%+d)", dir);
        if (dir && act.step) act.step(dir);
    } else if (!strcmp(type, "hbbtv-component") && !S.app.independent) {
        int kind = (int) jnum(m, "kind", -1), index = (int) jnum(m, "index", -1);
        int on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "on"));
        mt_log("[hbbweb] page %s component kind %d index %d%s%s", on ? "selects" : "unselects", kind, index,
               jstr(m, "sub") ? " sub " : "", jstr(m, "sub") ? jstr(m, "sub") : "");
        if (act.component) act.component(kind, index, jstr(m, "sub"), on);
    } else if (!strcmp(type, "hbbtv-volume") && !S.app.independent) {
        volume((int) jnum(m, "percent", 100));
    } else if (!strcmp(type, "hbbtv-streamevent")) {
        /* the page registers for a stream event (polyfill.js) - for the log */
        mt_log("[hbbweb] stream event '%s' of %s: %s (tag %d, event %d)", jstr(m, "name") ? jstr(m, "name") : "",
               jstr(m, "url") ? jstr(m, "url") : "-", jstr(m, "state") ? jstr(m, "state") : "-",
               (int) jnum(m, "tag", -1), (int) jnum(m, "id", -1));
    } else if (!strcmp(type, "hbbtv-exit")) {
        if (S.starting) { /* the one that it has started takes its place */
            S.app.gone = 1;
            return;
        }
        count_life(0);
        hbbweb_close("app exits");
    } else if (!strcmp(type, "hbbtv-video") && !hbbmedia_active()) {
        video_from(m);
    } else if (!strcmp(type, "hbbtv-media")) {
        /* replacement's message; playback goes via tvf-media (media.js) */
        mt_log("[hbbweb] page %s", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "playing")) ? "playing" : "stopped");
    } else if (!strcmp(type, "hbbtv-show")) {
        mt_log("[hbbweb] app shows itself");
        S.app.says = 1;
        if (S.app.shown) return;
        S.app.shown = 1;
        S.hidden_at = 0;
        script_later();
        webr_visible(1);
        apply_video();
        show_app();
    } else if (!strcmp(type, "hbbtv-hide")) {
        mt_log("[hbbweb] app hides itself");
        S.app.says = 1;
        if (!S.app.shown) return;
        /* It keeps running and may show itself again (OIPF DAE 4.4.6), usually on Red */
        S.hidden_at = SDL_GetTicks() | 1;
        S.app.shown = S.user = 0;
        script_later();
        show_layer(0);
        webr_visible(0);
        act.video(0, 0, 0, 0);
    } else if (!strcmp(type, "hbbtv-keyset")) {
        S.app.keyset = (int) jnum(m, "value", 0);
        S.app.keyset_set = 1;
        mt_log("[hbbweb] keyset 0x%X", S.app.keyset);
        script_later();
    } else if (!strcmp(type, "hbbtv-page")) {
        S.pointer = 0;
        S.bc_wait = 0;
        volume(100); /* its video/broadcast objects are new */
        new_lists();
        labels_reset();
        S.shows.next = S.shows.sent = 0;
    } else if (!strcmp(type, "hbbtv-loaded")) {
        S.loaded = 1;
        S.pointer = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "pointer"));
        mt_log("[hbbweb] page with OIPF replacement %s, keyset %s0x%X", jstr(m, "url") ? jstr(m, "url") : "",
               S.app.keyset_set ? "" : "(default) ", keyset());
    } else if (!strcmp(type, "hbbtv-labels")) {
        labels_result(m);
    } else if (!strcmp(type, "hbbtv-shows")) {
        shows_result(m);
    } else if (!strcmp(type, "hbbtv-pointer")) {
        S.pointer = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "on"));
        mt_log("[hbbweb] pointer control %s", S.pointer ? "on" : "off");
    }
}

static void on_event(const cJSON *ev) {
    const char *e = jstr(ev, "event");
    if (!e) return;
    /* a late event about the previous page says nothing about this one */
    int load = (int) jnum(ev, "load", 0);
    if (load && load != S.load) {
        mt_log("[hbbweb] %s about an earlier page: %s", e, jstr(ev, "url") ? jstr(ev, "url") : "");
        return;
    }
    if (!S.running && (!strcmp(e, "loaded") || !strcmp(e, "loadFailed") || !strcmp(e, "crashed"))) S.blank_at = 0;
    if (!strcmp(e, "msg")) {
        on_msg(cJSON_GetObjectItemCaseSensitive(ev, "data"));
    } else if (!strcmp(e, "console")) {
        mt_log("[web:js] %.1900s", jstr(ev, "text") ? jstr(ev, "text") : "");
    } else if (!strcmp(e, "loaded")) {
        int status = (int) jnum(ev, "status", 0);
        mt_log("[hbbweb] loaded %s (%d)", jstr(ev, "url") ? jstr(ev, "url") : "", status);
        if (!S.running) return;
        if (S.starting) take_over();
        snprintf(S.page, sizeof(S.page), "%s", jstr(ev, "url") ? jstr(ev, "url") : "");
        /* An app whose first page is an error page has not loaded. Later, an error without a page
         * would leave the viewer with an invisible one that takes the keys. This is also how the
         * relay reports that it cannot reach the server */
        if (status >= 400 && (!S.app.loaded || jnum(ev, "size", -1) == 0))
            failed(_("HbbTV page not reachable"), "load error", 0);
        else {
            S.app.loaded = 1;
            if (S.red && S.loaded) hbbweb_open(); /* Red was pressed meanwhile */
        }
    } else if (!strcmp(e, "loadFailed")) {
        const char *err = jstr(ev, "error"), *u = jstr(ev, "url");
        mt_log("[hbbweb] load error %s: %s", u ? u : "", err ? err : "");
        /* The bundle released with TVF 1.0.0 (without "load") also reports the
         * rejected first response of an HbbTV page (content type), which is not
         * an error */
        if (load || (!S.layer && u && !strcmp(u, S.app.url) && err && !strstr(err, "interrupted")))
            failed(_("HbbTV page not reachable"), "load error", !jtrue(ev, "gone"));
    } else if (!strcmp(e, "tlsError")) {
        mt_log("[hbbweb] TLS error %s (flags %d)", jstr(ev, "url") ? jstr(ev, "url") : "", (int) jnum(ev, "flags", 0));
        failed(_("HbbTV: invalid certificate"), "TLS", !jtrue(ev, "gone")); /* (a browser may show its own page for it) */
    } else if (!strcmp(e, "crashed")) {
        mt_log("[hbbweb] WebProcess gone (%s)", jstr(ev, "reason") ? jstr(ev, "reason") : "?");
        failed(_("HbbTV crashed"), "crash", 0);
    } else if (!strcmp(e, "exit")) {
        if (V.wanted) osd_message(_("HbbTV renderer stopped"), 3000, 1);
        int needed = S.running || V.wanted;
        failed(_("HbbTV renderer stopped"), "helper exited", 0);
        if (needed) V.check = V.wanted = 0; /* not again and again */
        S.blank_at = 0;
    }
}

/* Script from the package (res/hbbtv), NULL if it is missing */
static char *load_text(const char *path) {
    FILE *f = path && path[0] ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    char *t = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        t = n > 0 ? malloc((size_t) n + 1) : NULL;
        if (t && fread(t, 1, (size_t) n, f) == (size_t) n) t[n] = 0;
        else {
            free(t);
            t = NULL;
        }
    }
    fclose(f);
    return t;
}

void hbbweb_init(const hbbweb_cfg *c, const hbbweb_actions *a, void (*wake)(void)) {
    cfg = *c;
    act = *a;
    g_media_js = load_text(cfg.media_js);
    if (!g_media_js) mt_log("[hbbweb] %s missing - no media playback", cfg.media_js);
    g_drm_js = load_text(cfg.drm_js);
    if (!g_drm_js) mt_log("[hbbweb] %s missing - no DRM agent", cfg.drm_js);
    g_ttml_js = load_text(cfg.ttml_js);
    g_labels_js = load_text(cfg.labels_js);
    g_polyfill = load_text(cfg.polyfill);
    if (!g_polyfill) mt_log("[hbbweb] %s missing - no OIPF replacement", cfg.polyfill);
    /* Renderer capabilities, one per line in <bundle>/features:
     * video-hole = an element with the tvf-hole attribute and its own layer
     * punches a hole for the video plane in the compositor (WebKit patch 0008).
     * If it is missing (older bundle), media.js approximates the hole via clip-path. */
    if (cfg.bundle[0]) {
        char fp[300];
        snprintf(fp, sizeof(fp), "%s/features", cfg.bundle);
        FILE *f = fopen(fp, "r");
        if (f) {
            char line[64];
            while (fgets(line, sizeof(line), f)) {
                if (!strncmp(line, "video-hole", 10)) g_hole = 1;
                if (!strncmp(line, "media", 5) && (line[5] == '\n' || !line[5])) g_can_media = 1;
                if (!strncmp(line, "eme", 3) && (line[3] == '\n' || !line[3])) g_can_eme = 1;
            }
            fclose(f);
        }
    }
    hbbdrm_on_rights(drm_rights);
    static const webr_actions wa = {on_event, on_frame};
    webr_init(&wa, wake);
    choose_player();
    mt_log("[hbbweb] renderer %s (video hole %s, media %s%s), proxy %s", cfg.bundle,
           g_hole ? "in compositor" : "via clip-path",
           g_native ? "in WebKit -> TV decoder" : g_can_media ? "via media.js (WebKit capable)" : "via media.js",
           g_native && g_eme ? ", EME via the TV's CDMs" : "", cfg.proxy[0] ? cfg.proxy : "direct");
}

void hbbweb_set_player(hbbweb_player player) {
    cfg.player = player;
    if (!S.running) choose_player();
}

/* HbbTV stream events of the channel (sidedata.c) to the page's listeners
 * (polyfill.js __tvfSE), whether it is visible or not */
static void stream_events(void) {
    sidedata_stream_event ev;
    while (sidedata_stream_event_next(&ev)) {
        if (!S.running || V.moved) continue;
        char js[64 + 2 * sizeof(ev.data)];
        int o = snprintf(js, sizeof(js), "window.__tvfSE&&__tvfSE(%d,%d,%llu,'", ev.component_tag, ev.event_id, ev.npt);
        for (int i = 0; i < ev.len && o + 3 < (int) sizeof(js); i++) o += snprintf(js + o, sizeof(js) - (size_t) o, "%02x", ev.data[i]);
        snprintf(js + o, sizeof(js) - (size_t) o, "')");
        webr_eval(js);
    }
}

/* the page gets the components and the events of the channel again when they have changed */
static void update_list(char *(*get)(void), char **last, const char *fn) {
    char *s = get ? get() : NULL;
    if (!s || (*last && !strcmp(s, *last))) {
        free(s);
        return;
    }
    size_t n = strlen(s) + 2 * strlen(fn) + 16;
    char *js = malloc(n);
    if (js) {
        snprintf(js, n, "window.%s&&%s(%s)", fn, fn, s);
        webr_eval(js);
    }
    free(js);
    if (*last) script_later(); /* the next page of the app starts with it */
    free(*last);
    *last = s;
}

#define LISTS_MS 2000

static void update_lists(void) {
    uint32_t now = SDL_GetTicks();
    if (!S.running || S.app.independent || V.given || V.moved || (int32_t) (now - S.lists_at) < 0) return;
    S.lists_at = now + LISTS_MS;
    update_list(act.components, &S.components, "__tvfComponents");
    update_list(act.programmes, &S.programmes, "__tvfProgrammes");
}

void hbbweb_video_back(void) {
    if (S.running) apply_video();
}

void hbbweb_poll(void) {
    webr_poll();
    /* It has hidden itself: its video would have to run on unseen, and without the TV picture (TS 102 796
     * A.2.14). Most of them stop it in the same moment, which takes a little until it has arrived here */
    if (S.hidden_at && (int32_t) (SDL_GetTicks() - S.hidden_at) > HIDDEN_MS) {
        S.hidden_at = 0;
        if (hbbmedia_active() || webmedia_active()) {
            count_life(0);
            hbbweb_close("app hides itself during its video");
        }
    }
    lifecycle();
    update_focus();
    stream_events();
    update_lists();
    if (S.bc_wait && S.running && act.broadcast_shown()) {
        S.bc_wait = 0;
        webr_eval("window.__tvfBC&&__tvfBC()");
    }
    labels_poll();
    shows_poll();
    if (S.script_at && S.running && (int32_t) (SDL_GetTicks() - S.script_at) >= 0) set_user_script();
}
