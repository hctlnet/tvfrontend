/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * TVF (TV Frontend) - native webOS client for TVHeadend.
 *
 * Channels, EPG, recordings and the live picture come directly from tvh via HTSP
 * (tvsrc.c, tvrec.c); the picture is played by our own player (src/player,
 * Starfish BUFFERSTREAM/LIVE), the UI is LVGL. Kore and Home
 * Assistant control TVF via its Kodi JSON-RPC (kodi.c).
 *
 * Launch (development):
 *   ares-launch -d <tv> com.lsd.tvf -p '{"log":"<pc>:5555","stats":2000}'
 * Keys: "log":"host:port" (UDP log), "debug":port (debug port),
 * player tuning knobs see player.c. The basic settings (tvh host,
 * credentials, extra services, language ...) live in the settings file and on
 * the settings page (Red long); launch parameters for them are remembered.
 */
#include "i18n.h"
#include "cJSON.h"
#include "choice.h"
#include "debugctl.h"
#include "dish.h"
#include "epg.h"
#include "svclist.h"
#include "fetch.h"
#include "hbbtv.h"
#include "egress.h"
#include "htsp.h"
#include "hbbdrm.h"
#include "hbbmedia.h"
#include "webmedia.h"
#include "cdmtest.h"
#include "hbbweb.h"
#include "webr.h"
#include "http.h"
#include "keys_sdl.h"
#include "kodi.h"
#include "livehttp.h"
#include "log.h"
#include "luna.h"
#include "mdns.h"
#include "osd.h"
#include "radio.h"
#include "saver.h"
#include "player.h"
#include "prefs.h"
#include "recbrowser.h"
#include "relay.h"
#include "recdlg.h"
#include "recplay.h"
#include "skin.h"
#include "settings.h"
#include "search.h"
#include "server.h"
#include "subs.h"
#include "sidedata.h"
#include "pmtinfo.h"
#include "ta.h"
#include "tshift.h"
#include "ttx.h"
#include "info.h"
#include "tvhstat.h"
#include "tvsrc.h"
#include "tvhapi.h"
#include "svcsrc.h"
#include "ui_sdl.h"

#include <SDL.h>
#include <ctype.h>
#include <pthread.h>
#include <SDL_webOS.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <execinfo.h>
#include <netdb.h>
#include <signal.h>
#include <sys/socket.h>
#include <ucontext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SCREEN_W 1920
#define SCREEN_H 1080
#define DIGIT_TIMEOUT_MS 2000 /* like the HTML5 app */
#define DIGIT_LONG_MS 600     /* held longer: webOS quick access, not a digit */
#define SCANCODE_RED_LONG 453 /* webOS: Red held long (instead of the red key) */
#define CURSOR_OFF_RED_MS 1500 /* webOS shows the pointer about half a second after a long red press */
#define CURSOR_OFF_KEY_MS 300  /* after an arrow key: what is still on its way */
#define COLOR_LONG_MS 600     /* colour key held this long with HbbTV open: TVF instead of the app */
#define OK_LONG_MS 600        /* OK held this long in the live picture: info window for the event */
#define CLICK_DEDUP_MS 150
#define RESTART_MS 500 /* after the settings came from a remote */
#define WEB_REPEAT_MS 150 /* a held arrow key, for an HbbTV page */
#define OSD_ZAP_MS 6000
/* the page's stop() takes effect this late: Anixe calls stop() and
 * bindToCurrentChannel() 40-70 ms apart whenever it moves the picture -
 * stopping and restarting the subscription each time was ~0.4 s without picture */
#define HBB_BC_OFF_MS 500
#define HBB_BC_ON_MS 2000 /* picture returned by the page: time for it to start a video instead */
#define OSD_INFO_MS 8000
#define STALL_MS 10000     /* this long without a new frame although the stream is flowing: reconnect */
#define RETRY_HINT_MS 3000 /* this long without a reply from tvh: hint "not responding" */

typedef struct {
    player *pl;
    int channel;
    char url[1024];
    char digits[8];
    uint32_t digit_at;
    int held_digit;      /* pressed digit key (SDL keycode), 0 = none */
    uint32_t held_at;
    int held_long;
    int held_color;      /* colour key pressed with HbbTV open (KEY_*), 0 = none */
    uint32_t held_color_at;
    int held_color_long; /* already handled as long (repeat) */
    int held_ok;         /* OK pressed in the live picture (short/long undecided) */
    uint32_t held_ok_at;
    int held_ok_long;    /* already handled as long */
    int key_to_tvf;      /* on_key: key belongs to TVF, not to the HbbTV app */
    long now_stop;       /* end of the current event (Unix s), 0 = unknown */
    int nn_requested;    /* now/next for now_stop already requested */
    int background;      /* playback stopped because of background */
    player_track menu_tracks[PLAYER_MAX_TRACKS]; /* audio tracks of the open selection */
    int menu_ntracks, menu_cur;
    int side_local; /* HTSP subscription: teletext, subtitles, AIT from sidedata.c (IPTV: none of these) */
    /* Magic Remote: pointer visible (webOS reports show/hide as a
     * scancode). Then the click at the pointer position counts; an OK key that
     * belongs to the same press (within CLICK_DEDUP_MS) is dropped. */
    int timeshift; /* launch parameter "timeshift" (default 1) */
    uint32_t retry_at; /* broken live stream: new attempt */
    int retries;
    char chname[64];      /* name of the current channel (for hints) */
    char variant[64];     /* regional variant chosen for it, "" = the default or none */
    int variant_told;     /* tvh sends another one: said so */
    char icon[512];       /* logo URL of the current channel (info window) */
    char retry_text[160]; /* own hint for the retry, "" = none */
    int stalled;          /* retry because of a frozen picture (data kept coming) */
    /* a service of tvh plays, not a channel (the service list, our tvheadend fork):
     * CH+/- zap in that list, Back opens it */
    int svc_mode;
    char svc_id[40];
    int zapping;          /* on_play starts the live picture of the new channel itself */
    int hbbtv_live_off;   /* live picture stopped: HbbTV media playing instead of live */
    int hbb_media_on;     /* ... because the page's media are playing */
    int hbb_bc_off;       /* ... because the page stopped the TV picture */
    uint32_t hbb_bc_off_at; /* the page's stop() pending until then (HBB_BC_OFF_MS), 0 = none */
    uint32_t hbb_bc_on_at;  /* the picture that the page has returned comes back then (HBB_BC_ON_MS) */
    int rx_live_off;      /* live picture stopped: the reception page needs its tuner */
    int pointer;
    uint32_t mouse_at, ok_pending;
    uint32_t cursor_off_at; /* the pointer was hidden then (0 = not by TVF) ... */
    int cursor_off_ms;      /* ... and is not to come back for this long */
    int wheel_logged, click_logged, motion_logged;
    uint32_t streams_at;
} app_state;

static app_state app;
static volatile sig_atomic_t g_quit;
static int g_restart; /* settings saved: restart after cleaning up */
static uint32_t g_restart_at; /* restart then, once the remote has got its answer (0 = not) */
/* key layout "HbbTV first" (keys.layout = hbbtv): the channel's HbbTV app gets the
 * keys that it asks for as soon as it is visible, short colour keys belong to it, long ones
 * to TVF. With "Standard" that is so after Red. The settings are Red long without HbbTV in
 * front in both. */
static uint32_t g_fr_n, g_fr_sum, g_fr_max; /* debug port "FRAMES": passes of the UI that took time, their sum and longest */
static int g_ta_test; /* debug port "TRAFFIC 1": a traffic announcement of the channel as if its RDS said so */
/* "radio.hbbtv" = screen: the HbbTV app of a radio station (the ARD's carry
 * their visual radio so) does not start by itself - TVF's radio screen with
 * the RDS shows; Red opens the app */
static int g_radio_screen;
/* tvh server search (mDNS): running; started at the start because no server
 * is set (then the result decides); the settings opened once for the login */
static int g_finding, g_find_first, g_noaccess_shown;
/* test: tvh server and login of this run only, not saved (launch parameter
 * "tvhTest": {"host", "user", "pass", "htspPort", "httpPort", "radioProfile"}) */
static cJSON *g_tvh_test;

static void on_signal(int s) {
    (void) s;
    g_quit = 1;
}

/* Crash: location to the log (also via UDP) - we cannot get at the TVs'
 * system logs. pc/lr including the library from /proc/self/maps; addresses in
 * tvf (no PIE) are resolved with addr2line on the PC. */
static void on_crash(int sig, siginfo_t *si, void *ucv) {
    unsigned long pc = 0, lr = 0;
#ifdef __arm__
    const ucontext_t *uc = ucv;
    pc = uc->uc_mcontext.arm_pc;
    lr = uc->uc_mcontext.arm_lr;
#else
    (void) ucv;
#endif
    mt_log("[app] CRASH: signal %d, address %p, pc %08lx, lr %08lx", sig, si ? si->si_addr : NULL, pc, lr);
    FILE *f = fopen("/proc/self/maps", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            unsigned long a, b, off;
            char path[300] = "";
            if (sscanf(line, "%lx-%lx %*s %lx %*s %*s %299s", &a, &b, &off, path) < 3) continue;
            int in_pc = pc >= a && pc < b, in_lr = lr >= a && lr < b;
            if (in_pc) mt_log("[app]   pc in %s (offset %08lx)", path[0] ? path : "?", pc - a + off);
            if (in_lr) mt_log("[app]   lr in %s (offset %08lx)", path[0] ? path : "?", lr - a + off);
        }
        fclose(f);
    }
    void *bt[32];
    int n = backtrace(bt, 32);
    char **s = backtrace_symbols(bt, n);
    for (int i = 0; i < n; i++) mt_log("[app]   #%d %s", i, s ? s[i] : "?");
    raise(sig); /* SA_RESETHAND: now with the normal effect */
}

static void crash_handler_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) sigaction(sigs[i], &sa, NULL);
}

/* ---------------- Messages from tvsrc/tvrec ---------------- */

#if TVF_PMT_FALLBACK
/* the app thread's side of the PMT fallback: the player found no HTSP details in the stream list;
 * the lookup (thread) hands the PMT back, to be merged into the session's tracks */
static void on_pmt_request(void *user, unsigned long channel, int ids) {
    (void) user;
    pmtinfo_lookup(channel, ids);
}

static void on_pmtinfo(unsigned long channel, const ts_pmt *pmt) {
    for (int i = 0; i < pmt->n; i++)
        if (pmt->es[i].codec == ES_TELETEXT && pmt->es[i].ttx_initial) {
            sidedata_set_ttx_initial(pmt->es[i].ttx_initial);
            break;
        }
    if (player_merge_pmt(app.pl, channel, pmt)) livehttp_pmt_merged();
}
#endif

static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : 0;
}

/* ---------------- Audio tracks ---------------- */

/* audio track: codes with a special meaning in broadcasting, otherwise the language name */
static const char *lang_name(const char *l) { return i18n_audio_lang(l); }

/* Audio track for the selection: the kind (audio_type: audio description, clear
 * speech or for the hearing impaired) takes precedence over the language - tvh takes both from
 * the supplementary audio descriptor (ORF: "qks" arrives as German with kind 2). A
 * supplementary track for mixing (receiver mix) is on its own only the narrator's voice. */
static void track_label(const player_track *all, int count, int i, char *out, size_t n) {
    const player_track *t = &all[i];
    /* the codec in short (DD = Dolby Digital, DD+ = Dolby Digital Plus), with the layout where
     * a frame of the track told it: "DD+ 5.1", "AC-4 5.1.4" (five channels, one LFE, four at
     * the top), and "Atmos" when the TV's decoder reports it for the track that plays */
    static const struct {
        const char *code, *name;
        int layout;
    } c[] = {{"ac3", "DD", 1},  {"eac3", "DD+", 1}, {"mp2", "Stereo", 0}, {"aac", "AAC", 1},
             {"latm", "AAC", 1}, {"dts", "DTS", 0},  {"flac", "FLAC", 0},  {"ac4", "AC-4", 1}};
    char name[64];
    (void) count;
    const char *lang = t->lang;
    const char *ln = lang_name(lang);
    if (t->type == 3) snprintf(name, sizeof(name), "%s", _("Audio description"));
    else if (t->type == 2) snprintf(name, sizeof(name), "%s", _("Clear speech"));
    else if (ln) snprintf(name, sizeof(name), "%s", ln);
    else if (lang[0]) snprintf(name, sizeof(name), "%s", lang);
    else snprintf(name, sizeof(name), _("Track %d"), i + 1);
    if (t->receiver_mix) {
        size_t l = strlen(name);
        snprintf(name + l, sizeof(name) - l, "%s", _(" (voice only)"));
    }
    char cn[48] = "";
    for (size_t k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
        if (strcmp(c[k].code, t->codec)) continue;
        size_t l = (size_t) snprintf(cn, sizeof(cn), "%s", c[k].name);
        int main_ch = t->channels - t->lfe - t->top;
        if (c[k].layout && t->lfe >= 0 && main_ch > 0) {
            l += (size_t) snprintf(cn + l, sizeof(cn) - l, " %d.%d", main_ch, t->lfe);
            if (t->top > 0) l += (size_t) snprintf(cn + l, sizeof(cn) - l, ".%d", t->top);
        }
        if (t->atmos) l += (size_t) snprintf(cn + l, sizeof(cn) - l, " Atmos");
        if (t->http) snprintf(cn + l, sizeof(cn) - l, ", HTTP"); /* (see livehttp.h) */
    }
    if (cn[0]) snprintf(out, n, "%s (%s)", name, cn);
    else snprintf(out, n, "%s", name);
}

/* remembered choice for the channel (language, kind, codec) for the next starts */
static void apply_audio_pref(int ch) {
    char key[32];
    snprintf(key, sizeof(key), "audio.%d", ch);
    const cJSON *p = prefs_get(key);
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(p, "lang"), *t = cJSON_GetObjectItemCaseSensitive(p, "type"),
                *c = cJSON_GetObjectItemCaseSensitive(p, "codec");
    player_set_audio_pref(app.pl, cJSON_IsString(l) ? l->valuestring : NULL, cJSON_IsNumber(t) ? t->valueint : 0,
                          cJSON_IsString(c) ? c->valuestring : NULL);
}

/* the live picture is off on purpose */
static int live_held(void) { return app.hbbtv_live_off || app.rx_live_off; }

/* the live picture from app.url, or from the HTTP stream of the channel (livehttp.h) */
static void live_start(void) {
    char url[640];
    int pid;
    if (livehttp_url(url, sizeof(url), &pid)) player_play_track(app.pl, url, pid);
    else player_play(app.pl, app.url);
}

/* teletext and subtitles from our own store (filled with whatever tvh delivers in the HTSP
 * subscription - live or timeshift), HbbTV and the timeshift: all with the subscription only */
static void live_source(void) {
    int htsp = !strncmp(app.url, "htsp://", 7) && !livehttp_on();
    app.side_local = htsp;
    sidedata_reset();
    ttx_set_source(htsp);
    subs_set_source(htsp, app.channel);
    tshift_on_play(htsp ? app.url : "", app.timeshift);
}

/* the channel goes over from HTSP to HTTP or back */
static void live_over(void) {
    hbbweb_close("other source of the live picture");
    app.retries = 0;
    app.retry_at = 0;
    app.stalled = 0;
    live_source();
    live_start();
}

/* play audio track t of the running channel and remember it for the channel */
static void live_audio(const player_track *t) {
    int again = livehttp_choose(t);
    apply_audio_pref(app.channel);
    if (again) live_over();
    else player_select_audio(app.pl, t->pid);
}

/* Sound offset to the picture (like the subtitle offset): + = sound later,
 * remembered per channel, without its own value the last one set applies.
 * Adjusted with Left/Right (25 ms), OK/Back done; stored when done (the
 * settings file is written with fsync: not with every key). Recordings: channel 0 */
#define AOFF_STEP 25
#define AOFF_MAX 2000
static int aoff_ms, aoff_channel, aoff_adjusting, aoff_dirty;

/* the offset of the channel and as the last one set; clear: remove both */
static void aoff_store(int ch, int ms, int clear) {
    char key[40];
    snprintf(key, sizeof(key), "audio.offset.%d", ch);
    prefs_set(key, clear ? NULL : cJSON_CreateNumber(ms));
    prefs_set("audio.offset", clear ? NULL : cJSON_CreateNumber(ms));
}

static void aoff_done(void) {
    if (aoff_dirty) aoff_store(aoff_channel, aoff_ms, 0);
    aoff_dirty = 0;
    if (aoff_adjusting) {
        aoff_adjusting = 0;
        osd_message(NULL, 0, 0);
    }
}

static void aoff_load(int ch) {
    aoff_done();
    char key[40];
    snprintf(key, sizeof(key), "audio.offset.%d", ch);
    const cJSON *v = prefs_get(key);
    if (!cJSON_IsNumber(v)) v = prefs_get("audio.offset");
    aoff_channel = ch;
    aoff_ms = cJSON_IsNumber(v) ? v->valueint : 0;
    player_set_audio_offset(app.pl, aoff_ms);
}

static void aoff_label(char *out, size_t n) {
    int a = aoff_ms < 0 ? -aoff_ms : aoff_ms;
    snprintf(out, n, "%s%d ms", aoff_ms > 0 ? "+" : aoff_ms < 0 ? "\xE2\x88\x92" : "\xC2\xB1", a);
}

static void aoff_show(void) {
    char l[32], t[160];
    aoff_label(l, sizeof(l));
    snprintf(t, sizeof(t), _("Audio offset %s     Left earlier \xC2\xB7 Right later \xC2\xB7 OK done"), l);
    osd_message(t, 0, 0);
}

static int aoff_key(int key) {
    if (key == KEY_LEFT || key == KEY_RIGHT) {
        aoff_ms += key == KEY_RIGHT ? AOFF_STEP : -AOFF_STEP;
        if (aoff_ms > AOFF_MAX) aoff_ms = AOFF_MAX;
        if (aoff_ms < -AOFF_MAX) aoff_ms = -AOFF_MAX;
        aoff_dirty = 1;
        player_set_audio_offset(app.pl, aoff_ms);
        aoff_show();
    } else if (key == KEY_OK || key == KEY_BACK) {
        aoff_done();
    }
    return 1;
}

/* Yellow selection: first the audio tracks (from two on) and the sound offset,
 * then "Subtitles off" and the channel's subtitles (like audio.openMenu of the
 * HTML5 app) */
#define VARIANTS_MAX (CHOICE_MAX - 1)

/* Regional variants of the channel (our tvheadend fork; ORF 2, the German third
 * programmes): a list of their own, opened from the yellow selection. First
 * the default of tvh, then each by name; remembered for the channel */
static void on_variant_pick(void *user, int i) {
    (void) user;
    const char *names[VARIANTS_MAX], *def;
    int chosen, n = tvsrc_variants(app.channel, names, VARIANTS_MAX, &def, &chosen);
    if (i < 0 || i > n || i == chosen + 1) return;
    tvsrc_set_variant(app.channel, i ? names[i - 1] : NULL);
}

static void variant_default_label(const char *def, char *out, size_t n) { snprintf(out, n, _("Default (%s)"), def); }

static void open_variants(void) {
    const char *names[VARIANTS_MAX], *def, *lp[VARIANTS_MAX + 1];
    int chosen, n = tvsrc_variants(app.channel, names, VARIANTS_MAX, &def, &chosen);
    if (!n) return;
    char l[96];
    variant_default_label(def, l, sizeof(l));
    lp[0] = l;
    for (int i = 0; i < n; i++) lp[i + 1] = names[i];
    choice_open(_("Region"), lp, n + 1, chosen + 1, chosen + 1, on_variant_pick, NULL);
}

static subs_option menu_subs[SUBS_MAX];
static int menu_variant_idx = -1;
static int menu_nsubs, menu_naudio_shown, menu_offset_idx = -1, menu_aoff_idx = -1, menu_subs_base;

/* a sound track or a subtitle is chosen: in the yellow selection, or on a phone (kodi.c) */
static void choose_audio(const player_track *all, int n, int i, int cur) {
    const player_track *t = &all[i];
    char label[96];
    track_label(all, n, i, label, sizeof(label));
    osd_message(label, 3000, 0);
    if (i == cur) return;
    if (recplay_active()) { /* recording: only for this playback */
        recplay_select_audio(t->pid);
        return;
    }
    mt_log("[app] audio track %s (PID %d) for channel %d", label, t->pid, app.channel);
    if (t->http) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s\n%s", label, _("Without timeshift, teletext, subtitles and HbbTV"));
        osd_message(msg, 5000, 0);
    }
    live_audio(t);
}

static void choose_subs(const subs_option *o) { /* NULL = off */
    subs_choose(o ? o->id : NULL);
    osd_message(o ? o->label : _("Subtitles off"), 3000, 0);
}

static void on_audio_pick(void *user, int i) {
    (void) user;
    if (i == menu_offset_idx) {
        subs_adjust_start();
        return;
    }
    if (i == menu_variant_idx) {
        open_variants();
        return;
    }
    if (i == menu_aoff_idx) {
        aoff_adjusting = 1;
        aoff_show();
        return;
    }
    if (i >= menu_subs_base) { /* subtitles */
        int k = i - menu_subs_base;
        if (k == 0) choose_subs(NULL);
        else if (k - 1 < menu_nsubs) choose_subs(&menu_subs[k - 1]);
        return;
    }
    if (i >= 0 && i < app.menu_ntracks) choose_audio(app.menu_tracks, app.menu_ntracks, i, app.menu_cur);
}

/* stream info in the banner: video (codec, size and frame rate from the player)
 * and audio tracks, the current one highlighted */
