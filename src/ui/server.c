/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The skin draws the page (layout "server"). Values: title, path (what is
 * open), count, note (until the next key), msg (in place of the rows), foot,
 * k.red, k.green, k.yellow, k.blue (key hints, empty: none), table (the rows
 * are shown), h.name, h.sub, h.c1, h.c2, h.c3 (heads of the columns),
 * d1, d2, d3 (lines about the selected row), run (a scan or an alignment runs)
 * with run.text, run.sub and run.bar (0-1000: how far it is), done (what a scan
 * found that has ended); sig (one tuner is shown large) with sig.tuner,
 * sig.mux, sig.cn, sig.cn_u (the C/N and its unit), sig.lvl, sig.lvl_u,
 * sig.cn_bar, sig.lvl_bar (0-1000), sig.best, sig.need, sig.state and the
 * boxes "scope.cn" and "scope.lvl"; dish (the picture of the dish is
 * shown: box "sky") with dish.at, dish.lon, dish.state, dish.sub, dish.on, dish.adjust (a page of setup.c shows it);
 * list "sections" (kind "section"): label, cur, sel; list "rows" (kind "row"):
 * sel, name, sub, c1, c2, c3, bar (0-1000, empty: none), st (the state: ok,
 * warn, bad, busy = waits, run = being scanned, off, empty: none), action (the row does something); the keyboard of
 * the pages of setup.c: edit, edit.num, edit.title, edit.text and the lists "keyrows" and "padrows" as in "settings".
 * Params: rows (of a page).
 */
#include "server.h"

#include "dish.h"
#include "i18n.h"
#include "keys.h"
#include "log.h"
#include "muxhold.h"
#include "setup.h"
#include "skin.h"
#include "spectrum.h"
#include "tvhapi.h"
#include "ui.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_PAGE 20
#define TICK_MS 250
#define SCAN_GAP_MS 6000  /* between the transponders of a scan */
#define HOLD_AFTER_MS 400 /* the pause after CH+/- before the tuner of the next transponder is asked for */

typedef enum { S_TUNERS, S_NETS, S_BLIND, S_LNB, S_DISH, S_N } section;
typedef enum { V_TUNERS, V_SIGNAL, V_NETS, V_MUXES, V_SERVICES, V_BLIND, V_LNB, V_ALIGN, V_CARRIERS, V_DISH, V_SETUP } view_id;
typedef server_state state;

static const char *const ST_NAME[] = {"", "ok", "warn", "bad", "busy", "off", "run"};
static const char *const SECTION_NAME[] = {N_("Tuners"), N_("Networks and scan"), N_("Blind scan"), N_("LNB alignment"),
                                           N_("Dish")};

typedef struct {
    char id[40];
    char name[128], sub[192], c1[32], c2[48], c3[48];
    state st;
    int bar;    /* 0-1000, -1 = none */
    int action; /* a button */
    double order;
    int depth;            /* a stream inside a transponder: 1, inside of that one: 2 ... */
    const char *root;     /* the transponder it is in (the id) */
    const cJSON *j;
} trow;

static server_actions act;
static skin_view *v;
static int vis, page_rows = 10;

/* the areas there are */
static int secs[S_N], nsecs, sec, in_secs;
static int cap_blind, cap_align;
static char g_err[16]; /* "noaccess", "offline": nothing works */

static view_id cur;
static trow *rows;
static int nrows, caprows, sel, scroll;
static char want_id[40]; /* to select when the rows are there */
static char g_note[256];

/* The answers shown now; gen counts the changes of the view: an answer to an older one is dropped */
static cJSON *doc_inputs, *doc_subs, *doc_nets, *doc_muxes, *doc_services, *doc_align;
static unsigned gen;
static int loading;
static uint32_t due; /* when to ask again (0 = not) */
static uint32_t hold_due; /* when to ask for the tuner of the transponder shown (0 = not) */
static int paused; /* TVF is in the background */

static char net_id[40], net_name[128], net_ways[24], mux_id[40], mux_name[128];
static int net_ip; /* a network over IP: nothing in it takes a tuner */
static int net_queue = -1;                 /* transponders left to scan when last asked */
static enum { F_ALL, F_OK, F_FAILED, F_N } mux_filter;
static view_id mux_from, services_from, signal_from;

/* the scan of the network that is open: how many transponders it began with, and the services there were then */
static struct {
    int on, total, left, svc0, svc;
    char now[128]; /* the transponders being received for it */
} pg;
static uint32_t scan_seen; /* when tvheadend was last seen scanning, 0 = not at all */
static int scan_asked;     /* a scan was started here and has not come to its end */

/* the alignment: the LNB and for each band the transponder and its true frequency */
static struct {
    char lnb[40];
    char mux[2][40];
    unsigned khz[2];
    int touched;    /* chosen here: not overwritten by what the server has stored */
    int band;       /* of the list of carriers */
    char entry[10]; /* the digits typed */
    int entering;
    int started;
} al;

static void open_view(view_id which);
static void refresh(void);
static void render(void);

/* ---------------- small things ---------------- */

static const cJSON *jget(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : cJSON_IsTrue(i) ? 1 : 0;
}
static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static void copy(char *out, size_t n, const char *s) { ui_oneline(out, n, s, n - 1); }

/* a number with one or more decimals as the language writes it, with a real minus */
static void num_text(double x, int decimals, char *out, size_t n) {
    char b[32];
    snprintf(b, sizeof(b), "%.*f", decimals, fabs(x));
    char *p = strchr(b, '.');
    if (p) *p = i18n_decimal();
    snprintf(out, n, "%s%s", x < 0 && strpbrk(b, "123456789") ? "\xE2\x88\x92" : "", b);
}

void server_db_text(int centi_db, char *out, size_t n) {
    char b[20];
    num_text(centi_db / 100.0, 1, b, sizeof(b));
    snprintf(out, n, "%s dB", b);
}

/* scale: tvheadend's *_scale, 1 = 0..65535, 2 = 0.001 dB */
static void level_text(double val, int scale, const char *unit, char *out, size_t n) {
    char b[32];
    out[0] = 0;
    if (scale == 2) {
        num_text(val / 1000, 1, b, sizeof(b));
        snprintf(out, n, "%s %s", b, unit);
    } else if (scale == 1) {
        snprintf(out, n, "%d %%", (int) (val * 100 / 65535 + 0.5));
    }
}

/* "today 22:19" as "22:19", an older day as "23.12. 14:05" */
static void when_text(long t, char *out, size_t n) {
    out[0] = 0;
    if (t <= 0) return;
    time_t tt = (time_t) t, nowt = time(NULL);
    struct tm a, b;
    localtime_r(&tt, &a);
    localtime_r(&nowt, &b);
    if (a.tm_yday == b.tm_yday && a.tm_year == b.tm_year) snprintf(out, n, "%02d:%02d", a.tm_hour, a.tm_min);
    else snprintf(out, n, "%02d.%02d. %02d:%02d", a.tm_mday, a.tm_mon + 1, a.tm_hour, a.tm_min);
}

/* appends a part to a line, with a dot between two */
static void part(char *line, size_t n, const char *s) {
    size_t l = strlen(line);
    if (!s || !s[0] || l + 6 >= n) return;
    snprintf(line + l, n - l, "%s%s", l ? "  \xC2\xB7  " : "", s);
}

static void set_doc(cJSON **d, const cJSON *reply) {
    cJSON_Delete(*d);
    *d = reply ? cJSON_Duplicate(reply, 1) : NULL;
}

/* "19.2E" -> 19.2, "5W" -> -5; NAN for anything else */
static double orbital(const char *s) {
    char *end;
    double x = strtod(s, &end);
    if (end == s || (*end != 'E' && *end != 'W') || end[1]) return NAN;
    return *end == 'W' ? -x : x;
}

static int is_sat(const cJSON *net) { return !strcmp(jstr(net, "class"), "dvb_network_dvbs"); }

static const cJSON *entry_by_uuid(const cJSON *doc, const char *uuid) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc, "entries"))
        if (!strcmp(jstr(e, "uuid"), uuid)) return e;
    return NULL;
}

/* ---------------- rows ---------------- */

static trow *add_row(const char *id, const cJSON *j) {
    if (nrows == caprows) {
        trow *n = realloc(rows, sizeof(*n) * (size_t) (caprows + 128));
        if (!n) return NULL;
        rows = n;
        caprows += 128;
    }
    trow *r = &rows[nrows++];
    memset(r, 0, sizeof(*r));
    snprintf(r->id, sizeof(r->id), "%s", id);
    r->bar = -1;
    r->j = j;
    r->order = nrows;
    return r;
}

/* as people sort: #2 before #10 */
static int natural(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char) *a) && isdigit((unsigned char) *b)) {
            char *ea, *eb;
            unsigned long x = strtoul(a, &ea, 10), y = strtoul(b, &eb, 10);
            if (x != y) return x < y ? -1 : 1;
            a = ea;
            b = eb;
            continue;
        }
        int c = tolower((unsigned char) *a) - tolower((unsigned char) *b);
        if (c) return c;
        a++;
        b++;
    }
    return (unsigned char) *a - (unsigned char) *b;
}

static int by_order(const void *a, const void *b) {
    const trow *x = a, *y = b;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    int c = 0;
    if (x->depth || y->depth) { /* what is inside a transponder comes below it */
        if (x->root && y->root && (c = strcmp(x->root, y->root))) return c;
        if (!x->depth != !y->depth) return x->depth ? 1 : -1;
        c = natural(jstr(x->j, "name"), jstr(y->j, "name"));
    }
    if (!c) c = natural(x->name, y->name);
    return c ? c : strcmp(x->id, y->id);
}

static void sort_rows(void) {
    if (nrows > 1) qsort(rows, (size_t) nrows, sizeof(*rows), by_order);
}

/* ---- tuners ---- */

/* tvheadend names a tuner that receives by the transponder on it (another uuid with every tune), so one is known here
 * by its name; the streams of an IPTV input, several of one name, by their uuid */
static void tuner_id(const cJSON *e, char *out, size_t n) {
    const cJSON *o;
    const char *nm = jstr(e, "input");
    cJSON_ArrayForEach(o, jget(doc_inputs, "entries")) {
        if (o == e || strcmp(jstr(o, "input"), nm)) continue;
        snprintf(out, n, "%s", jstr(e, "uuid"));
        return;
    }
    unsigned h = 2166136261u;
    for (; *nm; nm++) h = (h ^ (unsigned char) *nm) * 16777619u;
    snprintf(out, n, "t%08x", h);
}

/* the last minutes of a tuner: C/N and level (NAN: nothing received), and whether its errors count up now */
#define HIST 620
#define TUNER_MS 300000 /* a graph of a tuner */
#define FINDER_MS 60000 /* and of the satellite finder: asked twice a second */
typedef struct {
    char id[40];
    uint32_t t[HIST], seen;
    float cn[HIST], lvl[HIST];
    int n, at; /* at: where the next one goes */
    double errors;
    int rising, had_errors;
} history;
static history *hist[24];

static history *history_of(const char *id, int make) {
    int spare = -1;
    for (int i = 0; i < 24; i++) {
        if (hist[i] && !strcmp(hist[i]->id, id)) return hist[i];
        if (!hist[i]) spare = spare < 0 ? i : spare;
    }
    if (!make) return NULL;
    if (spare < 0) { /* the one not heard of for the longest time */
        spare = 0;
        for (int i = 1; i < 24; i++)
            if (lv_tick_elaps(hist[i]->seen) > lv_tick_elaps(hist[spare]->seen)) spare = i;
    }
    if (!hist[spare]) hist[spare] = malloc(sizeof(history));
    if (!hist[spare]) return NULL;
    memset(hist[spare], 0, sizeof(history));
    snprintf(hist[spare]->id, sizeof(hist[spare]->id), "%s", id);
    return hist[spare];
}

/* the value in its unit: dB (scale 2) or percent (scale 1) */
static float scaled(const cJSON *e, const char *key, const char *scale_key) {
    int sc = (int) jnum(e, scale_key);
    return sc == 2 ? (float) (jnum(e, key) / 1000) : sc == 1 ? (float) (jnum(e, key) * 100 / 65535) : NAN;
}

static void history_add(void) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_inputs, "entries")) {
        char id[40];
        tuner_id(e, id, sizeof(id));
        history *h = history_of(id, 1);
        if (!h) return;
        int on = jstr(e, "stream")[0] != 0;
        h->seen = h->t[h->at] = lv_tick_get();
        h->cn[h->at] = on ? scaled(e, "snr", "snr_scale") : NAN;
        h->lvl[h->at] = on ? scaled(e, "signal", "signal_scale") : NAN;
        h->at = (h->at + 1) % HIST;
        if (h->n < HIST) h->n++;
        double er = jnum(e, "unc") + jnum(e, "te") + jnum(e, "cc");
        h->rising = h->had_errors && er > h->errors ? 3 : LV_MAX(h->rising - 1, 0);
        h->errors = er;
        h->had_errors = 1;
    }
}

static void bits_text(double bps, char *out, size_t n) {
    char b[32];
    num_text(bps / 1e6, 1, b, sizeof(b));
    if (bps > 0) snprintf(out, n, "%s Mbit/s", b);
    else out[0] = 0;
}

/* the tuners of a card differ only at the end of a long name: "Maker Card 1234 #3 : DVB-S #0" becomes "#3 : DVB-S #0",
 * unless two tuners would be called the same then */
