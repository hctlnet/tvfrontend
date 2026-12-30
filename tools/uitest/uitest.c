/* SPDX-License-Identifier: GPL-3.0-or-later */
/* PC test of the TVF UI (tools/uitest/build.sh): LVGL renders into a buffer that is saved as
 * PNG (over a stand-in "video"). Keys from argv.
 *   uitest <res> <grid.json> <out-prefix> [step ...]
 * Step: key name (UP DOWN LEFT RIGHT OK BACK RED GREEN YELLOW BLUE CH+ CH-),
 * "open", "osd", "settings", "shot" (write PNG), D0..D9 digits; "oklong" OK held in the guide (the regions
 * of a channel are made up from its programmes); "radio" shows
 * the radio screen (logo from $RADIO_LOGO, an http URL), "slide:<file>" a slide of the slideshow in it, "radio0" without a
 * logo and a programme, "radio1" also without them but with RadioText, "saver1"/"saver2" the screen protection,
 * "radiopty1".."radiopty3" the programme type (PTY, with PTYN, an alarm),
 * "radiolong1".."radiolong3" texts too long for a line, "radioplus1"/"radioplus2" the song of RT+ (the
 * RadioText not shown / shown under it),
 * "skip:<ms>" moves the clock ahead (the radio card moves
 * every minute), "svc:<file>" opens the service list with the data of mksvc.py
 * (keys then go to it). "server" opens the page for reception and scan with the tvheadend of $UITEST_TVH
 * (host:port[:user:password]; faketvh.py is one with made-up data) and the positioner of $UITEST_DISH, "dish" shows
 * the small dish over the picture while the positioner turns it. "wheel:1"/"wheel:-1" turns the wheel of the remote,
 * "pause:1"/"pause:0" is TVF going to the background and coming back, "live:1"/"live:0" says whether the live picture of
 * this TV takes a tuner (the page then stops it before it takes one itself). "search" opens the search, "search:<title>"
 * the other showings of a title (keys then go to it), "found" is the reply, from the programmes of the grid. */
#include "i18n.h"
#include "choice.h"
#include "dish.h"
#include "epg.h"
#include "fetch.h"
#include "info.h"
#include "recdlg.h"
#include "recbrowser.h"
#include "search.h"
#include "server.h"
#include "settings.h"
#include "svclist.h"
#include "keys.h"
#include "log.h"
#include "osd.h"
#include "prefs.h"
#include "skin.h"
#include "tvhapi.h"
#include "radio.h"
#include "saver.h"
#include "ui.h"
#include "lodepng.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define W 1920
#define H 1080
static uint8_t *fb;
static int shots;
static const char *prefix;

static uint32_t skew; /* "skip:<ms>": the clock jumps ahead */
/* UITEST_SIM=1: a clock of its own that only pump() moves - the same pictures at every run */
static int sim;
static uint32_t sim_ms;
static uint32_t tick(void) {
    if (sim) return sim_ms + skew;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000 + ts.tv_nsec / 1000000) + skew;
}
static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px) { (void) a; (void) px; lv_display_flush_ready(d); }
static void req(long s, long d) { printf("-> grid request start=%ld dur=%ld\n", s, d); }
static void tune(int ch, const char *region) { printf("-> tune %d %s\n", ch, region ? region : "-"); }
static void rec(int ch, const char *region, double ev) {
    printf("-> record %d %s %.0f\n", ch, region ? region : "-", ev);
}
static void restart(void) { printf("-> restart\n"); }
/* the regions of a channel: made up from its programmes, some of them regional */
static cJSON *g_grid;
static cJSON *regions(int ch, long start, long dur) {
    static const char *const name[] = {"Wien", "Tirol", "Steiermark"};
    const cJSON *c, *src = NULL;
    (void) start;
    (void) dur;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(g_grid, "channels"))
        if ((int) cJSON_GetObjectItem(c, "id")->valuedouble == ch) src = c;
    if (!src) return NULL;
    cJSON *out = cJSON_CreateArray();
    for (int i = 0; i < 3; i++) {
        cJSON *r = cJSON_CreateObject(), *b;
        int k = 0;
        cJSON_AddNumberToObject(r, "id", ch);
        cJSON_AddStringToObject(r, "region", name[i]);
        cJSON_AddBoolToObject(r, "chosen", i == 1);
        cJSON *bs = cJSON_Duplicate(cJSON_GetObjectItem(src, "broadcasts"), 1);
        cJSON_ArrayForEach(b, bs) {
            cJSON_DeleteItemFromObject(b, "regional");
            if ((k++ + i) % 3 == 0) cJSON_AddBoolToObject(b, "regional", 1);
        }
        cJSON_AddItemToObject(r, "broadcasts", bs);
        cJSON_AddItemToArray(out, r);
    }
    printf("-> regions %d\n", ch);
    return out;
}
/* server search: two servers at once (documentation addresses) */
static void find(void) {
    static const settings_server s[] = {{"Tvheadend \xE2\x80\x93 server (192.0.2.10)", "192.0.2.10", 9981, 9982},
                                        {"Tvheadend #2 \xE2\x80\x93 backup (192.0.2.11)", "192.0.2.11", 9991, 9992}};
    printf("-> find\n");
    settings_servers(s, 2);
}
static void current(const char *key, char *out, size_t n) {
    static const char *const v[][2] = {
        {"tvh.host", "192.0.2.10"},    {"tvh.http_port", "9981"}, {"tvh.htsp_port", "9982"},
        {"tvh.user", "tvf"},           {"tvh.pass", "example-pass"},
        {"hbbtv.egress", "rules"},
        {"ui.lang", "auto"}, {"ui.size", "normal"}, {"ui.guide_span", "3"}, {"ui.skin", "classic"},           {"ui.saver_dim", "1"},     {"ui.saver_dark", "5"}, {"ui.saver_black", "clock"},
        {"kore.name", "TVF"},
        {"kore.http_port", "8080"}, {"kore.tcp_port", "0"}};
    out[0] = 0;
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++)
        if (!strcmp(v[i][0], key)) snprintf(out, n, "%s", v[i][1]);
    const cJSON *p = getenv("UITEST_PREFS") ? prefs_get(key) : NULL; /* what was stored */
    if (cJSON_IsString(p)) snprintf(out, n, "%s", p->valuestring);
}