static void update_streams(void) {
    player_status st;
    player_status_get(app.pl, &st);
    int w = st.video_w, h = st.video_h;
    const char *codec = NULL;
    if (st.vcodec[0] && strcmp(st.vcodec, "-")) codec = !strcmp(st.vcodec, "MPEG-2 Video") ? "MPEG-2" : st.vcodec;
    /* radio: nothing about a picture (the size and rate of the channel before may still be there) */
    if (st.radio) {
        codec = NULL;
        w = h = 0;
        st.video_fps = 0;
    }
    char v[128] = "";
    size_t o = 0;
#define ADD(...)                                                                                                       \
    do {                                                                                                               \
        if (o < sizeof(v)) o += (size_t) snprintf(v + o, sizeof(v) - o, __VA_ARGS__);                                \
    } while (0)
    if (w && h) ADD("%s", w >= 3800 ? "UHD" : (w >= 1280 || h >= 720) ? "HD" : "SD");
    if (codec) ADD("%s%s", o ? " \xC2\xB7 " : "", codec);
    if (w && h) ADD("%s%d\xC3\x97%d", o ? " \xC2\xB7 " : "", w, h);
    /* frame rate from the decoder (VIDEO_INFO) */
    double fps = st.video_fps;
    if (fps > 0) {
        char f[16];
        snprintf(f, sizeof(f), "%g", fps);
        char *dot = strchr(f, '.');
        if (dot) *dot = i18n_decimal();
        ADD("%s%s fps", o ? " \xC2\xB7 " : "", f);
    }
#undef ADD
    player_track tr[PLAYER_MAX_TRACKS];
    int cur;
    int n = player_audio_tracks(app.pl, tr, PLAYER_MAX_TRACKS, &cur);
    char labels[PLAYER_MAX_TRACKS][96];
    const char *lp[PLAYER_MAX_TRACKS];
    for (int i = 0; i < n; i++) {
        track_label(tr, n, i, labels[i], sizeof(labels[i]));
        lp[i] = labels[i];
    }
    osd_set_streams(v, lp, n, cur);
}

static void open_audio_menu(void) {
    app.menu_ntracks = player_audio_tracks(app.pl, app.menu_tracks, PLAYER_MAX_TRACKS, &app.menu_cur);
    int cur_sub = -1;
    menu_nsubs = recplay_active() ? 0 : subs_options(menu_subs, SUBS_MAX, &cur_sub);
    const char *vn[VARIANTS_MAX], *vdef = NULL;
    int vchosen = -1;
    int nvar = recplay_active() || app.svc_mode ? 0 : tvsrc_variants(app.channel, vn, VARIANTS_MAX, &vdef, &vchosen);
    if (!app.menu_ntracks && !menu_nsubs && !nvar) {
        osd_message(_("No audio tracks"), 3000, 0);
        return;
    }
    char labels[PLAYER_MAX_TRACKS + SUBS_MAX + 3][96];
    const char *lp[PLAYER_MAX_TRACKS + SUBS_MAX + 3];
    int marks[PLAYER_MAX_TRACKS + SUBS_MAX + 3] = {0};
    int n = 0;
    menu_naudio_shown = app.menu_ntracks > 1 ? app.menu_ntracks : 0;
    for (int i = 0; i < menu_naudio_shown; i++, n++) {
        track_label(app.menu_tracks, app.menu_ntracks, i, labels[n], sizeof(labels[n]));
        marks[n] = i == app.menu_cur;
    }
    menu_aoff_idx = -1;
    if (app.menu_ntracks) {
        char ol[32];
        aoff_label(ol, sizeof(ol));
        snprintf(labels[n], sizeof(labels[n]), _("Audio offset: %s"), ol);
        menu_aoff_idx = n++;
    }
    menu_subs_base = n;
    menu_offset_idx = -1;
    if (menu_nsubs) {
        snprintf(labels[n], sizeof(labels[n]), "%s", _("Subtitles off"));
        marks[n++] = cur_sub < 0;
        for (int k = 0; k < menu_nsubs; k++, n++) {
            snprintf(labels[n], sizeof(labels[n]), "%s", menu_subs[k].label);
            marks[n] = k == cur_sub;
        }
        if (subs_enabled()) {
            char ol[32];
            subs_offset_label(ol, sizeof(ol));
            snprintf(labels[n], sizeof(labels[n]), _("Subtitle offset: %s"), ol);
            menu_offset_idx = n++;
        }
    }
    menu_variant_idx = -1;
    if (nvar) {
        char d[96];
        variant_default_label(vdef, d, sizeof(d));
        snprintf(labels[n], sizeof(labels[n]), _("Region: %s"), vchosen >= 0 ? vn[vchosen] : d);
        menu_variant_idx = n++;
    }
    for (int i = 0; i < n; i++) lp[i] = labels[i];
    osd_hide();
    int sel = menu_naudio_shown && app.menu_cur >= 0 ? app.menu_cur : 0;
    const char *title = app.menu_ntracks ? (menu_nsubs ? _("Audio / subtitles") : _("Audio track"))
                                         : menu_nsubs ? _("Subtitles") : _("Region");
    choice_open_multi(title, lp, n, marks, sel, on_audio_pick, NULL);
}

/* ---------------- Hint while the live stream is not running ---------------- */

static int rx_build(const tvhstat_info *i, osd_rx *out);
static void noacc_detail(const tvhstat_info *i, char *out, size_t n);
#define NOACC_HINT_MS 2000 /* "No access" this long without a picture: hint that decryption fails */

/* remove our own hint; another message that replaced it stays */
static void retry_clear(void) {
    if (!app.retry_text[0]) return;
    if (osd_message_is(app.retry_text)) osd_message(NULL, 0, 0);
    app.retry_text[0] = 0;
}

/* the dish turns, or did less than ms ago: no channel can answer meanwhile, and the small picture of it says so */
static int dish_since(uint32_t nowt, uint32_t ms) {
    static uint32_t at;
    if (dish_get()->turning) at = nowt ? nowt : 1;
    if (at && nowt - at >= ms) at = 0;
    return at != 0;
}

/* Channel not responding, not available or broken off: hint with a
 * countdown to the next attempt, during the attempt "retrying",
 * on the first attempt already after RETRY_HINT_MS without a reply.
 * Gone as soon as a frame arrives. */
static void retry_status(const player_status *rs, uint32_t nowt) {
    const char *name = app.chname[0] ? app.chname : _("Channel");
    char msg[sizeof(app.retry_text)] = "";
    /* scrambled and the key does not come (tvheadend fork): say so, with the CA
     * systems and the reception - "not responding" would point the wrong way.
     * Briefly every scrambled channel reports it until its first key. */
    static uint32_t noacc_at, noacc_ch;
    tvhstat_info na;
    uint32_t ch = tvsrc_status_channel(app.channel);
    int noacc = !rs->first_frame && tvhstat_no_access(ch, &na);
    if (!noacc || noacc_ch != ch) noacc_at = 0;
    if (noacc && !noacc_at) noacc_at = nowt ? nowt : 1, noacc_ch = ch;
    noacc = noacc && nowt - noacc_at >= NOACC_HINT_MS;
    if (noacc) {
        char d[sizeof(msg) / 2];
        noacc_detail(&na, d, sizeof(d));
        int left = app.retry_at ? ((int32_t) (app.retry_at - nowt) + 999) / 1000 : 0;
        if (app.retry_at && left < 1) left = 1;
        if (app.retry_at)
            snprintf(msg, sizeof(msg), _("%s: decryption failed \xE2\x80\x93 retrying in %d s"), name, left);
        else if (app.retries > 0)
            snprintf(msg, sizeof(msg), _("%s: decryption failed \xE2\x80\x93 retrying \xE2\x80\xA6"), name);
        else
            snprintf(msg, sizeof(msg), _("%s: decryption failed"), name);
        if (d[0]) snprintf(msg + strlen(msg), sizeof(msg) - strlen(msg), "\n%s", d);
    } else if (app.retry_at) {
        int left = ((int32_t) (app.retry_at - nowt) + 999) / 1000;
        if (left < 1) left = 1;
        /* whole sentences per case: word order differs per language */
        if (app.stalled && rs->first_frame)
            snprintf(msg, sizeof(msg), _("%s: picture frozen \xE2\x80\x93 retrying in %d s"), name, left);
        else if (rs->first_frame)
            snprintf(msg, sizeof(msg), _("%s: connection lost \xE2\x80\x93 retrying in %d s"), name, left);
        else if (rs->http_status == 0)
            snprintf(msg, sizeof(msg), _("%s is not responding \xE2\x80\x93 retrying in %d s"), name, left);
        else if (rs->http_status >= 300)
            snprintf(msg, sizeof(msg), _("%s not available (HTTP %d) \xE2\x80\x93 retrying in %d s"), name,
                     rs->http_status, left);
        else if (rs->radio)
            snprintf(msg, sizeof(msg), _("%s delivers no sound \xE2\x80\x93 retrying in %d s"), name, left);
        else snprintf(msg, sizeof(msg), _("%s delivers no picture \xE2\x80\x93 retrying in %d s"), name, left);
    } else if (app.retries > 0 && !rs->first_frame) {
        snprintf(msg, sizeof(msg), _("%s \xE2\x80\x93 retrying \xE2\x80\xA6"), name);
    } else if (rs->http_wait_ms >= RETRY_HINT_MS && !dish_since(nowt, RETRY_HINT_MS)) {
        snprintf(msg, sizeof(msg), _("%s is not responding \xE2\x80\xA6"), name);
    }
    if (!strcmp(msg, app.retry_text)) return;
    if (!msg[0]) {
        retry_clear();
        return;
    }
    snprintf(app.retry_text, sizeof(app.retry_text), "%s", msg);
    osd_message(msg, 0, 1);
}

/* ---------------- Radio ---------------- */

/* a channel without a picture shows a screen of its own: as soon as the
 * session finds no video stream, for a radio channel of tvh already while it
 * starts (until a first picture says otherwise). Not over HbbTV, HbbTV media,
 * recordings, and not in the background. */
static void radio_update(void) {
    player_status rs;
    player_status_get(app.pl, &rs);
    int radio = rs.radio || (tvsrc_channel_radio(app.channel) && rs.active && !rs.first_frame);
    int on = radio && app.url[0] && !app.background && !recplay_active() && !live_held() && !hbbweb_visible();
    if (on) {
        epg_entry now, next;
        osd_get_nownext(&now, &next);
        char rt[RADIOTEXT_MAX], playing[520];
        int covered = 0;
        sidedata_radiotext(rt, sizeof(rt));
        /* RT+: the song that is on in a line of its own; the RadioText goes
         * when it says nothing else */
        sidedata_playing(playing, sizeof(playing), &covered);
        radio_set_playing(playing);
        /* the programme type; an alarm (PTY 31) says so on the screen too, once */
        char ptyn[64];
        int pty = sidedata_pty(ptyn, sizeof(ptyn));
        radio_set_pty(pty, ptyn);
        static int alarm_said;
        if (pty == 31 && !alarm_said) {
            char msg[256];
            snprintf(msg, sizeof(msg), _("Alarm announcement on %s"), app.chname);
            osd_message(msg, 15000, 1);
            mt_log("[app] RDS alarm (PTY 31) on %d %s", app.channel, app.chname);
        }
        alarm_said = pty == 31;
        radio_set(app.channel, app.chname, app.icon, covered ? "" : rt, sidedata_traffic() | (g_ta_test ? 3 : 0), &now,
                  &next);
        /* the slide of its slideshow, when it has one and that changed */
        static unsigned slide;
        uint8_t *img = NULL;
        size_t len = 0;
        unsigned serial = sidedata_slide(slide, &img, &len);
        if (serial != slide) {
            slide = serial;
            radio_set_slide(serial, img, len);
        }
        free(img);
    }
    radio_show(on);
    radio_tick();
}

/* ---------------- Traffic announcements ---------------- */

/* A radio station whose cluster has a traffic announcement that another
 * station carries says so in its RDS (EON, the PI of that one; libdvbdab
 * 2.12 for DAB). With "radio.ta" = switch TVF plays the channel of that one
 * (tvh fork: the service ids of the channels) for it, and the first one
 * again when its own TA went off - or did not come on within TA_WAIT_MS
 * (ta.c). Another channel tuned meanwhile ends it without going back. The
 * previous channel stays what it was. */
static int g_ta_switch;
static ta_state ta;

static void ta_update(void) {
    if (!g_ta_switch) return;
    ta_input in = {.now = SDL_GetTicks(), .channel = app.channel};
    in.recording = recplay_active();
    in.live = app.url[0] && !app.background;
    in.radio = tvsrc_channel_radio(app.channel);
    in.paused = player_paused(app.pl);
    in.shifted = tshift_active();
    in.hbbtv = app.hbbtv_live_off || hbbweb_foreground();
    in.ta = sidedata_traffic() & 1;
    in.other_pi = sidedata_other_traffic();
    in.other_channel = in.other_pi ? tvsrc_channel_by_sid(in.other_pi) : 0;
    switch (ta_tick(&ta, &in)) {
    case TA_GO: {
        char name[128] = "", msg[256];
        tvsrc_channel_meta(ta.to, name, sizeof(name), NULL, 0);
        mt_log("[app] traffic announcement at PI %04X: switching from %d to %d %s", ta.pi, ta.from, ta.to, name);
        snprintf(msg, sizeof(msg), _("Traffic announcement on %s"), name);
        osd_message(msg, 4000, 0);
        tvsrc_tune_keep_last(ta.to);
        break;
    }
    case TA_BACK:
        mt_log("[app] traffic announcement on %d %s: back to %d", app.channel, ta.seen ? "over" : "not seen", ta.from);
        tvsrc_tune_keep_last(ta.from);
        break;
    case TA_LEFT:
        mt_log("[app] traffic announcement: channel %d tuned meanwhile, not going back", app.channel);
        break;
    case TA_NONE: break;
    }
}

/* The volume of a traffic announcement ("radio.ta_volume": steps up, 0 =
 * none): while one is on - the TA of the channel played, or the switch to
 * another station for one - TVF turns the volume of the TV up by so many
 * steps, and down by as many when it is over. The steps are presses of the
 * volume keys (com.webos.audio/volumeUp, volumeDown): with the sound at an
 * external device (ARC) the TV has no volume of its own to set or read, and
 * whether the device took a step is not told - the steps are blind. One step
 * every TA_STEP_MS; over when off for TA_OFF_MS (a TA flag that blinks makes
 * no steps), at once in the background and at the end of TVF. */
#define TA_STEP_MS 250
#define TA_OFF_MS 3000
static int g_ta_steps;
static struct {
    int target;    /* steps up wanted now: g_ta_steps during an announcement, else 0 */
    int net;       /* steps up sent less steps down sent */
    uint32_t off_at, sent_at;
} tav;

static void on_volume_reply(const char *reply, void *user) {
    if (!reply || !strstr(reply, "\"returnValue\":true"))
        mt_log("[app] traffic announcement: volume %s: %s", (const char *) user, reply ? reply : "no reply");
}

/* one step towards the volume wanted; 0 = there */
static int ta_volume_step(void) {
    if (tav.net == tav.target) return 0;
    int up = tav.net < tav.target;
    if (luna_call(up ? "luna://com.webos.audio/volumeUp" : "luna://com.webos.audio/volumeDown", "{}", on_volume_reply,
                  up ? "up" : "down") != 0) {
        mt_log("[app] traffic announcement: no volume keys, %d steps left", tav.target - tav.net);
        tav.target = tav.net; /* (nothing to send them with) */
        return 0;
    }
    tav.net += up ? 1 : -1;
    tav.sent_at = SDL_GetTicks();
    return 1;
}

static void ta_volume_update(void) {
    if (!g_ta_steps && !tav.net) return;
    uint32_t now = SDL_GetTicks();
    /* (during a recording the station of before says nothing any more) */
    int on = !app.background && !recplay_active() && !live_held() &&
             ((sidedata_traffic() & 1) || ta.to || g_ta_test);
    if (on) {
        tav.off_at = 0;
        if (tav.target != g_ta_steps) {
            tav.target = g_ta_steps;
            mt_log("[app] traffic announcement: volume up %d steps", g_ta_steps);
        }
    } else if (tav.target) {
        if (!tav.off_at) tav.off_at = now ? now : 1;
        if (app.background || now - tav.off_at >= TA_OFF_MS) {
            mt_log("[app] traffic announcement over: volume down %d steps", tav.net);
            tav.target = 0;
            tav.off_at = 0;
        }
    }
    if (now - tav.sent_at >= TA_STEP_MS) ta_volume_step();
}

/* at the end of TVF: the steps up still on go down now */
static void ta_volume_exit(void) {
    if (tav.net <= 0) return;
    mt_log("[app] exit during a traffic announcement: volume down %d steps", tav.net);
    tav.target = 0;
    while (ta_volume_step()) SDL_Delay(TA_STEP_MS);
}

/* ---------------- Screen protection (OLED) ---------------- */

/* over a still picture after so long without a key: dimmed (stage 1), the
 * panel off (stage 2); 0 = that stage is off (settings ui.saver_dim 1-5 min,
 * default 1, and ui.saver_dark 1-15 min, default 5). The second before the
 * first leaves the first out. */
static uint32_t saver_t1_ms, saver_t2_ms;
static uint32_t saver_input_at; /* the last input, or the last moment the picture was moving */
static int saver_swallow_sc = -1; /* the key that woke: its repeats and release go too */
static int saver_swallow_up;      /* the pointer press that woke: its release goes too */

/* a key, the pointer, Kore: the time since then counts; 1 = the screen was
 * protected and is woken by it (a key that does only this) */
static void panel_set(int on);

static int saver_wake(void) {
    saver_input_at = SDL_GetTicks();
    if (!saver_stage()) return 0;
    saver_set(0);
    panel_set(1);
    mt_log("[app] screen protection off");
    return 1;
}

static int tvf_overlay(void);

/* the live picture does not come: if a dish turns for it, that is shown meanwhile. Not at once, or every channel change
 * would ask the positioner */
#define DISH_AFTER_MS 1500
static void dish_overlay_update(void) {
    static uint32_t since;
    player_status rs;
    uint32_t nowt = SDL_GetTicks();
    int waits = app.url[0] && !app.background && !live_held() && !recplay_active() && !tvf_overlay();
    if (waits) {
        player_status_get(app.pl, &rs);
        waits = !rs.first_frame && !player_paused(app.pl);
    }
    if (!waits) since = 0;
    else if (!since) since = nowt ? nowt : 1;
    dish_overlay(DISH_LIVE, waits && nowt - since >= DISH_AFTER_MS);
}

/* the picture stands still: radio, a paused picture, a TVF menu, no picture
 * at all. Not while the viewer is in HbbTV or it plays a video, and not in the background */
static int screen_still(void) {
    if (app.background || hbbweb_foreground() || app.hbbtv_live_off) return 0;
    if (server_measuring()) return 0; /* somebody turns a dish by it: the values must stay readable */
    if (radio_visible() || tvf_overlay() || player_paused(app.pl)) return 1;
    if (!app.url[0]) return !recplay_active(); /* nothing playing */
    player_status rs;
    player_status_get(app.pl, &rs);
    if (rs.radio) return hbbweb_visible(); /* the HbbTV app of the station instead of the radio screen */
    return !rs.first_frame || rs.ended; /* waiting, lost, retrying */
}

/* Stage 2: the panel itself is switched off (the black layer stays below
 * it, for a TV that does not let TVF do this). Two services, by
 * the generation of the TV: tvpower (webOS 4) and the panel controller
 * (webOS 25); the one a TV does not have or does not allow says so. The
 * sound goes on, and a key still comes to TVF, which switches the panel on
 * again (seen on webOS 26). */
static int panel_off;
static int panel_allowed = 1;   /* launch parameter "panel":0 leaves the panel alone (stage 2 only draws black) */
static volatile int panel_woke; /* the TV switched it on again by itself (Luna thread) */

/* the service this TV does not have or allow says so with every call: once in the log */
static void on_panel_reply(const char *reply, void *user) {
    static int said[2];
    int *once = &said[!strcmp((const char *) user, "tvpower")];
    cJSON *j = cJSON_Parse(reply ? reply : "");
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "returnValue")) && !__atomic_exchange_n(once, 1, __ATOMIC_RELAXED))
        mt_log("[app] panel via %s: %s", (const char *) user, reply ? reply : "-");
    cJSON_Delete(j);
}

static void panel_set(int on) {
    if (!panel_allowed || panel_off == !on) return;
    panel_off = !on;
    panel_woke = 0;
    mt_log("[app] panel %s", on ? "on" : "off");
    luna_call(on ? "luna://com.webos.service.tvpower/power/turnOnScreen"
                 : "luna://com.webos.service.tvpower/power/turnOffScreen",
              "{}", on_panel_reply, "tvpower");
    luna_call("luna://com.webos.service.panelcontroller/setScreenOnOff", on ? "{\"OnOff\":true}" : "{\"OnOff\":false}",
              on_panel_reply, "panelcontroller");
}

/* The TV's own screensaver starts over a still picture too, a few minutes
 * in. While TVF protects the screen itself and is in front, it is declined:
 * it would cover the dimmed picture, and switch a panel TVF turned off on
 * again. (Luna thread) */
#define SCREENSAVER_CLIENT "com.lsd.tvf"

static void on_screensaver_request(const char *reply, void *user) {
    (void) user;
    cJSON *j = cJSON_Parse(reply ? reply : "");
    const cJSON *ts = cJSON_GetObjectItemCaseSensitive(j, "timestamp");
    if (!strcmp(jstr(j, "state"), "Active") && ts) {
        char *t = cJSON_PrintUnformatted(ts); /* as it came, a string or a number */
        int decline = !app.background;
        char p[256];
        snprintf(p, sizeof(p), "{\"clientName\":\"" SCREENSAVER_CLIENT "\",\"ack\":%s,\"timestamp\":%s}",
                 decline ? "false" : "true", t ? t : "0");
        luna_call("luna://com.webos.service.tvpower/power/responseScreenSaverRequest", p, NULL, NULL);
        mt_log("[app] TV screensaver %s", decline ? "declined" : "let through (TVF is in the background)");
        free(t);
    } else if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(j, "returnValue"))) {
        mt_log("[app] TV screensaver: no requests to TVF (%s)", reply ? reply : "-");
    }
    cJSON_Delete(j);
}