const char *server_short_name(const char *const *all, int n, int i) {
    const char *a = all[i];
    size_t word = strcspn(a, " "), l = strlen(a);
    int same = 0;
    if (l <= 28 || !a[word]) return a;
    for (int k = 0; k < n; k++) {
        const char *b = all[k];
        size_t c = 0;
        if (!strcmp(a, b) || strncmp(a, b, word + 1)) continue;
        while (c < l && a[c] == b[c]) c++;
        l = c;
        same = 1;
    }
    while (l && a[l - 1] != ' ') l--;
    if (!same || !l) return a;
    for (int k = 0; k < n; k++) {
        const char *b = all[k];
        size_t bl = strlen(b), m = strlen(a + l);
        if (strncmp(a, b, word + 1) && bl >= m && !strcmp(b + bl - m, a + l)) return a;
    }
    return a + l;
}

static void short_tuner_names(void) {
    const char *all[64];
    int n = LV_MIN(nrows, 64);
    for (int i = 0; i < n; i++) all[i] = jstr(rows[i].j, "input");
    for (int i = 0; i < n; i++) copy(rows[i].name, sizeof(rows[i].name), server_short_name(all, n, i));
}

static void fill_tuners(void) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_inputs, "entries")) {
        char id[40];
        tuner_id(e, id, sizeof(id));
        trow *r = add_row(id, e);
        if (!r) return;
        const char *stream = jstr(e, "stream");
        int on = stream[0] != 0;
        copy(r->name, sizeof(r->name), jstr(e, "input"));
        copy(r->sub, sizeof(r->sub), on ? stream : _("free"));
        if (on) {
            level_text(jnum(e, "snr"), (int) jnum(e, "snr_scale"), "dB", r->c1, sizeof(r->c1));
            level_text(jnum(e, "signal"), (int) jnum(e, "signal_scale"), "dBm", r->c2, sizeof(r->c2));
            bits_text(jnum(e, "bps"), r->c3, sizeof(r->c3));
            int sc = (int) jnum(e, "snr_scale");
            if (sc == 2) r->bar = LV_CLAMP(0, (int) (jnum(e, "snr") / 20), 1000); /* 20 dB: full */
            else if (sc == 1) r->bar = LV_CLAMP(0, (int) (jnum(e, "snr") * 1000 / 65535), 1000);
        }
        const history *h = history_of(id, 0);
        r->st = !on ? ST_NONE : h && h->rising ? ST_WARN : ST_OK;
        r->order = !on;
    }
    short_tuner_names();
    sort_rows();
}

/* who a subscription is of: "client: channel or service" */
static void sub_text(const cJSON *s, char *out, size_t n) {
    char what[128], who[96] = "";
    const char *ch = jstr(s, "channel"), *sv = jstr(s, "service"), *t = jstr(s, "title");
    const char *last = strrchr(sv, '/');
    copy(what, sizeof(what), ch[0] ? ch : last && last[1] ? last + 1 : sv);
    part(who, sizeof(who), t);
    const char *u = jstr(s, "username"), *h = jstr(s, "hostname");
    if (u[0]) part(who, sizeof(who), u);
    else if (h[0]) part(who, sizeof(who), h);
    char line[256];
    snprintf(line, sizeof(line), "%.100s%s%.96s%s", what[0] ? what : t, what[0] && who[0] ? " (" : "", what[0] ? who : "",
             what[0] && who[0] ? ")" : "");
    copy(out, n, line);
}

/* ---- networks ---- */

static const char *ways_text(const char *ways) {
    if (!strcmp(ways, "fixed rotor")) return _("fixed dish and rotor");
    if (!strcmp(ways, "rotor")) return _("rotor");
    if (!strcmp(ways, "fixed")) return _("fixed dish");
    return "";
}

/* Transponders can wait for a scan for days, when no tuner reaches them. That tvheadend really scans is told by its
 * subscription "scan"; between two transponders there is none for a moment. */
static int scan_runs(void) { return scan_seen && lv_tick_elaps(scan_seen) < SCAN_GAP_MS; }

static int net_scans(const char *name) {
    const cJSON *e;
    char part_of[140];
    snprintf(part_of, sizeof(part_of), "/%.130s/", name);
    cJSON_ArrayForEach(e, jget(doc_subs, "entries"))
        if (!strcmp(jstr(e, "title"), "scan") && strstr(jstr(e, "service"), part_of)) return 1;
    return 0;
}

static void fill_networks(int sat_only) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_nets, "entries")) {
        int off = !jnum(e, "enabled");
        if (sat_only && (off || !is_sat(e))) continue;
        trow *r = add_row(jstr(e, "uuid"), e);
        if (!r) return;
        double pos = orbital(jstr(e, "orbital_pos"));
        int q = (int) jnum(e, "scanq_length");
        copy(r->name, sizeof(r->name), jstr(e, "networkname"));
        copy(r->sub, sizeof(r->sub), is_sat(e) ? ways_text(jstr(e, "ways")) : strstr(jstr(e, "class"), "iptv") ? "IPTV" : "");
        snprintf(r->c1, sizeof(r->c1), "%d", (int) jnum(e, "num_mux"));
        snprintf(r->c2, sizeof(r->c2), "%d", (int) jnum(e, "num_svc"));
        if (q) snprintf(r->c3, sizeof(r->c3), _("%d to scan"), q);
        else if (off) snprintf(r->c3, sizeof(r->c3), "%s", _("off"));
        r->st = off ? ST_OFF : !q ? ST_NONE : net_scans(jstr(e, "networkname")) ? ST_RUN : ST_BUSY;
        r->order = isnan(pos) ? 1000 : pos;
    }
    sort_rows();
}

/* transponders of all networks waiting for their scan */
static int queue_all(void) {
    int n = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_nets, "entries")) n += (int) jnum(e, "scanq_length");
    return n;
}

/* ---- transponders ---- */

/* the C/N of the last scans, a way each: "14.5 / 16.9 dB" (our tvheadend fork: cn_scan "f:l:1453 r:l:1685"), else that
 * of the last scan. States: l the FEC locked, n it did not, c and u nothing locked, "-" not measured */
static void cn_text(const cJSON *m, char *out, size_t n) {
    const char *s = jstr(m, "cn_scan");
    char val[2][20] = {"", ""};
    int k = 0, any = 0, known = 0;
    out[0] = 0;
    while (*s && k < 2) {
        char way = 0, st = 0;
        int cn = 0, got = sscanf(s, "%c:%c:%d", &way, &st, &cn);
        if (got == 3) {
            char b[16];
            num_text(cn / 100.0, 1, b, sizeof(b));
            snprintf(val[k], sizeof(val[k]), st == 'n' ? "(%s)" : "%s", b); /* (a value without a FEC lock is a guess) */
            any = 1;
        } else {
            snprintf(val[k], sizeof(val[k]), "\xE2\x80\x93");
        }
        known |= st && st != '-';
        k++;
        while (*s && *s != ' ') s++;
        while (*s == ' ') s++;
    }
    if (known) snprintf(out, n, "%s%s%s%s", val[0], k > 1 ? " / " : "", val[1], any ? " dB" : "");
    else if (jnum(m, "scan_lock") == 2 || jnum(m, "scan_snr")) level_text(jnum(m, "scan_snr"), (int) jnum(m, "scan_snr_scale"), "dB", out, n);
}

/* what was measured last through a way, in words (our tvheadend fork: cn_*_saved
 * "<0.01 dB>:<0 no FEC lock, 1 locked, 2 nothing found, 3 no lock>:<time>:<the best>:<its time>") */
static void way_text(const cJSON *m, const char *key, const char *way, char *out, size_t n) {
    int cn = 0, how = 0, best = 0;
    long long t = 0, best_t = 0;
    char w[32], b[24];
    out[0] = 0;
    if (sscanf(jstr(m, key), "%d:%d:%lld:%d:%lld", &cn, &how, &t, &best, &best_t) != 5 || t <= 0) return;
    when_text((long) t, w, sizeof(w));
    if (how >= 2) {
        snprintf(out, n, "%s: %s (%s)", way, how == 2 ? _("nothing found") : _("no lock"), w);
        return;
    }
    server_db_text(cn, b, sizeof(b));
    snprintf(out, n, "%s: %s%s%s (%s)", way, b, how ? "" : ", ", how ? "" : _("no lock"), w);
    if (best_t > 0 && best - cn >= 10) {
        server_db_text(best, b, sizeof(b));
        size_t l = strlen(out);
        snprintf(out + l, n - l, ", ");
        snprintf(out + l + 2, n - l - 2, _("best %s"), b);
    }
}

/* how a transponder is: tvheadend's scan_state (1, 2 waiting, 3 being scanned), scan_result (1 OK, 2 failed, 3 in part,
 * 4 ignored) and scan_lock (2: the receiver locked) */
static state mux_state(const cJSON *m, const char **text) {
    int en = (int) jnum(m, "enabled"), ss = (int) jnum(m, "scan_state"), sr = (int) jnum(m, "scan_result");
    if (en < 0 || sr == 4) return *text = _("ignored"), ST_OFF;
    if (!en) return *text = _("disabled"), ST_OFF;
    if (ss == 3) return *text = _("being scanned"), ST_RUN;
    if (ss == 1) return *text = _("waiting"), ST_BUSY;
    if (sr == 1) return *text = "OK", ST_OK;
    if (sr == 3) return *text = _("in part"), ST_WARN;
    if (sr == 2 && jnum(m, "scan_lock") == 2) return *text = _("lock, no data"), ST_WARN;
    if (sr == 2) return *text = _("failed"), ST_BAD;
    return *text = _("not scanned"), ST_NONE;
}

static const cJSON *mux_by_id(const char *id) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_muxes, "entries"))
        if (!strcmp(jstr(e, "uuid"), id)) return e;
    return NULL;
}

/* a stream inside a transponder (of a multistream, or in a PID): how deep, the transponder, and its name without that of
 * the one it is in */
static int mux_inside(const cJSON *m, const cJSON **root, char *name, size_t n) {
    int depth = 0;
    const char *full = jstr(m, "name"), *in = "";
    *root = m;
    for (const cJSON *p = m; depth < 4 && jstr(p, "parent")[0] && (p = mux_by_id(jstr(p, "parent"))); *root = p)
        if (!depth++) in = jstr(p, "name");
    size_t l = strlen(in);
    if (l && !strncmp(full, in, l) && full[l] == ' ') full += l + 1;
    else if (depth && isdigit((unsigned char) full[0]) && strchr(full, ' ')) full = strchr(full, ' ') + 1; /* (that one was renamed) */
    copy(name, n, full);
    return depth;
}

static void fill_muxes(void) {
    const cJSON *e, *root;
    cJSON_ArrayForEach(e, jget(doc_muxes, "entries")) {
        const char *txt;
        state st = mux_state(e, &txt);
        if (mux_filter == F_OK && st != ST_OK && st != ST_WARN) continue;
        if (mux_filter == F_FAILED && st != ST_BAD && st != ST_BUSY && st != ST_RUN) continue;
        trow *r = add_row(jstr(e, "uuid"), e);
        if (!r) return;
        char nm[96];
        r->depth = mux_inside(e, &root, nm, sizeof(nm));
        r->root = jstr(root, "uuid");
        double f = jnum(root, "frequency"), sr = jnum(e, "symbolrate");
        const char *pol = jstr(root, "polarisation"), *fec = jstr(e, "fec");
        int sub = jstr(e, "parent")[0] != 0;
        snprintf(r->name, sizeof(r->name), "%*s%s", r->depth * 4, "", nm);
        if (sub) {
            char t[160];
            copy(t, sizeof(t), jstr(e, "sub_type"));
            part(r->sub, sizeof(r->sub), t);
            copy(t, sizeof(t), jstr(e, "sub_info"));
            part(r->sub, sizeof(r->sub), t);
        } else if (jstr(e, "delsys")[0]) {
            snprintf(r->sub, sizeof(r->sub), "%s  %s%s%s", jstr(e, "delsys"), jstr(e, "modulation"),
                     fec[0] && strcmp(fec, "AUTO") ? "  " : "", strcmp(fec, "AUTO") ? fec : "");
            if (sr > 0) snprintf(r->sub + strlen(r->sub), sizeof(r->sub) - strlen(r->sub), "  %d kBd", (int) (sr / 1000 + 0.5));
        }
        if (jnum(e, "num_svc") > 0) snprintf(r->c1, sizeof(r->c1), "%d", (int) jnum(e, "num_svc"));
        if (!sub) cn_text(e, r->c2, sizeof(r->c2));
        snprintf(r->c3, sizeof(r->c3), "%s", txt);
        r->st = st;
        r->order = f * 4 + (pol[0] == 'V' || pol[0] == 'R' ? 1 : 0);
    }
    sort_rows();
}

static int failed_muxes(void) {
    int n = 0;
    const cJSON *e;
    const char *t;
    cJSON_ArrayForEach(e, jget(doc_muxes, "entries")) n += mux_state(e, &t) == ST_BAD;
    return n;
}

/* ---- services ---- */

static const char *service_kind(const cJSON *s) {
    int t = (int) jnum(s, "dvb_servicetype");
    switch (t) {
    case 0x01: case 0x16: case 0x17: case 0x18: return _("TV, SD");
    case 0x02: case 0x07: case 0x0A: return _("Radio");
    case 0x11: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: return _("TV, HD");
    case 0x1F: case 0x20: return _("TV, UHD");
    default: return jstr(s, "kind");
    }
}