static void pump(int ms) {
    uint32_t end = tick() + (uint32_t) ms;
    while ((int32_t) (end - tick()) > 0) {
        ui_poll();
        fetch_poll();
        radio_tick();
        lv_timer_handler();
        if (sim) sim_ms += 5;
        else usleep(5000);
    }
}

static void shot(void) {
    lv_refr_now(NULL);
    uint8_t *rgba = malloc((size_t) W * H * 4);
    for (size_t i = 0; i < (size_t) W * H; i++) {
        /* stand-in video: gradient, the UI on top of it (ARGB8888 = B,G,R,A) */
        int x = (int) (i % W), y = (int) (i / W);
        int vr = 40 + x * 120 / W, vg = 70 + y * 100 / H, vb = 110;
        int a = fb[i * 4 + 3];
        rgba[i * 4 + 0] = (uint8_t) ((fb[i * 4 + 2] * a + vr * (255 - a)) / 255);
        rgba[i * 4 + 1] = (uint8_t) ((fb[i * 4 + 1] * a + vg * (255 - a)) / 255);
        rgba[i * 4 + 2] = (uint8_t) ((fb[i * 4 + 0] * a + vb * (255 - a)) / 255);
        rgba[i * 4 + 3] = 255;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s%02d.png", prefix, shots++);
    unsigned char *png = NULL;
    size_t plen = 0;
    unsigned err = lodepng_encode32(&png, &plen, rgba, W, H);
    FILE *f = err ? NULL : fopen(path, "wb");
    if (f) {
        fwrite(png, 1, plen, f);
        fclose(f);
    }
    printf("PNG %s %s\n", path, err ? lodepng_error_text(err) : "ok");
    lv_free(png);
    free(rgba);
}

static int keyval(const char *s) {
    static const struct { const char *n; int k; } m[] = {
        {"UP", KEY_UP}, {"DOWN", KEY_DOWN}, {"LEFT", KEY_LEFT}, {"RIGHT", KEY_RIGHT}, {"OK", KEY_OK},
        {"BACK", KEY_BACK}, {"RED", KEY_RED}, {"GREEN", KEY_GREEN}, {"YELLOW", KEY_YELLOW},
        {"BLUE", KEY_BLUE}, {"CH+", KEY_CH_UP}, {"CH-", KEY_CH_DOWN}, {"INFO", KEY_INFO}};
    if (s[0] == 'D' && s[1] >= '0' && s[1] <= '9' && !s[2]) return KEY_DIGIT0 + (s[1] - '0');
    for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++)
        if (!strcmp(m[i].n, s)) return m[i].k;
    return KEY_NONE;
}