static void saver_update(void) {
    if (!saver_t1_ms && !saver_t2_ms) return;
    if (panel_woke) { /* a key the TV kept for itself */
        panel_woke = 0;
        if (panel_off) {
            panel_off = 0;
            mt_log("[app] panel on (by the TV)");
            saver_wake();
        }
    }
    int still = screen_still();
    /* The gap between a long film of an HbbTV page and the TV picture is not a long still picture. */
    if (!still) saver_input_at = SDL_GetTicks();
    uint32_t idle = SDL_GetTicks() - saver_input_at;
    int stage = 0;
    if (still) stage = saver_t2_ms && idle >= saver_t2_ms ? 2 : saver_t1_ms && idle >= saver_t1_ms ? 1 : 0;
    if (stage != saver_stage()) {
        saver_set(stage);
        panel_set(stage != 2);
        if (stage) mt_log("[app] screen protection stage %d (still for %u s)", stage, idle / 1000);
    }
    saver_tick();
}

/* a key while the screen is protected: only wakes it; 1 = swallowed */
static int saver_swallow(const SDL_KeyboardEvent *k, int down) {
    int sc = (int) k->keysym.scancode;
    if (sc == saver_swallow_sc) {
        if (!down) saver_swallow_sc = -1;
        return 1;
    }
    if (!down || !saver_wake()) return 0;
    saver_swallow_sc = sc;
    return 1;
}

/* ---------------- Reception (tvh, banner below the logo) ---------------- */

static void num_de(char *out, size_t n, double v) {
    /* one decimal place, the language's decimal separator, a real minus sign */
    char t[32];
    snprintf(t, sizeof(t), "%.1f", v < 0 ? -v : v);
    char *d = strchr(t, '.');
    if (d) *d = i18n_decimal();
    snprintf(out, n, "%s%s", v < 0 ? "\xE2\x88\x92" : "", t);
}

static float frac(double v, double lo, double hi) {
    double f = (v - lo) / (hi - lo);
    return (float) (f < 0 ? 0 : f > 1 ? 1 : f);
}

/* the reception of the current channel, preformatted (banner, info window); 0 = none */
static int rx_build(const tvhstat_info *i, osd_rx *out) {
    if (!i->channel_id || i->channel_id != tvsrc_status_channel(app.channel)) return 0;
    osd_rx r;
    memset(&r, 0, sizeof(r));
    snprintf(r.provider, sizeof(r.provider), "%s", i->provider);
    char t[40];
    if (i->has_snr) {
        /* bars: SNR 0..20 dB, signal -90..-30 dBm (relative values directly) */
        if (i->snr_abs) {
            num_de(t, sizeof(t), i->snr / 1000.0);
            snprintf(r.snr, sizeof(r.snr), "%.16s dB", t);
            r.snr_frac = frac(i->snr / 1000.0, 0, 20);
        } else {
            snprintf(r.snr, sizeof(r.snr), "%d %%", (int) (i->snr * 100 / 65535));
            r.snr_frac = (float) i->snr / 65535;
        }
    }
    if (i->has_signal) {
        if (i->signal_abs) {
            num_de(t, sizeof(t), i->signal / 1000.0);
            char *c = strchr(t, i18n_decimal()); /* whole dBm are enough */
            if (c) *c = 0;
            snprintf(r.signal, sizeof(r.signal), "%.16s dBm", t);
            r.signal_frac = frac(i->signal / 1000.0, -90, -30);
        } else {
            snprintf(r.signal, sizeof(r.signal), "%d %%", (int) (i->signal * 100 / 65535));
            r.signal_frac = (float) i->signal / 65535;
        }
    }
    if (i->status[0]) {
        r.level = !strcmp(i->status, "GOOD") ? 1 : !strcmp(i->status, "FAINT") ? 2 : 3; /* BAD, NONE */
    }
    if (i->has_unc && i->unc) snprintf(r.errs, sizeof(r.errs), "UNC %u", i->unc);
    else if (i->has_ber && i->ber) snprintf(r.errs, sizeof(r.errs), "BER %u", i->ber);
    if (i->no_access) {
        /* no key (tvheadend fork): the CA systems the channel offers */
        r.ca_failed = 1;
        snprintf(r.ca_via, sizeof(r.ca_via), "%.39s", i->ca_list);
    } else if (i->has_descr) {
        if (!i->caid && !i->ecmtime) {
            r.ca_failed = 1;
        } else {
            char cs[sizeof(i->cardsystem)];
            snprintf(cs, sizeof(cs), "%s", i->cardsystem[0] ? i->cardsystem : "CA");
            if (cs[0] >= 'a' && cs[0] <= 'z') cs[0] = (char) (cs[0] - 'a' + 'A'); /* cryptoworks -> Cryptoworks */
            snprintf(r.ca, sizeof(r.ca), "%.24s %04X", cs, i->caid);
            snprintf(r.ca_time, sizeof(r.ca_time), "%u ms", i->ecmtime);
            /* reader (OSCam), otherwise the path (newcamd, capmt ...) */
            if (i->reader[0]) snprintf(r.ca_via, sizeof(r.ca_via), "%.20s", i->reader);
            else if (i->protocol[0]) snprintf(r.ca_via, sizeof(r.ca_via), "via %.16s", i->protocol);
        }
    }
    snprintf(r.error, sizeof(r.error), "%.40s", i->error);
    *out = r;
    return 1;
}

/* the second line of the "decryption failed" hint: CA systems and reception */
static void noacc_detail(const tvhstat_info *i, char *out, size_t n) {
    osd_rx r;
    size_t o = 0;
    out[0] = 0;
    if (i->ca_list[0]) o += (size_t) snprintf(out + o, n - o, "%s", i->ca_list);
    if (!rx_build(i, &r)) return;
    if (r.signal[0] && o < n)
        o += (size_t) snprintf(out + o, n - o, "%s%s %s", o ? " \xC2\xB7 " : "", _("Signal"), r.signal);
    if (r.snr[0] && o < n) o += (size_t) snprintf(out + o, n - o, "%sSNR %s", o ? " \xC2\xB7 " : "", r.snr);
    if (i->status[0] && o < n) {
        const char *q = !strcmp(i->status, "GOOD")    ? _("Good")
                        : !strcmp(i->status, "FAINT") ? _("Weak")
                        : !strcmp(i->status, "BAD")   ? _("Bad")
                                                      : _("No signal");
        snprintf(out + o, n - o, "%s%s", o ? " \xC2\xB7 " : "", q);
    }
}

static tvhstat_info rx_last; /* the last reception state (also for the info window) */

static void show_reception(const tvhstat_info *i) {
    osd_rx r;
    rx_last = *i;
    osd_set_rx(rx_build(i, &r) ? &r : NULL);
}

/* info window: reception (as in the banner, with a quality line) and DVB ids below the logo */
static void info_rx_update(void) {
    const tvhstat_info *i = &rx_last;
    osd_rx r;
    int have = rx_build(i, &r);
    if (have) {
        const char *q = !i->status[0]                 ? ""
                        : !strcmp(i->status, "GOOD")  ? _("Good")
                        : !strcmp(i->status, "FAINT") ? _("Weak")
                        : !strcmp(i->status, "BAD")   ? _("Bad")
                                                      : _("No signal");
        size_t o = (size_t) snprintf(r.quality, sizeof(r.quality), "%s", q);
        if (i->has_ber && o < sizeof(r.quality))
            o += (size_t) snprintf(r.quality + o, sizeof(r.quality) - o, "%sBER %u", o ? " \xC2\xB7 " : "", i->ber);
        if (i->has_unc && o < sizeof(r.quality))
            snprintf(r.quality + o, sizeof(r.quality) - o, "%sUNC %u", o ? " \xC2\xB7 " : "", i->unc);
    }
    char ids[48] = "";
    int onid, tsid, sid;
    if (player_dvb_ids(app.pl, &onid, &tsid, &sid))
        snprintf(ids, sizeof(ids), "%d \xC2\xB7 %d \xC2\xB7 %d", onid, tsid, sid);
    info_set_rx(have ? &r : NULL, ids);
}

/* the audio track remembered for the channel has turned out to be only in its HTTP stream (the PMT
 * lookup of a subscription without it): go over to that */
static void live_http_tick(void) {
    if (!livehttp_merged() || app.background || recplay_active() || live_held() || !app.url[0]) return;
    player_track t[PLAYER_MAX_TRACKS];
    int cur, n = player_audio_tracks(app.pl, t, PLAYER_MAX_TRACKS, &cur), i = livehttp_wanted(t, n, cur);
    if (i < 0) return;
    mt_log("[app] the audio track of channel %d is only in the HTTP stream", app.channel);
    live_audio(&t[i]);
}

static void reception_tick(void) {
    uint32_t want = 0;
    if (!app.background && !recplay_active() && app.url[0] && !live_held()) {
        player_status st;
        player_status_get(app.pl, &st);
        uint32_t ch = tvsrc_status_channel(app.channel);
        /* reception also while a scrambled channel waits for its key */
        if (!livehttp_on() && (st.first_frame || tvhstat_no_access(ch, NULL))) want = ch;
    }
    tvhstat_watch(want);
    tvhstat_info ti;
    int changed = tvhstat_get(&ti);
    if (changed) show_reception(&ti);
    /* the region chosen cannot be had (its transponder, no free tuner): tvh sends another one */
    if (changed && ti.variant[0] && app.variant[0] && !strcmp(ti.variant_asked, app.variant) &&
        strcmp(ti.variant, app.variant) && !app.variant_told) {
        char t[192];
        snprintf(t, sizeof(t), _("%s is not available, this is %s"), app.variant, ti.variant);
        osd_message(t, 6000, 0);
        app.variant_told = 1;
    }
    /* info window: with the reception, and once a second (the DVB ids of the PMT lookup come later) */
    static uint32_t info_at;
    if (info_visible() && (changed || SDL_GetTicks() - info_at >= 1000)) {
        info_at = SDL_GetTicks();
        info_rx_update();
    }
}

static void on_play(const tvsrc_play_info *p) {
    int ch = p->channel;
    const char *url = p->url;
    const char *name = p->name;
    int initial = p->initial;
    const epg_entry *now = &p->now, *next = &p->next;
    mt_log("[app] play %d \"%s\" %s%s", ch, name, url, initial ? " (initial)" : "");
    if (!initial) saver_wake();

    player_status st;
    player_status_get(app.pl, &st);
    /* reconnecting to the current channel: do not restart */
    if (initial && ch == app.channel && !strcmp(url, app.url) && st.active) {
        osd_set_nownext(now, next);
        app.now_stop = now->stop;
        app.nn_requested = 0;
        return;
    }
    /* (another region of the channel is another service, with its own app) */
    int other_service = ch != app.channel || strcmp(p->variant, app.variant) || strcmp(url, app.url);
    if (ch != app.channel) info_close(); /* was showing the old channel */
    if (ch != app.channel || strcmp(p->variant, app.variant)) app.variant_told = 0;
    app.channel = ch;
    snprintf(app.url, sizeof(app.url), "%s", url);
    snprintf(app.chname, sizeof(app.chname), "%s", name);
    snprintf(app.variant, sizeof(app.variant), "%s", p->variant);
    char label[160]; /* for the banner: with the region chosen */
    snprintf(label, sizeof(label), "%s%s%s", name, app.variant[0] ? " \xC2\xB7 " : "", app.variant);
    /* new channel: retries of the old one, including the hint, are over */
    app.retries = 0;
    app.retry_at = 0;
    app.stalled = 0;
    retry_clear();
    livehttp_channel(ch, url);
    live_source();
    if (other_service) {
        app.zapping = 1;
        hbbweb_service(ch, name, hbbtv_rewrites());
        app.zapping = 0;
        if (!app.hbb_media_on) { /* what the app did to the picture of the channel before */
            app.hbb_bc_off = app.hbbtv_live_off = 0;
            app.hbb_bc_off_at = app.hbb_bc_on_at = 0;
        }
    }
    if (ch != aoff_channel) aoff_load(ch);
    app.now_stop = now->stop;
    app.nn_requested = 0;
    if (!settings_looking()) epg_close();
    search_close();
    osd_set_channel(ch, label, p->icon);
    snprintf(app.icon, sizeof(app.icon), "%s", p->icon ? p->icon : "");
    osd_set_nownext(now, next);
    osd_show(OSD_ZAP_MS);
    if (!*url) {
        osd_message(_("No stream for this channel"), 4000, 1);
        player_stop(app.pl);
        return;
    }
    apply_audio_pref(ch);
    if (!initial) app.rx_live_off = 0; /* chosen from outside (Kore) while the reception page is open */
    if (!app.background && !live_held()) live_start();
}

/* ---------------- From tvsrc/tvrec ---------------- */

static void app_play(const tvsrc_play_info *p) {
    app.svc_mode = 0; /* a channel */
    if (recplay_active()) {
        /* tvh reconnected during a recording: keep playing, report the state */
        if (p->initial) {
            recplay_report();
            return;
        }
        recplay_exit();
    }
    recbrowser_close();
    on_play(p);
}

static void app_now_next(const epg_entry *now, const epg_entry *next) {
    if (app.svc_mode) return; /* that of the channel before, a service of the list plays */
    osd_set_nownext(now, next);
    app.now_stop = now->stop;
    app.nn_requested = 0;
}

static void app_groups_changed(void) { epg_refresh(); }
static void app_grid(cJSON *grid) { epg_on_grid(grid); }
static void app_schedule(cJSON *schedule) { recdlg_on_schedule(schedule); }
static void app_found(cJSON *found) { search_on_found(found); }

static void app_connected(int up) {
    if (up) {
        osd_message(NULL, 0, 0);
        svclist_on_connected();
    } else
        osd_message(_("No connection to the TVH server - hold red for settings"), 0, 1);
}

static void app_recordings(cJSON *list) {
    mt_log("[app] %d recordings", cJSON_GetArraySize(list));
    recbrowser_on_recordings(list);
}

static void app_timers(cJSON *list) {
    recbrowser_on_timers(list);
    epg_refresh();
}

static void app_play_recording(cJSON *item) {
    hbbweb_close("recording");
    tshift_stop();
    subs_set_source(0, 0);
    aoff_load(0);
    ttx_set_source(0);
    if (!settings_looking()) epg_close();
    search_close();
    recbrowser_close();
    recdlg_close();
    choice_close();
    recplay_start(item);
    cJSON_Delete(item);
}

static void app_timer_result(const char *action, int ok, const char *err) {
    char t[160];
    int failed = recdlg_result_text(action, ok, err, t, sizeof(t));
    osd_message(t, failed ? 5000 : 3000, failed);
}

/* ---------------- EPG actions ---------------- */

static void epg_request(long start, long duration) { tvsrc_grid(start, duration); }

/* ---------------- All services (svclist/svcsrc) ---------------- */

static char g_htsp_host[64]; /* for the URL of a service */
static int g_htsp_port;
static char g_add_name[128]; /* service a channel is made of */

/* play a service of tvh (no channel: no EPG, no recording) */
static void app_play_service(const char *id, const char *name) {
    if (recplay_active()) recplay_exit();
    recbrowser_close();
    char url[160];
    snprintf(url, sizeof(url), "htsp://%s:%d/s/%s", g_htsp_host, g_htsp_port, id);
    tvsrc_play_info p;
    memset(&p, 0, sizeof(p));
    p.channel = 0;
    p.name = name;
    p.url = url;
    p.icon = p.variant = "";
    app.channel = -1; /* (on_play: a new service is a new "channel" - HbbTV, info) */
    on_play(&p);
    app.svc_mode = 1;
    snprintf(app.svc_id, sizeof(app.svc_id), "%s", id);
    osd_message(_("Service without a channel: no EPG, no recording"), 4000, 0);
}

/* CH+/- while a service plays: the next one of the service list */
static void svc_zap(int dir) {
    char id[40], name[128];
    if (svclist_step(app.svc_id, dir, id, sizeof(id), name, sizeof(name))) app_play_service(id, name);
}

static void svl_sources(void) { svcsrc_sources(); }
static void svl_services(const char *orbital, const char *network) { svcsrc_services(orbital, network); }
static void svl_bouquets(const char *orbital) { svcsrc_bouquets(orbital && *orbital ? orbital : NULL); }
static void svl_add_channel(const char *id, const char *name) {
    snprintf(g_add_name, sizeof(g_add_name), "%s", name);
    svcsrc_add_channel(id);
}

static void svs_channel_added(const char *id, uint32_t channel, int existing, const char *err) {
    char msg[256];
    if (!channel) {
        if (err && !strcmp(err, "noaccess"))
            snprintf(msg, sizeof(msg), "%s", _("Making a channel needs the admin right in TVH"));
        else snprintf(msg, sizeof(msg), "%s: %s", _("No channel made"), err ? err : "?");
        if (server_visible()) server_note(msg);
        else if (svclist_visible()) svclist_note(msg);
        else osd_message(msg, 5000, 1);
        return;
    }
    snprintf(msg, sizeof(msg), "%s: %s", existing ? _("Channel exists already") : _("Channel made"), g_add_name);
    if (server_visible()) server_note(msg);
    else if (svclist_visible()) svclist_note(msg);
    else osd_message(msg, 4000, 0);
    svclist_channel_added(id);
}

/* Selecting the channel that is already playing (list, EPG, digits): no restart
 * as long as the live stream plays cleanly - only the banner (nothing with HbbTV
 * open). It is still restarted if it has broken off, has no picture yet,
 * or a recording or HbbTV media are currently playing instead of live. In timeshift
 * it stays time-shifted (back to live: Back) */
static int tune_is_noop(int channel) {
    if (channel != app.channel || !app.url[0] || recplay_active() || live_held()) return 0;
    player_status st;
    player_status_get(app.pl, &st);
    if (!st.active || !st.first_frame || st.ended || app.retry_at || app.retries) return 0;
    mt_log("[app] channel %d already playing - no restart", channel);
    if (!hbbweb_foreground()) {
        tvsrc_refresh_now_next();
        osd_show(OSD_INFO_MS);
    }
    return 1;
}

static void tune(int channel) {
    if (tune_is_noop(channel)) return;
    /* An app has switched the picture of this channel off, or plays a video of its own. The viewer selects
     * the channel, which ends it (TS 102 796 6.2.2.6), and the picture comes back */
    if (channel == app.channel && app.hbbtv_live_off && !recplay_active()) hbbweb_close("channel selected again");
    else tvsrc_tune(channel);
}

/* region: that of a row of the unfolded channel, chosen with it */
static void epg_tune(int channel, const char *region) {
    const char *names[VARIANTS_MAX], *def;
    int chosen, n = region ? tvsrc_variants(channel, names, VARIANTS_MAX, &def, &chosen) : 0;
    if (n && strcmp(region, chosen >= 0 ? names[chosen] : def) != 0) {
        int on = channel == tvsrc_channel(); /* then it plays by that already */
        tvsrc_set_variant(channel, strcmp(region, def) ? region : NULL);
        if (on) return;
    }
    tune(channel);
}

static void epg_record(int channel, const char *region, double event_id) { recdlg_open(channel, region, event_id); }

static cJSON *epg_regions(int channel, long start, long duration) { return tvsrc_regions(channel, start, duration); }

/* ---------------- Recording dialog ---------------- */

static void rd_request(int channel, const char *region) { tvsrc_schedule(channel, region); }

/* timer action for an event (EPG/schedule: id = event) or a
 * timer (recordings: eventId, timerId, autorecId); result: app_timer_result */
static void rd_action(const char *action, const cJSON *b, int channel, const char *region) {
    const cJSON *ev = cJSON_GetObjectItemCaseSensitive(b, "eventId");
    if (!cJSON_IsNumber(ev)) ev = cJSON_GetObjectItemCaseSensitive(b, "id");
    uint32_t event = cJSON_IsNumber(ev) ? (uint32_t) ev->valuedouble : 0;
    uint32_t timer = (uint32_t) jnum(b, "timerId");
    mt_log("[app] Timer: %s event %u timer %u series %s channel %d", action, event, timer, jstr(b, "autorecId"),
           channel);
    tvrec_action(action, event, timer, jstr(b, "autorecId"), channel, region, NULL, NULL);
}

/* the other showings of a programme, from the recording dialog */
static void rd_search(const char *title) {
    recdlg_close();
    osd_hide();
    search_open(title);
}

/* ---------------- Search in the guide ---------------- */

static void search_tune(int channel) {
    search_close();
    epg_close();
    tune(channel);
}

/* ---------------- Recordings ---------------- */

static void rb_request(void) {
    tvrec_request_list(0);
    tvrec_request_list(1);
}

/* (a timer of the list is for the region it records, "" = the default one, not
 * for the one chosen for the channel now) */
static void rb_action(const char *action, const cJSON *b, int channel) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(b, "variant");
    rd_action(action, b, channel, cJSON_IsString(v) ? v->valuestring : NULL);
}

static void rb_play(const char *id, int from_start) { tvrec_play_uuid(id, from_start); }

/* browser closed at the top level: if nothing is playing (recording finished),
 * back to live TV */
static void rb_closed(void) {
    player_status st;
    player_status_get(app.pl, &st);
    if (!recplay_active() && !st.active) tvsrc_tune_current();
}

static void rp_exited(const char *id) { recbrowser_open(id); }

static long long subs_now_pts(void) { return player_stream_pts(app.pl); }

static void ttx_zap(int dir) {
    if (app.svc_mode) svc_zap(dir > 0 ? 1 : -1);
    else tvsrc_step(dir > 0 ? 1 : -1);
}

static uint32_t fetch_sdl_event = (uint32_t) -1;
static void fetch_wake(void) {
    if (fetch_sdl_event == (uint32_t) -1) return; /* still before fetch_init */
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = fetch_sdl_event;
    SDL_PushEvent(&e);
}

/* ---------------- Keys ---------------- */

static void tune_digits(void) {
    int n = atoi(app.digits);
    app.digits[0] = 0;
    osd_number("");
    if (n > 0) tune(n);
}

static void digit(int d) {
    /* 0 without input: back to the previous channel */
    if (d == 0 && !app.digits[0]) {
        tvsrc_tune_last();
        return;
    }
    size_t n = strlen(app.digits);
    if (n < 4) {
        app.digits[n] = (char) ('0' + d);
        app.digits[n + 1] = 0;
    }
    osd_number(app.digits);
    app.digit_at = SDL_GetTicks();
    if (strlen(app.digits) >= 4) tune_digits();
}

/* a TVF window is open and gets the keys - also on top of an HbbTV app
 * (e.g. teletext via Blue long: arrows and Fastext belong to it) */
/* ---------------- Info window (OK long in the live picture) ---------------- */