static void fill_services(void) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_services, "entries")) {
        trow *r = add_row(jstr(e, "uuid"), e);
        if (!r) return;
        char prov[96];
        int chan = cJSON_GetArraySize(jget(e, "channel")) > 0;
        copy(r->name, sizeof(r->name), jstr(e, "svcname"));
        if (!r->name[0]) snprintf(r->name, sizeof(r->name), "SID %d", (int) jnum(e, "sid"));
        copy(prov, sizeof(prov), jstr(e, "provider"));
        part(r->sub, sizeof(r->sub), service_kind(e));
        part(r->sub, sizeof(r->sub), prov);
        snprintf(r->c1, sizeof(r->c1), "%d", (int) jnum(e, "sid"));
        snprintf(r->c2, sizeof(r->c2), "%s", jnum(e, "encrypted") ? _("encrypted") : _("free to air"));
        if (chan) snprintf(r->c3, sizeof(r->c3), "%s", _("channel"));
        r->st = !jnum(e, "enabled") ? ST_OFF : ST_NONE;
    }
    sort_rows();
}

/* ---- alignment ---- */

static const cJSON *align_lnb(void) {
    const cJSON *e, *l = jget(doc_align, "lnbs");
    cJSON_ArrayForEach(e, l)
        if (!strcmp(jstr(e, "uuid"), al.lnb)) return e;
    return l ? l->child : NULL;
}

static const cJSON *align_carrier(const char *uuid) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_align, "carriers"))
        if (uuid[0] && !strcmp(jstr(e, "uuid"), uuid)) return e;
    return NULL;
}

static int align_running(void) { return !strcmp(jstr(jget(doc_align, "run"), "state"), "running"); }

static void khz_text(double khz, char *out, size_t n) {
    char b[32];
    num_text(khz / 1000, 3, b, sizeof(b));
    snprintf(out, n, "%s MHz", b);
}

static void carrier_text(const cJSON *c, char *out, size_t n) {
    char f[32], cn[24] = "";
    num_text(jnum(c, "freq") / 1000, 3, f, sizeof(f));
    if (jget(c, "cn")) server_db_text((int) jnum(c, "cn"), cn, sizeof(cn));
    snprintf(out, n, "%s %s  %d kBd  %s%s%s", f, jstr(c, "pol"), (int) (jnum(c, "sr") / 1000 + 0.5), jstr(c, "delsys"),
             cn[0] ? "  " : "", cn);
}

static void signed_khz(double khz, char *out, size_t n) {
    char b[16];
    num_text(khz, 0, b, sizeof(b));
    snprintf(out, n, "%s%s kHz", khz > 0 ? "+" : "", b);
}

static const char *band_name(int band) { return band ? _("High band") : _("Low band"); }

/* the fields the user has not touched follow what the server has stored */
static void align_defaults(void) {
    const cJSON *e;
    if (!al.lnb[0] || !align_lnb()) snprintf(al.lnb, sizeof(al.lnb), "%s", jstr(doc_align, "lnb"));
    if (al.touched) return;
    al.mux[0][0] = al.mux[1][0] = 0;
    cJSON_ArrayForEach(e, jget(doc_align, "carriers")) {
        int b = (int) jnum(e, "band");
        if (b < 0 || b > 1 || !jnum(e, "ref")) continue;
        snprintf(al.mux[b], sizeof(al.mux[b]), "%s", jstr(e, "uuid"));
        al.khz[b] = (unsigned) jnum(e, "ref");
    }
}

/* the digits typed so far: "10714.2__" */
static void entry_text(char *out, size_t n) {
    char b[16];
    size_t l = strlen(al.entry);
    int o = 0;
    for (size_t i = 0; i < 8; i++) {
        if (i == 5) b[o++] = i18n_decimal();
        b[o++] = i < l ? al.entry[i] : '_';
    }
    b[o] = 0;
    snprintf(out, n, "%s MHz", b);
}

enum { AR_LNB, AR_MUX0, AR_KHZ0, AR_MUX1, AR_KHZ1, AR_START, AR_RESULT };

static int band_there(int band) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_align, "carriers"))
        if ((int) jnum(e, "band") == band) return 1;
    return 0;
}

static void fill_align(void) {
    const cJSON *lnb = align_lnb(), *run = jget(doc_align, "run"), *e;
    trow *r;
    if (!doc_align) return;
    if ((r = add_row("lnb", NULL))) {
        snprintf(r->name, sizeof(r->name), "LNB");
        char nm[80];
        copy(nm, sizeof(nm), jstr(lnb, "name"));
        part(r->sub, sizeof(r->sub), nm);
        part(r->sub, sizeof(r->sub), ways_text(jstr(lnb, "path")));
        part(r->sub, sizeof(r->sub), jstr(lnb, "type"));
    }
    for (int b = 0; b < 2; b++) {
        if (!band_there(b)) continue;
        const cJSON *c = align_carrier(al.mux[b]);
        if ((r = add_row(b ? "mux1" : "mux0", NULL))) {
            snprintf(r->name, sizeof(r->name), "%s: %s", band_name(b), _("reference"));
            if (c) carrier_text(c, r->sub, sizeof(r->sub));
            else snprintf(r->sub, sizeof(r->sub), "%s", _("none (this band is left out)"));
            const cJSON *corr = cJSON_GetArrayItem(jget(lnb, "corr"), b);
            if (cJSON_IsNumber(corr)) signed_khz(corr->valuedouble, r->c3, sizeof(r->c3));
        }
        if (c && (r = add_row(b ? "khz1" : "khz0", NULL))) {
            snprintf(r->name, sizeof(r->name), "%s: %s", band_name(b), _("true frequency"));
            if (al.entering && sel < nrows && nrows - 1 == sel) entry_text(r->sub, sizeof(r->sub));
            else khz_text(al.khz[b], r->sub, sizeof(r->sub));
        }
    }
    if ((align_running() || cJSON_GetArraySize(jget(doc_align, "carriers"))) && (r = add_row("start", NULL))) {
        snprintf(r->name, sizeof(r->name), "%s", align_running() ? _("Stop") : _("Start the alignment"));
        r->action = 1;
    }
    cJSON_ArrayForEach(e, jget(run, "refs")) {
        char id[16], a[24];
        const char *s = jstr(e, "state");
        int b = (int) jnum(e, "band");
        if (!jstr(e, "mux")[0]) continue;
        snprintf(id, sizeof(id), "res%d", b);
        if (!(r = add_row(id, NULL))) return;
        snprintf(r->name, sizeof(r->name), "%s: %s", band_name(b), _("result"));
        r->st = !strcmp(s, "found") ? ST_OK : !strcmp(s, "failed") ? ST_BAD : ST_BUSY;
        if (r->st == ST_OK) {
            signed_khz(jnum(e, "dev"), a, sizeof(a));
            snprintf(r->sub, sizeof(r->sub), _("received %s beside the true frequency"), a);
            signed_khz(jnum(e, "corr_old"), r->c2, sizeof(r->c2));
            signed_khz(jnum(e, "corr_new"), r->c3, sizeof(r->c3));
        } else {
            const char *er = jstr(e, "error");
            snprintf(r->sub, sizeof(r->sub), "%s", er[0] ? er : !strcmp(s, "running") ? _("is being measured") : _("waiting"));
        }
    }
}

static void fill_carriers(void) {
    const cJSON *e;
    trow *r = add_row("none", NULL);
    if (r) {
        snprintf(r->name, sizeof(r->name), "%s", _("none (this band is left out)"));
        r->order = -1;
    }
    cJSON_ArrayForEach(e, jget(doc_align, "carriers")) {
        if ((int) jnum(e, "band") != al.band || !(r = add_row(jstr(e, "uuid"), e))) continue;
        char f[32];
        num_text(jnum(e, "freq") / 1000, 3, f, sizeof(f));
        snprintf(r->name, sizeof(r->name), "%s %s", f, jstr(e, "pol"));
        snprintf(r->sub, sizeof(r->sub), "%s  %d kBd", jstr(e, "delsys"), (int) (jnum(e, "sr") / 1000 + 0.5));
        if (jget(e, "cn")) server_db_text((int) jnum(e, "cn"), r->c2, sizeof(r->c2));
        if (jnum(e, "ref")) snprintf(r->c3, sizeof(r->c3), "%s", _("reference"));
        r->st = jnum(e, "received") ? ST_OK : ST_NONE;
        r->order = jnum(e, "freq");
    }
    sort_rows();
}

/* ---- a tuner large (the satellite finder) ---- */

static struct {
    char tuner[40];                /* its id, "" = the one on the transponder below */
    char mux[40], mux_name[128];   /* held for this page, "" = a tuner that receives something anyway */
    float best;                    /* NAN = none yet */
    float need;                    /* dB the transponder needs, 0 = not known */
} sg;

/* the tuner shown: that of the list, or the one tvheadend put the transponder on */
static const cJSON *signal_input(void) {
    const cJSON *e;
    size_t ml = strlen(sg.mux_name), nl = strlen(net_name);
    cJSON_ArrayForEach(e, jget(doc_inputs, "entries")) {
        char id[40];
        const char *s = jstr(e, "stream");
        size_t l = strlen(s);
        if (sg.mux[0]) { /* "<transponder> in <network>" */
            if (l >= ml + nl && !strncmp(s, sg.mux_name, ml) && !strcmp(s + l - nl, net_name)) return e;
            continue;
        }
        tuner_id(e, id, sizeof(id));
        if (!strcmp(id, sg.tuner)) return e;
    }
    return NULL;
}

/* the range of a graph: whole steps around what there is, a minimum height so that noise does not look like a storm */
static void scope_range(const history *h, const float *val, uint32_t span, float least, float *lo, float *hi) {
    float a = INFINITY, b = -INFINITY;
    for (int i = 0; i < h->n; i++) {
        if (isnan(val[i]) || lv_tick_elaps(h->t[i]) > span) continue;
        a = LV_MIN(a, val[i]);
        b = LV_MAX(b, val[i]);
    }
    if (a > b) a = b = 0;
    float mid = (a + b) / 2, half = LV_MAX((b - a) / 2 * 1.15f, least / 2);
    *lo = floorf(mid - half);
    *hi = ceilf(mid + half);
}

static void scope_text(lv_layer_t *l, lv_obj_t *o, float x, float y, float w, lv_text_align_t al, const char *s, lv_color_t c) {
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = lv_obj_get_style_text_font(o, 0);
    d.text = s;
    d.text_local = 1; /* it is on the stack */
    d.color = c;
    d.align = al;
    lv_area_t a = {(int32_t) x, (int32_t) y, (int32_t) (x + w), (int32_t) y + lv_font_get_line_height(d.font)};
    lv_draw_label(l, &d, &a);
}

static void scope_line(lv_layer_t *l, float y, float x0, float x1, lv_color_t c, lv_opa_t opa, int h) {
    lv_draw_rect_dsc_t d;
    lv_area_t a = {(int32_t) x0, (int32_t) y, (int32_t) x1, (int32_t) y + h - 1};
    lv_draw_rect_dsc_init(&d);
    d.bg_color = c;
    d.bg_opa = opa;
    lv_draw_rect(l, &d, &a);
}

/* C/N or level over the last minutes, now on the right */
static void draw_scope(lv_event_t *e) {
    int level = (int) (intptr_t) lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target_obj(e);
    lv_layer_t *l = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_content_coords(o, &a);
    const cJSON *in = signal_input();
    char id[40] = "";
    if (in) tuner_id(in, id, sizeof(id));
    const history *h = id[0] ? history_of(id, 0) : NULL;
    lv_color_t cdim = skin_color(v, "dim"), cacc = skin_color(v, "accent"), ctext = skin_color(v, "text");
    float x0 = (float) a.x1 + 70, x1 = (float) a.x2, y0 = (float) a.y1 + 8, y1 = (float) a.y2 - 34, lo = 0, hi = 0;
    static history none;
    if (!h) h = &none;
    const float *val = level ? h->lvl : h->cn;
    uint32_t span = sg.mux[0] ? FINDER_MS : TUNER_MS;
    scope_range(h, val, span, 6, &lo, &hi);
    if (!level && sg.need > 0) lo = LV_MIN(lo, floorf(sg.need) - 1);
    if (!level && lo < 0) lo = 0;
#define SY(q) (y1 - ((q) - lo) / (hi - lo) * (y1 - y0))
    int step = hi - lo > 50 ? 20 : hi - lo > 24 ? 10 : hi - lo > 12 ? 5 : 2;
    for (int k = (int) ceilf(lo / (float) step) * step; h->n && (float) k <= hi; k += step) {
        char b[16];
        snprintf(b, sizeof(b), "%s%d", k < 0 ? "\xE2\x88\x92" : "", abs(k));
        scope_line(l, SY((float) k), x0, x1, cdim, 40, 1);
        scope_text(l, o, x0 - 70, SY((float) k) - 12, 60, LV_TEXT_ALIGN_RIGHT, b, cdim);
    }
    for (int m = 0; m <= 5; m++) {
        char b[24];
        float x = x1 - (x1 - x0) * (float) m / 5;
        if (m) snprintf(b, sizeof(b), span == FINDER_MS ? "\xE2\x88\x92%d s" : "\xE2\x88\x92%d min", span == FINDER_MS ? m * 12 : m);
        else snprintf(b, sizeof(b), "%s", _("now"));
        scope_text(l, o, x - (m == 5 ? 0 : m ? 60 : 120), y1 + 6, 120, m == 5 ? LV_TEXT_ALIGN_LEFT : m ? LV_TEXT_ALIGN_CENTER : LV_TEXT_ALIGN_RIGHT,
                   b, cdim);
    }
    if (!level && sg.need > 0 && sg.need < hi) {
        scope_line(l, SY(sg.need), x0, x1, skin_color(v, "bad"), 200, 2);
        scope_text(l, o, x0 + 10, SY(sg.need) - 28, 400, LV_TEXT_ALIGN_LEFT, _("needed"), ctext);
    }
    static lv_point_precise_t p[HIST];
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = cacc;
    d.width = 3;
    int n = 0;
    for (int i = 0; i <= h->n; i++) {
        int k = (h->at - h->n + i + 2 * HIST) % HIST;
        int gap = i == h->n || isnan(val[k]) || lv_tick_elaps(h->t[k]) > span;
        if (!gap) {
            p[n].x = (lv_value_precise_t) (x1 - (float) lv_tick_elaps(h->t[k]) / (float) span * (x1 - x0));
            p[n++].y = (lv_value_precise_t) SY(val[k]);
            continue;
        }
        d.points = p;
        d.point_cnt = n;
        if (n > 1) lv_draw_line(l, &d);
        n = 0;
    }
#undef SY
}