/* the search: what the grid has, and the timers that "record" makes. The reply comes with the next step */
static char find_text[256];
static int find_all;
static double timer_of; /* a programme with a timer */
static void find_start(const char *text, int all) {
    printf("-> search \"%s\" %s\n", text ? text : "", all ? "in all texts" : "in titles");
    snprintf(find_text, sizeof(find_text), "%s", text ? text : "");
    find_all = all;
}
static int by_start(const void *a, const void *b) {
    double x = cJSON_GetObjectItem(*(cJSON *const *) a, "start")->valuedouble;
    double y = cJSON_GetObjectItem(*(cJSON *const *) b, "start")->valuedouble;
    return x < y ? -1 : x > y;
}
static void find_reply(const cJSON *grid) {
    if (!find_text[0]) return;
    static cJSON *hit[5000];
    int n = 0;
    const cJSON *c, *b;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(grid, "channels"))
        cJSON_ArrayForEach(b, cJSON_GetObjectItem(c, "broadcasts")) {
            const cJSON *t = cJSON_GetObjectItem(b, "title"), *p = cJSON_GetObjectItem(b, "plot");
            int in = (t && strcasestr(t->valuestring, find_text)) ||
                     (find_all && cJSON_IsString(p) && strcasestr(p->valuestring, find_text));
            if (!in || n == 5000 || cJSON_GetObjectItem(b, "stop")->valuedouble < time(NULL)) continue;
            cJSON *e = hit[n++] = cJSON_Duplicate(b, 1);
            cJSON_AddNumberToObject(e, "channel", cJSON_GetObjectItem(c, "id")->valuedouble);
            cJSON_AddStringToObject(e, "name", cJSON_GetObjectItem(c, "name")->valuestring);
            cJSON_AddStringToObject(e, "icon", cJSON_GetObjectItem(c, "icon")->valuestring);
            if (cJSON_GetObjectItem(e, "id")->valuedouble == timer_of)
                cJSON_ReplaceItemInObject(e, "rec", cJSON_CreateString("scheduled"));
        }
    qsort(hit, (size_t) n, sizeof(*hit), by_start);
    cJSON *j = cJSON_CreateObject(), *l = cJSON_AddArrayToObject(j, "events");
    cJSON_AddStringToObject(j, "text", find_text);
    cJSON_AddNumberToObject(j, "total", n);
    if (!strcmp(find_text, "error")) cJSON_AddStringToObject(j, "error", "Invalid arguments");
    for (int i = 0; i < n; i++)
        if (i < 200) cJSON_AddItemToArray(l, hit[i]);
        else cJSON_Delete(hit[i]);
    printf("-> found %d\n", n);
    search_on_found(j);
}
static void find_tune(int channel) { printf("-> tune %d\n", channel); }
static void find_action(const char *action, const cJSON *b, int channel, const char *region) {
    (void) region;
    printf("-> %s \"%s\" on %d\n", action, cJSON_GetObjectItem(b, "title")->valuestring, channel);
    timer_of = !strcmp(action, "record") ? cJSON_GetObjectItem(b, "id")->valuedouble : 0;
}
static void other_showings(const char *title) {
    recdlg_close();
    search_open(title);
}

/* the service list: the replies come at once from the file of mksvc.py */
static cJSON *svc_doc;
static void svc_sources(void) { svclist_on_sources(cJSON_Duplicate(cJSON_GetObjectItem(svc_doc, "sources"), 1)); }
static void svc_services(const char *orbital, const char *network) {
    printf("request services %s %s\n", orbital ? orbital : "-", network ? network : "-");
    /* (the file has one position: it answers for whichever is asked) */
    cJSON *d = cJSON_Duplicate(cJSON_GetObjectItem(svc_doc, "services"), 1);
    cJSON_DeleteItemFromObject(d, "orbital");
    if (orbital) cJSON_AddStringToObject(d, "orbital", orbital);
    if (network) cJSON_AddStringToObject(d, "network", network);
    svclist_on_services(d);
}
static void svc_bouquets(const char *orbital) {
    printf("request bouquets %s\n", orbital ? orbital : "-");
    svclist_on_bouquets(cJSON_Duplicate(cJSON_GetObjectItem(svc_doc, "bouquets"), 1));
}
static void svc_play(const char *id, const char *name) { printf("play service %s \"%s\"\n", id, name); }
static void svc_add(const char *id, const char *name) { printf("make channel of %s \"%s\"\n", id, name); }

/* UITEST_KEYBOARD: language of the TV's keyboard */
static void keyboard(char *out, size_t n) {
    const char *l = getenv("UITEST_KEYBOARD");
    snprintf(out, n, "%s", l ? l : "");
}

static void guide(int on, int grid) {
    if (!on) {
        epg_close();
        return;
    }
    epg_open(1);
    epg_view(grid);
}