/* DVB genre (EN 300 468, content_nibble 1/2) as tvh reports it as contentType */
static const char *genre_name(unsigned g) {
    static const struct {
        unsigned code;
        const char *name;
    } tab[] = {
        {0x10, N_("Movie")}, {0x11, N_("Crime")}, {0x12, N_("Adventure")}, {0x13, N_("Science fiction")},
        {0x14, N_("Comedy")}, {0x15, N_("Soap")}, {0x16, N_("Romance")}, {0x17, N_("Historical")},
        {0x18, N_("Adult")}, {0x20, N_("News")}, {0x21, N_("News/weather")}, {0x22, N_("Magazine")},
        {0x23, N_("Documentary")}, {0x24, N_("Discussion")}, {0x30, N_("Show")}, {0x31, N_("Quiz")},
        {0x32, N_("Variety")}, {0x33, N_("Talk show")}, {0x40, N_("Sport")}, {0x41, N_("Sports event")},
        {0x42, N_("Sports magazine")}, {0x43, N_("Football")}, {0x44, N_("Tennis")}, {0x45, N_("Team sports")},
        {0x46, N_("Athletics")}, {0x47, N_("Motor sport")}, {0x48, N_("Water sport")}, {0x49, N_("Winter sports")},
        {0x4A, N_("Equestrian")}, {0x4B, N_("Martial arts")}, {0x50, N_("Children")}, {0x51, N_("Pre-school")},
        {0x55, N_("Cartoons")}, {0x60, N_("Music")}, {0x61, N_("Rock/pop")}, {0x62, N_("Classical music")},
        {0x63, N_("Folk music")}, {0x64, N_("Jazz")}, {0x65, N_("Musical/opera")}, {0x66, N_("Ballet")},
        {0x70, N_("Arts/culture")}, {0x80, N_("Society")}, {0x81, N_("Report")}, {0x82, N_("Economics")},
        {0x90, N_("Knowledge")}, {0x91, N_("Nature")}, {0x92, N_("Technology")}, {0x93, N_("Medicine")},
        {0x94, N_("Travel")}, {0xA0, N_("Leisure")}, {0xA1, N_("Travel")}, {0xA5, N_("Cooking")},
        {0xA6, N_("Shopping")}, {0xA7, N_("Gardening")},
    };
    static const char *main_names[16] = {NULL, N_("Movie"), N_("News"), N_("Show"), N_("Sport"), N_("Children"),
                                         N_("Music"), N_("Arts/culture"), N_("Society"), N_("Knowledge"), N_("Leisure"),
                                         NULL, NULL, NULL, NULL, NULL};
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if (tab[i].code == g) return _(tab[i].name);
    const char *m = main_names[(g >> 4) & 0xF];
    return m ? _(m) : NULL;
}

static void info_from_tvsrc(const tvsrc_event *e, info_event *o) {
    o->id = e->id;
    o->start = (long) e->start;
    o->stop = (long) e->stop;
    snprintf(o->title, sizeof(o->title), "%s", e->title);
    snprintf(o->subtitle, sizeof(o->subtitle), "%s", e->subtitle);
    size_t m = 0;
#define META(...)                                                                                                      \
    do {                                                                                                               \
        if (m < sizeof(o->meta))                                                                                       \
            m += (size_t) snprintf(o->meta + m, sizeof(o->meta) - m, "%s", m ? "  \xC2\xB7  " : "");                  \
        if (m < sizeof(o->meta)) m += (size_t) snprintf(o->meta + m, sizeof(o->meta) - m, __VA_ARGS__);               \
    } while (0)
    const char *g = e->genre ? genre_name(e->genre) : NULL;
    if (g) META("%s", g);
    if (e->season && e->episode) META(_("Season %u, episode %u"), e->season, e->episode);
    else if (e->episode) META(_("Episode %u"), e->episode);
    else if (e->onscreen[0]) META("%.20s", e->onscreen);
    if (e->year) META("%u", e->year);
    if (e->age) META(_("%u+"), e->age);
    if (e->stop > e->start) META("%ld min", (long) ((e->stop - e->start + 30) / 60));
    if (e->regional) META("%s", _("Regional"));
#undef META
    /* short text before the long text if tvh has both and it is not already the
     * subtitle (DVB EIT of the private channels: short text = subtitle) */
    if (e->summary[0] && e->text[0] && strcmp(e->summary, e->subtitle))
        snprintf(o->text, sizeof(o->text), "%s\n\n%s", e->summary, e->text);
    else snprintf(o->text, sizeof(o->text), "%s", e->text[0] ? e->text : e->summary);
    char other[1500];
    if (e->regional && tvsrc_other_regions(e->id, other, sizeof(other))) {
        size_t l = strlen(o->text);
        if (l + strlen(other) + 64 > sizeof(o->text)) l = sizeof(o->text) - strlen(other) - 64;
        while (l && (o->text[l] & 0xC0) == 0x80) l--; /* (not within a character) */
        snprintf(o->text + l, sizeof(o->text) - l, "%s%s\n%s", l ? "\n\n" : "", _("In other regions:"), other);
    }
    snprintf(o->image, sizeof(o->image), "%s", e->image);
}

static void open_info(void) {
    info_data d;
    memset(&d, 0, sizeof(d));
    d.number = app.channel;
    snprintf(d.channel, sizeof(d.channel), "%s%s%s", app.chname, app.variant[0] ? " \xC2\xB7 " : "", app.variant);
    snprintf(d.logo, sizeof(d.logo), "%s", app.icon);
    tvsrc_event e;
    if (tvsrc_event_info(app.channel, 0, &e)) {
        d.have_now = 1;
        info_from_tvsrc(&e, &d.now);
    }
    if (tvsrc_event_info(app.channel, 1, &e)) {
        d.have_next = 1;
        info_from_tvsrc(&e, &d.next);
    }
    osd_hide();
    info_open(&d);
    info_rx_update();
}

static int tvf_overlay(void) {
    return server_visible() || settings_visible() || subs_adjusting() || aoff_adjusting || choice_visible() || ttx_visible() || recdlg_visible() || recbrowser_visible() ||
           search_visible() || epg_visible() || svclist_visible() || info_visible();
}

static void open_teletext(void) {
    if (recplay_active() || !ttx_available() ||
        (!strncmp(app.url, "htsp://", 7) && !sidedata_has_teletext())) {
        /* without the one of the broadcast the digital one, an HbbTV app */
        if (recplay_active() || !app.side_local || !hbbweb_open_teletext())
            osd_message(livehttp_or(_("No teletext for this channel")), 3000, 0);
    } else {
        osd_hide();
        ttx_open();
    }
}

static void on_key(int key) {
    if (server_visible()) { /* (over the settings, from where it opens) */
        server_key(key);
        return;
    }
    if (settings_visible()) {
        settings_key(key);
        return;
    }
    if (!app.key_to_tvf && !tvf_overlay() && hbbweb_key(key)) return;
    if (subs_adjusting() && subs_adjust_key(key)) return;
    if (aoff_adjusting && aoff_key(key)) return;
    if (choice_visible() && choice_key(key)) return;
    if (ttx_visible() && ttx_key(key)) return;
    if (recdlg_visible() && recdlg_key(key)) return;
    if (recbrowser_visible() && recbrowser_key(key)) return;
    if (search_visible() && search_key(key)) return;
    if (svclist_visible() && svclist_key(key)) return;
    if (epg_visible() && epg_key(key)) return;
    if (info_visible()) {
        if (key == KEY_RECORD) { /* record the event shown */
            uint32_t id = info_event_id();
            info_close();
            recdlg_open(app.channel, NULL, id);
            return;
        }
        if (info_key(key)) return;
    }
    if (recplay_active() && !KEY_IS_DIGIT(key) && recplay_key(key)) return;
    if (KEY_IS_DIGIT(key)) {
        digit(key - KEY_DIGIT0);
        return;
    }
    switch (key) {
    case KEY_CH_UP:
        if (app.svc_mode) svc_zap(1);
        else tvsrc_step(1);
        break;
    case KEY_CH_DOWN:
        if (app.svc_mode) svc_zap(-1);
        else tvsrc_step(-1);
        break;
    case KEY_OK:
        /* like the HTML5 app: in timeshift or with the banner visible, pause/resume */
        if (app.digits[0]) tune_digits();
        else if (tshift_active() || (osd_visible() && tshift_available())) tshift_toggle_pause();
        else if (osd_visible()) osd_hide();
        else {
            if (!app.svc_mode) tvsrc_refresh_now_next();
            osd_show(OSD_INFO_MS);
        }
        break;
    case KEY_LEFT: tshift_seek(-30); break; /* timeshift 30 s back */
    case KEY_RIGHT:
        if (tshift_active()) tshift_seek(30); /* at the end: live */
        break;
    case KEY_PLAY:
        if (tshift_active() && player_paused(app.pl)) tshift_toggle_pause();
        break;
    case KEY_PAUSE:
        if (!player_paused(app.pl)) tshift_toggle_pause();
        break;
    case KEY_PLAYPAUSE: tshift_toggle_pause(); break;
    case KEY_REWIND: tshift_seek(-30); break;
    case KEY_FFWD:
        if (tshift_active()) tshift_seek(30);
        break;
    case KEY_INFO:
        if (osd_visible()) osd_hide();
        else {
            if (!app.svc_mode) tvsrc_refresh_now_next();
            osd_show(OSD_INFO_MS);
        }
        break;
    case KEY_BACK:
        /* in timeshift back to live, otherwise clear the input or the banner, otherwise
         * the channel list (like the HTML5 app) */
        if (tshift_active()) {
            tshift_live();
        } else if (app.digits[0]) {
            app.digits[0] = 0;
            osd_number("");
        } else if (osd_visible()) {
            osd_hide();
        } else if (app.svc_mode) {
            svclist_open(app.svc_id);
        } else {
            epg_open(app.channel);
        }
        break;
    case KEY_UP:
    case KEY_DOWN:
        osd_hide();
        if (app.svc_mode) svclist_open(app.svc_id);
        else epg_open(app.channel);
        break;
    case KEY_YELLOW: open_audio_menu(); break;
    case KEY_RED: /* the broadcaster's HbbTV in our own renderer */
        if (recplay_active()) break;
        if (app.side_local && hbbweb_open()) osd_hide();
        else osd_message(livehttp_or(_("No HbbTV for this channel")), 3000, 0);
        break;
    case KEY_GREEN:
        osd_hide();
        epg_close();
        recbrowser_open(NULL);
        break;
    case KEY_BLUE: open_teletext(); break;
    case KEY_RECORD:
        osd_hide();
        if (app.svc_mode)
            osd_message(_("A service without a channel cannot be recorded - make it a channel (Green in the service list)"),
                        5000, 0);
        else recdlg_open(app.channel, NULL, 0);
        break;
    case KEY_STOP: /* like the HTML5 app: in timeshift back to live, otherwise quit */
        if (tshift_active()) {
            tshift_live();
            break;
        }
        mt_log("[app] Stop: quitting app");
        g_quit = 1;
        break;
    default: break;
    }
}

/* ---------------- HbbTV in our own renderer (hbbweb.c) ---------------- */

/* What hbbweb.c starts apps for: 0 = no channel plays that could have some, 1 = only with
 * Red, 2 = its autostart app starts by itself */
static int hbb_service(void) {
    if (!app.side_local || !app.url[0] || app.background || app.rx_live_off || recplay_active()) return 0;
    player_status st;
    player_status_get(app.pl, &st);
    return g_radio_screen && (st.radio || tvsrc_channel_radio(app.channel)) ? 1 : 2;
}

/* Live picture with HbbTV: off while the page's media are playing (they need
 * the decoder) or the page has stopped the TV picture */
static void hbb_live_apply(void) {
    int off = app.hbb_media_on || app.hbb_bc_off;
    if (off && !app.hbbtv_live_off) {
        app.hbbtv_live_off = 1;
        player_stop(app.pl);
    } else if (!off && app.hbbtv_live_off) {
        app.hbbtv_live_off = 0;
        if (app.url[0] && !app.background && !live_held() && !app.zapping) live_start();
    }
}

static void hbb_media(int playing) {
    app.hbb_media_on = playing;
    hbb_live_apply();
}

static void hbb_broadcast(int on, int returned) {
    app.hbb_bc_on_at = 0;
    if (on && app.hbb_bc_off_at) {
        app.hbb_bc_off_at = 0; /* stopped and bound again at once: the picture keeps running */
        mt_log("[app] HbbTV: TV picture stopped and back at once - left running");
        return;
    }
    if (!on && !app.hbb_bc_off) {
        if (!app.hbb_bc_off_at) app.hbb_bc_off_at = (SDL_GetTicks() + HBB_BC_OFF_MS) | 1;
        return;
    }
    if (app.hbb_bc_off == !on) return;
    if (returned) {
        app.hbb_bc_on_at = (SDL_GetTicks() + HBB_BC_ON_MS) | 1;
        return;
    }
    app.hbb_bc_off = !on;
    mt_log("[app] HbbTV: TV picture back");
    hbb_live_apply();
}

/* main loop: a pending stop() or release() of the page takes effect */
static void hbb_broadcast_tick(void) {
    if (app.hbb_bc_on_at && (int32_t) (SDL_GetTicks() - app.hbb_bc_on_at) >= 0) {
        app.hbb_bc_on_at = 0;
        app.hbb_bc_off = 0;
        mt_log("[app] HbbTV: TV picture returned by the app%s", app.hbb_media_on ? " - after its video" : "");
        hbb_live_apply();
    }
    if (!app.hbb_bc_off_at || (int32_t) (SDL_GetTicks() - app.hbb_bc_off_at) < 0) return;
    app.hbb_bc_off_at = 0;
    app.hbb_bc_off = 1;
    mt_log("[app] HbbTV: TV picture stopped by the app");
    hbb_live_apply();
}

static int hbb_broadcast_shown(void) {
    player_status st;
    player_status_get(app.pl, &st);
    return !live_held() && st.active && st.first_frame;
}

static void hbb_step(int dir) { ttx_zap(dir); }

/* events of the channel, the running one first */
#define HBB_PROGRAMMES 24
static char *hbb_programmes(void) {
    static tvsrc_event ev[HBB_PROGRAMMES * 2];
    int n = tvsrc_events(app.channel, ev, HBB_PROGRAMMES * 2), sent = 0;
    int64_t now = time(NULL);
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < n && i < HBB_PROGRAMMES * 2 && sent < HBB_PROGRAMMES; i++) {
        if (ev[i].stop <= now) continue;
        /* short text of the event: tvh has it as summary or subtitle, or only one text at all */
        const char *text = ev[i].summary[0] ? ev[i].summary : ev[i].subtitle[0] ? ev[i].subtitle : ev[i].text;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", ev[i].title);
        if (text[0]) cJSON_AddStringToObject(o, "text", text);
        if (ev[i].text[0]) cJSON_AddStringToObject(o, "long", ev[i].text);
        cJSON_AddNumberToObject(o, "start", (double) ev[i].start);
        cJSON_AddNumberToObject(o, "duration", (double) (ev[i].stop - ev[i].start));
        if (ev[i].age) cJSON_AddNumberToObject(o, "age", ev[i].age);
        cJSON_AddItemToArray(a, o);
        sent++;
    }
    char *s = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return s;
}

static int hbb_radio(void) { return tvsrc_channel_radio(app.channel); }

static void hbb_video(int x, int y, int w, int h) { player_set_video_rect(app.pl, x, y, w, h); }
static void hbb_volume(int percent) { player_set_volume(app.pl, percent); }

static int hbb_dvb_ids(int *onid, int *tsid, int *sid) { return player_dvb_ids(app.pl, onid, tsid, sid); }

/* HbbTV getComponents(): video, audio and subtitles of the subscription with component tag
 * (tvh with HTSP extension); sub = subtitle ID as in subs.c */
static char *hbb_components(void) {
    player_component c[PLAYER_MAX_COMPONENTS];
    int n = player_components(app.pl, c, PLAYER_MAX_COMPONENTS);
    subs_option so[SUBS_MAX];
    int cur = -1;
    subs_options(so, SUBS_MAX, &cur);
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        char sub[24] = "";
        if (c[i].kind == 2 && c[i].ttx_page) snprintf(sub, sizeof(sub), "%03X", c[i].ttx_page);
        else if (c[i].kind == 2) snprintf(sub, sizeof(sub), "dvb:%d:%d", c[i].index, c[i].composition);
        cJSON_AddNumberToObject(o, "kind", c[i].kind);
        cJSON_AddNumberToObject(o, "index", c[i].index);
        if (c[i].tag >= 0) cJSON_AddNumberToObject(o, "tag", c[i].tag);
        cJSON_AddStringToObject(o, "enc", c[i].encoding);
        cJSON_AddStringToObject(o, "lang", c[i].lang);
        cJSON_AddBoolToObject(o, "ad", c[i].kind == 1 && c[i].audio_type == 3);
        cJSON_AddBoolToObject(o, "hi", c[i].kind == 2 ? c[i].hearing : c[i].audio_type == 2);
        if (c[i].channels) cJSON_AddNumberToObject(o, "ch", c[i].channels);
        if (sub[0]) cJSON_AddStringToObject(o, "sub", sub);
        cJSON_AddBoolToObject(o, "active", c[i].kind == 2 ? cur >= 0 && !strcmp(so[cur].id, sub) : c[i].active);
        cJSON_AddItemToArray(a, o);
    }
    char *s = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return s;
}

/* HbbTV selectComponent/unselectComponent: only for this session (no
 * remembered choice); unselecting audio keeps the current track */
static void hbb_component(int kind, int index, const char *sub, int on) {
    if (kind == 1 && on) {
        player_track t[PLAYER_MAX_TRACKS];
        int cur = -1, n = player_audio_tracks(app.pl, t, PLAYER_MAX_TRACKS, &cur);
        for (int i = 0; i < n; i++)
            if (t[i].pid == index && i != cur && !t[i].http) {
                mt_log("[app] HbbTV selects audio track %d", index);
                player_select_audio(app.pl, index);
            }
    } else if (kind == 2) {
        if (on && sub && sub[0]) subs_select_session(sub);
        else if (!on) subs_select_session(NULL);
    }
}

/* catch-up service in our own renderer (hbbmedia.c): live picture off/on, video window */
static void hbb_live(int on) { hbb_media(!on); }
static const char *hbb_window(void) { return player_window_id(app.pl); }
static void hbb_source(int w, int h) { player_set_video_source(app.pl, w, h); }

/* A page can change between WebKit's videos and LG's pipeline. Each of the two returns the
 * live picture a moment after its last video, but not if the other one is playing by then. */
static void web_live(int on) {
    if (on && hbbmedia_active()) return;
    if (on) hbbweb_video_back();
    hbb_live(on);
}
static void lg_live(int on) {
    if (!on || !webmedia_active()) hbb_live(on);
}
static void web_video(int x, int y, int w, int h) {
    if (!hbbmedia_active()) hbb_video(x, y, w, h);
}

static void hbb_closed(void) {
    app.hbb_bc_off = 0; /* without an app the TV picture applies again */
    app.hbb_bc_off_at = app.hbb_bc_on_at = 0;
    /* WebKit was playing itself: the media server returns the live picture
     * once WebKit's pipeline is gone (otherwise both would fight over the decoder) */
    if (webmedia_active()) return;
    player_set_video_rect(app.pl, 0, 0, 0, 0);
    if (app.zapping) {
        app.hbb_media_on = app.hbbtv_live_off = 0;
        return;
    }
    if (app.hbbtv_live_off) {
        hbb_media(0);
        return;
    }
    /* a page without a replacement (with its own player) does not report its video,
     * but may have taken the decoder from the live picture: then restart
     * right away (not only via the retry) */
    player_status st;
    player_status_get(app.pl, &st);
    if (app.url[0] && !app.background && !recplay_active() && !live_held() && (st.ended || !st.active)) {
        mt_log("[app] after HbbTV: restarting live picture");
        app.retries = 0;
        app.retry_at = 0;
        retry_clear();
        live_start();
    }
}

/* Magic Remote wheel: lists up/down, teletext page forward/back, recording
 * and timeshift +/-30 s, HbbTV see hbbweb_wheel, in the live picture channel +/-1
 * (like LG's own live TV) */
/* pointer to the topmost open view */
static void on_pointer(int ev, int x, int y) {
    if (ev == PTR_UP && saver_swallow_up) {
        saver_swallow_up = 0; /* the press woke the screen */
        return;
    }
    if (saver_wake()) {
        saver_swallow_up = ev == PTR_DOWN;
        return;
    }
    if (subs_adjusting() || aoff_adjusting || ttx_visible()) return;
    if (server_visible()) server_pointer(ev, x, y);
    else if (settings_visible()) settings_pointer(ev, x, y);
    else if (choice_visible()) choice_pointer(ev, x, y);
    else if (recdlg_visible()) recdlg_pointer(ev, x, y);
    else if (recbrowser_visible()) recbrowser_pointer(ev, x, y);
    else if (search_visible()) search_pointer(ev, x, y);
    else if (svclist_visible()) svclist_pointer(ev, x, y);
    else if (epg_visible()) epg_pointer(ev, x, y);
    else if (info_visible()) info_pointer(ev, x, y);
    else if (hbbweb_pointer(ev, x, y)) return; /* HbbTV page with pointer control */
    else if (recplay_active()) recplay_pointer(ev, x, y);
    else if (ev == PTR_UP) on_key(KEY_OK); /* live picture, HbbTV without pointer: click like OK */
}

/* forget held keys (background, focus lost): no late "long" */
static void reset_keys(void) {
    app.held_ok = app.held_ok_long = 0;
    app.held_color = app.held_color_long = 0;
    app.held_digit = 0;
    app.ok_pending = 0;
}

static void pointer_visible(int vis) {
    if (vis == app.pointer) return;
    app.pointer = vis;
    if (vis) app.held_ok = 0; /* OK press with pointer movement: neither short nor long */
    mt_log("[app] pointer %s", vis ? "visible" : "hidden");
    if (!vis) {
        recplay_pointer_gone();
        hbbweb_pointer_gone();
    }
}

/* Hide the pointer of the Magic Remote on the screen too; moving the remote brings it back. Needed on webOS 4: there
 * it appears with a long red press and then stays through the arrow keys - where it is, its position would choose
 * another row again after every one of them. ms: what still reports it for so long does not count */
