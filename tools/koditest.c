/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * koditest - sound tracks, subtitles and the keys of HbbTV and teletext over the Kodi interface (src/app/kodi.c), on the PC.
 * Requests come over HTTP on 127.0.0.1; channels, player and HbbTV are replaced.
 *
 *   cc -O2 -Wall -Wextra -DLV_CONF_INCLUDE_SIMPLE -Isrc/app -Isrc/core -Isrc/net -Isrc/player -Isrc/ui -Ithird_party/cJSON \
 *      -Ithird_party/lvgl tools/koditest.c src/app/kodi.c src/net/md5.c third_party/cJSON/cJSON.c -lm -lpthread -o koditest && ./koditest
 */
#include "cJSON.h"
#include "http.h"
#include "keys.h"
#include "kodi.h"
#include "log.h"
#include "mdns.h"
#include "prefs.h"
#include "recplay.h"
#include "tvrec.h"
#include "tvsrc.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failed, checks, requests, logged;
static char did[200]; /* what kodi.c has asked TVF for */

/* ---- TVF ---- */

void mt_log(const char *fmt, ...) { logged += !strcmp(fmt, "[kodi] %s"); }
int mdns_start(const char *a, const char *b, const mdns_service *s, int n) { return (void) a, (void) b, (void) s, (void) n, 0; }
const cJSON *prefs_get(const char *k) { return (void) k, NULL; }
void prefs_set(const char *k, cJSON *v) { (void) k, cJSON_Delete(v); }
int http_open_quiet(const char *u, const char *n, const char *p, http_conn *c) { return (void) u, (void) n, (void) p, (void) c, -1; }
ssize_t http_read(http_conn *c, void *b, size_t n) { return (void) c, (void) b, (void) n, -1; }
void http_close(http_conn *c) { (void) c; }
int recplay_info(uint32_t *n, double *p, double *d, int *z) { return (void) n, (void) p, (void) d, (void) z, 0; }
void recplay_control(const cJSON *m) { (void) m; }
void tvrec_action(const char *a, uint32_t e, uint32_t t, const char *r, int c, const char *g, void (*f)(void *, int, const char *), void *u) {
    (void) a, (void) e, (void) t, (void) r, (void) c, (void) g, (void) f, (void) u;
}
cJSON *tvrec_list(int t) { return (void) t, cJSON_CreateArray(); }
int tvrec_play(uint32_t n, int s) { return (void) n, (void) s, 0; }
cJSON *tvrec_recording(uint32_t n) { return (void) n, NULL; }
int tvrec_timer_of_event(uint32_t e, uint32_t *t, char *a, size_t n, int *r) { return (void) e, (void) t, (void) a, (void) n, (void) r, 0; }
int tvsrc_channel_meta(int c, char *n, size_t nn, char *i, size_t ni) { return (void) c, snprintf(n, nn, "One"), snprintf(i, ni, "%s", ""), 1; }
int tvsrc_channel_radio(int c) { return (void) c, 0; }
int tvsrc_channels_kind(uint32_t t, int r, int *o, int m) { return (void) t, (void) r, (void) o, (void) m, 0; }
int tvsrc_event_by_id(uint32_t i, tvsrc_event *o, int *n) { return (void) i, (void) o, (void) n, 0; }
int tvsrc_event_info(int c, int n, tvsrc_event *o) { return (void) c, (void) n, (void) o, 0; }
int tvsrc_events(int c, tvsrc_event *o, int m) { return (void) c, (void) o, (void) m, 0; }
int tvsrc_groups(uint32_t *i, const char **n, int m) { return (void) i, (void) n, (void) m, 0; }

static const kodi_track sounds[] = {{"German (Stereo)", "deu", "mp2", 2, 0}, {"Track 2", "", "", 0, 0}, {"English (AC-4, HTTP)", "eng", "ac4", 6, 1}},
                        subtitles[] = {{"Subtitles German (DVB)", "deu", "", 0, 0}, {"Subtitles 777 (teletext)", "", "", 0, 0}};
static int n_sounds = 3, sound = 0, n_subtitles = 2, subtitle = -1, app_on;
static kodi_hbbtv app;
static int ttx_on;
static kodi_teletext ttx = {"100", {{"101", "Index"}, {"300", "\"A\xC3\x84\""}, {"110", ""}, {"", "Sport"}}};