static void show_signal(void) {
    const cJSON *e = signal_input();
    char b[160], t[160], w[32];
    int sc = (int) jnum(e, "snr_scale"), on = e && jstr(e, "stream")[0], sl = (int) jnum(e, "signal_scale");
    float cn = on ? scaled(e, "snr", "snr_scale") : NAN, lvl = on ? scaled(e, "signal", "signal_scale") : NAN;
    copy(b, sizeof(b), jstr(e, "input"));
    skin_str(v, "sig.tuner", b);
    copy(b, sizeof(b), jstr(e, "stream"));
    skin_str(v, "sig.mux", b[0] ? b : sg.mux_name);
    if (isnan(cn)) snprintf(b, sizeof(b), "\xE2\x80\x93");
    else num_text(cn, sc == 2 ? 1 : 0, b, sizeof(b));
    skin_str(v, "sig.cn", b);
    skin_str(v, "sig.cn_u", isnan(cn) ? "" : sc == 2 ? "dB" : "%");
    if (isnan(lvl)) snprintf(b, sizeof(b), "\xE2\x80\x93");
    else num_text(lvl, sl == 2 ? 1 : 0, b, sizeof(b));
    skin_str(v, "sig.lvl", b);
    skin_str(v, "sig.lvl_u", isnan(lvl) ? "" : sl == 2 ? "dBm" : "%");
    skin_int(v, "sig.cn_bar", isnan(cn) ? 0 : LV_CLAMP(0, (int) (sc == 2 ? cn * 50 : cn * 10), 1000));          /* 20 dB: full */
    skin_int(v, "sig.lvl_bar", isnan(lvl) ? 0 : LV_CLAMP(0, (int) (sl == 2 ? (lvl + 90) * 14 : lvl * 10), 1000)); /* -90 to -20 dBm */
    if (!isnan(cn) && cn > 0 && (isnan(sg.best) || cn > sg.best)) sg.best = cn;
    b[0] = 0;
    if (!isnan(sg.best)) {
        num_text(sg.best, sc == 1 ? 0 : 1, w, sizeof(w));
        snprintf(t, sizeof(t), "%s %s", w, sc == 1 ? "%" : "dB");
        snprintf(b, sizeof(b), _("best %s"), t);
    }
    skin_str(v, "sig.best", b);
    b[0] = 0;
    if (sg.need > 0) {
        num_text(sg.need, 1, w, sizeof(w));
        snprintf(b, sizeof(b), _("needs %s dB"), w);
        if (!isnan(cn) && sc == 2 && !(sg.mux[0] && muxhold_get() != MUXHOLD_RUNNING)) {
            num_text(cn - sg.need, 1, w, sizeof(w));
            snprintf(t, sizeof(t), _("margin %s dB"), w);
            part(b, sizeof(b), t);
        }
    }
    skin_str(v, "sig.need", b);
    const char *s = "";
    int st = muxhold_status();
    if (!sg.mux[0]) s = on ? "" : _("The tuner is free: nothing is received");
    else if (muxhold_get() == MUXHOLD_ENDED)
        s = st == 503 ? _("No tuner is free for this transponder, or none can receive it")
            : st == 401 || st == 403 ? _("tvheadend refuses this: the user of TVF needs the right for advanced streaming there")
                                     : _("tvheadend did not tune the transponder");
    else if (!e) s = _("Waiting for a tuner\xE2\x80\xA6");
    else if (muxhold_get() == MUXHOLD_WAITING) s = _("No data from the transponder yet");
    skin_str(v, "sig.state", s);
    static const char *const id[] = {"scope.cn", "scope.lvl"};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *o = skin_obj(v, id[i]);
        if (o) lv_obj_invalidate(o);
    }
}

/* ---------------- on the screen ---------------- */

static void fill(void) {
    char keep[40] = "";
    if (want_id[0]) snprintf(keep, sizeof(keep), "%s", want_id);
    else if (sel >= 0 && sel < nrows) snprintf(keep, sizeof(keep), "%s", rows[sel].id);
    nrows = 0;
    switch (cur) {
    case V_TUNERS: fill_tuners(); break;
    case V_NETS: fill_networks(0); break;
    case V_BLIND:
    case V_LNB: fill_networks(1); break;
    case V_MUXES: fill_muxes(); break;
    case V_SERVICES: fill_services(); break;
    case V_ALIGN: fill_align(); break;
    case V_CARRIERS: fill_carriers(); break;
    case V_SETUP: setup_fill(); break;
    case V_SIGNAL:
    case V_DISH: break;
    }
    int at = -1;
    for (int i = 0; i < nrows && keep[0]; i++)
        if (!strcmp(rows[i].id, keep)) at = i;
    if (at >= 0) {
        sel = at;
        want_id[0] = 0;
    }
    if (sel >= nrows) sel = nrows - 1;
    if (sel < 0) sel = 0;
}

static setup_frame sf; /* of the page of setup.c that is open */

/* the lines about the selected row */
static void details(void) {
    char d[3][320] = {"", "", ""}, t[160];
    const trow *r = sel < nrows ? &rows[sel] : NULL;
    const cJSON *j = r ? r->j : NULL;
    if (cur == V_SIGNAL) j = signal_input();
    if ((cur == V_TUNERS || cur == V_SIGNAL) && j) {
        if (cur == V_TUNERS) {
            copy(d[0], sizeof(d[0]), jstr(j, "input"));
            part(d[0], sizeof(d[0]), jstr(j, "stream"));
        }
        const cJSON *s;
        cJSON_ArrayForEach(s, jget(doc_subs, "entries")) {
            if (!strstr(jstr(s, "service"), jstr(j, "input"))) continue;
            sub_text(s, t, sizeof(t));
            part(d[1], sizeof(d[1]), t);
        }
        if (d[1][0]) {
            snprintf(d[2], sizeof(d[2]), "%s", d[1]);
            snprintf(d[1], sizeof(d[1]), _("Used by: %s"), d[2]);
        }
        snprintf(d[2], sizeof(d[2]), _("Errors since the last reset: %d uncorrected blocks, %d in the transport stream, %d gaps"),
                 (int) jnum(j, "unc"), (int) jnum(j, "te"), (int) jnum(j, "cc"));
    } else if ((cur == V_NETS || cur == V_BLIND || cur == V_LNB) && j) {
        snprintf(d[0], sizeof(d[0]), _("Transponders: %d, services: %d, channels: %d"), (int) jnum(j, "num_mux"), (int) jnum(j, "num_svc"),
                 (int) jnum(j, "num_chn"));
        if (cur == V_BLIND) snprintf(d[1], sizeof(d[1]), "%s", _("OK shows the spectrum of the last blind scan, a new one starts from there"));
        else if (cur == V_LNB) snprintf(d[1], sizeof(d[1]), "%s", _("Two transponders with a known frequency tell how far the LNB is off"));
    } else if (cur == V_MUXES && j) {
        if (r->depth) part(d[0], sizeof(d[0]), jstr(j, "name")); /* (the row has only the end of it) */
        else {
            copy(t, sizeof(t), jstr(j, "label"));
            part(d[0], sizeof(d[0]), t);
        }
        copy(t, sizeof(t), jstr(j, "pnetwork_name"));
        part(d[0], sizeof(d[0]), t);
        if (jnum(j, "onid") < 65536 && jnum(j, "tsid") < 65536) {
            snprintf(t, sizeof(t), "ONID %d, TSID %d", (int) jnum(j, "onid"), (int) jnum(j, "tsid"));
            part(d[0], sizeof(d[0]), t);
        }
        snprintf(t, sizeof(t), _("Services: %d, channels: %d"), (int) jnum(j, "num_svc"), (int) jnum(j, "num_chn"));
        part(d[0], sizeof(d[0]), t);
        way_text(j, "cn_fixed_saved", _("fixed dish"), t, sizeof(t));
        part(d[1], sizeof(d[1]), t);
        way_text(j, "cn_rotor_saved", _("rotor"), t, sizeof(t));
        part(d[1], sizeof(d[1]), t);
        if (jnum(j, "cn_need") > 0) {
            char b[24];
            num_text(jnum(j, "cn_need"), 1, b, sizeof(b));
            snprintf(t, sizeof(t), _("needs %s dB"), b);
            part(d[1], sizeof(d[1]), t);
        }
        char w[32];
        when_text((long) jnum(j, "scan_tried"), w, sizeof(w));
        if (w[0]) {
            snprintf(t, sizeof(t), _("last scan %s"), w);
            part(d[2], sizeof(d[2]), t);
        }
        when_text((long) jnum(j, "scan_last"), w, sizeof(w));
        if (w[0]) {
            snprintf(t, sizeof(t), _("last seen %s"), w);
            part(d[2], sizeof(d[2]), t);
        }
        when_text((long) jnum(j, "created"), w, sizeof(w));
        if (w[0]) {
            snprintf(t, sizeof(t), _("added %s"), w);
            part(d[2], sizeof(d[2]), t);
        }
    } else if (cur == V_SERVICES && j) {
        char w[32];
        copy(t, sizeof(t), jstr(j, "data")); /* what else it carries (our tvheadend fork) */
        part(d[0], sizeof(d[0]), jstr(j, "streams"));
        part(d[0], sizeof(d[0]), t);
        if (jnum(j, "encrypted")) part(d[1], sizeof(d[1]), jstr(j, "caid"));
        when_text((long) jnum(j, "last_seen"), w, sizeof(w));
        if (w[0]) {
            snprintf(t, sizeof(t), _("last seen %s"), w);
            part(d[1], sizeof(d[1]), t);
        }
    } else if (cur == V_ALIGN && doc_align) {
        const cJSON *run = jget(doc_align, "run"), *lnb = align_lnb();
        const char *s = jstr(run, "state");
        if (lnb) snprintf(d[0], sizeof(d[0]), _("Received by %s"), jstr(lnb, "tuner"));
        if (!strcmp(s, "running")) snprintf(d[1], sizeof(d[1]), "%s", _("The alignment runs"));
        else if (!cJSON_GetArraySize(jget(doc_align, "carriers")))
            snprintf(d[1], sizeof(d[1]), "%s", _("This network has no enabled transponder that could be the reference"));
        else if (!strcmp(s, "done"))
            snprintf(d[1], sizeof(d[1]), _("Done: the correction was set at %d places that use this LNB"), (int) jnum(run, "elements"));
        else if (!strcmp(s, "cancelled")) snprintf(d[1], sizeof(d[1]), "%s", _("The alignment was stopped"));
        else if (!strcmp(s, "failed")) snprintf(d[1], sizeof(d[1]), _("The alignment failed: %s"), jstr(run, "error"));
        if (r && !strncmp(r->id, "khz", 3))
            snprintf(d[2], sizeof(d[2]), "%s", _("Digits: the frequency at which the satellite sends it. Left/right: 1 kHz less or more"));
    } else if (cur == V_SETUP) {
        memcpy(d, sf.d, sizeof(d));
    }
    skin_str(v, "d1", d[0]);
    skin_str(v, "d2", d[1]);
    skin_str(v, "d3", d[2]);
}

static void head(const char *name, const char *sub, const char *c1, const char *c2, const char *c3) {
    skin_str(v, "h.name", name);
    skin_str(v, "h.sub", sub);
    skin_str(v, "h.c1", c1);
    skin_str(v, "h.c2", c2);
    skin_str(v, "h.c3", c3);
}

const char *server_hint_of(const skin_view *x, int key) {
    return skin_get(x, key == KEY_RED      ? COLOR_HINT("red")
                       : key == KEY_GREEN  ? COLOR_HINT("green")
                       : key == KEY_YELLOW ? COLOR_HINT("yellow")
                                           : COLOR_HINT("blue"));
}
void server_foot(skin_view *x, const char *text) {
    int menu = !TVF_FULL_REMOTE && (server_hint_of(x, KEY_RED)[0] || server_hint_of(x, KEY_GREEN)[0] ||
                                    server_hint_of(x, KEY_YELLOW)[0] || server_hint_of(x, KEY_BLUE)[0]);
    skin_fmt(x, "foot", "%s%s%s", text, menu ? "  \xC2\xB7  " : "", menu ? _("Hold OK: menu") : "");
}