static void cursor_off(int ms) {
    SDL_webOSCursorVisibility(SDL_FALSE);
    app.cursor_off_at = SDL_GetTicks();
    app.cursor_off_ms = ms;
    pointer_visible(0);
}

/* the pointer shows up or moves: 1 = not wanted now, hidden again */
static int cursor_unwanted(void) {
    if (!app.cursor_off_at || SDL_GetTicks() - app.cursor_off_at >= (uint32_t) app.cursor_off_ms) return 0;
    SDL_webOSCursorVisibility(SDL_FALSE);
    return 1;
}

static void on_wheel(int dir) {
    if (saver_wake()) return;
    int key = dir > 0 ? KEY_UP : KEY_DOWN;
    if (aoff_adjusting) aoff_key(dir > 0 ? KEY_RIGHT : KEY_LEFT); /* offsets: up = later */
    else if (subs_adjusting()) subs_adjust_key(dir > 0 ? KEY_RIGHT : KEY_LEFT);
    else if (server_visible()) server_wheel(dir);
    else if (settings_visible()) settings_wheel(dir);
    else if (choice_visible()) choice_key(key);
    else if (ttx_visible()) ttx_key(key); /* Up = next page */
    else if (recdlg_visible()) recdlg_key(key);
    else if (recbrowser_visible()) recbrowser_key(key);
    else if (search_visible()) search_wheel(dir);
    else if (svclist_visible()) svclist_wheel(dir);
    else if (epg_visible()) epg_wheel(dir);
    else if (info_visible()) info_wheel(dir);
    else if (recplay_active()) recplay_wheel(dir);
    else if (hbbweb_wheel(dir)) return; /* HbbTV open: wheel goes to the page, never a channel change */
    else if (tshift_active()) tshift_seek(dir > 0 ? 30 : -30);
    else if (app.svc_mode) svc_zap(dir > 0 ? 1 : -1);
    else tvsrc_step(dir > 0 ? 1 : -1);
}

static int key_is_color(int key) { return key == KEY_RED || key == KEY_GREEN || key == KEY_YELLOW || key == KEY_BLUE; }

/* OK in the live picture (no TVF window, no pointer, no partially entered
 * channel number; with HbbTV open only if the app does not take OK): short as
 * before, long the info window */
static int live_ok(void) {
    return !tvf_overlay() && !recplay_active() && !app.pointer && !app.digits[0] &&
           !hbbweb_takes(KEY_OK);
}

/* OK in the channel list (no dialog over it): short switches, long opens
 * the recording dialog (a channel with regions: shows them) - the Magic Remote has no INFO or REC key for apps */
static int list_ok(void) {
    return epg_visible() && !search_visible() && !settings_visible() && !choice_visible() && !recdlg_visible() &&
           !app.pointer;
}

/* Blue in the channel or service list: short the group selection, long
 * the other list; Yellow in the channel list: short the other view, long the
 * search (the remote sends no repeats of colour keys, so short can only be
 * decided on release) */
static int list_color(int key) {
    return ((key == KEY_BLUE && (epg_visible() || svclist_visible())) || (key == KEY_YELLOW && epg_visible())) &&
           !search_visible() && !recdlg_visible() && !settings_visible() && !choice_visible();
}

/* ---- Basic settings (settings page) ----
 * Stored in prefs; whatever is missing comes from the defaults here. "" = off. */
#ifndef TVF_DEFAULT_TVH_HOST /* build option (CMake, local.env) */
#define TVF_DEFAULT_TVH_HOST ""
#endif
static void cfg_get(const char *key, char *out, size_t n) {
    const cJSON *v = prefs_get(key);
    if (cJSON_IsString(v)) {
        snprintf(out, n, "%s", v->valuestring);
        return;
    }
    if (cJSON_IsNumber(v)) {
        snprintf(out, n, "%d", (int) v->valuedouble);
        return;
    }
    if (!strcmp(key, "tvh.host")) {
        snprintf(out, n, "%s", TVF_DEFAULT_TVH_HOST);
        return;
    }
    if (!strcmp(key, "tvh.http_port")) snprintf(out, n, "9981");
    else if (!strcmp(key, "tvh.htsp_port")) snprintf(out, n, "9982");
    else if (!strcmp(key, "hbbtv.egress")) snprintf(out, n, "rules");
    else if (!strcmp(key, "hbbtv.ua")) snprintf(out, n, "auto");
    else if (!strcmp(key, "web.media")) snprintf(out, n, "auto");
    else if (!strcmp(key, "keys.layout")) snprintf(out, n, "classic");
    else if (!strcmp(key, "ui.saver_dim")) snprintf(out, n, "1");
    else if (!strcmp(key, "ui.saver_dark")) snprintf(out, n, "5");
    else if (!strcmp(key, "ui.lang")) snprintf(out, n, "auto");
    else if (!strcmp(key, "ui.keyboard")) snprintf(out, n, "auto");
    else if (!strcmp(key, "ui.size")) snprintf(out, n, "normal");
    else if (!strcmp(key, "ui.guide_span")) snprintf(out, n, "3");
    else if (!strcmp(key, "ui.skin")) snprintf(out, n, SKIN_DEFAULT);
    else if (!strncmp(key, "ui.skin.", 8)) snprintf(out, n, "auto");
    else if (!strcmp(key, "radio.ta")) snprintf(out, n, "switch");
    else if (!strcmp(key, "radio.ta_volume")) snprintf(out, n, "0");
    else if (!strcmp(key, "radio.hbbtv")) snprintf(out, n, "app");
    else if (!strcmp(key, "kore.name")) snprintf(out, n, "TVF");
    else if (!strcmp(key, "kore.http_port")) snprintf(out, n, "8080");
    else if (!strcmp(key, "kore.tcp_port")) snprintf(out, n, "9090");
    else out[0] = 0;
}

static int cfg_int(const char *key) {
    char b[32];
    cfg_get(key, b, sizeof(b));
    return atoi(b);
}

/* who plays the videos of HbbTV pages */
static hbbweb_player hbb_player(void) {
    char v[16];
    cfg_get("web.media", v, sizeof(v));
    return !strcmp(v, "browser") ? HBBWEB_PLAYER_BROWSER : !strcmp(v, "tv") ? HBBWEB_PLAYER_TV : HBBWEB_PLAYER_AUTO;
}

static void settings_restart(void) {
    mt_log("[app] settings changed - restarting");
    g_restart = 1;
    g_quit = 1;
}

/* the guide while its size is chosen on the settings page */
static void settings_guide(int on, int grid) {
    if (!on) {
        epg_close();
        return;
    }
    epg_open(app.channel > 0 ? app.channel : tvsrc_channel());
    epg_view(grid);
}

/* a service of the page for reception and scan */
/* The live picture of this TV takes a tuner, and its RF input is set to the polarisation of its transponder: what the
 * reception page starts would wait for that tuner, or be refused. A channel over IP or a recording is in nobody's way. */
static int reception_live_on(void) {
    return app.url[0] && !app.background && !recplay_active() && !live_held() &&
           (app.svc_mode || tvsrc_status_channel(app.channel) != 0);
}

static void reception_live_hold(int hold) {
    if (hold && reception_live_on()) {
        app.rx_live_off = 1;
        mt_log("[app] live picture stopped for the reception page");
        hbbweb_close("reception page");
        tshift_stop();
        player_stop(app.pl);
    } else if (!hold && app.rx_live_off) {
        app.rx_live_off = 0;
        if (!app.url[0] || app.background || recplay_active()) return;
        mt_log("[app] live picture again");
        app.retries = 0;
        app.retry_at = 0;
        app.stalled = 0;
        live_source();
        live_start();
    }
}

static void reception_play(const char *id, const char *name) {
    app.rx_live_off = 0; /* (this channel does not come back) */
    settings_close(); /* (first: it would come back into view) */
    server_close();
    app_play_service(id, name);
}

static void open_settings(void) {
    osd_hide();
    settings_open();
}

#define FIND_WAIT_MS 1500

/* search the network for tvh servers (settings page, start without a server) */
static void app_find(void) {
    if (mdns_find_tvh(FIND_WAIT_MS) == 0) g_finding = 1;
    else settings_servers(NULL, 0);
}

/* the result of the search: to the settings page; at the start without a
 * server the only one found is taken (TVF restarts with it), otherwise the
 * page opens to choose or enter one */
static void found_servers(void) {
    mdns_tvh f[MDNS_TVH_MAX];
    int n = mdns_find_tvh_result(f, MDNS_TVH_MAX);
    if (n < 0) return;
    g_finding = 0;
    settings_server s[MDNS_TVH_MAX];
    for (int i = 0; i < n; i++) {
        char hn[64];
        snprintf(hn, sizeof(hn), "%s", f[i].hostname);
        size_t l = strlen(hn);
        if (l > 6 && !strcmp(hn + l - 6, ".local")) hn[l - 6] = 0;
        snprintf(s[i].label, sizeof(s[i].label), "%s \xE2\x80\x93 %s (%s)", f[i].name, hn, f[i].addr);
        snprintf(s[i].host, sizeof(s[i].host), "%s", f[i].addr);
        s[i].http_port = f[i].http_port;
        s[i].htsp_port = f[i].htsp_port;
    }
    if (!g_find_first) {
        settings_servers(s, n);
        return;
    }
    g_find_first = 0;
    /* (with tvhTest nothing is saved: the page shows it instead) */
    if (n == 1 && !g_tvh_test) {
        mt_log("[app] the only tvh server in the network: %s - taken", s[0].label);
        prefs_set("tvh.host", cJSON_CreateString(s[0].host));
        if (s[0].http_port > 0) prefs_set("tvh.http_port", cJSON_CreateNumber(s[0].http_port));
        prefs_set("tvh.htsp_port", cJSON_CreateNumber(s[0].htsp_port));
        settings_restart();
        return;
    }
    osd_hide();
    settings_servers(s, n);
    settings_open_at(n ? "tvh.find" : "tvh.host",
                     n ? _("Choose the TVH server with left/right, then save")
                       : _("No TVH server found in the network - enter its address"));
}

/* tvh refuses the user: once the settings at the login */
static void app_noaccess(void) {
    if (g_noaccess_shown || settings_visible()) return;
    g_noaccess_shown = 1;
    osd_hide();
    settings_open_at("tvh.user", _("The TVH server refused the login - enter user and password"));
}

/* Colour key short with HbbTV open: to the app if its keyset requests it.
 * Otherwise not to TVF (that would differ depending on the keyset), only a
 * hint, and so does Red (KEY_RED in on_key) */
static void color_short(int key) {
    if (hbbweb_active() && !tvf_overlay()) {
        if (hbbweb_key(key)) return;
        if (key != KEY_RED) {
            osd_message(key == KEY_GREEN    ? _("Recordings: hold green")
                        : key == KEY_YELLOW ? _("Audio: hold yellow")
                                            : _("Teletext: hold blue"),
                        2000, 0);
            return;
        }
    }
    on_key(key);
}

/* Colour key long: TVF (recordings, audio, teletext); Red long closes HbbTV
 * that is in front, and otherwise opens the settings - also over an app that
 * started by itself and shows only its hint - in both key layouts */
static void color_long(int key) {
    if (key == KEY_RED && hbbweb_foreground()) {
        hbbweb_close("red long");
        osd_message(_("HbbTV closed"), 2000, 0);
        return;
    }
    if (key == KEY_RED && !tvf_overlay()) {
        open_settings();
        return;
    }
    /* Yellow long in the channel list: the search. Blue long there: all services, and back */
    if (key == KEY_YELLOW && list_color(key)) {
        search_open(NULL);
        return;
    }
    if (key == KEY_BLUE && epg_visible() && list_color(key)) {
        epg_close();
        svclist_open(app.svc_mode ? app.svc_id : NULL);
        return;
    }
    if (key == KEY_BLUE && svclist_visible() && list_color(key)) {
        svclist_close();
        epg_open(app.channel > 0 ? app.channel : tvsrc_channel());
        return;
    }
    app.key_to_tvf = 1;
    on_key(key);
    app.key_to_tvf = 0;
}

/* OK long: in the channel list the regions or the recording dialog for the row (where
 * that is not possible, like OK), otherwise the info window */
static void ok_long(void) {
    if (epg_visible()) {
        if (!epg_ok_long()) on_key(KEY_OK);
        return;
    }
    open_info();
}

/* Colour key held: long already after COLOR_LONG_MS, not only on
 * release (the remote does not repeat colour keys); OK in the live picture
 * after OK_LONG_MS (repeats of OK do not count) */
static void color_hold_tick(void) {
    if (app.held_ok && !app.held_ok_long && SDL_GetTicks() - app.held_ok_at >= OK_LONG_MS) {
        app.held_ok_long = 1;
        mt_log("[app] key OK long");
        ok_long();
    }
    if (!app.held_color || app.held_color_long || SDL_GetTicks() - app.held_color_at < COLOR_LONG_MS) return;
    app.held_color_long = 1;
    mt_log("[app] key %s long", key_name(app.held_color));
    color_long(app.held_color);
}

/* Digit keys only take effect on release: when held long, webOS starts the key's
 * quick access, which must not trigger a channel change beforehand. */
static void on_sdl_key(const SDL_KeyboardEvent *k, int down) {
    int key = key_from_sdl(k);
    int kc = (int) k->keysym.sym;
    /* the pointer appearing wakes the screen, but its notification goes on */
    if (k->keysym.scancode == (SDL_Scancode) SDL_WEBOS_SCANCODE_CURSOR_SHOW && down) {
        if (cursor_unwanted()) return;
        saver_wake();
    } else if (saver_swallow(k, down)) return;
    /* webOS decides Red itself: when held long no red key arrives, only
     * this code (and webOS shows the pointer) */
    if (k->keysym.scancode == (SDL_Scancode) SCANCODE_RED_LONG) {
        if (down && !k->repeat) {
            mt_log("[app] key RED long");
            cursor_off(CURSOR_OFF_RED_MS);
            color_long(KEY_RED);
            app.cursor_off_at = SDL_GetTicks(); /* (a page that opens takes its time) */
        }
        return;
    }
    if (k->keysym.scancode == (SDL_Scancode) SDL_WEBOS_SCANCODE_CURSOR_SHOW ||
        k->keysym.scancode == (SDL_Scancode) SDL_WEBOS_SCANCODE_CURSOR_HIDE) {
        if (down) pointer_visible(k->keysym.scancode == (SDL_Scancode) SDL_WEBOS_SCANCODE_CURSOR_SHOW);
        return;
    }
    /* arrow keys hide the pointer */
    if (down && app.pointer && (key == KEY_UP || key == KEY_DOWN || key == KEY_LEFT || key == KEY_RIGHT))
        cursor_off(CURSOR_OFF_KEY_MS);
    if (key == KEY_OK && app.pointer) {
        /* pointer visible: the click decides; if none comes, the key counts */
        if (down && !k->repeat && SDL_GetTicks() - app.mouse_at > CLICK_DEDUP_MS) app.ok_pending = SDL_GetTicks();
        return;
    }
    /* OK in the live picture: short on release as before (banner, pause), long
     * after OK_LONG_MS (color_hold_tick) the info window; in the channel
     * list short switches, long opens the recording dialog; all events
     * of this press belong here (the info window does not get the
     * release) */
    if (key == KEY_OK && ((down && !k->repeat && (live_ok() || list_ok())) || app.held_ok)) {
        if (down) {
            if (!k->repeat) {
                app.held_ok = 1;
                app.held_ok_at = SDL_GetTicks();
                app.held_ok_long = 0;
            }
        } else {
            int was_long = app.held_ok_long;
            app.held_ok = 0;
            if (!was_long) {
                mt_log("[app] key OK");
                on_key(KEY_OK);
            }
        }
        return;
    }
    if (KEY_IS_DIGIT(key)) {
        if (down) {
            if (app.held_digit == kc) {
                app.held_long = 1; /* repeat */
            } else {
                app.held_digit = kc;
                app.held_at = SDL_GetTicks();
                app.held_long = k->repeat != 0;
            }
        } else if (app.held_digit == kc) {
            int is_long = app.held_long || SDL_GetTicks() - app.held_at > DIGIT_LONG_MS;
            app.held_digit = 0;
            if (!is_long) on_key(key);
        }
        return;
    }
    /* Colour keys with HbbTV open (no TVF window): short = app, long = TVF;
     * Blue in the channel/service list: short groups, long the other list.
     * Red long: SCANCODE_RED_LONG.
     * Short on release, long after COLOR_LONG_MS (color_hold_tick) or on
     * the first repeat; whether the key belongs here is decided by the
     * first press */
    if (key_is_color(key) &&
        ((down && !k->repeat && ((hbbweb_active() && !tvf_overlay()) || list_color(key))) ||
         app.held_color == key)) {
        uint32_t now = SDL_GetTicks();
        if (down) {
            if (!k->repeat || app.held_color != key) {
                app.held_color = key;
                app.held_color_at = now;
                app.held_color_long = 0;
            } else if (!app.held_color_long) {
                app.held_color_long = 1;
                mt_log("[app] key %s long", key_name(key));
                color_long(key);
            }
        } else {
            int was_long = app.held_color_long, is_long = now - app.held_color_at >= COLOR_LONG_MS;
            app.held_color = 0;
            if (!was_long) {
                mt_log("[app] key %s%s", key_name(key), is_long ? " long" : "");
                if (is_long) color_long(key);
                else color_short(key);
            }
        }
        return;
    }
    static uint32_t at;
    if (!down || k->repeat) {
        /* repeat only for navigating lists, and pages: not faster than they can draw */
        if (!down || !(key == KEY_UP || key == KEY_DOWN || key == KEY_LEFT || key == KEY_RIGHT)) return;
        if (!(epg_visible() || search_visible() || svclist_visible() || settings_visible()) &&
            (tvf_overlay() || !hbbweb_takes(key) || SDL_GetTicks() - at < WEB_REPEAT_MS))
            return;
    }
    at = SDL_GetTicks();
    if (key == KEY_NONE) {
        mt_log("[app] unmapped key: scancode=%d keycode=%d (%s)", (int) k->keysym.scancode,
               (int) k->keysym.sym, SDL_GetKeyName(k->keysym.sym));
        return;
    }
    mt_log("[app] key %s", key_name(key));
    on_key(key);
}

/* reply to LUNA from the debug port (libhelpers thread): whole, long ones in
 * chunks "reply <offset>/<length>:" (a log line holds 2 KB) */
#define LUNA_DEBUG_CHUNK 1500
static void on_luna_debug_reply(const char *reply, void *user) {
    (void) user;
    size_t len = reply ? strlen(reply) : 0;
    if (len <= LUNA_DEBUG_CHUNK) {
        mt_log("[luna] reply: %s", reply ? reply : "(none)");
        return;
    }
    for (size_t off = 0; off < len; off += LUNA_DEBUG_CHUNK) {
        mt_log("[luna] reply %zu/%zu: %.1500s", off, len, reply + off);
        SDL_Delay(2); /* do not overrun the UDP log */
    }
}

/* development aid: commands from the debug port */
static void kore_tv_on_test(void);

/* debug LOCAL <path>: reply of our own teletext/subtitle store to the log */
static void on_local_debug(void *user, int status, const char *body, size_t len) {
    (void) user;
    mt_log("[debug] local -> %d (%zu bytes), picture pts %lld: %.900s", status, len, player_stream_pts(app.pl),
           body ? body : "");
}