static int channel(void) { return 1; }
static int live_paused(void) { return 0; }
static void tune(int n) { snprintf(did, sizeof(did), "tune %d", n); }
static void step(int d) { snprintf(did, sizeof(did), "step %d", d); }
static void stop(void) { snprintf(did, sizeof(did), "stop"); }
static void key(int k) { snprintf(did, sizeof(did), "key %d", k); }
static void request(void) { requests++; }
static void front(void) { snprintf(did, sizeof(did), "front"); }
static int tracks(int subs, kodi_track *out, int max, int *cur) {
    int n = subs ? n_subtitles : n_sounds;
    *cur = subs ? subtitle : sound;
    if (n > max) n = max;
    if (n) memcpy(out, subs ? subtitles : sounds, sizeof(*out) * (size_t) n);
    return n;
}
static int choose(int subs, int i) {
    if (i >= (subs ? n_subtitles : n_sounds)) return 0;
    *(subs ? &subtitle : &sound) = i;
    snprintf(did, sizeof(did), "%s %d", subs ? "subtitle" : "sound", i);
    return 1;
}
static int hbbtv(kodi_hbbtv *o) {
    if (app_on) *o = app;
    return app_on;
}
static void page_key(int k) { snprintf(did, sizeof(did), "page %d", k); }
static void teletext_key(void) { snprintf(did, sizeof(did), "teletext"); }
static int teletext(kodi_teletext *o) {
    if (ttx_on) *o = ttx;
    return ttx_on;
}

static cJSON *settings(const char *lang) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "language", lang);
    return r;
}
static int set(const cJSON *values, int restart, char *err, size_t n) {
    char *s = values ? cJSON_PrintUnformatted(values) : NULL;
    snprintf(did, sizeof(did), "set %.100s", s ? s : "nothing");
    free(s);
    if (cJSON_GetObjectItem(values, "bad")) {
        snprintf(err, n, "There is no setting bad");
        return -1;
    }
    return !cJSON_GetArraySize(values) ? KODI_RESTART_NO : restart ? KODI_RESTART_NOW : KODI_RESTART_DUE;
}

static int loud = -1, quiet; /* -1: a device without a volume */
static int volume(int *muted) { return *muted = quiet, loud; }
static void set_volume(int what, int v) { snprintf(did, sizeof(did), "%s %d", what == KODI_VOLUME ? "volume" : what == KODI_VOLUME_STEP ? "step" : "mute", v); }

/* ---- client ---- */

static int port;

static const char *http(const char *text) {
    static char in[1 << 16];
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t) port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    size_t n = 0;
    in[0] = 0;
    if (connect(fd, (struct sockaddr *) &a, sizeof(a)) == 0 && send(fd, text, strlen(text), MSG_NOSIGNAL) > 0)
        for (int i = 0; i < 2000; i++) {
            kodi_poll();
            ssize_t r = recv(fd, in + n, sizeof(in) - 1 - n, MSG_DONTWAIT);
            if (r == 0) break;
            if (r > 0) in[n += (size_t) r] = 0;
            else usleep(1000);
        }
    close(fd);
    const char *body = strstr(in, "\r\n\r\n");
    return body ? body + 4 : in;
}

/* "result", or the code of the error, of a call */
static const char *call(const char *method, const char *params) {
    static char out[1 << 16];
    char body[2048], text[4096];
    snprintf(body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":%s}", method, params);
    snprintf(text, sizeof(text), "POST /jsonrpc HTTP/1.1\r\nHost: tv\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
             strlen(body), body);
    did[0] = 0;
    cJSON *j = cJSON_Parse(http(text)), *r = cJSON_GetObjectItem(j, "result");
    char *s = r ? cJSON_PrintUnformatted(r) : NULL;
    if (s) snprintf(out, sizeof(out), "%s", s);
    else snprintf(out, sizeof(out), "error %d", cJSON_GetObjectItem(cJSON_GetObjectItem(j, "error"), "code") ? cJSON_GetObjectItem(cJSON_GetObjectItem(j, "error"), "code")->valueint : 0);
    free(s);
    cJSON_Delete(j);
    return out;
}