static void hints(const char *ok, const char *red, const char *green, const char *yellow, const char *blue) {
    char t[256];
    if (in_secs) { /* (the keys are in the list of the areas) */
        snprintf(t, sizeof(t), "%s", cur == V_DISH ? _("Up/down section  \xC2\xB7  OK stored places  \xC2\xB7  Back close")
                                                   : _("Up/down section  \xC2\xB7  OK or right into it  \xC2\xB7  Back close"));
        red = green = yellow = blue = "";
    } else {
        snprintf(t, sizeof(t), "%s%s%s", ok, ok[0] ? "  \xC2\xB7  " : "", _("Back"));
    }
    skin_str(v, COLOR_HINT("red"), red);
    skin_str(v, COLOR_HINT("green"), green);
    skin_str(v, COLOR_HINT("yellow"), yellow);
    skin_str(v, COLOR_HINT("blue"), blue);
    server_foot(v, t);
}

static const char *filter_name(void) {
    return mux_filter == F_OK ? _("received") : mux_filter == F_FAILED ? _("failed") : _("all");
}

static void frame(void) {
    char p[384] = "", c[64] = "", y[64];
    switch (cur) {
    case V_TUNERS: {
        int n = cJSON_GetArraySize(jget(doc_subs, "entries"));
        snprintf(p, sizeof(p), "%s", _("Tuners"));
        if (doc_subs) snprintf(c, sizeof(c), n == 1 ? _("%d subscription") : _("%d subscriptions"), n);
        head(_("Tuner"), _("Transponder"), "C/N", _("Level"), _("Data rate"));
        hints(_("OK large, with a graph"), _("Reset the counters"), "", "", "");
        break;
    }
    case V_SIGNAL:
        snprintf(p, sizeof(p), "%s", sg.mux[0] ? _("Satellite finder") : _("Tuner"));
        if (sg.mux[0]) part(p, sizeof(p), net_name);
        head("", "", "", "", "");
        hints(sg.mux[0] ? _("CH+/- transponder") : _("CH+/- tuner"), _("Forget the best"), "", "", "");
        break;
    case V_NETS: {
        snprintf(p, sizeof(p), "%s", _("Networks"));
        if (queue_all()) snprintf(c, sizeof(c), _("%d transponders waiting"), queue_all());
        head(_("Network"), "", _("Transponders"), _("Services"), "");
        hints(_("OK transponders"), nrows ? _("Edit") : "", nrows ? _("Scan") : "", doc_nets ? _("New network") : "", cap_blind && nrows && is_sat(rows[sel].j) ? _("Spectrum") : "");
        break;
    }
    case V_BLIND:
    case V_LNB:
        snprintf(p, sizeof(p), "%s", cur == V_BLIND ? _("Blind scan") : _("LNB alignment"));
        head(_("Network"), "", _("Transponders"), _("Services"), "");
        hints(cur == V_BLIND ? _("OK spectrum") : _("OK choose"), "", "", "", "");
        break;
    case V_MUXES:
        snprintf(p, sizeof(p), "%s  \xC2\xB7  %s", _("Transponders"), net_name);
        if (nrows) snprintf(c, sizeof(c), "%d / %d", sel + 1, nrows);
        head(_("Transponder"), "", _("Services"), strstr(net_ways, "fixed rotor") ? _("C/N dish / rotor") : "C/N", _("Last scan"));
        snprintf(y, sizeof(y), _("Show: %s"), filter_name());
        hints(nrows ? _("OK services") : "", nrows ? _("Signal") : "", nrows ? _("Scan") : "", nrows || mux_filter != F_ALL ? y : "",
              cap_blind && net_ways[0] ? _("Spectrum") : "");
        break;
    case V_SERVICES:
        snprintf(p, sizeof(p), "%s  \xC2\xB7  %s  \xC2\xB7  %s", _("Services"), net_name, mux_name);
        if (nrows) snprintf(c, sizeof(c), "%d / %d", sel + 1, nrows);
        head(_("Service"), "", "SID", "", "");
        hints(nrows ? _("OK play") : "", "", nrows && act.add_channel ? _("Make a channel") : "", "", "");
        break;
    case V_ALIGN:
        snprintf(p, sizeof(p), "%s  \xC2\xB7  %s", _("LNB alignment"), net_name);
        head("", "", "", _("before"), _("Correction"));
        hints(al.entering ? _("OK take the frequency") : sel >= AR_START ? sel == AR_START ? _("OK") : "" : _("OK or left/right change"), "", "", "",
              "");
        break;
    case V_CARRIERS:
        snprintf(p, sizeof(p), "%s  \xC2\xB7  %s  \xC2\xB7  %s", _("LNB alignment"), net_name, band_name(al.band));
        head(_("Transponder"), "", "", "C/N", "");
        hints(_("OK choose"), "", "", "", "");
        break;
    case V_DISH:
        snprintf(p, sizeof(p), "%s", _("Dish"));
        head("", "", "", "", "");
        hints("", "", "", "", "");
        break;
    case V_SETUP:
        snprintf(p, sizeof(p), "%s", sf.path);
        snprintf(c, sizeof(c), "%s", sf.count);
        head(sf.head[0], sf.head[1], sf.head[2], sf.head[3], sf.head[4]);
        hints(sf.ok, sf.red, sf.green, sf.yellow, sf.blue);
        break;
    }
    skin_str(v, "path", p);
    skin_str(v, "count", c);
    skin_str(v, "note", g_note);
}

static void show_dish(void) {
    const dish_state *d = dish_get();
    char lon[24], to[24];
    dish_lon_text(d->lon, lon, sizeof(lon));
    skin_int(v, "dish.on", d->turning);
    skin_str(v, "dish.lon", d->known ? lon : "");
    skin_str(v, "dish.at", d->at);
    skin_str(v, "dish.sub", "");
    if (d->failed) skin_str(v, "dish.state", _("The positioner does not answer"));
    else if (!d->known) skin_str(v, "dish.state", _("Asking the positioner\xE2\x80\xA6"));
    else if (d->turning && d->going) {
        dish_lon_text(d->to_lon, to, sizeof(to));
        skin_fmt(v, "dish.state", _("The dish turns to %s"), d->to[0] ? d->to : to);
        if (d->left_s >= 0) skin_fmt(v, "dish.sub", _("about %d s left"), d->left_s);
    } else if (d->turning) skin_str(v, "dish.state", _("The dish turns"));
    else skin_str(v, "dish.state", _("The dish stands still"));
}

/* what runs, large and with something that moves (run), and the end of a scan (done) */
static void show_progress(void) {
    static int most; /* transponders waiting in all networks: the most of this scan */
    char t[160] = "", s[320] = "", d[320] = "", b[200];
    int bar = 0, q = cur == V_NETS ? queue_all() : 0;
    if (cur == V_NETS) most = q ? LV_MAX(most, q) : 0;
    if (cur == V_MUXES && pg.on && pg.total > 0) {
        int n = pg.total - pg.left;
        char *to = pg.left ? s : d;
        if (pg.left) {
            if (pg.total > 1 && scan_runs()) snprintf(t, sizeof(t), _("Scan runs: %d of %d"), n, pg.total);
            else if (scan_runs()) snprintf(t, sizeof(t), "%s", _("Scan runs"));
            else if (scan_asked) snprintf(t, sizeof(t), "%s", _("The scan waits for a tuner"));
            bar = n * 1000 / pg.total;
        } else snprintf(d, sizeof(d), pg.total == 1 ? _("Scan finished: %d transponder") : _("Scan finished: %d transponders"), pg.total);
        if (pg.left && pg.now[0]) {
            snprintf(b, sizeof(b), _("now %s"), pg.now);
            part(s, sizeof(s), b);
        }
        if (pg.svc > pg.svc0) {
            snprintf(b, sizeof(b), _("%d services more"), pg.svc - pg.svc0);
            part(to, sizeof(s), b);
        }
    } else if (q && (scan_runs() || scan_asked)) {
        snprintf(t, sizeof(t), "%s", scan_runs() ? _("Scan runs") : _("The scan waits for a tuner"));
        snprintf(s, sizeof(s), _("%d transponders to scan"), q);
        bar = (most - q) * 1000 / most;
    } else if (cur == V_ALIGN && align_running()) snprintf(t, sizeof(t), "%s", _("The LNB alignment runs"));
    skin_int(v, "run", t[0] != 0);
    skin_str(v, "run.text", t);
    skin_str(v, "run.sub", s);
    skin_int(v, "run.bar", LV_CLAMP(0, bar, 1000));
    if (t[0]) skin_str(v, "count", "");
    skin_str(v, "done", d);
}

static void render(void) {
    if (!vis) return;
    int n = skin_param(v, "rows", page_rows);
    page_rows = LV_CLAMP(1, n, MAX_PAGE);
    if (sel < scroll) scroll = sel;
    if (sel >= scroll + page_rows) scroll = sel - page_rows + 1;
    if (scroll > LV_MAX(nrows - page_rows, 0)) scroll = LV_MAX(nrows - page_rows, 0);
    if (scroll < 0) scroll = 0;

    skin_list_begin(v, "sections");
    for (int i = 0; i < nsecs; i++) {
        int k = skin_list_add(v, "sections", "section");
        skin_item_str(v, "sections", k, "label", _(SECTION_NAME[secs[i]]));
        skin_item_int(v, "sections", k, "cur", i == sec);
        skin_item_int(v, "sections", k, "sel", i == sec && in_secs);
    }
    skin_list_end(v, "sections");

    skin_list_begin(v, "rows");
    for (int i = scroll; i < nrows && i < scroll + page_rows; i++) {
        const trow *r = &rows[i];
        int k = skin_list_add(v, "rows", "row");
        skin_item_int(v, "rows", k, "sel", i == sel && !in_secs);
        skin_item_str(v, "rows", k, "name", r->name);
        skin_item_str(v, "rows", k, "sub", r->sub);
        skin_item_str(v, "rows", k, "c1", r->c1);
        skin_item_str(v, "rows", k, "c2", r->c2);
        skin_item_str(v, "rows", k, "c3", r->c3);
        skin_item_str(v, "rows", k, "st", ST_NAME[r->st]);
        skin_item_int(v, "rows", k, "action", r->action);
        if (r->bar >= 0) skin_item_int(v, "rows", k, "bar", r->bar);
        else skin_item_str(v, "rows", k, "bar", "");
    }
    skin_list_end(v, "rows");

    const char *msg = "";
    if (cur == V_SETUP) setup_texts(nrows ? rows[sel].id : "", &sf);
    int sky = cur == V_DISH || (cur == V_SETUP && sf.dish);
    if (sky) msg = ""; /* (not from tvheadend) */
    else if (cur == V_SETUP) msg = nrows ? "" : sf.msg;
    else if (!strcmp(g_err, "noaccess")) msg = _("tvheadend refuses this: the user of TVF needs the admin right there");
    else if (g_err[0]) msg = _("tvheadend does not answer");
    else if (cur != V_SIGNAL && !nrows)
        msg = loading ? _("Loading\xE2\x80\xA6") : cur == V_TUNERS ? _("tvheadend has no tuner") : _("There is nothing here");
    skin_str(v, "msg", msg);
    skin_int(v, "table", !sky && cur != V_SIGNAL && !msg[0]);
    skin_int(v, "dish", sky);
    skin_int(v, "dish.adjust", cur == V_SETUP);
    skin_int(v, "sig", cur == V_SIGNAL && !msg[0]);
    if (sky) show_dish();
    if (cur == V_SIGNAL) show_signal();
    frame();
    show_progress(); /* (its strip stands where the count is) */
    details();
}

/* ---------------- asking tvheadend ---------------- */

/* an answer for the view it was asked for; what is wrong is shown in place of the rows */
static int mine(void *user, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return 0;
    loading = 0;
    snprintf(g_err, sizeof(g_err), "%s", err && (!strcmp(err, "noaccess") || !strcmp(err, "offline")) ? err : "");
    return !err;
}

static void shown(void) {
    fill();
    render();
}

static void ask_again(uint32_t ms) {
    due = lv_tick_get() + ms;
    if (!due) due = 1;
}

static void on_inputs(void *user, const cJSON *j, const char *err) {
    if (mine(user, err)) {
        set_doc(&doc_inputs, j);
        history_add();
    }
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    ask_again(err ? 5000 : cur == V_SIGNAL && sg.mux[0] ? 500 : 1000);
    shown();
}

static void on_subs(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis || err) return;
    set_doc(&doc_subs, j);
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(doc_subs, "entries"))
        if (!strcmp(jstr(e, "title"), "scan")) scan_seen = LV_MAX(lv_tick_get(), 1);
    if (cur == V_NETS) shown(); /* (its rows say which network is scanned) */
    else render();
}

static void on_nets(void *user, const cJSON *j, const char *err) {
    if (mine(user, err)) set_doc(&doc_nets, j);
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    ask_again(err ? 5000 : queue_all() ? 2000 : 10000);
    if (!err && !queue_all()) scan_asked = 0;
    shown();
}