static void on_debug(const char *c) {
    mt_log("[debug] %.200s", c);
    if (!strncmp(c, "LOCAL ", 6)) {
        char u[256];
        snprintf(u, sizeof(u), "local:%s", c + 6);
        fetch_get(u, on_local_debug, NULL);
        return;
    }
    if (!strncmp(c, "WEBJS ", 6)) {
        /* evaluate an expression in the HbbTV page; result line by line as
         * [web:js] lines prefixed with "WEBJS" */
        size_t n = strlen(c + 6) + 320;
        char *js = malloc(n);
        if (js) {
            snprintf(js, n,
                     "(function(){var r;try{r=(function(){return %.8000s;})();}catch(e){r='error '+e;}"
                     "r=typeof r==='string'?r:JSON.stringify(r);String(r).split('\\n').forEach("
                     "function(l){console.log('WEBJS '+l);});})()",
                     c + 6);
            webr_eval(js);
            free(js);
        }
        return;
    }
    if (!strncmp(c, "KEYSHORT ", 9) || !strncmp(c, "KEYLONG ", 8)) { /* colour key/OK short/long as if pressed */
        int lng = c[3] == 'L', off = lng ? 8 : 9;
        if (!strcmp(c + off, "OK")) {
            if (lng && (live_ok() || list_ok())) ok_long();
            else on_key(KEY_OK);
            return;
        }
        for (int k = 1; k <= KEY_FFWD; k++)
            if (key_is_color(k) && !strcmp(c + off, key_name(k))) {
                if (lng) color_long(k);
                else color_short(k);
            }
    } else if (!strncmp(c, "KEY ", 4)) {
        if (saver_wake()) return; /* like the remote: only wakes */
        for (int k = 1; k <= KEY_FFWD; k++) {
            if (!strcmp(c + 4, key_name(k))) {
                on_key(k);
                return;
            }
        }
        if (c[4] >= '0' && c[4] <= '9' && !c[5]) on_key(KEY_DIGIT0 + (c[4] - '0'));
    } else if (!strncmp(c, "SHOT ", 5)) {
        ui_screenshot_send(c + 5);
    } else if (!strncmp(c, "KEYLAYOUT ", 10)) { /* KEYLAYOUT <hbbtv|classic>: for this run, the setting stays */
        hbbweb_set_keys_first(!strcmp(c + 10, "hbbtv"));
    } else if (!strncmp(c, "CHANNEL ", 8)) { /* CHANNEL <number>: tune a channel (no digits sent blind) */
        int ch = atoi(c + 8);
        if (ch > 0) tune(ch);
    } else if (!strncmp(c, "AIT ", 4)) { /* AIT <json>: the apps of a channel without tuning it (hbbweb.h) */
        mt_log("[debug] given AIT -> %d", hbbweb_open_given(app.channel, c + 4, hbbtv_rewrites()));
    } else if (!strncmp(c, "SERVICE ", 8)) { /* SERVICE <uuid> [name]: play a service of tvh, as the service list does */
        char id[40] = "";
        int n = 0;
        if (sscanf(c + 8, "%39s %n", id, &n) >= 1 && id[0]) {
            const char *name = n ? c + 8 + n : "";
            app_play_service(id, *name ? name : id);
        }
    } else if (!strncmp(c, "AOFF ", 5)) { /* AOFF <ms|clear> [channel]: sound offset (test, cleanup) */
        char v[16] = "";
        int ch = aoff_channel;
        sscanf(c + 5, "%15s %d", v, &ch);
        int clear = !strcmp(v, "clear");
        aoff_store(ch, atoi(v), clear);
        if (ch == aoff_channel) {
            aoff_dirty = 0;
            aoff_load(ch);
        }
        mt_log("[app] audio offset of channel %d: %s", ch, clear ? "removed (and the last one set)" : v);
    } else if (!strcmp(c, "TVON")) { /* test: as if the TV had just been switched on (Kore rule) */
        kore_tv_on_test();
    } else if (!strncmp(c, "CURSOR ", 7)) { /* CURSOR 1|0: the pointer on the screen (its events tell what came of it) */
        int on = atoi(c + 7) != 0;
        SDL_bool r = SDL_webOSCursorVisibility(on ? SDL_TRUE : SDL_FALSE);
        mt_log("[app] cursor %s: %d", on ? "on" : "off", (int) r);
    } else if (!strncmp(c, "PTR ", 4)) { /* PTR MOVE|DOWN|UP x y */
        char what[8];
        int x, y;
        if (sscanf(c + 4, "%7s %d %d", what, &x, &y) == 3) {
            pointer_visible(1);
            on_pointer(!strcmp(what, "DOWN") ? PTR_DOWN : !strcmp(what, "UP") ? PTR_UP : PTR_MOVE, x, y);
        }
    } else if (!strncmp(c, "VDROP ", 6)) { /* VDROP <s>: discard video (test of the picture watchdog) */
        player_test_drop_video(app.pl, atoi(c + 6));
    } else if (!strncmp(c, "CUT", 3) && (!c[3] || c[3] == ' ')) { /* CUT [n]: cut the file connection (test) */
        player_test_cut(app.pl, c[3] ? atoi(c + 4) : 0);
    } else if (!strcmp(c, "FRAMES")) {
        /* FRAMES: what drawing the UI took since the last FRAMES (how heavy is a skin on this TV?) */
        mt_log("[app] UI passes that took time: %u, %u ms in all, the longest %u ms", g_fr_n, g_fr_sum, g_fr_max);
        g_fr_n = g_fr_sum = g_fr_max = 0;
    } else if (!strncmp(c, "SKIN ", 5)) {
        /* SKIN <id>: this skin for all screens; SKIN <group> <id>: for a group of them ("banner");
         * SKIN reload: read the files again. Not stored: the settings are as they were. */
        char a[32] = "", b[32] = "";
        int na = sscanf(c + 5, "%31s %31s", a, b);
        if (na == 1 && !strcmp(a, "reload")) skin_reload();
        else if (na == 2) skin_select(a, b);
        else if (na == 1) skin_select(NULL, a);
        mt_log("[app] skin %s %s", a, b);
    } else if (!strncmp(c, "SIZE ", 5)) { /* SIZE <percent> [hours]: of the lists, and of the time grid (not stored) */
        int pc = 100, h = 0;
        sscanf(c + 5, "%d %d", &pc, &h);
        skin_size(pc);
        if (h) epg_span(h);
        mt_log("[app] size %d%%, %d h", pc, h);
    } else if (!strncmp(c, "TRAFFIC ", 8)) { /* TRAFFIC 1|0: a traffic announcement of the channel on/off (test) */
        g_ta_test = atoi(c + 8) != 0;
        mt_log("[app] test: traffic announcement %s", g_ta_test ? "on" : "off");
    } else if (!strncmp(c, "WHEEL ", 6)) { /* WHEEL 1 / WHEEL -1 */
        on_wheel(atoi(c + 6) > 0 ? 1 : -1);
    } else if (!strncmp(c, "LUNA ", 5)) { /* LUNA <uri> <json>: call a system service */
        char uri[256];
        int n = 0;
        if (sscanf(c + 5, "%255s %n", uri, &n) == 1 && n > 0) {
            int r = luna_call(uri, c + 5 + n, on_luna_debug_reply, NULL);
            mt_log("[luna] %s -> %s", uri, r == 0 ? "sent" : "failed");
        }
    } else if (!strncmp(c, "RECFILE ", 8)) { /* RECFILE <url>: a TS file played like a recording (test) */
        cJSON *item = cJSON_CreateObject();
        if (item) {
            cJSON_AddStringToObject(item, "id", "debug");
            cJSON_AddStringToObject(item, "title", "Test file");
            cJSON_AddStringToObject(item, "fileUrl", c + 8);
            app_play_recording(item);
        }
    } else if (!strncmp(c, "MEDIA ", 6)) { /* MEDIA <URI|HLS|MPEG-DASH> <url>: media URL instead of live */
        char type[16];
        int n = 0;
        if (sscanf(c + 6, "%15s %n", type, &n) == 1 && n > 0) {
            app.hbbtv_live_off = 1;
            player_play_media(app.pl, type, c + 6 + n);
        }
    } else if (!strncmp(c, "HMEDIA ", 7)) { /* HMEDIA <url>: like an HbbTV page (uMediaServer via Luna) */
        hbbmedia_play(99, c + 7, "", 0);
    } else if (!strncmp(c, "HMEDIAT ", 8)) { /* HMEDIAT <URI|HLS|MPEG-DASH> <url> */
        char type[16];
        int n = 0;
        if (sscanf(c + 8, "%15s %n", type, &n) == 1 && n > 0) hbbmedia_play(99, c + 8 + n, type, 0);
    } else if (!strcmp(c, "DRMLOAD")) { /* load the PlayReady client (test T1) */
        hbbdrm_load();
    } else if (!strncmp(c, "DRMPROXY ", 9)) { /* DRMPROXY 0|1: licences direct / via the relay */
        hbbdrm_proxy(atoi(c + 9));
    } else if (!strncmp(c, "DRMOVR ", 7)) { /* DRMOVR <la_url>: licence URL override (T2) */
        char x[2048];
        snprintf(x, sizeof(x),
                 "<PlayReadyInitiator xmlns=\"http://schemas.microsoft.com/DRM/2007/03/protocols/\">"
                 "<LicenseServerUriOverride><LA_URL>%s</LA_URL></LicenseServerUriOverride></PlayReadyInitiator>",
                 c + 7);
        hbbdrm_send(HBBDRM_INITIATOR, x, HBBDRM_PLAYREADY, NULL, NULL);
    } else if (!strncmp(c, "DRMMSG ", 7)) { /* DRMMSG <initiator XML> */
        hbbdrm_send(HBBDRM_INITIATOR, c + 7, HBBDRM_PLAYREADY, NULL, NULL);
    } else if (!strcmp(c, "DRMRESET")) {
        hbbdrm_reset();
    } else if (!strcmp(c, "DRMUNLOAD")) {
        hbbdrm_unload();
    } else if (!strncmp(c, "HMEDIADRM ", 10)) { /* HMEDIADRM 0|1: subsequent HMEDIA with option.drm */
        hbbmedia_drm(atoi(c + 10));
    } else if (!strncmp(c, "HMEDIAOPT ", 10)) { /* HMEDIAOPT 1: transport type in option (old way) */
        hbbmedia_transport_in_option(atoi(c + 10));
    } else if (!strcmp(c, "HMEDIASTOP")) {
        hbbmedia_stop_all();
    } else if (!strncmp(c, "WEBMEDIA ", 9)) { /* WEBMEDIA auto|browser|tv: who plays the videos of the pages */
        prefs_set("web.media", cJSON_CreateString(c + 9));
        hbbweb_set_player(hbb_player());
    } else if (!strncmp(c, "WEBMEDIACT ", 11)) { /* WEBMEDIACT LIVE|none|...: contentsType of the web pipelines */
        prefs_set("web.mediactype", cJSON_CreateString(c + 11));
        webmedia_set_ctype(c + 11);
    } else if (!strncmp(c, "HMEDIASEEK ", 11)) {
        hbbmedia_seek(99, atof(c + 11));
    } else if (!strcmp(c, "MEDIASTOP")) {
        if (app.hbbtv_live_off) {
            app.hbbtv_live_off = 0;
            if (app.url[0]) live_start();
        }
    } else if (!strncmp(c, "MEDIASEEK ", 10)) {
        player_media_seek(app.pl, atof(c + 10));
    } else if (!strncmp(c, "MEDIAPAUSE ", 11)) {
        player_set_paused(app.pl, atoi(c + 11));
    } else if (!strncmp(c, "CDMTEST ", 8)) { /* CDMTEST <system> <licence server> <PSSH>: check the TV's CDMs */
        cdmtest_start(c + 8);
    } else if (!strcmp(c, "MEDIASTAT")) {
        player_media m;
        player_media_get(app.pl, &m);
        mt_log("[app] media: active %d playing %d ended %d error %d pos %lld ms duration %lld ms", m.active, m.playing,
               m.ended, m.error, (long long) m.pos_ms, (long long) m.dur_ms);
    }
}

/* ---------------- Foreground/background ---------------- */

static void go_background(const char *why) {
    if (app.background) return;
    app.background = 1;
    sidedata_traffic_lost();
    reset_keys();
    mt_log("[app] background (%s): playback stopped", why);
    server_pause(1);
    /* the HbbTV app ends like on an input change of the TV; its media server
     * pipeline would otherwise keep the decoder */
    hbbmedia_background(1);
    hbbweb_close("background");
    hbbmedia_stop_all();
    if (recplay_active()) recplay_suspend();
    else {
        tshift_stop();
        player_stop(app.pl);
    }
}

static void go_foreground(const char *why) {
    if (!app.background) return;
    app.background = 0;
    mt_log("[app] foreground (%s)", why);
    hbbmedia_background(0);
    server_pause(0);
    if (recplay_active()) recplay_resume();
    else if (app.url[0] && !app.rx_live_off) {
        tshift_on_play(livehttp_on() ? "" : app.url, app.timeshift);
        live_start();
    }
}

static void on_window(const SDL_WindowEvent *w) {
    switch (w->event) {
    case SDL_WINDOWEVENT_HIDDEN:
    case SDL_WINDOWEVENT_MINIMIZED: go_background("window hidden"); break;
    case SDL_WINDOWEVENT_SHOWN:
    case SDL_WINDOWEVENT_RESTORED: go_foreground("window shown"); break;
    case SDL_WINDOWEVENT_FOCUS_LOST: reset_keys(); break;
    default: break;
    }
    mt_log("[app] window event %d", w->event);
}

/* ---------------- Start ---------------- */

/* menu language of the TV (webOS settings, "de-DE" -> "de") and the languages
 * of its on-screen keyboards. The context stays static: a late answer finds it */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int done;
    char lang[16], keyboard[16], country[8];
} g_tvlang = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, "", "", ""};

static void on_tv_lang(const char *reply, void *user) {
    (void) user;
    cJSON *j = reply ? cJSON_Parse(reply) : NULL;
    const cJSON *info = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "settings"), "localeInfo");
    const char *ui = jstr(cJSON_GetObjectItemCaseSensitive(info, "locales"), "UI"), *kb = NULL;
    /* "keyboards": ["en", "de"] - English is always there, so the one of the menu language counts, else the first */
    const cJSON *e;
    cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(info, "keyboards")) {
        if (!cJSON_IsString(e)) continue;
        int same = ui && !strncmp(e->valuestring, ui, 2);
        if (!kb || same) kb = e->valuestring;
        if (same) break;
    }
    pthread_mutex_lock(&g_tvlang.lock);
    if (ui) snprintf(g_tvlang.lang, sizeof(g_tvlang.lang), "%s", ui);
    if (kb) snprintf(g_tvlang.keyboard, sizeof(g_tvlang.keyboard), "%s", kb);
    g_tvlang.done = 1;
    pthread_cond_signal(&g_tvlang.cond);
    pthread_mutex_unlock(&g_tvlang.lock);
    cJSON_Delete(j);
}

/* ask for it: 0 = an answer will come */
static int tv_language_ask(void) {
    return luna_call("luna://com.webos.settingsservice/getSystemSettings", "{\"keys\":[\"localeInfo\"]}", on_tv_lang, NULL);
}

/* country the TV is set to ("AUT"), for the pages of the broadcasters */
static void on_tv_country(const char *reply, void *user) {
    (void) user;
    cJSON *j = reply ? cJSON_Parse(reply) : NULL;
    const char *c = jstr(cJSON_GetObjectItemCaseSensitive(j, "settings"), "country");
    if (c && strlen(c) == 3) {
        pthread_mutex_lock(&g_tvlang.lock);
        snprintf(g_tvlang.country, sizeof(g_tvlang.country), "%s", c);
        pthread_mutex_unlock(&g_tvlang.lock);
        mt_log("[app] TV country: %s", c);
    }
    cJSON_Delete(j);
}

static void tv_country(char *out, size_t n) {
    pthread_mutex_lock(&g_tvlang.lock);
    snprintf(out, n, "%s", g_tvlang.country);
    pthread_mutex_unlock(&g_tvlang.lock);
}

/* size of the TV's panel in inches, for the capabilities that the pages read; 0 = not known */
static int g_tv_inches;
static void on_tv_panel(const char *reply, void *user) {
    (void) user;
    cJSON *j = reply ? cJSON_Parse(reply) : NULL;
    const char *s = jstr(cJSON_GetObjectItemCaseSensitive(j, "configs"), "tv.model.moduleInchType");
    int inches = s ? atoi(s) : 0;
    if (inches >= 10 && inches <= 200) {
        __atomic_store_n(&g_tv_inches, inches, __ATOMIC_RELAXED);
        mt_log("[app] TV panel: %d inches", inches);
    }
    cJSON_Delete(j);
}
static int tv_inches(void) { return __atomic_load_n(&g_tv_inches, __ATOMIC_RELAXED); }

/* language of the TV's keyboard, "" = not known */
static void tv_keyboard(char *out, size_t n) {
    pthread_mutex_lock(&g_tvlang.lock);
    snprintf(out, n, "%s", g_tvlang.keyboard);
    pthread_mutex_unlock(&g_tvlang.lock);
}

/* the menu language: waits at most 1.5 s for the answer */
static void tv_ui_language(char *out, size_t n) {
    out[0] = 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 500000000L;
    ts.tv_sec += 1 + ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&g_tvlang.lock);
    while (!g_tvlang.done)
        if (pthread_cond_timedwait(&g_tvlang.cond, &g_tvlang.lock, &ts) != 0) break;
    snprintf(out, n, "%s", g_tvlang.lang);
    pthread_mutex_unlock(&g_tvlang.lock);
    mt_log("[app] TV language: %s", out[0] ? out : "unknown (no answer)");
}

static void res_dir_of_exe(char *out, size_t n) {
    char exe[480];
    ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (len <= 0) {
        snprintf(out, n, "res");
        return;
    }
    exe[len] = 0;
    char *slash = strrchr(exe, '/');
    if (slash) *slash = 0;
    snprintf(out, n, "%s/res", exe);
}

/* WebKit bundle (tvf-web): a remembered path (launch parameter webBundle), otherwise
 * - also with "auto" or if the remembered one lacks run.sh - the package
 * com.lsd.tvf.web next to TVF (package-web.sh), otherwise the old location on the
 * developer partition */
#define WEB_BUNDLE_TEMP "/media/developer/temp/tvf-web-sdk/tvf-web-sdk-armhf"
static void web_bundle(const char *res, const char *want, char *out, size_t n) {
    char run[600];
    if (want && *want && strcmp(want, "auto")) {
        snprintf(run, sizeof(run), "%s/run.sh", want);
        if (access(run, R_OK) == 0) {
            snprintf(out, n, "%s", want);
            mt_log("[app] WebKit bundle %s (remembered)", out);
            return;
        }
        mt_log("[app] WebKit bundle %s missing", want);
    }
    /* res = <Apps>/com.lsd.tvf/res -> <Apps>/com.lsd.tvf.web/bundle */
    char apps[512];
    snprintf(apps, sizeof(apps), "%s", res);
    char *s = strrchr(apps, '/');
    if (s) *s = 0;
    s = strrchr(apps, '/');
    if (s) {
        *s = 0;
        char pkg[560];
        int len = snprintf(pkg, sizeof(pkg), "%s/com.lsd.tvf.web/bundle", apps);
        snprintf(run, sizeof(run), "%s/run.sh", pkg);
        if (len > 0 && (size_t) len < n && access(run, R_OK) == 0) {
            memcpy(out, pkg, (size_t) len + 1);
            mt_log("[app] WebKit bundle from package: %s", out);
            return;
        }
    }
    snprintf(out, n, "%s", WEB_BUNDLE_TEMP);
    mt_log("[app] WebKit bundle %s (no package com.lsd.tvf.web)", out);
}

/* ---------------- Kodi/Kore (kodi.c) ---------------- */

static int kodi_channel(void) { return app.url[0] && !recplay_active() ? app.channel : 0; }
static int kodi_live_paused(void) { return !recplay_active() && player_paused(app.pl); }
static void kodi_tune(int num) { tune(num); }
static void kodi_step(int dir) { tvsrc_step(dir > 0 ? 1 : -1); }
/* Stop: a recording leads back to live TV, otherwise playback off */
static void kodi_stop(void) {
    if (recplay_active()) {
        recplay_exit();
        tvsrc_tune_current();
    } else {
        player_stop(app.pl);
        app.url[0] = 0;
    }
}
static void kodi_key(int key) {
    mt_log("[app] key %s (Kore)", key_name(key));
    saver_wake(); /* from the phone: wakes and acts */
    on_key(key);
}

/* Something plays whose sound and subtitles can be chosen. Not while HbbTV has the TV picture off for a
 * video of its own: the player still knows the tracks, and a new choice would start the picture again */
static int kodi_can_choose(void) {
    return !app.background && (recplay_active() || (app.url[0] && !live_held()));
}

static int kodi_tracks(int subs, kodi_track *out, int max, int *current) {
    int n = 0;
    *current = -1;
    if (!kodi_can_choose()) return 0;
    if (subs) {
        static subs_option so[SUBS_MAX];
        if (!recplay_active()) n = subs_options(so, SUBS_MAX, current);
        for (int i = 0; i < n && i < max; i++) {
            memset(&out[i], 0, sizeof(out[i]));
            snprintf(out[i].name, sizeof(out[i].name), "%s", so[i].label);
            snprintf(out[i].lang, sizeof(out[i].lang), "%s", so[i].lang);
        }
    } else {
        player_track tr[PLAYER_MAX_TRACKS];
        n = player_audio_tracks(app.pl, tr, PLAYER_MAX_TRACKS, current);
        for (int i = 0; i < n && i < max; i++) {
            memset(&out[i], 0, sizeof(out[i]));
            track_label(tr, n, i, out[i].name, sizeof(out[i].name));
            snprintf(out[i].lang, sizeof(out[i].lang), "%s", tr[i].lang);
            snprintf(out[i].codec, sizeof(out[i].codec), "%s", tr[i].codec);
            out[i].channels = tr[i].channels;
            out[i].http = tr[i].http;
        }
    }
    return n < max ? n : max;
}

static int kodi_choose(int subs, int i) {
    if (!kodi_can_choose()) return 0;
    int cur;
    if (subs) {
        static subs_option so[SUBS_MAX];
        /* (a recording has none, and "off" would forget the choice for the channel behind it) */
        if (recplay_active()) return i < 0;
        int n = subs_options(so, SUBS_MAX, &cur);
        if (i >= n) return 0;
        choose_subs(i < 0 ? NULL : &so[i]);
        return 1;
    }
    player_track tr[PLAYER_MAX_TRACKS];
    int n = player_audio_tracks(app.pl, tr, PLAYER_MAX_TRACKS, &cur);
    if (i < 0 || i >= n) return 0;
    choose_audio(tr, n, i, cur);
    return 1;
}

/* What a key from the phone does now (kodi_key), told by one key of each group */
static int kodi_hbbtv_app(kodi_hbbtv *o) {
    static const int one[KODI_KEY_GROUPS] = {KEY_RED, KEY_GREEN,  KEY_YELLOW, KEY_BLUE,
                                             KEY_OK,  KEY_DIGIT0, KEY_INFO,   KEY_PLAY};
    const char *url, *name;
    if (app.background || !hbbweb_app(&url, &name)) return 0;
    snprintf(o->url, sizeof(o->url), "%.*s", (int) strcspn(url, "?#"), url);
    snprintf(o->title, sizeof(o->title), "%s", name);
    o->page = o->tvf = o->colors = 0;
    for (int i = KODI_RED; i <= KODI_BLUE; i++)
        if (!tvf_overlay() && hbbweb_takes_color(one[i])) o->colors |= 1u << i;
    hbbweb_labels(o->colors, o->label);
    for (int i = 0; i < KODI_KEY_GROUPS; i++) {
        if (tvf_overlay()) o->tvf |= 1u << i;
        else if (one[i] == KEY_RED ? hbbweb_takes_red() : hbbweb_takes(one[i])) o->page |= 1u << i;
        /* a Red that the page does not want gives it the other keys (hbbweb_open). Once it has them, Red does nothing */
        else if (one[i] != KEY_RED || !hbbweb_foreground()) o->tvf |= 1u << i;
    }
    return 1;
}

static void kodi_app_key(int key) {
    if (app.background) return;
    saver_wake();
    int went = !tvf_overlay() && hbbweb_color(key);
    mt_log("[app] key %s for HbbTV (Kore)%s", key_name(key), went ? "" : ": the page does not take it now");
    if (went) osd_hide();
}

/* Teletext from the phone, open and close: over an HbbTV app and the lists, whatever Blue means there. Not over the
 * windows that get their keys before it (on_key) */
static void kodi_ttx_key(void) {
    if (app.background) return;
    saver_wake();
    int no = server_visible() || settings_visible() || subs_adjusting() || aoff_adjusting || choice_visible();
    if (ttx_visible()) no = 0;
    mt_log("[app] teletext (Kore)%s", no ? ": not now, a menu is open" : "");
    if (ttx_visible()) ttx_close();
    else if (!no) open_teletext();
}