static void is(const char *what, const char *got, const char *want) {
    checks++;
    if (!strcmp(got, want)) return;
    failed++;
    printf("FAILED %s\n  got  %s\n  want %s\n", what, got, want);
}
static void does(const char *what, const char *method, const char *params, const char *answer, const char *want) {
    is(what, call(method, params), answer);
    is(what, did, want);
}

int main(void) {
    static const kodi_actions a = {channel, live_paused, tune, step, stop, key, request, front, tracks, choose, hbbtv, page_key, teletext, teletext_key, settings, set, volume, set_volume};
    kodi_cfg c = {.name = "TVF"};
    for (port = 18080; port < 18180; port++) {
        c.http_port = port;
        if (kodi_start(&c, &a, NULL) == 0) break;
    }

#define ALL "{\"playerid\":1,\"properties\":[\"audiostreams\",\"currentaudiostream\",\"subtitles\",\"currentsubtitle\",\"subtitleenabled\"]}"
#define DE "{\"index\":0,\"name\":\"German (Stereo)\",\"language\":\"deu\",\"codec\":\"mp2\",\"channels\":2}"
#define T2 "{\"index\":1,\"name\":\"Track 2\",\"language\":\"\",\"codec\":\"unknown\",\"channels\":0}"
#define EN "{\"index\":2,\"name\":\"English (AC-4, HTTP)\",\"language\":\"eng\",\"codec\":\"ac4\",\"channels\":6,\"http\":true}"
#define S0 "{\"index\":0,\"name\":\"Subtitles German (DVB)\",\"language\":\"deu\"}"
#define S1 "{\"index\":1,\"name\":\"Subtitles 777 (teletext)\",\"language\":\"\"}"
    is("lists", call("Player.GetProperties", ALL), "{\"audiostreams\":[" DE "," T2 "," EN "],\"currentaudiostream\":" DE
       ",\"subtitles\":[" S0 "," S1 "],\"currentsubtitle\":null,\"subtitleenabled\":false}");

    does("sound", "Player.SetAudioStream", "{\"playerid\":1,\"stream\":2}", "\"OK\"", "sound 2");
    does("sound that is not there", "Player.SetAudioStream", "{\"playerid\":1,\"stream\":3}", "error -32602", "");
    does("sound before the first", "Player.SetAudioStream", "{\"playerid\":1,\"stream\":-1}", "error -32602", "");
    does("sound far off", "Player.SetAudioStream", "{\"playerid\":1,\"stream\":1e300}", "error -32602", "");
    does("sound without a number", "Player.SetAudioStream", "{\"playerid\":1,\"stream\":\"off\"}", "error -32602", "");
    does("no sound given", "Player.SetAudioStream", "{\"playerid\":1}", "error -32602", "");
    does("subtitle", "Player.SetSubtitle", "{\"playerid\":1,\"subtitle\":1,\"enable\":true}", "\"OK\"", "subtitle 1");
    is("chosen ones", call("Player.GetProperties", ALL), "{\"audiostreams\":[" DE "," T2 "," EN "],\"currentaudiostream\":" EN
       ",\"subtitles\":[" S0 "," S1 "],\"currentsubtitle\":" S1 ",\"subtitleenabled\":true}");
    does("subtitle that is not there", "Player.SetSubtitle", "{\"playerid\":1,\"subtitle\":2,\"enable\":true}", "error -32602", "");
    does("subtitle with another word", "Player.SetSubtitle", "{\"playerid\":1,\"subtitle\":\"next\"}", "error -32602", "");
    does("subtitles off", "Player.SetSubtitle", "{\"playerid\":1,\"subtitle\":\"off\"}", "\"OK\"", "subtitle -1");
    n_sounds = n_subtitles = 0, sound = subtitle = -1;
    is("nothing to choose from", call("Player.GetProperties", ALL),
       "{\"audiostreams\":[],\"currentaudiostream\":{},\"subtitles\":[],\"currentsubtitle\":null,\"subtitleenabled\":false}");

    char want[4][16];
    static const int colour[4] = {KEY_GREEN, KEY_GREEN, KEY_RED, KEY_BLUE};
    for (int i = 0; i < 4; i++) snprintf(want[i], sizeof(want[i]), "%s %d", i ? "page" : "key", colour[i]);
    does("green for TVF", "Input.ExecuteAction", "{\"action\":\"green\"}", "\"OK\"", want[0]);
    does("green for the page", "Input.ExecuteAction", "{\"action\":\"hbbtv.green\"}", "\"OK\"", want[1]);
    does("red for the page", "Input.ExecuteAction", "{\"action\":\"hbbtv.red\"}", "\"OK\"", want[2]);
    does("blue for the page", "Input.ExecuteAction", "{\"action\":\"hbbtv.blue\"}", "\"OK\"", want[3]);
    does("only colours go to the page this way", "Input.ExecuteAction", "{\"action\":\"hbbtv.up\"}", "\"OK\"", "");
    does("teletext", "Input.ExecuteAction", "{\"action\":\"teletext\"}", "\"OK\"", "teletext");
    does("no key for the page", "Input.ExecuteAction", "{\"action\":\"hbbtv.\"}", "\"OK\"", "");

    requests = 0;
    is("settings", call("TVF.GetSettings", "{\"language\":\"de\"}"), "{\"language\":\"de\"}");
    is("settings without a language", call("TVF.GetSettings", "{}"), "{\"language\":\"\"}");
    does("store settings", "TVF.SetSettings", "{\"values\":{\"ui.lang\":\"en\"}}", "{\"restart\":\"due\"}", "set {\"ui.lang\":\"en\"}");
    does("and restart", "TVF.SetSettings", "{\"values\":{\"ui.lang\":\"en\"},\"restart\":true}", "{\"restart\":\"now\"}", "set {\"ui.lang\":\"en\"}");
    does("no values", "TVF.SetSettings", "{\"restart\":true}", "{\"restart\":\"no\"}", "set nothing");
    does("values that are none", "TVF.SetSettings", "{\"values\":[1]}", "error -32602", "");
    does("a setting that is not there", "TVF.SetSettings", "{\"values\":{\"bad\":\"1\"}}", "error -32602", "set {\"bad\":\"1\"}");
    snprintf(want[0], sizeof(want[0]), "%d", requests);
    is("the settings do not bring TVF to the front", want[0], "0");

    requests = logged = 0;
    is("no app", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\"],\"teletext\":false,\"hbbtv\":null}");
    app_on = 1;
    snprintf(app.url, sizeof(app.url), "http://tv.example/red/");
    app.page = 1u << KODI_RED;
    app.tvf = (1u << KODI_KEY_GROUPS) - 1;
    app.colors = 1u << KODI_RED | 1u << KODI_GREEN | 1u << KODI_BLUE;
    snprintf(app.label[0], sizeof(app.label[0]), "Back to \"TV\"");
    snprintf(app.label[2], sizeof(app.label[2]), "Yellow is not the page's");
    snprintf(app.label[3], sizeof(app.label[3]), "Men\xC3\xBC");
    is("hint of an app", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\"],\"teletext\":false,\"hbbtv\":{\"url\":\"http://tv.example/red/\",\"keys\":[\"red\"],"
       "\"tvf\":[\"green\",\"yellow\",\"blue\",\"navigation\",\"numeric\",\"info\",\"vcr\"],\"colors\":[\"red\",\"green\",\"blue\"],\"labels\":{\"red\":\"Back to \\\"TV\\\"\",\"blue\":\"Men\xC3\xBC\"}}}");
    snprintf(app.title, sizeof(app.title), "Media library");
    app.page = 1u << KODI_NAVIGATION | 1u << KODI_VCR;
    app.tvf = 1u << KODI_INFO;
    app.colors = 0;
    is("app with a name", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\"],\"teletext\":false,\"hbbtv\":{\"url\":\"http://tv.example/red/\",\"title\":\"Media library\","
       "\"keys\":[\"navigation\",\"vcr\"],\"tvf\":[\"info\"],\"colors\":[],\"labels\":{}}}");
    ttx_on = 1;
    is("teletext over the app", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\"],\"teletext\":{\"page\":\"100\",\"keys\":{\"red\":{\"page\":\"101\",\"label\":\"Index\"},"
       "\"green\":{\"page\":\"300\",\"label\":\"\\\"A\xC3\x84\\\"\"},\"yellow\":{\"page\":\"110\"},\"blue\":{\"action\":\"close\"}}},"
       "\"hbbtv\":{\"url\":\"http://tv.example/red/\",\"title\":\"Media library\",\"keys\":[\"navigation\",\"vcr\"],\"tvf\":[\"info\"],\"colors\":[],\"labels\":{}}}");
    memset(ttx.key, 0, sizeof(ttx.key));
    app_on = 0;
    is("teletext without pages for the keys", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\"],\"teletext\":{\"page\":\"100\",\"keys\":{\"red\":{\"action\":\"prev\"},"
       "\"green\":{\"action\":\"next\"},\"yellow\":{\"action\":\"index\"},\"blue\":{\"action\":\"close\"}}},\"hbbtv\":null}");
    ttx_on = 0;
    app_on = 1;
    char n[40];
    snprintf(n, sizeof(n), "%d %d", requests, logged);
    is("the state is neither a request of the viewer nor in the log", n, "0 0");
    const char *g = http("GET /jsonrpc?request={\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"TVF.GetState\"} HTTP/1.1\r\nHost: tv\r\nConnection: close\r\n\r\n");
    is("the state with GET", strstr(g, "Media library") ? "there" : g, "there");
    did[0] = 0;
    g = http("GET /jsonrpc?request={\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Player.SetSubtitle\",\"params\":{\"subtitle\":\"off\"}} HTTP/1.1\r\nHost: tv\r\nConnection: close\r\n\r\n");
    is("no choice with GET", strstr(g, "-32600") ? did : g, "");
#define LOUD "{\"properties\":[\"volume\",\"muted\"]}"
    app_on = 0;
    is("no volume", call("Application.GetProperties", LOUD), "{\"volume\":100,\"muted\":false}");
    does("no volume to set", "Application.SetVolume", "{\"volume\":30}", "100", "");
    does("nothing to mute", "Application.SetMute", "{\"mute\":\"toggle\"}", "100", "");
    does("no volume for a key", "Input.ExecuteAction", "{\"action\":\"volumeup\"}", "\"OK\"", "");
    is("state without a volume", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\"],\"teletext\":false,\"hbbtv\":null}");
    loud = 0, quiet = 1;
    is("volume", call("Application.GetProperties", LOUD), "{\"volume\":0,\"muted\":true}");
    is("state with a volume", call("TVF.GetState", "{}"), "{\"actions\":[\"teletext\",\"volumeup\",\"volumedown\",\"mute\"],\"volume\":{\"level\":0,\"muted\":true},"
       "\"teletext\":false,\"hbbtv\":null}");
    does("volume set", "Application.SetVolume", "{\"volume\":30}", "30", "volume 30");
    does("louder", "Application.SetVolume", "{\"volume\":\"increment\"}", "1", "step 1");
    does("quieter than nothing", "Application.SetVolume", "{\"volume\":\"decrement\"}", "0", "step -1");
    loud = 100;
    does("louder than all", "Application.SetVolume", "{\"volume\":\"increment\"}", "100", "step 1");
    does("volume too high", "Application.SetVolume", "{\"volume\":101}", "error -32602", "");
    does("volume of 1e300", "Application.SetVolume", "{\"volume\":1e300}", "error -32602", "");
    does("volume with another word", "Application.SetVolume", "{\"volume\":\"up\"}", "error -32602", "");
    does("no volume given", "Application.SetVolume", "{}", "error -32602", "");
    does("mute the other way", "Application.SetMute", "{\"mute\":\"toggle\"}", "false", "mute 0");
    does("mute", "Application.SetMute", "{\"mute\":true}", "true", "mute 1");
    does("mute with a number", "Application.SetMute", "{\"mute\":1}", "error -32602", "");
    does("key for louder", "Input.ExecuteAction", "{\"action\":\"volumeup\"}", "\"OK\"", "step 1");
    does("key for quieter", "Input.ExecuteAction", "{\"action\":\"volumedown\"}", "\"OK\"", "step -1");
    does("key for mute", "Input.ExecuteAction", "{\"action\":\"mute\"}", "\"OK\"", "mute 0");
    loud = -1;
    requests = 0;
    call("Player.GetItem", "{\"playerid\":1}");
    is("another call is a request", requests == 1 ? "1" : "not 1", "1");

    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