static void on_muxes(void *user, const cJSON *j, const char *err) {
    if (mine(user, err)) set_doc(&doc_muxes, j);
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    const cJSON *e;
    int svc = 0;
    net_queue = 0;
    pg.now[0] = 0;
    cJSON_ArrayForEach(e, jget(doc_muxes, "entries")) {
        int s = (int) jnum(e, "scan_state");
        net_queue += s == 1 || s == 3;
        svc += (int) jnum(e, "num_svc");
        if (s != 3 || jstr(e, "parent")[0]) continue;
        size_t l = strlen(pg.now);
        snprintf(pg.now + l, sizeof(pg.now) - l, "%s%s", l ? ", " : "", jstr(e, "name"));
    }
    if (net_queue && (!pg.on || !pg.left)) { /* a scan begins (or was running when the network was opened) */
        pg.on = 1;
        pg.total = pg.left = 0;
        pg.svc0 = svc;
    }
    if (net_queue > pg.left) pg.total += net_queue - pg.left; /* more were put in, or found meanwhile */
    pg.left = net_queue;
    pg.svc = svc;
    if (pg.now[0]) scan_seen = LV_MAX(lv_tick_get(), 1);
    /* (thousands of them, as in an IPTV network, are megabytes: not so often) */
    ask_again((err ? 5000 : net_queue ? 2000 : 15000) * (cJSON_GetArraySize(jget(doc_muxes, "entries")) > 1000 ? 5 : 1));
    shown();
}

static void on_services(void *user, const cJSON *j, const char *err) {
    if (mine(user, err)) set_doc(&doc_services, j);
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    if (err) ask_again(5000);
    shown();
}

static void on_align(void *user, const cJSON *j, const char *err) {
    if (mine(user, err)) {
        set_doc(&doc_align, j);
        align_defaults();
    }
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    ask_again(err ? 5000 : align_running() || al.started ? 1000 : 10000);
    if (al.started && !align_running()) al.started = 0;
    if (cur == V_ALIGN || cur == V_CARRIERS) shown();
}

/* what is used of a transponder: a large network with everything tvheadend knows about each would be megabytes */
#define MUX_FIELDS \
    "uuid,parent,name,label,pnetwork_name,onid,tsid,enabled,frequency,polarisation,symbolrate,delsys,modulation,fec," \
    "sub_type,sub_info,num_svc,num_chn,scan_state,scan_result,scan_lock,scan_snr,scan_snr_scale,scan_tried,scan_last," \
    "created,cn_scan,cn_need,cn_fixed_saved,cn_rotor_saved"

/* {"field":..., "type":"string", "value":...}: the grid calls of tvheadend; list: the fields to answer with, NULL = all */
static void grid(const char *path, const char *field, const char *value, const char *list, tvhapi_cb cb) {
    char f[200];
    snprintf(f, sizeof(f), "[{\"field\":\"%s\",\"type\":\"string\",\"value\":\"%s\"}]", field, value);
    tvhapi_call(path, cb, (void *) (uintptr_t) gen, "limit", "99999", "filter", f, "list", list, NULL);
}

static void refresh(void) {
    void *g = (void *) (uintptr_t) gen;
    due = 0;
    switch (cur) {
    case V_TUNERS:
    case V_SIGNAL:
        tvhapi_call("status/inputs", on_inputs, g, NULL);
        tvhapi_call("status/subscriptions", on_subs, g, NULL);
        break;
    case V_NETS: tvhapi_call("status/subscriptions", on_subs, g, NULL); /* fall through */
    case V_BLIND:
    case V_LNB: tvhapi_call("mpegts/network/grid", on_nets, g, "limit", "9999", NULL); break;
    case V_MUXES: grid("mpegts/mux/grid", "network_uuid", net_id, MUX_FIELDS, on_muxes); break;
    case V_SERVICES: grid("mpegts/service/grid", "multiplex_uuid", mux_id, NULL, on_services); break;
    case V_ALIGN:
    case V_CARRIERS:
        tvhapi_call("mpegts/network/lnb_align_status", on_align, g, "uuid", net_id, "lnb", al.lnb[0] ? al.lnb : NULL, NULL);
        break;
    case V_DISH: break;
    case V_SETUP: shown(); break;
    }
}

static void open_view(view_id which) {
    int reload = which != V_CARRIERS && !(which == V_ALIGN && cur == V_CARRIERS);
    if (which != V_SIGNAL) {
        muxhold_stop();
        hold_due = 0;
    }
    al.entering = 0;
    al.entry[0] = 0;
    cur = which;
    gen++;
    sel = scroll = 0;
    nrows = 0;
    due = 0;
    loading = reload && which != V_DISH && which != V_SETUP;
    dish_watch(DISH_PAGE, which == V_DISH);
    if (which != V_SETUP) setup_closed();
    if (!reload) ask_again(1000);
    fill();
    render();
    if (reload && which != V_SETUP) refresh();
}

/* ---------------- for setup.c ---------------- */

void server_row(const char *id, const char *name, const char *sub, const char *c1, const char *c2, const char *c3, server_state st,
                int action) {
    trow *r = add_row(id, NULL);
    if (!r) return;
    copy(r->name, sizeof(r->name), name);
    copy(r->sub, sizeof(r->sub), sub ? sub : "");
    snprintf(r->c1, sizeof(r->c1), "%s", c1 ? c1 : "");
    copy(r->c2, sizeof(r->c2), c2 ? c2 : "");
    snprintf(r->c3, sizeof(r->c3), "%s", c3 ? c3 : "");
    r->st = st;
    r->action = action;
}

void server_setup(const char *row) {
    if (!vis) return;
    in_secs = 0;
    snprintf(want_id, sizeof(want_id), "%s", row ? row : "");
    open_view(V_SETUP);
}

void server_setup_changed(const char *row) {
    if (!vis || cur != V_SETUP) return;
    if (row) snprintf(want_id, sizeof(want_id), "%s", row);
    shown();
}

/* the section a page of setup.c leads to */
static void section_mark(int which) {
    for (int i = 0; i < nsecs; i++)
        if (secs[i] == which) sec = i;
}

void server_networks(const char *net) {
    if (!vis) return;
    section_mark(S_NETS);
    snprintf(want_id, sizeof(want_id), "%s", net ? net : "");
    set_doc(&doc_nets, NULL);
    open_view(V_NETS);
}

void server_dish(void) {
    if (!vis) return;
    section_mark(S_DISH);
    in_secs = 1; /* (there is nothing to choose on that page) */
    open_view(V_DISH);
}

int server_can_scan_blind(void) { return cap_blind; }

/* ---------------- questions ---------------- */

static struct {
    char title[160], text[256];
    char answer[6][96];
    int n, takes;
    choice_cb cb;
    void *user;
    unsigned serial; /* of the question that waits for the list of subscriptions, */
    int pending;     /* and that it does: what it is about may not change meanwhile */
    int index;       /* the answer that waits until the live picture has let go of its tuner, */
    uint32_t go;     /* and when it is carried out (0 = none waits) */
} q;

/* the tuner of the live picture is free this long after it was stopped */
#define LIVE_GONE_MS 600

static void on_answer(void *user, int index) {
    (void) user;
    if (index >= q.n || !q.cb) return;
    if (index < q.takes && act.live_on && act.live_on()) {
        act.live_hold(1);
        q.index = index;
        q.pending = 1;
        q.go = lv_tick_get() + LIVE_GONE_MS;
        if (!q.go) q.go = 1;
        return;
    }
    q.cb(q.user, index);
}

static const char *failure(const char *err) {
    return !strcmp(err, "noaccess") ? _("tvheadend refuses this: the user of TVF needs the admin right there")
                                    : _("tvheadend does not answer");
}
const char *server_failure(const char *err) { return failure(err); }

static void on_in_use(void *user, const cJSON *j, const char *err) {
    if (!vis || !q.pending || (unsigned) (uintptr_t) user != q.serial) return;
    q.pending = 0;
    if (err) {
        if (spectrum_visible()) spectrum_note(failure(err));
        else server_note(failure(err));
        return;
    }
    char text[1280], t[200];
    const cJSON *s;
    int n = cJSON_GetArraySize(jget(j, "entries")), k = 0;
    const char *own = q.takes > 0 && act.live_on && act.live_on() ? _("TVF stops its own picture for it until this page is closed.") : "";
    snprintf(text, sizeof(text), "%s%s%s%s%s", q.text, q.text[0] ? "\n" : "", own, own[0] ? "\n" : "",
             n ? _("Receiving at the moment:") : _("Nobody receives through this server at the moment."));
    /* viewers and recordings first, then what tvheadend does for itself (scans, transponders kept ready) */
    for (int own_work = 0; own_work < 2 && k <= 4; own_work++)
        cJSON_ArrayForEach(s, jget(j, "entries")) {
            size_t l = strlen(text);
            if ((jstr(s, "channel")[0] || jstr(s, "hostname")[0] || jstr(s, "username")[0]) == own_work) continue;
            if (k++ == 4) {
                snprintf(text + l, sizeof(text) - l, "\n");
                snprintf(text + l + 1, sizeof(text) - l - 1, _("and %d more"), n - 4);
                break;
            }
            sub_text(s, t, sizeof(t));
            snprintf(text + l, sizeof(text) - l, "\n\xE2\x80\xA2 %s", t);
        }
    const char *l[7];
    for (int i = 0; i < q.n; i++) l[i] = q.answer[i];
    l[q.n] = _("Cancel");
    choice_open_text(q.title, text, l, q.n + 1, n || q.takes < 0 ? q.n : 0, on_answer, NULL);
}

void server_ask(const char *title, const char *text, const char *const *answers, int n, int takes, choice_cb cb,
                void *user) {
    snprintf(q.title, sizeof(q.title), "%s", title);
    snprintf(q.text, sizeof(q.text), "%s", text);
    q.n = LV_MIN(n, 6);
    for (int i = 0; i < q.n; i++) snprintf(q.answer[i], sizeof(q.answer[i]), "%s", answers[i]);
    q.takes = takes;
    q.cb = cb;
    q.user = user;
    q.pending = 1;
    q.go = 0;
    tvhapi_call("status/subscriptions", on_in_use, (void *) (uintptr_t) ++q.serial, NULL);
}

void server_note(const char *text) {
    snprintf(g_note, sizeof(g_note), "%s", text);
    if (vis) skin_str(v, "note", g_note);
}

/* ---- scans ---- */

static const char *const WAY[] = {NULL, "fixed", "rotor", "both"};
enum { W_ANY, W_FIXED, W_ROTOR, W_BOTH };
static struct {
    int what; /* one of the answers of the first question */
    int way[6];
    char id[40], name[128];
} sc;
enum { SCAN_NET, SCAN_MUX, SCAN_FAILED };

static void on_scan(void *user, const cJSON *j, const char *err) {
    (void) user;
    (void) j;
    if (!vis) return;
    if (!err) scan_asked = 1;
    server_note(!err ? _("The scan is queued")
                : !strcmp(err, "refused") ? _("tvheadend did not start the scan (is it disabled?)")
                                          : failure(err));
    refresh();
}

/* a tvheadend without a call to scan transponders: their state is written, as its web interface does it */
static void on_mux_scan(void *user, const cJSON *j, const char *err) {
    char *id = user;
    if (err && !strcmp(err, "unknown") && vis) {
        char node[1100];
        const char *q2 = id[0] == '[' ? "" : "\"";
        snprintf(node, sizeof(node), "{\"uuid\":%s%s%s,\"scan_state\":1}", q2, id, q2);
        tvhapi_call("idnode/save", on_scan, NULL, "node", node, NULL);
    } else {
        on_scan(NULL, j, err);
    }
    free(id);
}

/* id: a transponder, or a JSON list of them */
static void scan_muxes(const char *id, const char *way) {
    char *copy_of = strdup(id);
    if (copy_of) tvhapi_call("mpegts/mux/scan", on_mux_scan, copy_of, "uuid", id, "path", way, NULL);
}

static void scan_start(int way) {
    const char *w = WAY[way];
    mt_log("[server] scan %d of %s, way %s", sc.what, sc.name, w ? w : "any");
    if (sc.what == SCAN_NET) {
        tvhapi_call("mpegts/network/scan", on_scan, NULL, "uuid", sc.id, "path", w, NULL);
        return;
    }
    if (sc.what == SCAN_MUX) {
        scan_muxes(sc.id, w);
        return;
    }
    /* the failed ones: a list, in parts that fit into an address */
    char l[1024] = "";
    int n = 0;
    const cJSON *e;
    const char *t;
    cJSON_ArrayForEach(e, jget(doc_muxes, "entries")) {
        if (mux_state(e, &t) != ST_BAD) continue;
        snprintf(l + strlen(l), sizeof(l) - strlen(l), "%s\"%s\"", n ? "," : "[", jstr(e, "uuid"));
        if (++n < 24) continue;
        strcat(l, "]");
        scan_muxes(l, w);
        l[0] = 0;
        n = 0;
    }
    if (n) {
        strcat(l, "]");
        scan_muxes(l, w);
    }
}

static void on_way(void *user, int i) {
    (void) user;
    scan_start(sc.way[i]);
}

/* the way to the satellite (where there are two), and who receives: a scan takes tuners, and through a rotor it turns
 * the dish */