static int kodi_ttx(kodi_teletext *o) {
    if (app.background || !ttx_visible()) return 0;
    snprintf(o->page, sizeof(o->page), "%s", ttx_page());
    for (int i = 0; i < 4; i++) {
        const char *label, *p = ttx_color_page(i, &label);
        snprintf(o->key[i].page, sizeof(o->key[i].page), "%s", p ? p : "");
        snprintf(o->key[i].label, sizeof(o->key[i].label), "%s", label ? label : "");
    }
    return 1;
}

/* TV switched on (e.g. via Wake-on-LAN from Kore) and Kore asks within the
 * first KORE_RAISE_S seconds: bring TVF to the front if another app is
 * in front - once per power-on. State from the subscriptions to tvpower and
 * applicationManager (replies in the Luna thread) */
#define KORE_RAISE_S 30
static struct {
    pthread_mutex_t lock;
    char power[32]; /* "Active", "Active Standby", ... */
    char fg[128];   /* app in the foreground */
    time_t on_at;   /* TV switched on, 0 = not observed */
    int raised;
} g_tv = {PTHREAD_MUTEX_INITIALIZER, "", "", 0, 0};

static void on_power_state(const char *reply, void *user) {
    (void) user;
    cJSON *j = cJSON_Parse(reply ? reply : "");
    const char *st = jstr(j, "state");
    pthread_mutex_lock(&g_tv.lock);
    if (st[0] && strcmp(st, g_tv.power)) {
        int on = !strcmp(st, "Active") && g_tv.power[0];
        mt_log("[app] TV power: %s%s", st, on ? " (switched on)" : "");
        if (!strcmp(st, "Active") && !strcmp(g_tv.power, "Screen Off")) panel_woke = 1;
        if (on) {
            g_tv.on_at = time(NULL);
            g_tv.raised = 0;
        }
        snprintf(g_tv.power, sizeof(g_tv.power), "%s", st);
    }
    pthread_mutex_unlock(&g_tv.lock);
    cJSON_Delete(j);
}

static void on_foreground_app(const char *reply, void *user) {
    (void) user;
    cJSON *j = cJSON_Parse(reply ? reply : "");
    const char *id = jstr(j, "appId");
    pthread_mutex_lock(&g_tv.lock);
    if (cJSON_GetObjectItemCaseSensitive(j, "appId") && strcmp(id, g_tv.fg)) {
        snprintf(g_tv.fg, sizeof(g_tv.fg), "%s", id);
        mt_log("[app] foreground app: %s", id[0] ? id : "-");
    }
    pthread_mutex_unlock(&g_tv.lock);
    cJSON_Delete(j);
}

static void kore_tv_on_test(void) {
    pthread_mutex_lock(&g_tv.lock);
    g_tv.on_at = time(NULL);
    g_tv.raised = 0;
    pthread_mutex_unlock(&g_tv.lock);
    mt_log("[app] TV power: switched on (test)");
}

static void bring_to_front(const char *why) {
    mt_log("[app] %s, TVF not in front - bringing it to the front", why);
    luna_call("luna://com.webos.applicationManager/launch", "{\"id\":\"com.lsd.tvf\"}", NULL, NULL);
}

static int kodi_set(const cJSON *values, int restart, char *err, size_t n) {
    if (settings_set(values, err, n) < 0) return -1;
    if (!settings_restart_due()) return KODI_RESTART_NO;
    if (!restart || app.background) return KODI_RESTART_DUE; /* (in the background it would come to the front) */
    g_restart_at = (SDL_GetTicks() + RESTART_MS) | 1;
    return KODI_RESTART_NOW;
}

static void kodi_request(void) {
    pthread_mutex_lock(&g_tv.lock);
    time_t since = g_tv.on_at ? time(NULL) - g_tv.on_at : -1;
    int other = g_tv.fg[0] && strcmp(g_tv.fg, "com.lsd.tvf");
    int go = since >= 0 && since <= KORE_RAISE_S && !g_tv.raised && (other || app.background);
    if (go) g_tv.raised = 1;
    pthread_mutex_unlock(&g_tv.lock);
    if (go) bring_to_front("Kore shortly after TV on");
}

/* channel change or recording from Kore: always to the front */
static void kodi_front(void) {
    pthread_mutex_lock(&g_tv.lock);
    int other = g_tv.fg[0] && strcmp(g_tv.fg, "com.lsd.tvf");
    pthread_mutex_unlock(&g_tv.lock);
    if (other || app.background) bring_to_front("Kore channel change/recording");
}

/* a JSON file of the system (nyx), NULL if missing */
static cJSON *read_json_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    return cJSON_Parse(buf);
}

/* HbbTV part of the User-Agent (TS 102 796: capabilities; vendor; model;
 * software version; hardware version; family; reserved). Apps decide by it what
 * they offer, and some know the devices only by a list of names: one shows itself
 * only for "WEBOS6.0", "WEBOS22".."WEBOS25", another one links to its media library
 * only for a model year that it finds in "WEBOS1".."WEBOS6.0", "WEBOS22", "WEBOS23".
 * "WEBOS23" is the newest name that both lists have, so a newer TV carries it until
 * the lists have caught up. Others look at the hardware version instead, so that is
 * always the real one: "W" with the webOS name of the model year, and the board
 * ("W4_O18", "W50_O20", "W24_O24"). Setting "hbbtv.ua", for the software version:
 *   auto   - this TV: "WEBOS<name> <firmware>", from webOS 24 on the same as lg2024;
 *   webos6 - the former fixed "WEBOS6.0" (LG 2021);
 *   lg2024 - always "WEBOS23 <firmware>" (LG 2023; the value keeps its name for the
 *            saved settings).
 * The webOS name follows LG's numbering: platform 7 and 8 = webOS 22 and 23, below
 * that the platform version (4.4, 6.0). Model year and family come from the
 * OTA id ("HE_DTV_W22O_AFABATAA" -> 2022, "DTV_W22O"), the board from
 * "device_name" ("o18" -> "O18", also the model year where there is no OTA id). LG's
 * TVs without such a family (up to 2018) repeat the hardware version in its place.
 * *uhd: the panel is UHD ("panel_under_uhd" "0"), the TV decodes HEVC up to 2160p. */
static void hbbtv_ua_device(char *out, size_t n, int *uhd, const char *mode) {
    char model[48] = "webOS", sw[48] = "WEBOS6.0", family[32] = "", hw[32] = "1", board[16] = "";
    int year = 0; /* model year, two digits */
    *uhd = 0;
    cJSON *dev = read_json_file("/var/run/nyx/device_info.json");
    const cJSON *m = dev ? cJSON_GetObjectItemCaseSensitive(dev, "model_name") : NULL;
    if (!cJSON_IsString(m) || !m->valuestring[0]) /* webOS 4 (2018): only "product_id" */
        m = dev ? cJSON_GetObjectItemCaseSensitive(dev, "product_id") : NULL;
    if (cJSON_IsString(m) && m->valuestring[0]) {
        snprintf(model, sizeof(model), "%s", m->valuestring);
        char *dot = strchr(model, '.'); /* "OLED77G48LW.DEUQLJP" -> "OLED77G48LW" */
        if (dot) *dot = 0;
    }
    /* UHD panel: "panel_under_uhd" (webOS 24 on); older TVs lack it - LG's OLED TVs
     * are all UHD or above, the model name says OLED */
    const cJSON *pu = dev ? cJSON_GetObjectItemCaseSensitive(dev, "panel_under_uhd") : NULL;
    if (cJSON_IsString(pu)) *uhd = !strcmp(pu->valuestring, "0");
    else *uhd = !strncmp(model, "OLED", 4);
    const cJSON *dn = dev ? cJSON_GetObjectItemCaseSensitive(dev, "device_name") : NULL;
    if (cJSON_IsString(dn) && dn->valuestring[0]) {
        snprintf(board, sizeof(board), "%s", dn->valuestring);
        for (char *p = board; *p; p++) *p = (char) toupper((unsigned char) *p);
    }
    /* model year from the board ("o24", "o18": letter + two digits), the OTA id below
     * has the say where there is one */
    int board_year = 0;
    if (isalpha((unsigned char) board[0]) && isdigit((unsigned char) board[1]) && isdigit((unsigned char) board[2]))
        board_year = (board[1] - '0') * 10 + (board[2] - '0');
    cJSON *os = read_json_file("/var/run/nyx/os_info.json");
    const cJSON *ota = os ? cJSON_GetObjectItemCaseSensitive(os, "ota_id") : NULL;
    const char *d = cJSON_IsString(ota) ? strstr(ota->valuestring, "DTV_") : NULL;
    if (d) {
        const char *e = strchr(d + 4, '_');
        size_t l = e ? (size_t) (e - d) : strlen(d);
        if (l < sizeof(family)) snprintf(family, sizeof(family), "%.*s", (int) l, d);
        if (d[4] == 'W' && isdigit((unsigned char) d[5]) && isdigit((unsigned char) d[6]))
            year = (d[5] - '0') * 10 + (d[6] - '0');
    }
    const cJSON *rel = os ? cJSON_GetObjectItemCaseSensitive(os, "webos_release") : NULL;
    const cJSON *fw = os ? cJSON_GetObjectItemCaseSensitive(os, "webos_manufacturing_version") : NULL;
    const char *fws = cJSON_IsString(fw) && fw->valuestring[0] ? fw->valuestring : NULL;
    int major = 0, minor = 0;
    char name[16] = "";
    if (!year) year = board_year;
    if (cJSON_IsString(rel) && sscanf(rel->valuestring, "%d.%d", &major, &minor) >= 1 && major > 0) {
        /* up to 2021 the TVs keep the webOS of their year, and LG names it by
         * the year, not by the platform version (2018: platform 4.4 = "webOS 4.0") */
        static const char *const by_year[] = {"1.0", "2.0", "3.0", "3.5", "4.0", "4.5", "5.0", "6.0"}; /* 2014..2021 */
        if (major >= 7) snprintf(name, sizeof(name), "%d", major + 15);
        else if (year >= 14 && year <= 21) snprintf(name, sizeof(name), "%s", by_year[year - 14]);
        else snprintf(name, sizeof(name), "%d.%d", major, minor);
    }
    int lg2024 = (mode && !strcmp(mode, "lg2024")) || ((!mode || !strcmp(mode, "auto")) && major >= 9);
    if (mode && !strcmp(mode, "webos6")) {
        snprintf(sw, sizeof(sw), "WEBOS6.0");
    } else if (lg2024) {
        snprintf(sw, sizeof(sw), "WEBOS23%s%s", fws ? " " : "", fws ? fws : "");
    } else if (name[0]) {
        snprintf(sw, sizeof(sw), "WEBOS%s%s%s", name, fws ? " " : "", fws ? fws : "");
    }
    if (board[0] && year >= 14) {
        static const char *const hw_year[] = {"1", "2", "3", "3", "4", "45", "50", "60"}; /* 2014..2021 */
        if (year <= 21) snprintf(hw, sizeof(hw), "W%s_%s", hw_year[year - 14], board);
        else snprintf(hw, sizeof(hw), "W%02d_%s", year, board);
        if (!family[0]) snprintf(family, sizeof(family), "%s", hw);
    }
    cJSON_Delete(dev);
    cJSON_Delete(os);
    snprintf(out, n, "HbbTV/1.5.1 (+DRM; LGE; %.32s; %.40s; %.20s; %.20s;)", model, sw, hw, family);
}

/* restart after the settings: the same program in the same process (for
 * webOS it stays the same app), launch parameters without the remembered
 * settings - they would otherwise overwrite the new values */
static void restart_self(const char *arg0, const char *arg1) {
    cJSON *launch = cJSON_Parse(arg1 ? arg1 : "{}");
    if (!launch) launch = cJSON_CreateObject();
    cJSON *params = cJSON_GetObjectItemCaseSensitive(launch, "parameters");
    if (!cJSON_IsObject(params)) params = launch;
    static const char *const drop[] = {"tvhUser", "tvhPass",
                                       "webBundle", "lang", "hbbtvEgress"};
    for (size_t i = 0; i < sizeof(drop) / sizeof(drop[0]); i++) cJSON_DeleteItemFromObjectCaseSensitive(params, drop[i]);
    char *a1 = cJSON_PrintUnformatted(launch);
    cJSON_Delete(launch);
    mt_log("[app] restarting");
    /* inherit nothing open (connections, ports, the socket to the web helper -
     * which then exits) */
    DIR *d = opendir("/proc/self/fd");
    if (d) {
        struct dirent *e;
        int dfd = dirfd(d);
        while ((e = readdir(d)) != NULL) {
            int fd = atoi(e->d_name);
            if (fd > 2 && fd != dfd) fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        closedir(d);
    }
    char *av[] = {(char *) arg0, a1 ? a1 : "{}", NULL};
    execv("/proc/self/exe", av);
    mt_log("[app] restart failed: %s", strerror(errno));
    free(a1);
}

int main(int argc, char *argv[]) {
    mt_log_init("/tmp/tvf.log");

    /* launch parameters: argv[1] is JSON (with "parameters" for webOS launches) */
    cJSON *launch = cJSON_Parse(argc > 1 ? argv[1] : "{}");
    cJSON *params = cJSON_GetObjectItemCaseSensitive(launch, "parameters");
    if (!cJSON_IsObject(params)) params = launch;
    if (*jstr(params, "log")) mt_log_udp(jstr(params, "log"));
    if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(params, "panel"))) panel_allowed = (int) jnum(params, "panel") > 0;
    int debug_port = atoi(jstr(params, "debug"));
    if (*jstr(params, "htspQueue")) htsp_set_queue_depth(atoi(jstr(params, "htspQueue"))); /* test: bytes, 0 = tvh default */
    if (!debug_port && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(params, "debug")))
        debug_port = (int) jnum(params, "debug");
    char *pjson = params ? cJSON_PrintUnformatted(params) : NULL;
    {
        /* to the log without password (the log also goes over the network via UDP) */
        cJSON *lp = params ? cJSON_Duplicate(params, 1) : NULL;
        if (cJSON_GetObjectItemCaseSensitive(lp, "tvhPass"))
            cJSON_ReplaceItemInObjectCaseSensitive(lp, "tvhPass", cJSON_CreateString("***"));
        cJSON *lt = cJSON_GetObjectItemCaseSensitive(lp, "tvhTest");
        if (cJSON_GetObjectItemCaseSensitive(lt, "pass"))
            cJSON_ReplaceItemInObjectCaseSensitive(lt, "pass", cJSON_CreateString("***"));
        char *ls = lp ? cJSON_PrintUnformatted(lp) : NULL;
        mt_log("[app] TVF starting, parameters %s", ls ? ls : "{}");
        free(ls);
        cJSON_Delete(lp);
    }

    /* settings: file next to the app, launch parameters are remembered
     * (Home Assistant launches without parameters) */
    char res[512];
    res_dir_of_exe(res, sizeof(res));
    {
        char appdir[512];
        snprintf(appdir, sizeof(appdir), "%s", res);
        char *sl = strrchr(appdir, '/');
        if (sl) *sl = 0;
        prefs_init(appdir);
    }
    {
        /* launch parameter -> setting: tvh credentials "tvhUser"/"tvhPass", "webBundle"
         * (tvf-web), "hbbtvEgress" ("rules", "direct"
         * or proxy), "lang" ("de", "en" ..., "auto" = TV), "radioProfile" (tvh profile
         * for radio channels) */
        static const char *const map[][2] = {{"webBundle", "web.bundle"}, {"lang", "ui.lang"},
                                             {"hbbtvEgress", "hbbtv.egress"},
                                             {"radioProfile", "tvh.radio_profile"}};
        for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
            if (*jstr(params, map[i][0])) prefs_set(map[i][1], cJSON_CreateString(jstr(params, map[i][0])));
        /* formerly: channel source Bridge, live stream via HTTP, dvb-buffer server,
         * connection to the Bridge, StreamProxy (IPTV direct) */
        static const char *const gone[] = {"src.mode", "src.stream", "ext.dvbbuffer", "bridge.addr",
                                           "ext.streamproxy"};
        for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++)
            if (prefs_get(gone[i])) prefs_set(gone[i], NULL);
        if (*jstr(params, "tvhUser")) {
            prefs_set("tvh.user", cJSON_CreateString(jstr(params, "tvhUser")));
            prefs_set("tvh.pass", cJSON_CreateString(jstr(params, "tvhPass")));
        }
    }
    char host[128], saved_host[128];
    cfg_get("tvh.host", host, sizeof(host));
    snprintf(saved_host, sizeof(saved_host), "%s", host);
    {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(params, "tvhTest");
        if (cJSON_IsObject(t)) {
            g_tvh_test = cJSON_Duplicate(t, 1);
            if (cJSON_GetObjectItemCaseSensitive(g_tvh_test, "host"))
                snprintf(host, sizeof(host), "%s", jstr(g_tvh_test, "host"));
            mt_log("[app] test: tvh server and login of this run from tvhTest (not saved)");
        }
    }
    mt_log("[app] tvh %s (HTTP %d, HTSP %d)", host[0] ? host : "(not set)", cfg_int("tvh.http_port"),
           cfg_int("tvh.htsp_port"));
    {
        char kl[16];
        cfg_get("keys.layout", kl, sizeof(kl));
        int first = !strcmp(kl, "hbbtv");
        hbbweb_set_keys_first(first);
        mt_log("[app] key layout %s", first ? "HbbTV first" : "standard");
        char sv[8];
        cfg_get("ui.saver_dim", sv, sizeof(sv));
        int dim = atoi(sv); /* "off" = 0 */
        cfg_get("ui.saver_dark", sv, sizeof(sv));
        int dark = atoi(sv);
        dim = dim < 0 ? 0 : dim > 5 ? 5 : dim;
        dark = dark < 0 ? 0 : dark > 15 ? 15 : dark;
        saver_t1_ms = (uint32_t) dim * 60000;
        saver_t2_ms = (uint32_t) dark * 60000;
        mt_log("[app] screen protection: dim after %d min, panel off after %d min (0 = off)", dim, dark);
        char ta_mode[16];
        cfg_get("radio.ta", ta_mode, sizeof(ta_mode));
        g_ta_switch = !strcmp(ta_mode, "switch");
        mt_log("[app] traffic announcements of other stations: %s", g_ta_switch ? "switch over" : "off");
        char tv[16];
        cfg_get("radio.ta_volume", tv, sizeof(tv));
        g_ta_steps = atoi(tv);
        g_ta_steps = g_ta_steps < 0 ? 0 : g_ta_steps > 20 ? 20 : g_ta_steps;
        mt_log("[app] volume of traffic announcements: %d steps up", g_ta_steps);
        char rh[16];
        cfg_get("radio.hbbtv", rh, sizeof(rh));
        g_radio_screen = !strcmp(rh, "screen");
        mt_log("[app] radio stations with an HbbTV app: %s", g_radio_screen ? "radio screen" : "the app");
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    crash_handler_install();

    SDL_SetHint(SDL_HINT_WEBOS_ACCESS_POLICY_KEYS_BACK, "true");
    /* hide the Magic Remote pointer after 5 s of inactivity: webOS 4's SDL
     * otherwise never does (and does not report CURSOR_HIDE either) */
    SDL_SetHint(SDL_HINT_WEBOS_CURSOR_SLEEP_TIME, "5000");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        mt_log("[app] SDL_Init: %s", SDL_GetError());
        return 1;
    }
    {
        SDL_version sv;
        SDL_GetVersion(&sv);
        mt_log("[app] SDL %d.%d.%d", sv.major, sv.minor, sv.patch);
    }
    app.pl = player_create(pjson);
    app.timeshift = 1;
    if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(params, "timeshift")))
        app.timeshift = (int) jnum(params, "timeshift");
    tshift_init(app.pl);
    /* HTSP live: request tvh's timeshift in the subscription (tvh limits it according to its
     * settings; without timeshift in tvh it stays with the live picture) */
    if (app.timeshift) player_set_htsp_timeshift(app.pl, 7200);
    /* launch parameter "alpha":0 = window surface per SDL default (see below) */
    int want_alpha = cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(params, "alpha")) ? (int) jnum(params, "alpha") : 1;
    /* test: do not write timers and recording positions to tvh ("dvrReadOnly":1) */
    const cJSON *dro = cJSON_GetObjectItemCaseSensitive(params, "dvrReadOnly");
    int dvr_read_only = cJSON_IsTrue(dro) || (cJSON_IsNumber(dro) && dro->valuedouble != 0);
    free(pjson);
    cJSON_Delete(launch);

    /* Window surface with alpha channel: only then does the video plane show through the
     * transparent pixels of the UI. Otherwise webOS 4's SDL may
     * pick an opaque surface (OSD ok, video black). */
    if (want_alpha) {
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    }
    SDL_Window *win = SDL_CreateWindow("TVF", 0, 0, SCREEN_W, SCREEN_H,
                                       SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
    SDL_Renderer *ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC)
                            : NULL;
    if (!ren) {
        mt_log("[app] window/renderer: %s", SDL_GetError());
        return 1;
    }
    {
        int a = -1;
        SDL_RendererInfo ri;
        SDL_GL_GetAttribute(SDL_GL_ALPHA_SIZE, &a);
        mt_log("[app] renderer %s, window surface alpha %d bit (requested: %s)",
               SDL_GetRendererInfo(ren, &ri) == 0 ? ri.name : "?", a, want_alpha ? "8" : "default");
    }
    /* Video plane: exported window, filling the screen (webOS 5+). webOS 4's
     * SDL has none - there ACB binds each pipeline to the
     * video plane. Look it up at runtime: a weak symbol
     * does not help, in the program (no PIE) its address is the PLT entry,
     * never NULL - the call would go nowhere. */
    void *self = dlopen(NULL, RTLD_NOW);
    const char *(*create_win)(int) =
        self ? (const char *(*) (int)) dlsym(self, "SDL_webOSCreateExportedWindow") : NULL;
    SDL_bool (*set_win)(const char *, SDL_Rect *, SDL_Rect *) =
        self ? (SDL_bool (*)(const char *, SDL_Rect *, SDL_Rect *)) dlsym(self, "SDL_webOSSetExportedWindow") : NULL;
    void (*destroy_win)(const char *) =
        self ? (void (*)(const char *)) dlsym(self, "SDL_webOSDestroyExportedWindow") : NULL;
    char wid[128] = "";
    if (create_win && set_win && destroy_win) {
        const char *w = create_win(SDL_WEBOS_EXPORED_WINDOW_TYPE_VIDEO);
        if (w) {
            snprintf(wid, sizeof(wid), "%s", w);
            SDL_Rect r = {0, 0, SCREEN_W, SCREEN_H};
            set_win(wid, &r, &r);
        }
        mt_log("[app] window ready, video window %s", wid[0] ? wid : "MISSING");
    } else {
        mt_log("[app] window ready, video via ACB (webOS 4): %s", player_use_acb(app.pl) ? "ok" : "MISSING");
    }
    player_set_window(app.pl, wid);

    {
        /* https (catch-up services): our own, current root certificates - the TV's
         * are from 2011 */
        char ca[600];
        snprintf(ca, sizeof(ca), "%s/ca-certificates.crt", res);
        http_set_ca_file(ca);
    }
    {
        tvsrc_cfg tc = {.htsp_port = cfg_int("tvh.htsp_port"), .http_port = cfg_int("tvh.http_port")};
        snprintf(tc.tvh_host, sizeof(tc.tvh_host), "%.63s", host);
        cfg_get("tvh.radio_profile", tc.radio_profile, sizeof(tc.radio_profile));
        const cJSON *u = prefs_get("tvh.user"), *pw = prefs_get("tvh.pass");
        if (cJSON_IsString(u)) snprintf(tc.user, sizeof(tc.user), "%s", u->valuestring);
        if (cJSON_IsString(pw)) snprintf(tc.pass, sizeof(tc.pass), "%s", pw->valuestring);
        if (cJSON_GetObjectItemCaseSensitive(g_tvh_test, "user")) {
            snprintf(tc.user, sizeof(tc.user), "%s", jstr(g_tvh_test, "user"));
            snprintf(tc.pass, sizeof(tc.pass), "%s", jstr(g_tvh_test, "pass"));
        }
        {
            const cJSON *hp = cJSON_GetObjectItemCaseSensitive(g_tvh_test, "htspPort"),
                        *wp = cJSON_GetObjectItemCaseSensitive(g_tvh_test, "httpPort");
            if (cJSON_IsNumber(hp)) tc.htsp_port = (int) hp->valuedouble;
            if (cJSON_IsNumber(wp)) tc.http_port = (int) wp->valuedouble;
            if (cJSON_GetObjectItemCaseSensitive(g_tvh_test, "radioProfile"))
                snprintf(tc.radio_profile, sizeof(tc.radio_profile), "%s", jstr(g_tvh_test, "radioProfile"));
        }
        pmtinfo_init(tc.tvh_host, tc.http_port, tc.user, tc.pass);
        livehttp_init(tc.tvh_host, tc.http_port, tc.user, tc.pass);
        char port[16];
        snprintf(port, sizeof(port), "%d", tc.http_port);
        tvhapi_init(tc.tvh_host, port, tc.user, tc.pass);
        snprintf(g_htsp_host, sizeof(g_htsp_host), "%s", tc.tvh_host);
        g_htsp_port = tc.htsp_port;
        static const svcsrc_actions ssa = {.sources = svclist_on_sources,
                                           .services = svclist_on_services,
                                           .bouquets = svclist_on_bouquets,
                                           .channel_added = svs_channel_added};
        svcsrc_init(&ssa);
        {
            /* logos and EPG images from tvh's imagecache: with the TV user */
            char pre[160];
            snprintf(pre, sizeof(pre), "http://%s:%d/", tc.tvh_host, tc.http_port);
            ui_image_login(pre, tc.user, tc.pass);
        }
        /* live picture via HTSP subscription: tvh's timeshift, teletext, subtitles and
         * AIT from the subscription; with the dvbbuffer in the tvh fork, start at the keyframe */
        tc.dvr_read_only = dvr_read_only;
        if (dvr_read_only) mt_log("[app] DVR read-only (test): timers and positions are not written");
        const cJSON *ch = prefs_get("tv.channel"), *la = prefs_get("tv.last");
        static const tvsrc_actions sa = {.play = app_play,
                                         .now_next = app_now_next,
                                         .groups_changed = app_groups_changed,
                                         .grid = app_grid,
                                         .schedule = app_schedule,
                                         .found = app_found,
                                         .connected = app_connected,
                                         .noaccess = app_noaccess};
        static const tvrec_actions ra = {.recordings = app_recordings,
                                         .timers = app_timers,
                                         .play = app_play_recording,
                                         .timer_result = app_timer_result};
        tvsrc_start(&tc, &sa, &ra, cJSON_IsNumber(ch) ? (int) ch->valuedouble : 0,
                    cJSON_IsNumber(la) ? (int) la->valuedouble : 0);
        player_set_htsp_status(app.pl, tvhstat_feed); /* reception info in the banner */
        /* Kore and Home Assistant: Kodi JSON-RPC on the TV */
        kodi_cfg kc = {.http_port = cfg_int("kore.http_port"), .tcp_port = cfg_int("kore.tcp_port"),
                       .tvh_http_port = tc.http_port};
        cfg_get("kore.name", kc.name, sizeof(kc.name));
        cfg_get("kore.user", kc.kore_user, sizeof(kc.kore_user));
        cfg_get("kore.pass", kc.kore_pass, sizeof(kc.kore_pass));
        snprintf(kc.tvh_host, sizeof(kc.tvh_host), "%s", tc.tvh_host);
        snprintf(kc.user, sizeof(kc.user), "%s", tc.user);
        snprintf(kc.pass, sizeof(kc.pass), "%s", tc.pass);
        static const kodi_actions ka = {kodi_channel, kodi_live_paused, kodi_tune,    kodi_step,
                                        kodi_stop,    kodi_key,         kodi_request, kodi_front,
                                        kodi_tracks,  kodi_choose,      kodi_hbbtv_app, kodi_app_key,
                                        kodi_ttx,     kodi_ttx_key,     settings_get, kodi_set};
        if (kc.http_port > 0 || kc.tcp_port > 0) {
            if (kodi_start(&kc, &ka, fetch_wake) != 0) mt_log("[app] Kodi remote (Kore) could not start");
            /* for kodi_request: watch the foreground app (and power on/off, below) */
            luna_subscribe("luna://com.webos.applicationManager/getForegroundAppInfo", "{\"subscribe\":true}",
                           on_foreground_app, NULL);
        }
    }
    {
        /* UI language: launch parameter "lang" (remembered), otherwise the menu
         * language of the TV, otherwise English - before the UI builds its texts */
        const cJSON *lg = prefs_get("ui.lang");
        char lang[16] = "";
        int asked = tv_language_ask() == 0;
        if (!asked) mt_log("[app] TV language: no Luna");
        else {
            luna_call("luna://com.webos.settingsservice/getSystemSettings",
                      "{\"category\":\"option\",\"keys\":[\"country\"]}", on_tv_country, NULL);
            luna_call("luna://com.webos.service.config/getConfigs",
                      "{\"configNames\":[\"tv.model.moduleInchType\"]}", on_tv_panel, NULL);
        }
        if (cJSON_IsString(lg) && lg->valuestring[0] && strcmp(lg->valuestring, "auto"))
            snprintf(lang, sizeof(lang), "%s", lg->valuestring);
        else if (asked) tv_ui_language(lang, sizeof(lang));
        i18n_init(res, lang);
    }
    if (ui_init(ren, SCREEN_W, SCREEN_H, res) != 0) return 1;
    settings_looks_apply(); /* before the screens are built */
    subs_actions sa = {subs_now_pts};
    radio_init(); /* the lowest: a channel without a picture */
    subs_init(&sa); /* lies below banner and menus */
    osd_init();
    info_init(); /* above the banner */
    epg_actions ea = {epg_request, epg_tune, epg_record, epg_regions};
    epg_init(&ea);
    svclist_actions sla = {svl_sources, svl_services, svl_bouquets, app_play_service, svl_add_channel};
    svclist_init(&sla);
    search_actions sea = {tvsrc_search, search_tune, rd_action, tv_keyboard};
    search_init(&sea);
    recdlg_actions ra = {rd_request, rd_action, rd_search};
    recdlg_init(&ra);
    recbrowser_actions rba = {rb_request, rb_play, rb_action, rb_closed};
    recbrowser_init(&rba);
    recplay_actions rpa = {rp_exited};
    recplay_init(app.pl, &rpa);
    fetch_sdl_event = SDL_RegisterEvents(1);
    fetch_init(fetch_wake);
    sidedata_init(app.pl); /* teletext/subtitles from the HTSP stream ("local:") */