/* the live picture of this TV ("live:1": it takes a tuner) */
static int live;
static int live_on(void) { return live == 1; }
static void live_hold(int hold) {
    if (hold ? live != 1 : live != 2) return;
    live = hold ? 2 : 1;
    printf("live picture %s\n", hold ? "stopped" : "again");
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    prefix = argv[3];
    sim = getenv("UITEST_SIM") != NULL;
    lv_init();
    lv_tick_set_cb(tick);
    fb = calloc((size_t) W * H, 4);
    lv_display_t *d = lv_display_create(W, H);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(d, fb, NULL, W * H * 4, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(d, flush);
    lv_obj_set_style_bg_opa(lv_screen_active(), LV_OPA_TRANSP, 0);
    if (getenv("UITEST_PREFS")) prefs_init(getenv("UITEST_PREFS")); /* a directory for the settings ($HOME goes first) */
    if (getenv("UITEST_LANG")) i18n_init(argv[1], getenv("UITEST_LANG")); /* "de": the texts of that language */
    ui_res_init(argv[1], NULL);
    radio_init();
    osd_init();
    epg_actions a = {req, tune, rec, regions};
    epg_init(&a);
    recdlg_actions ra = {NULL, NULL, other_showings};
    recdlg_init(&ra);
    recbrowser_actions rba = {NULL, NULL, NULL, NULL};
    recbrowser_init(&rba);
    svclist_actions sla = {svc_sources, svc_services, svc_bouquets, svc_play, svc_add};
    svclist_init(&sla);
    search_actions sea = {find_start, find_tune, find_action, keyboard};
    search_init(&sea);
    choice_init();
    info_init();
    settings_actions sta = {restart, current, find, guide, keyboard, server_open};
    settings_init(&sta);
    {
        char t[256], *part[4] = {NULL, NULL, NULL, NULL}, *sv = NULL;
        snprintf(t, sizeof(t), "%s", getenv("UITEST_TVH") ? getenv("UITEST_TVH") : "");
        char *p = strtok_r(t, ":", &sv);
        for (int i = 0; i < 4 && p; i++, p = strtok_r(NULL, ":", &sv)) part[i] = p;
        tvhapi_init(part[0], part[1], part[2], part[3]);
        dish_init(getenv("UITEST_DISH"));
        static const server_actions sva = {svc_play, svc_add, settings_return, live_on, live_hold, keyboard};
        server_init(&sva);
    }
    saver_init();

    FILE *f = fopen(argv[2], "rb");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t) n + 1);
    fread(buf, 1, (size_t) n, f);
    buf[n] = 0;
    fclose(f);
    cJSON *msg = cJSON_Parse(buf);
    int cur = (int) cJSON_GetObjectItem(msg, "currentChannel")->valuedouble;

    for (int i = 4; i < argc; i++) {
        const char *s = argv[i];
        if (!strcmp(s, "oklong")) { /* OK held in the guide: the regions of the channel, or record */
            printf("oklong -> %d\n", epg_ok_long());
        } else if (!strncmp(s, "live:", 5)) { /* the live picture takes a tuner (1) or not */
            live = atoi(s + 5);
        } else if (!strcmp(s, "open")) {
            g_grid = msg;
            epg_open(cur);
            uint32_t t0 = tick();
            epg_on_grid(cJSON_Duplicate(msg, 1));
            printf("epg_on_grid %u ms\n", tick() - t0);
        } else if (!strcmp(s, "choice")) {
            const char *l[] = {"Deutsch (Dolby Digital)", "Englisch (Dolby Digital)", "Audiodeskription (Stereo)"};
            choice_open("Tonspur", l, 3, 0, 0, NULL, NULL);
        } else if (!strcmp(s, "recs")) {
            FILE *rf = fopen("recs.json", "rb");
            static char rb[4 * 1024 * 1024];
            size_t rn = fread(rb, 1, sizeof(rb) - 1, rf);
            fclose(rf);
            rb[rn] = 0;
            cJSON *rj = cJSON_Parse(rb);
            recbrowser_open(NULL);
            recbrowser_on_recordings(cJSON_DetachItemFromObject(rj, "recordings"));
            recbrowser_on_timers(cJSON_DetachItemFromObject(rj, "timers"));
            cJSON_Delete(rj);
        } else if (!strcmp(s, "rec")) {
            cJSON *ch = cJSON_GetArrayItem(cJSON_GetObjectItem(msg, "channels"), 1);
            cJSON *m = cJSON_CreateObject();
            cJSON_AddNumberToObject(m, "channel", cJSON_GetObjectItem(ch, "id")->valuedouble);
            cJSON_AddStringToObject(m, "name", cJSON_GetObjectItem(ch, "name")->valuestring);
            cJSON_AddStringToObject(m, "icon", cJSON_GetObjectItem(ch, "icon")->valuestring);
            cJSON_AddItemToObject(m, "broadcasts", cJSON_Duplicate(cJSON_GetObjectItem(ch, "broadcasts"), 1));
            recdlg_open((int) cJSON_GetObjectItem(ch, "id")->valuedouble, NULL, 0);
            recdlg_on_schedule(m);
        } else if (!strncmp(s, "search", 6)) {
            search_open(s[6] == ':' ? s + 7 : NULL);
        } else if (!strcmp(s, "found")) {
            find_reply(msg);
        } else if (!strcmp(s, "server")) {
            server_open();
        } else if (!strcmp(s, "dish")) {
            dish_overlay(DISH_LIVE, 1);
        } else if (!strcmp(s, "settings")) {
            settings_open();
        } else if (!strncmp(s, "getset", 6)) { /* the settings as a remote gets them; "getset:de": in that language */
            cJSON *g = settings_get(s[6] == ':' ? s + 7 : NULL);
            char *t = cJSON_PrintUnformatted(g);
            printf("-> settings %s\n", t);
            free(t);
            cJSON_Delete(g);
        } else if (!strncmp(s, "set:", 4)) { /* set:{"ui.skin":"glass"}: store some as a remote does */
            char err[120] = "";
            cJSON *v = cJSON_Parse(s + 4);
            int r = settings_set(v, err, sizeof(err));
            printf("-> set %d restart %d %s\n", r, settings_restart_due(), err);
            cJSON_Delete(v);
        } else if (!strncmp(s, "info", 4)) { /* "info"; "infolong": texts of some length (image and logo from $UITEST_IMAGE, $UITEST_LOGO) */
            /* info window with reception rows (example values) */
            info_data d;
            memset(&d, 0, sizeof(d));
            d.number = 1;
            snprintf(d.channel, sizeof(d.channel), "ORF1 HD");
            d.have_now = d.have_next = 1;
            d.now.start = time(NULL) - 1200;
            d.now.stop = time(NULL) + 1800;
            snprintf(d.now.title, sizeof(d.now.title), "Zeit im Bild");
            snprintf(d.now.meta, sizeof(d.now.meta), "Nachrichten \xC2\xB7 30 min");
            snprintf(d.now.text, sizeof(d.now.text), "Die wichtigsten Nachrichten des Tages aus dem In- und Ausland.");
            d.next.start = d.now.stop;
            d.next.stop = d.now.stop + 3000;
            snprintf(d.next.title, sizeof(d.next.title), "Wetter");
            if (!strcmp(s, "infolong")) {
                snprintf(d.now.title, sizeof(d.now.title), "Universum: Das Meer der Mitte - eine Reise von Gibraltar bis an den Bosporus");
                snprintf(d.now.subtitle, sizeof(d.now.subtitle), "Dokumentation, A/F 2024, Altersfreigabe: ab 6. Die K\xC3\xBCste und das tiefe Wasser");
                d.now.text[0] = 0;
                for (int k = 0; k < 9 && strlen(d.now.text) + 200 < sizeof(d.now.text); k++)
                    strcat(d.now.text, "Zwischen drei Kontinenten liegt ein Meer, das die Menschen seit Jahrtausenden verbindet und trennt. ");
                const char *im = getenv("UITEST_IMAGE"), *lo = getenv("UITEST_LOGO");
                snprintf(d.now.image, sizeof(d.now.image), "%s", im ? im : "");
                snprintf(d.logo, sizeof(d.logo), "%s", lo ? lo : "");
            }
            info_open(&d);
            osd_rx r;
            memset(&r, 0, sizeof(r));
            snprintf(r.provider, sizeof(r.provider), "ORF");
            r.level = 1;
            snprintf(r.snr, sizeof(r.snr), "14,2 dB");
            snprintf(r.signal, sizeof(r.signal), "\xE2\x88\x92" "62 dBm");
            r.snr_frac = 0.71f;
            r.signal_frac = 0.47f;
            snprintf(r.ca, sizeof(r.ca), "Cryptoworks 0D96");
            snprintf(r.ca_time, sizeof(r.ca_time), "35 ms");
            snprintf(r.ca_via, sizeof(r.ca_via), "Cache");
            snprintf(r.quality, sizeof(r.quality), "Gut \xC2\xB7 BER 0 \xC2\xB7 UNC 0");
            info_set_rx(&r, "1 \xC2\xB7 1007 \xC2\xB7 4911");
        } else if (!strcmp(s, "noaccess")) {
            settings_open_at("tvh.user", "The TVH server refused the login - enter user and password");
        } else if (!strcmp(s, "rx")) {
            /* reception in the banner (example values as in "info") */
            osd_rx r;
            memset(&r, 0, sizeof(r));
            snprintf(r.provider, sizeof(r.provider), "ORF");
            r.level = 1;
            snprintf(r.snr, sizeof(r.snr), "14,2 dB");
            snprintf(r.signal, sizeof(r.signal), "\xE2\x88\x92" "62 dBm");
            r.snr_frac = 0.71f;
            r.signal_frac = 0.47f;
            snprintf(r.ca, sizeof(r.ca), "Cryptoworks 0D96");
            snprintf(r.ca_time, sizeof(r.ca_time), "35 ms");
            snprintf(r.ca_via, sizeof(r.ca_via), "Cache");
            osd_set_rx(&r);
        } else if (!strcmp(s, "buffering")) { /* the sign that the picture waits for its buffer */
            osd_buffering(1);
            pump(400);
        } else if (!strncmp(s, "skin:", 5)) { /* skin:<id> for all screens, skin:<group>=<id> for one group */
            char g[32];
            const char *eq = strchr(s + 5, '=');
            if (eq && (size_t) (eq - s - 5) < sizeof(g)) {
                memcpy(g, s + 5, (size_t) (eq - s - 5));
                g[eq - s - 5] = 0;
                skin_select(g, eq + 1);
            } else {
                skin_select(NULL, s + 5);
            }
        } else if (!strncmp(s, "size:", 5)) { /* how large, in percent */
            skin_size(atoi(s + 5));
        } else if (!strncmp(s, "span:", 5)) { /* hours of the time grid */
            epg_span(atoi(s + 5));
        } else if (!strcmp(s, "number")) {
            osd_number("21");
        } else if (!strcmp(s, "tshift")) {
            osd_tshift("\xE2\x88\x92" "2:31", "Timeshift 20:14");
        } else if (!strcmp(s, "error")) {
            osd_message("Keine Verbindung zum TVH-Server", 3000, 1);
        } else if (!strcmp(s, "toast")) {
            osd_message("Englisch (Dolby Digital)", 3000, 0);
        } else if (!strncmp(s, "skip:", 5)) {
            skew += (uint32_t) atoi(s + 5);
            pump(300);
        } else if (!strcmp(s, "radio0")) { /* without a logo and a programme */
            radio_set(9901, "NRK P1 (DAB GSE)", "", NULL, 0, NULL, NULL);
            radio_show(1);
        } else if (!strcmp(s, "saver1") || !strcmp(s, "saver2")) { /* screen protection stage 1 / 2 */
            saver_set(s[5] - '0');
        } else if (!strcmp(s, "radio2")) { /* RadioText, no logo, only the next programme */
            epg_entry nx;
            memset(&nx, 0, sizeof(nx));
            snprintf(nx.title, sizeof(nx.title), "Die junge Nacht der ARD");
            nx.start = time(NULL) + 3600 * 8;
            radio_set(9902, "1LIVE (DAB MPE)", "", "Coldplay - A Sky Full Of Stars", 0, NULL, &nx);
            radio_show(1);
        } else if (!strncmp(s, "slide:", 6)) { /* a slide of the slideshow from a file; "slide:" = none */
            static unsigned serial;
            uint8_t *img = NULL;
            long n = 0;
            FILE *sf = s[6] ? fopen(s + 6, "rb") : NULL;
            if (sf) {
                fseek(sf, 0, SEEK_END);
                n = ftell(sf);
                fseek(sf, 0, SEEK_SET);
                img = malloc((size_t) n);
                if (img && fread(img, 1, (size_t) n, sf) != (size_t) n) n = 0;
                fclose(sf);
            }
            radio_set_slide(img && n > 0 ? ++serial : 0, img, (size_t) n);
            free(img);
        } else if (!strncmp(s, "radiolong", 9)) { /* texts too long for a line: 1 = two lines, 2 = the smaller font, 3 = dots */
            static const char *const rt[] = {
                "Sie hören: Die Deutschen Kammerphilharmonie Bremen unter Paavo Järvi mit Beethoven",
                "Sie hören: Die Deutsche Kammerphilharmonie Bremen unter der Leitung von Paavo Järvi mit der Sinfonie Nr. 7 "
                "A-Dur op. 92 von Ludwig van Beethoven",
                "Sie hören: Die Deutsche Kammerphilharmonie Bremen unter der Leitung von Paavo Järvi mit der Sinfonie Nr. 7 "
                "A-Dur op. 92 von Ludwig van Beethoven, aufgenommen im August 2006 in der Glocke in Bremen, danach die "
                "Nachrichten und das Wetter für Norddeutschland"};
            static const char *const ti[] = {
                "Nitimen med Rune Thomassen og en veldig lang tittel som ikke ruller",
                "Das Konzert am Abend: Aufnahmen aus den großen Sälen Europas, heute aus Bremen und aus Amsterdam",
                "Das Konzert am Abend: Aufnahmen aus den großen Sälen Europas, heute aus Bremen, aus Amsterdam, aus Wien, "
                "aus Prag und zum Schluss aus dem Konzerthaus in Berlin"};
            int k = s[9] >= '1' && s[9] <= '3' ? s[9] - '1' : 0;
            epg_entry nw, nx;
            memset(&nw, 0, sizeof(nw));
            memset(&nx, 0, sizeof(nx));
            snprintf(nw.title, sizeof(nw.title), "%s", ti[k]);
            nw.start = time(NULL) - 1500;
            nw.stop = time(NULL) + 2100;
            snprintf(nx.title, sizeof(nx.title), "Nachrichten");
            nx.start = nw.stop;
            nx.stop = nw.stop + 600;
            radio_set(9935, "KLASSIK RADIO", "", rt[k], 0, &nw, &nx);
            radio_show(1);
        } else if (!strncmp(s, "radioplus", 9)) { /* RT+: 1 = the RadioText says nothing else (not shown),
                                                       2 = it says more (dimmer under the song) */
            epg_entry nw, nx;
            memset(&nw, 0, sizeof(nw));
            memset(&nx, 0, sizeof(nx));
            snprintf(nw.title, sizeof(nw.title), "Die Consi Show");
            nw.start = time(NULL) - 1500;
            nw.stop = time(NULL) + 2100;
            snprintf(nx.title, sizeof(nx.title), "Nachrichten");
            nx.start = nw.stop;
            nx.stop = nw.stop + 600;
            int two = s[9] == '2';
            radio_set_playing(two ? "Britney Spears \u2013 Toxic" : "Train \u2013 Shake up Christmas");
            radio_set(two ? 10478 : 10443, two ? "MDR JUMP" : "SWR3", "",
                      two ? "Toxic von Britney Spears JETZT AUF MDR JUMP" : "", 2, &nw, &nx);
            radio_show(1);
        } else if (!strncmp(s, "radiopty", 8)) { /* the programme type: 1 PTY, 2 with PTYN, 3 an alarm */
            int k = s[8] - '0';
            radio_set_playing(k == 3 ? "" : "Train \u2013 Shake up Christmas");
            radio_set_pty(k == 3 ? 31 : 10, k == 2 ? "Charts" : "");
            radio_set(10443, "SWR3", "", k == 3 ? "Achtung: Unwetterwarnung f\u00fcr Baden-W\u00fcrttemberg" : "", 2, NULL,
                      NULL);
            radio_show(1);
        } else if (!strcmp(s, "radio1")) { /* without a logo and a programme, with RadioText */
            radio_set(9901, "NRK P1 (DAB GSE)", "", "Bastille - Pompeii", 0, NULL, NULL);
            radio_show(1);
        } else if (!strcmp(s, "radio")) {
            epg_entry nw, nx;
            memset(&nw, 0, sizeof(nw));
            memset(&nx, 0, sizeof(nx));
            snprintf(nw.title, sizeof(nw.title), "Nitimen med Rune Thomassen og en veldig lang tittel som ruller");
            nw.start = time(NULL) - 1500;
            nw.stop = time(NULL) + 2100;
            snprintf(nx.title, sizeof(nx.title), "Dagsnytt");
            nx.start = nw.stop;
            nx.stop = nw.stop + 600;
            const char *lg = getenv("RADIO_LOGO");
            const char *tr = getenv("RADIO_TRAFFIC");
            radio_set(9001, "NRK P1 Stor-Oslo", lg ? lg : "",
                      "Finn Hauge, Terje Gewelt, Olga Konkova, Frank Jakobsen - The Way", tr ? atoi(tr) : 0, &nw, &nx);
            radio_show(1);
        } else if (!strcmp(s, "osd")) {
            /* UITEST_LOGO: the URL of a logo (http://127.0.0.1:.../x.png from a server of yours) */
            osd_set_channel(210, "Sky Documentaries", getenv("UITEST_LOGO") ? getenv("UITEST_LOGO") : "");
            epg_entry nw, nx;
            memset(&nw, 0, sizeof(nw));
            memset(&nx, 0, sizeof(nx));
            snprintf(nw.title, sizeof(nw.title), "Life Below Zero - \xC3\x9C" "berleben in Alaska - Die gro\xC3\x9F" "e Sonderfolge zum Winteranfang");
            snprintf(nw.subtitle, sizeof(nw.subtitle), "Ende der Finsternis");
            snprintf(nw.plot, sizeof(nw.plot), "Ende der Finsternis - 2. Staffel, Folge 12: Der Fr\xC3\xBC" "hling naht, doch in Kaktovik "
                     "liegt noch meterhoch Schnee. Sue Aikens muss ihr Camp gegen hungrige B\xC3\xA4ren verteidigen, w\xC3\xA4hrend "
                     "Andy und Kate Bassich ihre Hundeschlitten f\xC3\xBC" "r die letzte gro\xC3\x9F" "e Tour vorbereiten. Glenn Villeneuve "
                     "zieht mit dem Boot los, um Vorr\xC3\xA4te zu holen.");
            nw.start = time(NULL) - 1200;
            nw.stop = time(NULL) + 1800;
            snprintf(nx.title, sizeof(nx.title), "Life Below Zero - \xC3\x9C" "berleben in Alaska");
            nx.start = nw.stop;
            nx.stop = nw.stop + 3000;
            osd_set_nownext(&nw, &nx);
            const char *au[] = {"Deutsch (Dolby Digital)", "Englisch (Dolby Digital)"};
            osd_set_streams("HD \xC2\xB7 H.264 \xC2\xB7 1920\xC3\x97" "1080 \xC2\xB7 25 fps", au, 2, 0);
            osd_show(0);
        } else if (s[0] == 'p' && (s[1] == 'm' || s[1] == 'd' || s[1] == 'u') && s[2] == ':') {
            /* pointer: pm:x:y (move), pd:x:y (OK down), pu:x:y (OK up) */
            int x = 0, y = 0;
            sscanf(s + 3, "%d:%d", &x, &y);
            int ev = s[1] == 'm' ? PTR_MOVE : s[1] == 'd' ? PTR_DOWN : PTR_UP;
            if (server_visible()) server_pointer(ev, x, y);
            else if (settings_visible()) settings_pointer(ev, x, y);
            else if (choice_visible()) choice_pointer(ev, x, y);
            else if (recdlg_visible()) recdlg_pointer(ev, x, y);
            else if (search_visible()) search_pointer(ev, x, y);
            else if (recbrowser_visible()) recbrowser_pointer(ev, x, y);
            else epg_pointer(ev, x, y);
            printf("pointer %s\n", s);
        } else if (!strncmp(s, "pause:", 6)) { /* pause:1 (TVF goes to the background), pause:0 */
            server_pause(atoi(s + 6));
        } else if (!strncmp(s, "wheel:", 6)) { /* wheel:1 (up), wheel:-1 (down) */
            if (server_visible()) server_wheel(atoi(s + 6));
            else if (settings_visible()) settings_wheel(atoi(s + 6));
        } else if (!strncmp(s, "svc:", 4)) {
            FILE *sf = fopen(s + 4, "rb");
            if (sf) {
                fseek(sf, 0, SEEK_END);
                long sn = ftell(sf);
                fseek(sf, 0, SEEK_SET);
                char *sb = malloc((size_t) sn + 1);
                fread(sb, 1, (size_t) sn, sf);
                sb[sn] = 0;
                fclose(sf);
                svc_doc = cJSON_Parse(sb);
                free(sb);
            }
            uint32_t t0 = tick();
            svclist_open(NULL);
            lv_refr_now(NULL);
            printf("svclist_open %u ms\n", tick() - t0);
        } else if (!strcmp(s, "shot")) {
            pump(1500);
            shot();
        } else if (!strncmp(s, "wait:", 5)) { /* wait:<ms>, then "snap": a picture in the middle of a transition */
            pump(atoi(s + 5));
        } else if (!strcmp(s, "snap")) {
            shot();
        } else if (!strcmp(s, "hide")) {
            osd_hide();
        } else {
            uint32_t t0 = tick();
            int k = keyval(s);
            if (!(server_visible() && server_key(k)) && !(settings_visible() && settings_key(k)) && !(choice_visible() && choice_key(k)) && !(recdlg_visible() && recdlg_key(k)) &&
                !(recbrowser_visible() && recbrowser_key(k)) && !(search_visible() && search_key(k)) && !(svclist_visible() && svclist_key(k)))
                epg_key(k);
            lv_refr_now(NULL);
            printf("key %s: %u ms\n", s, tick() - t0);
        }
    }
    return 0;
}