static void scan_ask(void) {
    char t[160];
    const char *a[4];
    int n = 0, two = !strcmp(net_ways, "fixed rotor"), turns = strstr(net_ways, "rotor") != NULL;
    snprintf(t, sizeof(t), _("Scan %s"), sc.name);
    if (two) {
        a[n] = _("As tvheadend chooses");
        sc.way[n++] = W_ANY;
        a[n] = _("Fixed dish");
        sc.way[n++] = W_FIXED;
        a[n] = _("Rotor");
        sc.way[n++] = W_ROTOR;
        a[n] = _("Both, one after the other");
        sc.way[n++] = W_BOTH;
    } else {
        a[n] = _("Start the scan");
        sc.way[n++] = W_ANY;
    }
    server_ask(t, turns ? _("The dish may turn for it.") : "", a, n, net_ip ? 0 : n, on_way, NULL);
}

static void on_scan_what(void *user, int i) {
    (void) user;
    static const int what[] = {SCAN_MUX, SCAN_NET, SCAN_FAILED};
    if (i > 2) return;
    sc.what = what[i];
    if (sc.what == SCAN_NET) {
        snprintf(sc.id, sizeof(sc.id), "%s", net_id);
        snprintf(sc.name, sizeof(sc.name), "%s", net_name);
    } else if (sc.what == SCAN_FAILED) {
        snprintf(sc.name, sizeof(sc.name), _("the failed ones of %s"), net_name);
    }
    scan_ask();
}

static void scan_menu(void) {
    if (!nrows) return;
    const trow *r = &rows[sel];
    if (cur == V_NETS) {
        sc.what = SCAN_NET;
        snprintf(sc.id, sizeof(sc.id), "%s", r->id);
        snprintf(sc.name, sizeof(sc.name), "%s", r->name);
        snprintf(net_ways, sizeof(net_ways), "%s", jstr(r->j, "ways"));
        net_ip = jget(r->j, "max_streams") != NULL;
        scan_ask();
        return;
    }
    snprintf(sc.id, sizeof(sc.id), "%s", r->id);
    copy(sc.name, sizeof(sc.name), jstr(r->j, "name"));
    char a[3][96];
    const char *l[3] = {a[0], a[1], a[2]};
    int n = 2, f = failed_muxes();
    snprintf(a[0], sizeof(a[0]), _("This transponder: %s"), sc.name);
    snprintf(a[1], sizeof(a[1]), _("The whole network: %s"), net_name);
    if (f) snprintf(a[n++], sizeof(a[2]), _("The %d failed ones"), f);
    choice_open(_("Scan"), l, n, -1, 0, on_scan_what, NULL);
}

/* ---- alignment ---- */

static void on_align_started(void *user, const cJSON *j, const char *err) {
    (void) user;
    if (!vis) return;
    if (err) server_note(!strcmp(err, "noaccess") ? failure(err) : _("tvheadend did not start the alignment"));
    else if (!jnum(j, "started")) {
        char t[256];
        snprintf(t, sizeof(t), _("tvheadend did not start the alignment: %s"), jstr(j, "error"));
        server_note(t);
    } else al.started = 1;
    refresh();
}

static void align_go(void *user, int i) {
    (void) user;
    (void) i;
    char f[2][16];
    for (int b = 0; b < 2; b++) snprintf(f[b], sizeof(f[b]), "%u", al.khz[b]);
    int lo = align_carrier(al.mux[0]) != NULL, hi = align_carrier(al.mux[1]) != NULL;
    mt_log("[server] alignment of an LNB of %s", net_name);
    tvhapi_call("mpegts/network/lnb_align", on_align_started, NULL, "uuid", net_id, "lnb", al.lnb[0] ? al.lnb : NULL, "low",
                lo ? al.mux[0] : NULL, "low_freq", lo ? f[0] : NULL, "high", hi ? al.mux[1] : NULL, "high_freq", hi ? f[1] : NULL, NULL);
}

static void on_stopped(void *user, const cJSON *j, const char *err) {
    (void) user;
    (void) j;
    (void) err;
    if (vis) refresh();
}

static void align_lnb_step(int d) {
    const cJSON *l = jget(doc_align, "lnbs"), *e;
    int n = cJSON_GetArraySize(l), at = 0, i = 0;
    if (n < 2) return;
    cJSON_ArrayForEach(e, l) {
        if (!strcmp(jstr(e, "uuid"), al.lnb)) at = i;
        i++;
    }
    snprintf(al.lnb, sizeof(al.lnb), "%s", jstr(cJSON_GetArrayItem(l, (at + d + n) % n), "uuid"));
    render();
    refresh(); /* the C/N of the carriers through this one */
}

static void align_enter_end(int take) {
    int b = !strcmp(rows[sel].id, "khz1");
    size_t l = strlen(al.entry);
    if (take && l >= 5) {
        unsigned x = (unsigned) strtoul(al.entry, NULL, 10);
        for (; l < 8; l++) x *= 10; /* 12188 is 12188.000 */
        al.khz[b] = x;
        al.touched = 1;
    }
    al.entering = 0;
    al.entry[0] = 0;
    shown();
}

static int align_key(int key) {
    const char *id = nrows ? rows[sel].id : "";
    int khz = !strncmp(id, "khz", 3), b = khz ? id[3] - '0' : !strncmp(id, "mux", 3) ? id[3] - '0' : 0;
    if (khz && KEY_IS_DIGIT(key)) {
        size_t l = strlen(al.entry);
        if (!al.entering) l = 0;
        al.entering = 1;
        if (l < 8) {
            al.entry[l] = (char) ('0' + key - KEY_DIGIT0);
            al.entry[l + 1] = 0;
        }
        shown();
        return 1;
    }
    if (al.entering) {
        size_t l = strlen(al.entry);
        if (key == KEY_OK) align_enter_end(1);
        else if (key == KEY_LEFT && l > 1) {
            al.entry[l - 1] = 0;
            shown();
        } else if (key != KEY_RIGHT) {
            align_enter_end(0);
            return key == KEY_BACK || key == KEY_LEFT;
        }
        return 1;
    }
    if (key != KEY_OK && key != KEY_LEFT && key != KEY_RIGHT) return 0;
    int d = key == KEY_LEFT ? -1 : 1;
    if (!strcmp(id, "lnb")) {
        if (key == KEY_LEFT && cJSON_GetArraySize(jget(doc_align, "lnbs")) < 2) return 0;
        align_lnb_step(d);
    } else if (khz) {
        if (key == KEY_OK) return 1;
        al.khz[b] += (unsigned) d;
        al.touched = 1;
        shown();
    } else if (!strncmp(id, "mux", 3)) {
        if (key == KEY_LEFT) return 0;
        al.band = b;
        snprintf(want_id, sizeof(want_id), "%s", al.mux[b][0] ? al.mux[b] : "none");
        open_view(V_CARRIERS);
    } else if (!strcmp(id, "start") && key == KEY_OK) {
        if (align_running()) {
            tvhapi_call("mpegts/network/blindscan_stop", on_stopped, NULL, "uuid", net_id, NULL);
            return 1;
        }
        if (!align_carrier(al.mux[0]) && !align_carrier(al.mux[1])) {
            server_note(_("Choose a reference transponder first"));
            return 1;
        }
        char t[160];
        const char *a[] = {_("Start the alignment")};
        int rotor = !strcmp(jstr(align_lnb(), "path"), "rotor");
        snprintf(t, sizeof(t), _("LNB alignment with %s"), net_name);
        server_ask(t, rotor ? _("It takes a tuner, turns the dish there and changes the correction of the LNB.")
                            : _("It takes a tuner and changes the correction of the LNB."),
                   a, 1, 1, align_go, NULL);
    } else if (key == KEY_LEFT) {
        return 0;
    }
    return 1;
}

/* ---------------- keys ---------------- */

static void enter_network(const trow *r) {
    snprintf(net_id, sizeof(net_id), "%s", r->id);
    snprintf(net_name, sizeof(net_name), "%s", r->name);
    snprintf(net_ways, sizeof(net_ways), "%s", jstr(r->j, "ways"));
    net_ip = jget(r->j, "max_streams") != NULL;
    if (is_sat(r->j) && !net_ways[0]) snprintf(net_ways, sizeof(net_ways), "sat"); /* (an older server does not tell) */
}

static void spectrum_at(const cJSON *mux) {
    const char *pol = jstr(mux, "polarisation");
    spectrum_open(net_id, net_name, net_ways, (unsigned) jnum(mux, "frequency"), pol[0]);
}

/* what a question was asked about: the list goes on changing behind it */
static struct {
    char id[40], name[128];
} asked;

static void ask_about(const char *id, const char *name) {
    snprintf(asked.id, sizeof(asked.id), "%s", id);
    snprintf(asked.name, sizeof(asked.name), "%s", name);
}

static void on_channel(void *user, int i) {
    (void) user;
    if (i == 0 && vis && act.add_channel) act.add_channel(asked.id, asked.name);
}

/* the C/N the transponder needs (our tvheadend fork) */
static float needed(const cJSON *mux) { return (float) jnum(mux, "cn_need"); }

/* wait: the transponder may be changed again at once (a key that is held), so the tuner is asked for a little later */
static void signal_of(const char *uuid, const char *name, int wait) {
    snprintf(sg.mux, sizeof(sg.mux), "%s", uuid);
    snprintf(sg.mux_name, sizeof(sg.mux_name), "%s", name);
    snprintf(mux_id, sizeof(mux_id), "%s", uuid);
    sg.best = NAN;
    sg.need = needed(entry_by_uuid(doc_muxes, uuid));
    if (cur != V_SIGNAL) signal_from = cur;
    in_secs = 0;
    hold_due = 0;
    if (wait) {
        muxhold_stop();
        hold_due = lv_tick_get() + HOLD_AFTER_MS;
        if (!hold_due) hold_due = 1;
    } else {
        muxhold_start(uuid);
    }
    open_view(V_SIGNAL);
}

void server_show_signal(const char *uuid, const char *name) {
    if (vis) signal_of(uuid, name, 0);
}

static void on_signal(void *user, int i) {
    (void) user;
    (void) i;
    if (cur == V_MUXES) server_show_signal(asked.id, asked.name);
}

static void signal_ask(void) {
    if (!nrows || jstr(rows[sel].j, "parent")[0]) return;
    char t[160];
    const char *a[] = {_("Start")};
    ask_about(rows[sel].id, jstr(rows[sel].j, "name"));
    snprintf(t, sizeof(t), _("Signal of %s"), asked.name);
    server_ask(t, strstr(net_ways, "rotor") ? _("It takes a tuner, and the dish may turn for it.") : _("It takes a tuner."), a, 1,
               !net_ip, on_signal, NULL);
}

/* the next tuner, or with a transponder held the next one of the network as it is listed */
static void signal_step(int d) {
    if (!sg.mux[0]) {
        const cJSON *l = jget(doc_inputs, "entries"), *e;
        int n = cJSON_GetArraySize(l), at = 0, i = 0;
        cJSON_ArrayForEach(e, l) {
            char id[40];
            tuner_id(e, id, sizeof(id));
            if (!strcmp(id, sg.tuner)) at = i;
            i++;
        }
        for (i = 1; i <= n; i++) { /* (free ones have nothing to show) */
            e = cJSON_GetArrayItem(l, (at + d * i + n * 2) % n);
            if (jstr(e, "stream")[0]) break;
        }
        if (n && i <= n) tuner_id(e, sg.tuner, sizeof(sg.tuner));
        sg.best = NAN;
        render();
        return;
    }
    const cJSON *e, *best = NULL, *now = entry_by_uuid(doc_muxes, sg.mux);
    double f = jnum(now, "frequency") * 2 + (jstr(now, "polarisation")[0] == 'V');
    cJSON_ArrayForEach(e, jget(doc_muxes, "entries")) {
        double g = jnum(e, "frequency") * 2 + (jstr(e, "polarisation")[0] == 'V');
        if (jstr(e, "parent")[0] || jnum(e, "enabled") < 1 || (g - f) * d <= 0) continue;
        if (!best || (g - (jnum(best, "frequency") * 2 + (jstr(best, "polarisation")[0] == 'V'))) * d < 0) best = e;
    }
    if (best) signal_of(jstr(best, "uuid"), jstr(best, "name"), 1);
}

static void activate(void) {
    if (!nrows) return;
    const trow *r = &rows[sel];
    switch (cur) {
    case V_TUNERS:
        memset(&sg, 0, sizeof(sg));
        snprintf(sg.tuner, sizeof(sg.tuner), "%s", r->id);
        sg.best = NAN;
        signal_from = V_TUNERS;
        open_view(V_SIGNAL);
        break;
    case V_NETS:
        enter_network(r);
        memset(&pg, 0, sizeof(pg));
        mux_filter = F_ALL;
        mux_from = V_NETS;
        set_doc(&doc_muxes, NULL);
        open_view(V_MUXES);
        break;
    case V_MUXES:
        snprintf(mux_id, sizeof(mux_id), "%s", r->id);
        copy(mux_name, sizeof(mux_name), jstr(r->j, "name"));
        services_from = V_MUXES;
        set_doc(&doc_services, NULL);
        open_view(V_SERVICES);
        break;
    case V_SERVICES:
        if (act.play) act.play(r->id, r->name);
        break;
    case V_BLIND:
        enter_network(r);
        spectrum_open(net_id, net_name, net_ways, 0, 0);
        break;
    case V_LNB:
        enter_network(r);
        memset(&al, 0, sizeof(al));
        set_doc(&doc_align, NULL);
        open_view(V_ALIGN);
        break;
    case V_CARRIERS: {
        const cJSON *c = r->j;
        snprintf(al.mux[al.band], sizeof(al.mux[al.band]), "%s", c ? r->id : "");
        if (c) al.khz[al.band] = (unsigned) (jnum(c, "ref") ? jnum(c, "ref") : jnum(c, "freq"));
        al.touched = 1;
        snprintf(want_id, sizeof(want_id), "%s", al.band ? "mux1" : "mux0");
        open_view(V_ALIGN);
        break;
    }
    default: break;
    }
}