#if TVF_PMT_FALLBACK
    /* a tvh without the HTSP extensions: stream details from the PMT of the channel */
    pmtinfo_set_callback(on_pmtinfo);
    player_set_pmt_request(app.pl, on_pmt_request, NULL);
#endif
    {
        /* HbbTV in our own renderer: WebKit bundle from its own package
         * com.lsd.tvf.web (too big for TVF's IPK) or a remembered path
         * (web_bundle), data on the developer partition. Egress via
         * TVF's relay according to the country rules (egress.json) */
        hbbweb_cfg hc;
        memset(&hc, 0, sizeof(hc));
        const cJSON *wb = prefs_get("web.bundle"), *eg = prefs_get("hbbtv.egress");
        web_bundle(res, cJSON_IsString(wb) ? wb->valuestring : NULL, hc.bundle, sizeof(hc.bundle));
        snprintf(hc.data_dir, sizeof(hc.data_dir), "/media/developer/temp/com.lsd.tvf/web");
        /* fixed proxy (hbbtvEgress): WebKit goes to it directly only when
         * the relay does not run; otherwise the relay decides per channel
         * (tvh tag before the setting, egress.c) */
        if (cJSON_IsString(eg) && strcmp(eg->valuestring, "rules"))
            snprintf(hc.proxy, sizeof(hc.proxy), "%s", strcmp(eg->valuestring, "direct") ? eg->valuestring : "");
        /* OIPF replacement and dash.js from the package (no gateway): the page fetches
         * dash.js from the relay when needed (hbbweb.c) */
        snprintf(hc.polyfill, sizeof(hc.polyfill), "%s/hbbtv/polyfill.js", res);
        char hbbua[150];
        char uamode[16];
        cfg_get("hbbtv.ua", uamode, sizeof(uamode));
        hbbtv_ua_device(hbbua, sizeof(hbbua), &hc.uhd, uamode);
        snprintf(hc.user_agent, sizeof(hc.user_agent),
                 "Mozilla/5.0 (Linux; armv7l) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15 %s",
                 hbbua);
        mt_log("[hbbweb] User-Agent: %s%s", hc.user_agent, hc.uhd ? " (UHD panel: HEVC profiles)" : "");
        snprintf(hc.media_js, sizeof(hc.media_js), "%s/hbbtv/media.js", res);
        snprintf(hc.drm_js, sizeof(hc.drm_js), "%s/hbbtv/drm.js", res);
        snprintf(hc.ttml_js, sizeof(hc.ttml_js), "%s/hbbtv/ttml.js", res);
        snprintf(hc.labels_js, sizeof(hc.labels_js), "%s/hbbtv/labels.js", res);
        /* country egress (rules as in the HbbTV gateway, but in TVF): for all
         * requests from TVF, WebKit (proxy = relay) and - via the
         * relay - for the media server's videos */
        char egf[600];
        snprintf(egf, sizeof(egf), "%s/hbbtv/egress.json", res);
        /* {host} = the saved server, also with tvhTest: the proxies run next
         * to the real tvh, not next to a test instance */
        egress_load(egf, g_tvh_test && saved_host[0] ? saved_host : host);
        egress_set_mode(cJSON_IsString(eg) ? eg->valuestring : "rules");
        snprintf(egf, sizeof(egf), "%s/hbbtv/entry.json", res);
        hbbtv_load(egf);
        http_set_proxy_resolver(egress_for);
        relay_start(8199);
        {
            char dj[600];
            snprintf(dj, sizeof(dj), "%s/hbbtv/dash.all.min.js", res);
            relay_add_file("hbbtv-dash.js", dj, "text/javascript");
        }
        /* media in WebKit (hbb_player): the sinks in the WebProcess send the streams to
         * the media server, which feeds them into the decoder */
        static const webmedia_actions wma = {web_live, web_video, hbb_window, hbb_source, hbbweb_may_play};
        const cJSON *wct = prefs_get("web.mediactype");
        if (cJSON_IsString(wct)) webmedia_set_ctype(wct->valuestring);
        if (webmedia_init(&wma, fetch_wake, 1280) == 0)
            snprintf(hc.media_sock, sizeof(hc.media_sock), "%s", webmedia_socket());
        hc.player = hbb_player();
        static const hbbweb_actions hwa = {hbb_service,   tshift_active, tvf_overlay, hbb_video, hbb_closed,    hbb_dvb_ids,
                                           hbb_broadcast, hbb_broadcast_shown, hbb_step, hbb_radio,
                                           hbb_programmes, tv_country, hbb_components, hbb_component, hbb_volume, tv_inches};
        hbbweb_init(&hc, &hwa, fetch_wake);
        static const hbbmedia_actions hma = {lg_live, hbbweb_media_update, hbb_window};
        hbbmedia_init(&hma, fetch_wake);
        hbbmedia_set_player(app.pl);
        hbbdrm_init(fetch_wake);
    }
    ttx_actions ta = {ttx_zap, sidedata_ttx_initial_page};
    ttx_init(res, &ta);
    choice_init();
    static const settings_actions sta = {settings_restart, cfg_get, app_find, settings_guide, tv_keyboard, server_open};
    settings_init(&sta);
    {
        char addr[128];
        cfg_get("dish.addr", addr, sizeof(addr));
        dish_init(addr);
        static const server_actions sva = {reception_play, svl_add_channel, settings_return, reception_live_on,
                                           reception_live_hold, tv_keyboard};
        server_init(&sva); /* above the settings; the selection window comes to the front by itself */
    }
    saver_init(); /* topmost */
    /* power on/off: for kodi_request, and a TV that switches a panel TVF turned
     * off on again by itself, keeping the key (webOS 4) */
    luna_subscribe("luna://com.webos.service.tvpower/power/getPowerState", "{\"subscribe\":true}", on_power_state, NULL);
    if (saver_t1_ms || saver_t2_ms)
        luna_subscribe("luna://com.webos.service.tvpower/power/registerScreenSaverRequest",
                       "{\"subscribe\":true,\"clientName\":\"" SCREENSAVER_CLIENT "\"}", on_screensaver_request, NULL);
    if (!host[0]) { /* no server set: look for one in the network */
        g_find_first = 1;
        app_find();
    }
    debugctl_start(debug_port);
    {
        time_t t = time(NULL);
        struct tm lt, ut;
        localtime_r(&t, &lt);
        gmtime_r(&t, &ut);
        mt_log("[app] local time %02d:%02d (UTC %02d:%02d, TZ=%s)", lt.tm_hour, lt.tm_min, ut.tm_hour, ut.tm_min,
               getenv("TZ") ? getenv("TZ") : "-");
    }

    while (!g_quit) {
        uint32_t f0 = SDL_GetTicks();
        uint32_t wait = ui_frame();
        uint32_t fd = SDL_GetTicks() - f0;
        if (fd) { /* (a pass that drew nothing takes no time worth counting) */
            g_fr_n++;
            g_fr_sum += fd;
            if (fd > g_fr_max) g_fr_max = fd;
        }
        if (wait > 20) wait = 20;
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, (int) wait)) {
            do {
                if (e.type == SDL_QUIT) g_quit = 1;
                else if (e.type == SDL_KEYDOWN) on_sdl_key(&e.key, 1);
                else if (e.type == SDL_KEYUP) on_sdl_key(&e.key, 0);
                else if (e.type == SDL_MOUSEWHEEL) {
                    int y = e.wheel.y;
                    if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) y = -y;
                    if (app.wheel_logged < 6) {
                        app.wheel_logged++;
                        mt_log("[app] wheel y=%d x=%d (direction %u)", e.wheel.y, e.wheel.x, e.wheel.direction);
                    }
                    for (int n = 0; n < (y < 0 ? -y : y) && n < 5; n++) on_wheel(y > 0 ? 1 : -1);
                } else if ((e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP) &&
                           e.button.button == SDL_BUTTON_LEFT && !cursor_unwanted()) {
                    int dn = e.type == SDL_MOUSEBUTTONDOWN;
                    if (app.click_logged < 8) {
                        app.click_logged++;
                        mt_log("[app] mouse %s at %d,%d (pointer %s)", dn ? "down" : "up", e.button.x, e.button.y,
                               app.pointer ? "visible" : "hidden");
                    }
                    app.mouse_at = SDL_GetTicks();
                    app.ok_pending = 0; /* the same press came as a key */
                    on_pointer(dn ? PTR_DOWN : PTR_UP, e.button.x, e.button.y);
                } else if (e.type == SDL_MOUSEMOTION) {
                    if (app.motion_logged < 3) {
                        app.motion_logged++;
                        mt_log("[app] pointer at %d,%d", e.motion.x, e.motion.y);
                    }
                    if (!cursor_unwanted()) {
                        pointer_visible(1);
                        on_pointer(PTR_MOVE, e.motion.x, e.motion.y);
                    }
                }
                else if (e.type == SDL_WINDOWEVENT) on_window(&e.window);
                else if (e.type == SDL_APP_DIDENTERBACKGROUND) go_background("App");
                else if (e.type == SDL_APP_DIDENTERFOREGROUND) go_foreground("App");
            } while (SDL_PollEvent(&e));
        }
        char *m;
        tvsrc_poll();
        if (g_finding) found_servers();
        kodi_poll();
        if (g_restart_at && (int32_t) (SDL_GetTicks() - g_restart_at) >= 0) {
            g_restart_at = 0;
            if (!app.background) settings_restart();
        }
        if (app.ok_pending && SDL_GetTicks() - app.ok_pending > CLICK_DEDUP_MS) {
            app.ok_pending = 0; /* OK key without click: treat as a key */
            on_key(KEY_OK);
        }
        while ((m = debugctl_pop()) != NULL) {
            on_debug(m);
            free(m);
        }
        color_hold_tick();
        ui_poll();
        fetch_poll();
        if (app.digits[0] && SDL_GetTicks() - app.digit_at > DIGIT_TIMEOUT_MS) tune_digits();
        /* event over: fetch new now/next (like the HTML5 app) */
        if (app.now_stop && !app.nn_requested && (long) time(NULL) > app.now_stop) {
            app.nn_requested = 1;
            tvsrc_refresh_now_next();
        }
        player_tick(app.pl);
        osd_buffering(!app.background && player_rebuffering(app.pl));
        /* live stream broken off (tvh restart, network): reconnect, with
         * growing intervals; when time-shifted, back to live */
        /* (not while HbbTV media are playing instead of live: they have the decoder) */
        if (!app.background && !recplay_active() && app.url[0] && !player_paused(app.pl) && !live_held()) {
            player_status rs;
            player_status_get(app.pl, &rs);
            uint32_t nowt = SDL_GetTicks();
            /* picture watchdog: data is arriving (otherwise the session already ends after
             * 8 s without data), but no new frame */
            int stalled = !rs.ended && rs.picture_age_ms >= STALL_MS;
            if (rs.ended || stalled) {
                if (!app.retry_at) {
                    if (stalled)
                        mt_log("[app] %s for %d s - reconnecting", rs.first_frame ? "picture frozen" : "no picture",
                               rs.picture_age_ms / 1000);
                    app.stalled = stalled;
                    sidedata_traffic_lost();
                    int wait = app.retries < 4 ? 1000 << app.retries : 10000;
                    app.retry_at = nowt + (uint32_t) wait;
                } else if ((int32_t) (nowt - app.retry_at) >= 0) {
                    app.retry_at = 0;
                    app.retries++;
                    mt_log("[app] %s - attempt %d", app.stalled ? "picture frozen" : "stream lost", app.retries);
                    if (tshift_active()) tshift_live();
                    else if (livehttp_failed(app.retries)) {
                        osd_message(_("No picture over HTTP \xE2\x80\x93 the audio track is not available"), 5000, 1);
                        live_over();
                    } else live_start();
                    player_status_get(app.pl, &rs); /* hint for the new session */
                }
            } else {
                app.retry_at = 0;
                app.stalled = 0;
                if (rs.first_frame) {
                    app.retries = 0;
                    livehttp_playing();
                }
            }
            retry_status(&rs, nowt);
        } else {
            retry_clear(); /* recording, background, pause */
        }
        live_http_tick();
        reception_tick();
        dish_overlay_update();
        radio_update();
        ta_update();
        ta_volume_update();
        saver_update();
        recplay_tick();
        info_tick();
        hbbweb_poll();
        hbb_broadcast_tick();
        hbbmedia_poll();
        webmedia_poll();
        hbbdrm_poll();
        tshift_tick();
        if (osd_visible() && SDL_GetTicks() - app.streams_at > 500) {
            app.streams_at = SDL_GetTicks();
            update_streams();
        }
        osd_tick();
        epg_tick();
        ttx_tick();
        subs_tick();
    }

    panel_set(1);
    mt_log("[app] exit - releasing decoder");
    /* HbbTV media: the media server's pipeline outlives TVF (also on the restart
     * after the settings) - unload it and wait for the reply */
    app.background = 1; /* closing the app must not start the live picture again */
    hbbmedia_background(1);
    hbbweb_close("exit");
    hbbmedia_stop_all();
    hbbmedia_flush(1500);
    pmtinfo_set_callback(NULL); /* a lookup on its way has no player to tell any more */
    player_destroy(app.pl);
    ta_volume_exit(); /* (takes 250 ms a step: not before the decoder is free) */
    ui_shutdown();
    if (wid[0]) destroy_win(wid);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    if (g_restart) restart_self(argv[0], argc > 1 ? argv[1] : NULL);
    mt_log("[app] exit");
    /* Not exit(): it waits for the lock of every open stream, and the thread that reads what the HbbTV
     * renderer prints (webr.c) holds one until the renderer ends - which waits for the end of TVF */
    _exit(0);
}