static void section_open(int k) {
    static const view_id first[] = {V_TUNERS, V_NETS, V_BLIND, V_LNB, V_DISH};
    sec = k;
    want_id[0] = 0;
    open_view(first[secs[k]]);
}

/* 0 = there is nothing before this view */
static int back(void) {
    switch (cur) {
    case V_SIGNAL:
        snprintf(want_id, sizeof(want_id), "%s", sg.mux[0] ? sg.mux : sg.tuner);
        open_view(signal_from);
        return 1;
    case V_MUXES:
        snprintf(want_id, sizeof(want_id), "%s", net_id);
        open_view(mux_from);
        return 1;
    case V_SERVICES:
        if (services_from == V_MUXES) {
            snprintf(want_id, sizeof(want_id), "%s", mux_id);
            open_view(V_MUXES);
        } else {
            snprintf(want_id, sizeof(want_id), "%s", net_id);
            open_view(services_from);
        }
        return 1;
    case V_ALIGN:
        snprintf(want_id, sizeof(want_id), "%s", net_id);
        open_view(V_LNB);
        return 1;
    case V_CARRIERS:
        snprintf(want_id, sizeof(want_id), "%s", al.band ? "mux1" : "mux0");
        open_view(V_ALIGN);
        return 1;
    case V_SETUP: return setup_key(KEY_BACK, nrows ? rows[sel].id : "");
    default: return 0;
    }
}

static void move(int d) {
    int n = sel + d;
    if (d == 1 && sel == nrows - 1) n = 0; /* around, as in the other lists; a page stops at the end */
    else if (d == -1 && sel == 0) n = nrows - 1;
    sel = LV_CLAMP(0, n, LV_MAX(nrows - 1, 0));
    render();
}

int server_key(int key) {
    if (!vis) return 0;
    if (choice_visible()) return choice_key(key);
    if (q.pending) { /* the question comes in a moment; Back takes it back */
        if (key == KEY_BACK || key == KEY_EXIT) q.pending = 0;
        return 1;
    }
    if (spectrum_visible()) return spectrum_key(key);
    g_note[0] = 0;
    skin_str(v, "note", "");
    if (key == KEY_EXIT) {
        server_close();
        return 1;
    }
    if (in_secs) {
        switch (key) {
        case KEY_UP:
        case KEY_DOWN: {
            int k = sec + (key == KEY_DOWN ? 1 : -1);
            if (k >= 0 && k < nsecs) section_open(k);
            break;
        }
        case KEY_OK:
        case KEY_RIGHT:
            if (cur == V_DISH) {
                setup_places();
                break;
            }
            in_secs = 0;
            render();
            break;
        case KEY_BACK: server_close(); break;
        default: break;
        }
        return 1;
    }
    if (cur == V_ALIGN && align_key(key)) return 1;
    if (cur == V_SETUP && setup_key(key, nrows ? rows[sel].id : "")) return 1;
    if (cur == V_SIGNAL) {
        if (key == KEY_CH_UP || key == KEY_CH_DOWN || key == KEY_UP || key == KEY_DOWN)
            signal_step(key == KEY_CH_UP || key == KEY_DOWN ? 1 : -1);
        else if (key == KEY_RED) {
            sg.best = NAN;
            render();
        } else if (key == KEY_BACK || key == KEY_LEFT) back();
        return 1;
    }
    switch (key) {
    case KEY_UP: move(-1); break;
    case KEY_DOWN: move(1); break;
    case KEY_CH_UP: move(-page_rows); break;
    case KEY_CH_DOWN: move(page_rows); break;
    case KEY_OK:
    case KEY_RIGHT:
        if (key == KEY_RIGHT && cur == V_SERVICES) break; /* (right does not start a picture) */
        activate();
        break;
    case KEY_LEFT:
    case KEY_BACK:
        if (back()) break;
        in_secs = 1;
        render();
        break;
    case KEY_GREEN:
        if (cur == V_NETS || cur == V_MUXES) scan_menu();
        else if (cur == V_SERVICES && nrows && act.add_channel) {
            const char *l[] = {_("Make a channel"), _("Cancel")};
            ask_about(rows[sel].id, rows[sel].name);
            choice_open(rows[sel].name, l, 2, -1, 0, on_channel, NULL);
        }
        break;
    case KEY_YELLOW:
        if (cur == V_NETS && doc_nets) setup_new_network();
        if (cur != V_MUXES) break;
        mux_filter = (mux_filter + 1) % F_N;
        shown();
        break;
    case KEY_BLUE:
        if (!cap_blind) break;
        if (cur == V_NETS && nrows && is_sat(rows[sel].j)) {
            enter_network(&rows[sel]);
            spectrum_open(net_id, net_name, net_ways, 0, 0);
        } else if (cur == V_MUXES && net_ways[0]) {
            if (nrows) spectrum_at(rows[sel].j);
            else spectrum_open(net_id, net_name, net_ways, 0, 0); /* (nothing in it yet: where a blind scan is wanted) */
        }
        break;
    case KEY_RED:
        if (cur == V_MUXES) signal_ask();
        if (cur == V_NETS && nrows) {
            char id[40];
            snprintf(id, sizeof(id), "%s", rows[sel].id);
            setup_network(id);
        }
        if (cur != V_TUNERS) break;
        for (int i = 0; i < nrows; i++) tvhapi_call("status/inputclrstats", NULL, NULL, "uuid", jstr(rows[i].j, "uuid"), NULL);
        for (int i = 0; i < 24; i++)
            if (hist[i]) hist[i]->had_errors = hist[i]->rising = 0;
        ask_again(300);
        break;
    default: break;
    }
    return 1;
}

int server_pointer(int ev, int x, int y) {
    if (!vis) return 0;
    if (choice_visible()) return choice_pointer(ev, x, y);
    if (q.pending) return 1;
    if (spectrum_visible()) return spectrum_pointer(ev, x, y);
    if (cur == V_SETUP && setup_pointer(ev, x, y)) return 1;
    int s = skin_item_at(v, "sections", x, y);
    if (s >= 0 && s < nsecs) {
        if (ev == PTR_UP) {
            section_open(s);
            in_secs = cur == V_DISH;
            render();
        }
        return 1;
    }
    int i = skin_item_at(v, "rows", x, y);
    if (i < 0 || scroll + i >= nrows) return 1;
    if (sel != scroll + i || in_secs) {
        if (al.entering) align_enter_end(0);
        sel = scroll + i;
        in_secs = 0;
        render();
    }
    if (ev == PTR_UP) server_key(KEY_OK);
    return 1;
}

void server_wheel(int dir) {
    if (!vis) return;
    if (choice_visible()) choice_key(dir > 0 ? KEY_UP : KEY_DOWN);
    else if (q.pending) return;
    else if (spectrum_visible()) spectrum_wheel(dir);
    else server_key(dir > 0 ? KEY_UP : KEY_DOWN);
}

/* ---------------- opening ---------------- */

static void sections_make(void) {
    int was = nsecs ? secs[sec] : S_TUNERS;
    nsecs = 0;
    secs[nsecs++] = S_TUNERS;
    secs[nsecs++] = S_NETS;
    if (cap_blind) secs[nsecs++] = S_BLIND;
    if (cap_align) secs[nsecs++] = S_LNB;
    if (dish_configured()) secs[nsecs++] = S_DISH;
    sec = 0;
    for (int i = 0; i < nsecs; i++)
        if (secs[i] == was) sec = i;
}

/* what this server can do: the blind scan is among its capabilities; the alignment came later and is only told by the
 * call itself (without arguments it refuses, a server without it does not know it) */
static void on_info(void *user, const cJSON *j, const char *err) {
    (void) user;
    const cJSON *c;
    if (err || !vis) return;
    cap_blind = 0;
    cJSON_ArrayForEach(c, jget(j, "capabilities"))
        if (cJSON_IsString(c) && !strcmp(c->valuestring, "blindscan")) cap_blind = 1;
    mt_log("[server] tvheadend %s, blind scan %s", jstr(j, "sw_version"), cap_blind ? "yes" : "no");
    sections_make();
    render();
}

static void on_align_probe(void *user, const cJSON *j, const char *err) {
    (void) user;
    (void) j;
    if (!vis) return;
    cap_align = err && !strcmp(err, "refused");
    sections_make();
    render();
}

static void on_dish(void) {
    if (!vis) return;
    if (cur == V_DISH) show_dish();
    else if (cur == V_SETUP) setup_dish_changed();
    if (spectrum_visible()) spectrum_dish_changed();
}

/* something here may wait for the dish */
static int dish_awaited(void) {
    if (!vis) return 0;
    if (spectrum_visible()) return spectrum_waits();
    return (cur == V_SIGNAL && sg.mux[0] && muxhold_get() == MUXHOLD_WAITING) || (cur == V_MUXES && pg.on && pg.left) || align_running();
}

static void tick(lv_timer_t *t) {
    (void) t;
    dish_overlay(DISH_SCAN, !paused && dish_awaited());
    if (paused) return;
    if (q.go && (int32_t) (lv_tick_get() - q.go) >= 0) {
        int go = q.pending;
        q.go = q.pending = 0;
        if (go && vis) q.cb(q.user, q.index);
    }
    if (hold_due && (int32_t) (lv_tick_get() - hold_due) >= 0) {
        hold_due = 0;
        if (vis && cur == V_SIGNAL && sg.mux[0]) muxhold_start(sg.mux);
    }
    if (!vis || !due || spectrum_visible()) return;
    if ((int32_t) (lv_tick_get() - due) < 0) return;
    if (al.entering) return; /* the row is being typed in */
    refresh();
}

static void built(skin_view *x, void *user) {
    (void) user;
    dish_draw_in(x, skin_obj(x, "sky"));
    lv_obj_t *o;
    if ((o = skin_obj(x, "scope.cn"))) lv_obj_add_event_cb(o, draw_scope, LV_EVENT_DRAW_MAIN, (void *) 0);
    if ((o = skin_obj(x, "scope.lvl"))) lv_obj_add_event_cb(o, draw_scope, LV_EVENT_DRAW_MAIN, (void *) (intptr_t) 1);
    if (vis) render(); /* (another number of rows) */
}

void server_init(const server_actions *a) {
    act = *a;
    v = skin_view_new("server", lv_screen_active(), built, NULL);
    setup_init(v, act.keyboard);
    spectrum_init();
    dish_on_change(on_dish);
    lv_timer_create(tick, TICK_MS, NULL);
}

void server_open(void) {
    vis = 1;
    in_secs = 1;
    g_err[0] = g_note[0] = 0;
    scan_seen = 0;
    scan_asked = 0;
    sections_make();
    skin_show(v, 1);
    skin_front(v);
    section_open(sec);
    tvhapi_call("serverinfo", on_info, NULL, NULL);
    tvhapi_call("mpegts/network/lnb_align_status", on_align_probe, NULL, NULL);
    mt_log("[server] open");
}

void server_close(void) {
    if (!vis) return;
    spectrum_close();
    choice_close();
    muxhold_stop();
    vis = 0;
    gen++;
    due = hold_due = 0;
    al.entering = q.pending = 0;
    q.go = 0;
    dish_watch(DISH_PAGE, 0);
    dish_overlay(DISH_SCAN, 0);
    setup_closed();
    skin_show(v, 0);
    /* (the lists of a large network are not kept for nothing) */
    nrows = 0;
    set_doc(&doc_muxes, NULL);
    set_doc(&doc_services, NULL);
    set_doc(&doc_align, NULL);
    mt_log("[server] closed");
    if (act.live_hold) act.live_hold(0);
    if (act.closed) act.closed();
}

void server_pause(int on) {
    if (on == paused) return;
    paused = on;
    spectrum_pause(on);
    if (!vis) return;
    dish_watch(DISH_PAGE, !on && cur == V_DISH);
    setup_pause(on);
    if (on) {
        q.pending = 0; /* (nothing starts from behind) */
        q.go = 0;
        if (cur == V_SIGNAL && sg.mux[0]) back();
    } else if (!spectrum_visible()) {
        refresh();
    }
}

void server_front(int on) {
    if (!vis) return;
    skin_show(v, on);
    if (on) {
        skin_front(v);
        refresh(); /* (a transponder may have come) */
    }
}

int server_visible(void) { return vis; }
const char *server_color_hint(int key) {
    return !vis || q.pending ? "" : spectrum_visible() ? spectrum_color_hint(key) : server_hint_of(v, key);
}
int server_measuring(void) {
    return vis && (spectrum_live() || cur == V_SIGNAL || (cur == V_SETUP && setup_turning()) || (cur == V_DISH && dish_get()->turning) || align_running());
}

void server_show_services(const char *uuid, const char *name) {
    if (!vis) return;
    snprintf(mux_id, sizeof(mux_id), "%s", uuid);
    snprintf(mux_name, sizeof(mux_name), "%s", name);
    services_from = cur == V_SERVICES ? V_MUXES : cur;
    in_secs = 0;
    set_doc(&doc_services, NULL);
    open_view(V_SERVICES);
}
