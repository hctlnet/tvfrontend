/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The skin draws the page (layout "spectrum"). Values: title, state (what the
 * blind scan did), run (one runs) with run.text, run.sub and run.bar (0-1000),
 * note (until the next key), msg (in place of the graphs), foot, k.red, k.green, k.yellow, k.blue (key hints), graphs (the two
 * polarisations are shown), d1, d2, d3 (lines about the selected carrier),
 * and for the live view live (it is shown), lv.cn, lv.cn_u (the C/N and its
 * unit), lv.best, lv.level, lv.peak, lv.lock, lv.locked, lv.window. The boxes
 * with the ids "graph.H", "graph.V" and "graph.live" are drawn here.
 */
#include "spectrum.h"

#include "cJSON.h"
#include "dish.h"
#include "i18n.h"
#include "keys.h"
#include "log.h"
#include "server.h"
#include "skin.h"
#include "tvhapi.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TICK_MS 100
#define POINTS "8000"        /* of a polarisation asked for */
#define COLS 960             /* columns of a graph at most, two pixels each */
#define AGAIN_MS 4000        /* after a request that failed */
#define SWEEP_W 160
#define SWEEP_MS 2200
#define PING_MS 5000         /* the live view ends 15 s after the last request */
#define COMET_MS 200         /* between two looks for its sweeps */
#define ENDING_MS 300        /* the live view before has not ended yet: once more after this */
#define ENDING_TRIES 40
#define NEW_FROM_DB 3        /* "tune the new carriers": those from this level, as tvheadend's web interface */
#define LANE 26              /* pixels below a graph for the transponders */
#define AXIS 30              /* and for the frequencies */
#define SCALE 66             /* room on the left for the levels */

typedef struct {
    double khz, sr; /* sr: symbols per second */
    int snr;        /* 0.01 dB above the noise */
} carrier;

typedef struct {
    int n, nfloor, ncar;
    int *freq, *floor_freq;     /* kHz */
    short *level, *floor_level; /* 0.01 dB */
    int noise;
    carrier *car;
    long time;
    char element[64], path[8];
    /* of the window shown: the highest level above the noise of each column, and how many columns */
    float col[COLS];
    int ncol;
} pol_data;

typedef struct {
    char uuid[40], name[64];
    double khz, sr;
    int pol, sub, state, result, lock, enabled, nsvc, nchn;
} mux;

/* what the selection moves over: the carriers, and the transponders without one */
typedef struct {
    double khz;
    int car, mux; /* -1 = none */
} item;

static skin_view *v;
static int vis;
static char net_id[40], net_name[128], net_ways[24];
static unsigned gen;

static pol_data pd[2]; /* H (and L), V (and R) */
static mux *muxes;
static int nmux;
static item *items[2];
static int nitems[2], sel[2], pol; /* pol: the graph with the selection */
static double full0, full1, win0, win1; /* kHz */
static double want_khz;
static int want_pol;
static float top_db;

static char bs_state[16], bs_error[160], g_err[16];
static int bs_slice, bs_slices, bs_pol;
static lv_obj_t *glow[2]; /* the light that goes through the polarisation being swept */
static uint32_t due_state, due_mux;
static int loaded, paused;

/* the live view */
static struct {
    int shown, on;          /* on: it runs or is being started */
    unsigned run;
    int have_run, tries;
    int busy, again;        /* a request is on its way; what goes after it: 1 the window, 2 the second tuner */
    int with_lock;          /* the one on its way was about the second tuner as well */
    double center, span;    /* kHz */
    double span_max;        /* the widest window that the tuner can fill, 0 = no limit */
    int pol;
    char path[8];
    double car_khz, car_sr; /* the carrier in it, 0 = none */
    int lock;               /* the second tuner is wanted */
    char boxid[48];
    int comet_busy;
    uint32_t due_ping, due_comet, due_retry;
    int no_lock;                /* there was no second tuner for the C/N: asked for again */
    /* the last sweep, and the highest level of each column so far */
    int n;
    int *freq;
    int *level;
    float hold[COLS];
    int hold_ok;
    float lo, hi;           /* dB at the lower and the upper edge of the graph */
    int cnr, have_cnr, best_cnr, have_best;
    int over, have_over, best_over;
    char status[200];
} live;
/* the live view was opened for turning the dish */
static struct {
    int on, own;
    int wait; /* it begins once the transponders are there: they tell the frequency */
    int hand; /* the arrows turn the dish, not the window */
} turn;

static const int SPANS[] = {10, 20, 40, 60, 100, 200}; /* MHz */
#define N_SPANS 6

static void render(void);
static void live_stop(void);
static void turn_over(void);

static const cJSON *jget(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : cJSON_IsTrue(i) ? 1 : 0;
}
static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static void mhz_text(double khz, int decimals, char *out, size_t n) {
    snprintf(out, n, "%.*f", decimals, khz / 1000);
    char *p = strchr(out, '.');
    if (p) *p = i18n_decimal();
}

/* ---------------- data ---------------- */

static void pol_free(pol_data *p) {
    free(p->freq);
    free(p->level);
    free(p->floor_freq);
    free(p->floor_level);
    free(p->car);
    memset(p, 0, sizeof(*p));
}

static int numbers(const cJSON *l, int **out, short **out16) {
    int n = cJSON_GetArraySize(l), i = 0;
    const cJSON *e;
    if (out) *out = malloc(sizeof(int) * (size_t) (n + 1));
    if (out16) *out16 = malloc(sizeof(short) * (size_t) (n + 1));
    if ((out && !*out) || (out16 && !*out16)) return 0;
    cJSON_ArrayForEach(e, l) {
        if (out) (*out)[i++] = (int) e->valuedouble;
        else (*out16)[i++] = (short) LV_CLAMP(-32000, e->valuedouble, 32000);
    }
    return n;
}

static void pol_read(pol_data *p, const cJSON *j) {
    pol_free(p);
    int a = numbers(jget(j, "freq"), &p->freq, NULL), b = numbers(jget(j, "level"), NULL, &p->level);
    p->n = LV_MIN(a, b);
    a = numbers(jget(j, "floor_freq"), &p->floor_freq, NULL);
    b = numbers(jget(j, "floor"), NULL, &p->floor_level);
    p->nfloor = LV_MIN(a, b);
    p->noise = (int) jnum(j, "noise");
    p->time = (long) jnum(j, "time");
    snprintf(p->element, sizeof(p->element), "%s", jstr(j, "element"));
    snprintf(p->path, sizeof(p->path), "%s", jstr(j, "path"));
    const cJSON *l = jget(j, "carriers"), *e;
    int n = cJSON_GetArraySize(l);
    p->car = calloc((size_t) n + 1, sizeof(*p->car));
    if (!p->car) return;
    cJSON_ArrayForEach(e, l) {
        carrier *c = &p->car[p->ncar++];
        c->khz = jnum(e, "freq");
        c->sr = jnum(e, "sr");
        c->snr = (int) jnum(e, "snr");
    }
}

/* the noise at a frequency: along the band (a Unicable LNB levels each user band on its own, a cable dampens the upper
 * frequencies more), or the one level of an older result; *at: where the last call left off (rising frequencies) */
static float floor_at(const pol_data *p, double f, int *at) {
    if (p->nfloor < 1) return (float) p->noise;
    int i = *at;
    while (i < p->nfloor - 1 && p->floor_freq[i + 1] < f) i++;
    *at = i;
    if (i >= p->nfloor - 1 || f <= p->floor_freq[i]) return p->floor_level[i];
    double w = (f - p->floor_freq[i]) / LV_MAX(p->floor_freq[i + 1] - p->floor_freq[i], 1);
    return (float) (p->floor_level[i] + w * (p->floor_level[i + 1] - p->floor_level[i]));
}

/* the columns of the window */
static void columns(pol_data *p, int ncol) {
    p->ncol = LV_CLAMP(0, ncol, COLS);
    for (int c = 0; c < p->ncol; c++) p->col[c] = -1e6f;
    if (!p->n || win1 <= win0) return;
    int at = 0;
    double w = (win1 - win0) / p->ncol;
    for (int i = 0; i < p->n; i++) {
        double f = p->freq[i];
        if (f < win0 || f > win1) continue;
        int c = LV_MIN((int) ((f - win0) / w), p->ncol - 1);
        float l = (p->level[i] - floor_at(p, f, &at)) / 100.0f;
        if (l > p->col[c]) p->col[c] = l;
    }
    /* columns between two points: a line between their neighbours */
    int last = -1;
    for (int c = 0; c < p->ncol; c++) {
        if (p->col[c] < -1e5f) continue;
        for (int k = last + 1; k < c; k++)
            p->col[k] = last < 0 ? p->col[c] : p->col[last] + (p->col[c] - p->col[last]) * (float) (k - last) / (float) (c - last);
        last = c;
    }
    for (int k = last + 1; k < p->ncol; k++) p->col[k] = last < 0 ? 0 : p->col[last];
}

static double occupied(double sr) { return sr * 1.35 / 1000; } /* kHz, roll-off 0.35 */

/* the transponder a carrier is: the rule by which tvheadend picks the one of a tune - the same side of the LNB, the
 * middle within the band, 1 MHz at least but below 1 MBd the symbol rate in kHz */
static int mux_of(double khz, double sr, int p) {
    int best = -1;
    double bd = 0;
    for (int i = 0; i < nmux; i++) {
        const mux *m = &muxes[i];
        if (m->pol != p || m->sub) continue;
        double s = sr > 0 && (m->sr <= 0 || sr < m->sr) ? sr : m->sr;
        double least = s > 0 && s < 1e6 ? s / 1000 : 1000, d = fabs(m->khz - khz);
        if (d <= LV_MAX(least, occupied(s) / 2) && (best < 0 || d < bd)) {
            best = i;
            bd = d;
        }
    }
    return best;
}

static int by_khz(const void *a, const void *b) {
    double x = ((const item *) a)->khz, y = ((const item *) b)->khz;
    return x < y ? -1 : x > y;
}

static void items_make(void) {
    for (int p = 0; p < 2; p++) {
        double keep = nitems[p] ? items[p][sel[p]].khz : 0;
        if (want_khz > 0 && want_pol == p) keep = want_khz;
        free(items[p]);
        items[p] = calloc((size_t) (pd[p].ncar + nmux + 1), sizeof(item));
        nitems[p] = 0;
        if (!items[p]) continue;
        char *used = calloc((size_t) nmux + 1, 1);
        for (int i = 0; i < pd[p].ncar; i++) {
            item *t = &items[p][nitems[p]++];
            t->khz = pd[p].car[i].khz;
            t->car = i;
            t->mux = mux_of(t->khz, pd[p].car[i].sr, p);
            if (t->mux >= 0 && used) used[t->mux] = 1;
        }
        for (int i = 0; i < nmux; i++) {
            if (muxes[i].pol != p || muxes[i].sub || (used && used[i])) continue;
            item *t = &items[p][nitems[p]++];
            t->khz = muxes[i].khz;
            t->car = -1;
            t->mux = i;
        }
        free(used);
        qsort(items[p], (size_t) nitems[p], sizeof(item), by_khz);
        sel[p] = 0;
        for (int i = 1; i < nitems[p] && keep > 0; i++)
            if (fabs(items[p][i].khz - keep) < fabs(items[p][sel[p]].khz - keep)) sel[p] = i;
    }
    if (want_khz > 0 && nitems[want_pol]) {
        pol = want_pol;
        if (loaded) want_khz = 0;
    }
    if (!nitems[pol] && nitems[!pol]) pol = !pol;
}

/* the range of the data, or the Ku band when there are none */
static void range_make(void) {
    double a = 0, b = 0;
    for (int p = 0; p < 2; p++) {
        if (pd[p].n) {
            if (!a || pd[p].freq[0] < a) a = pd[p].freq[0];
            if (pd[p].freq[pd[p].n - 1] > b) b = pd[p].freq[pd[p].n - 1];
        }
    }
    for (int i = 0; i < nmux; i++) {
        double h = occupied(muxes[i].sr) / 2 + 2000;
        if (muxes[i].sub || muxes[i].khz <= 0) continue;
        if (!a || muxes[i].khz - h < a) a = muxes[i].khz - h;
        if (muxes[i].khz + h > b) b = muxes[i].khz + h;
    }
    if (b <= a) {
        a = 10700000;
        b = 12750000;
    }
    int was_full = win1 <= win0 || (win0 <= full0 && win1 >= full1);
    full0 = a;
    full1 = b;
    if (was_full || win0 < a || win1 > b) {
        if (was_full) {
            win0 = a;
            win1 = b;
        } else {
            win0 = LV_MAX(win0, a);
            win1 = LV_MIN(win1, b);
        }
    }
    top_db = 10;
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < pd[p].ncar; i++) top_db = LV_MAX(top_db, (float) pd[p].car[i].snr / 100 + 3);
}

/* the window so that the selection is in it */
static void window_follow(void) {
    if (!nitems[pol]) return;
    double f = items[pol][sel[pol]].khz, w = win1 - win0;
    if (f < win0 + w * 0.05) win0 = f - w * 0.3;
    else if (f > win1 - w * 0.05) win0 = f - w * 0.7;
    win0 = LV_CLAMP(full0, win0, LV_MAX(full0, full1 - w));
    win1 = LV_MIN(win0 + w, full1);
}

static void zoom(int in) {
    double w = win1 - win0, f = nitems[pol] ? items[pol][sel[pol]].khz : (win0 + win1) / 2;
    double nw = LV_CLAMP(20000, in ? w / 2 : w * 2, full1 - full0);
    win0 = f - nw * ((f - win0) / w);
    win0 = LV_CLAMP(full0, win0, full1 - nw);
    win1 = win0 + nw;
}

static int zoomed(void) { return win0 > full0 + 1 || win1 < full1 - 1; }

/* ---------------- drawing ---------------- */

static void rect(lv_layer_t *l, float x0, float y0, float x1, float y1, lv_color_t c, lv_opa_t opa, int radius) {
    lv_draw_rect_dsc_t d;
    lv_area_t a = {(int32_t) x0, (int32_t) y0, (int32_t) LV_MAX(x1, x0), (int32_t) LV_MAX(y1, y0)};
    lv_draw_rect_dsc_init(&d);
    d.bg_color = c;
    d.bg_opa = opa;
    d.radius = radius;
    lv_draw_rect(l, &d, &a);
}

static void label(lv_layer_t *l, lv_obj_t *o, float x, float y, float w, lv_text_align_t al, const char *s, lv_color_t c, lv_opa_t opa) {
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = lv_obj_get_style_text_font(o, 0);
    d.text = s;
    d.text_local = 1;
    d.color = c;
    d.opa = opa;
    d.align = al;
    lv_area_t a = {(int32_t) x, (int32_t) y, (int32_t) (x + w), (int32_t) y + lv_font_get_line_height(d.font)};
    lv_draw_label(l, &d, &a);
}

static void curve(lv_layer_t *l, const lv_point_precise_t *p, int n, lv_color_t c, int w, lv_opa_t opa) {
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.points = (lv_point_precise_t *) p;
    d.point_cnt = n;
    d.color = c;
    d.width = w;
    d.opa = opa;
    if (n > 1) lv_draw_line(l, &d);
}

/* a step of 1, 2 or 5 times a power of ten for about n of them */
static double step_of(double range, int n) {
    double s = pow(10, floor(log10(range / n))), r = range / n / s;
    return s * (r < 1.5 ? 1 : r < 3.5 ? 2 : r < 7.5 ? 5 : 10);
}

/* the frequencies below a graph */
static void axis(lv_layer_t *l, lv_obj_t *o, float x0, float w, float y0, float y1, double f0, double f1, lv_color_t c) {
    double st = step_of((f1 - f0) / 1000, (int) (w / 170));
    int dec = st < 0.1 ? 2 : st < 1 ? 1 : 0;
    for (double m = ceil(f0 / 1000 / st) * st; m * 1000 <= f1; m += st) {
        float x = x0 + (float) ((m * 1000 - f0) / (f1 - f0)) * w;
        char b[24];
        rect(l, x, y0, x, y1, c, 26, 0);
        mhz_text(m * 1000, dec, b, sizeof(b));
        /* (a figure is about 11 px wide: at the edge, half of the text would be cut off) */
        if (x + (float) strlen(b) * 6 <= x0 + w) label(l, o, x - 80, y1 + 3, 160, LV_TEXT_ALIGN_CENTER, b, c, 230);
    }
}

typedef enum { M_OK, M_LOCK, M_FAIL, M_OFF, M_NONE, M_BUSY } mux_look;

static mux_look look_of(const mux *m) {
    if (m->enabled <= 0 || m->result == 4) return M_OFF;
    if (m->state == 1 || m->state == 3) return M_BUSY;
    if (m->result == 1 || m->result == 3) return M_OK;
    if (m->result == 2) return m->lock == 2 ? M_LOCK : M_FAIL;
    return M_NONE;
}

static lv_color_t look_color(mux_look k) {
    switch (k) {
    case M_OK: return skin_color(v, "good");
    case M_LOCK: return skin_color(v, "weak");
    case M_FAIL: return skin_color(v, "bad");
    case M_BUSY: return skin_color(v, "accent");
    default: return skin_color(v, "dim");
    }
}

static void draw_pol(lv_event_t *e) {
    int p = (int) (intptr_t) lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target_obj(e);
    lv_layer_t *l = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_content_coords(o, &a);
    float x0 = (float) a.x1, y0 = (float) a.y1, w = (float) lv_area_get_width(&a), h = (float) lv_area_get_height(&a);
    x0 += SCALE; /* the levels are beside the graph */
    w -= SCALE;
    float gh = h - LANE - AXIS, yb = y0 + gh; /* the graph, its lower edge */
    lv_color_t ctext = skin_color(v, "text"), cdim = skin_color(v, "dim"), cacc = skin_color(v, "accent");
    if (win1 <= win0 || w < 100 || gh < 40) return;
#define X(f) (x0 + (float) (((f) - win0) / (win1 - win0)) * w)
#define Y(db) (yb - LV_CLAMP(0.0f, (db) + 1, top_db + 1) / (top_db + 1) * gh)

    axis(l, o, x0, w, y0, yb + LANE, win0, win1, cdim);
    for (int db = 0; db < (int) top_db && pd[p].n; db += 5) {
        char b[16];
        rect(l, x0, Y(db), x0 + w, Y(db), cdim, db ? 30 : 80, 0);
        snprintf(b, sizeof(b), "%d dB", db);
        label(l, o, x0 - SCALE - 10, Y(db) - 12, SCALE, LV_TEXT_ALIGN_RIGHT, b, cdim, 255);
    }

    /* the selected carrier behind the curve */
    if (p == pol && nitems[p]) {
        const item *t = &items[p][sel[p]];
        double sr = t->car >= 0 ? pd[p].car[t->car].sr : t->mux >= 0 ? muxes[t->mux].sr : 0;
        float half = LV_MAX((float) (occupied(sr) / 2 / (win1 - win0)) * w, 3), x = X(t->khz);
        if (x > x0 && x < x0 + w) {
            rect(l, LV_MAX(x - half, x0), y0, LV_MIN(x + half, x0 + w), yb + LANE - 2, cacc, 70, 4);
            rect(l, x, y0, x + 1, yb, cacc, 220, 0);
        }
    }

    pol_data *d = &pd[p];
    if (d->ncol != (int) (w / 2)) columns(d, (int) (w / 2));
    if (d->n) {
        static lv_point_precise_t q[COLS];
        for (int c = 0; c < d->ncol; c++) {
            float x = x0 + (float) c * 2, y = Y(d->col[c]);
            q[c].x = (lv_value_precise_t) x;
            q[c].y = (lv_value_precise_t) y;
        }
        /* the area below: neighbours of about the same height in one piece */
        for (int c = 0; c < d->ncol;) {
            int k = c + 1;
            float y = (float) q[c].y;
            while (k < d->ncol && k - c < 16 && fabsf((float) q[k].y - y) <= 2) k++;
            rect(l, x0 + (float) c * 2, y, x0 + (float) k * 2 - 1, yb, cacc, 46, 0);
            c = k;
        }
        curve(l, q, d->ncol, ctext, 2, 230);
    }

    /* the transponders of the network, and the carriers that are none of them */
    for (int i = 0; i < nmux; i++) {
        const mux *m = &muxes[i];
        if (m->pol != p || m->sub) continue;
        float half = LV_MAX((float) (occupied(m->sr) / 2 / (win1 - win0)) * w, 2), x = X(m->khz);
        if (x + half < x0 || x - half > x0 + w) continue;
        /* told apart by the height too, not by the colour alone: received full, a lock without data half, failed or
         * not received a line */
        mux_look k = look_of(m);
        float th = k == M_OK || k == M_BUSY ? 14 : k == M_LOCK ? 8 : 4;
        rect(l, LV_MAX(x - half, x0), yb + LANE / 2 - th / 2, LV_MIN(x + half, x0 + w), yb + LANE / 2 + th / 2, look_color(k),
             k == M_NONE || k == M_OFF ? 120 : 230, 2);
    }
    for (int i = 0; i < nitems[p]; i++) {
        if (items[p][i].mux >= 0) continue;
        float x = X(items[p][i].khz);
        if (x < x0 || x > x0 + w) continue;
        rect(l, x - 3, yb + LANE / 2 - 3, x + 3, yb + LANE / 2 + 3, ctext, 255, LV_RADIUS_CIRCLE);
    }
    char nm[4] = {p ? 'V' : 'H', 0};
    label(l, o, x0 + w - 60, y0 + 4, 50, LV_TEXT_ALIGN_RIGHT, nm, p == pol ? cacc : cdim, 255);
}

static void draw_live(lv_event_t *e) {
    lv_obj_t *o = lv_event_get_target_obj(e);
    lv_layer_t *l = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_content_coords(o, &a);
    float x0 = (float) a.x1, y0 = (float) a.y1, w = (float) lv_area_get_width(&a), h = (float) lv_area_get_height(&a) - AXIS;
    float yb = y0 + h;
    lv_color_t ctext = skin_color(v, "text"), cdim = skin_color(v, "dim"), cacc = skin_color(v, "accent"),
               cweak = skin_color(v, "weak");
    double f0 = live.center - live.span / 2, f1 = live.center + live.span / 2;
    if (live.span <= 0) return;
    x0 += SCALE;
    w -= SCALE;
    axis(l, o, x0, w, y0, yb, f0, f1, cdim);
    if (live.car_khz > 0) {
        float half = (float) (occupied(live.car_sr) / 2 / live.span) * w,
              x = x0 + (float) ((live.car_khz - f0) / live.span) * w;
        if (x > x0 && x < x0 + w)
            rect(l, LV_MAX(x - half, x0), y0, LV_MIN(x + half, x0 + w), yb, cacc, 40, 4);
    }
    if (live.n < 2 || live.hi <= live.lo) return;
#define LY(db) (yb - (LV_CLAMP(live.lo, (db), live.hi) - live.lo) / (live.hi - live.lo) * h)
    for (float db = ceilf(live.lo / 5) * 5; db < live.hi; db += 5) {
        char b[16];
        snprintf(b, sizeof(b), "%s%d", db < 0 ? "\xE2\x88\x92" : "", abs((int) db));
        rect(l, x0, LY(db), x0 + w, LY(db), cdim, 36, 0);
        label(l, o, x0 - SCALE - 10, LY(db) - 12, SCALE, LV_TEXT_ALIGN_RIGHT, b, cdim, 255);
    }
    static lv_point_precise_t q[COLS + 48];
    int n = 0;
    if (live.hold_ok) {
        for (int c = 0; c < COLS; c += 2) {
            if (live.hold[c] < -1e5f) continue;
            q[n].x = (lv_value_precise_t) (x0 + (float) c / COLS * w);
            q[n++].y = (lv_value_precise_t) LY(live.hold[c]);
        }
        curve(l, q, n, cweak, 2, 150);
    }
    n = 0;
    float lastx = -100, ymin = yb;
    for (int i = 0; i < live.n && n < COLS + 40; i++) {
        float x = x0 + (float) ((live.freq[i] - f0) / live.span) * w, y = LY((float) live.level[i] / 100);
        if (x < x0 || x > x0 + w) continue;
        if (x - lastx < 1.5f && n) { /* the highest of what is at one place */
            ymin = LV_MIN(ymin, y);
            q[n - 1].y = (lv_value_precise_t) ymin;
            continue;
        }
        q[n].x = (lv_value_precise_t) x;
        q[n++].y = (lv_value_precise_t) y;
        ymin = y;
        lastx = x;
    }
    for (int i = 0; i + 1 < n;) {
        int k = i + 1;
        while (k + 1 < n && k - i < 16 && abs((int) q[k].y - (int) q[i].y) <= 2) k++;
        rect(l, (float) q[i].x, (float) q[i].y, (float) q[k].x - 1, yb, cacc, 60, 0);
        i = k;
    }
    curve(l, q, n, ctext, 3, 255);
}

/* ---------------- on the screen ---------------- */

static void when_text(long t, char *out, size_t n) {
    struct tm a;
    time_t tt = (time_t) t;
    localtime_r(&tt, &a);
    snprintf(out, n, "%02d.%02d. %02d:%02d", a.tm_mday, a.tm_mon + 1, a.tm_hour, a.tm_min);
}

static const char *look_text(const mux *m) {
    switch (look_of(m)) {
    case M_OK: return m->result == 3 ? _("in part") : "OK";
    case M_LOCK: return _("lock, no data");
    case M_FAIL: return _("failed");
    case M_OFF: return m->enabled < 0 || m->result == 4 ? _("ignored") : _("disabled");
    case M_BUSY: return m->state == 3 ? _("being scanned") : _("waiting");
    default: return _("not scanned");
    }
}

static void carrier_line(const item *t, int p, char *out, size_t n) {
    char f[24], b[24];
    double sr = t->car >= 0 ? pd[p].car[t->car].sr : muxes[t->mux].sr;
    mhz_text(t->khz, 3, f, sizeof(f));
    snprintf(out, n, "%s MHz %s", f, p ? "V" : "H");
    if (sr > 0) snprintf(out + strlen(out), n - strlen(out), "  \xC2\xB7  %d kBd", (int) (sr / 1000 + 0.5));
    if (t->car >= 0) {
        server_db_text(pd[p].car[t->car].snr, b, sizeof(b));
        snprintf(out + strlen(out), n - strlen(out), "  \xC2\xB7  ");
        snprintf(out + strlen(out), n - strlen(out), _("%s above the noise"), b);
    }
}

static int bs_running(void) { return !strcmp(bs_state, "running"); }

static void foot(const char *a, const char *b, const char *c, const char *d) {
    char t[256];
    snprintf(t, sizeof(t), "%s  \xC2\xB7  %s  \xC2\xB7  %s%s%s", a, b, c, d ? "  \xC2\xB7  " : "", d ? d : "");
    server_foot(v, t);
}
const char *spectrum_color_hint(int key) { return server_hint_of(v, key); }

static void turn_texts(void) {
    if (!turn.on || !live.shown) return;
    const dish_state *d = dish_get();
    char lon[24];
    dish_lon_text(d->lon, lon, sizeof(lon));
    if (d->known)
        skin_fmt(v, "title", "%s  \xC2\xB7  %s  \xC2\xB7  %d / %d%s", _("Live view"), lon, d->x, d->y, d->turning ? "  \xE2\x80\xA6" : "");
    skin_fmt(v, COLOR_HINT("blue"), dish_step_size() == 1 ? _("Step: %d count") : _("Step: %d counts"), dish_step_size());
    if (turn.hand) foot(_("Left east, right west, up north, down south"), _("OK arrows for the frequency"), _("Back ends it"), NULL);
    else foot(_("Left/right frequency"), _("Up/down width"), _("OK arrows turn the dish"), _("Back ends it"));
}

static void render_live(void) {
    char b[64], c[32];
    skin_int(v, "live", live.shown);
    if (!live.shown) return;
    mhz_text(live.center, 1, c, sizeof(c));
    snprintf(b, sizeof(b), "%s MHz %s  \xC2\xB7  %d MHz", c, live.pol ? "V" : "H", (int) (live.span / 1000));
    skin_str(v, "lv.window", b);
    if (live.have_cnr) {
        snprintf(b, sizeof(b), "%.1f", live.cnr / 100.0);
        char *p = strchr(b, '.');
        if (p) *p = i18n_decimal();
        skin_str(v, "lv.cn", b);
        skin_str(v, "lv.cn_u", "dB C/N");
    } else if (live.have_over) {
        snprintf(b, sizeof(b), "%.1f", live.over / 100.0);
        char *p = strchr(b, '.');
        if (p) *p = i18n_decimal();
        skin_str(v, "lv.cn", b);
        skin_str(v, "lv.cn_u", _("dB above the minimum"));
    } else {
        skin_str(v, "lv.cn", "\xE2\x80\x93");
        skin_str(v, "lv.cn_u", "");
    }
    b[0] = 0;
    if (live.have_best) {
        server_db_text(live.best_cnr, c, sizeof(c));
        snprintf(b, sizeof(b), _("best %s"), c);
    } else if (live.have_over) {
        server_db_text(live.best_over, c, sizeof(c));
        snprintf(b, sizeof(b), _("best %s"), c);
    }
    skin_str(v, "lv.best", b);
    b[0] = 0;
    if (live.have_over && live.have_cnr) {
        server_db_text(live.over, c, sizeof(c));
        snprintf(b, sizeof(b), _("%s above the minimum"), c);
    }
    skin_str(v, "lv.level", b);
    skin_int(v, "lv.locked", live.have_cnr);
    skin_str(v, "lv.lock", live.status);
}

static void sweep_x(void *o, int32_t x) { lv_obj_set_x(o, x); }

static void sweep_gone(lv_event_t *e) {
    for (int p = 0; p < 2; p++)
        if (glow[p] == lv_event_get_target_obj(e)) glow[p] = NULL;
}

/* only this strip is drawn again for it, not the graph */
static void sweep_show(void) {
    for (int p = 0; p < 2; p++) {
        lv_obj_t *o = glow[p];
        if (!o) continue;
        int on = !paused && !live.shown && bs_running() && bs_pol == (p ? 'V' : 'H');
        if (on == !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_anim_delete(o, sweep_x);
        if (!on) {
            lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_t *g = lv_obj_get_parent(o);
        lv_obj_update_layout(g);
        lv_color_t c = skin_color(v, "accent");
        lv_obj_set_size(o, SWEEP_W, lv_obj_get_content_height(g) - LANE - AXIS);
        lv_obj_set_style_bg_color(o, c, 0);
        lv_obj_set_style_bg_grad_color(o, c, 0);
        lv_obj_set_style_border_color(o, c, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, o);
        lv_anim_set_exec_cb(&a, sweep_x);
        lv_anim_set_values(&a, SCALE, lv_obj_get_content_width(g) - SWEEP_W);
        lv_anim_set_duration(&a, SWEEP_MS);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    }
}

static void graphs_dirty(void) {
    static const char *const id[] = {"graph.H", "graph.V", "graph.live"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *o = skin_obj(v, id[i]);
        if (o) lv_obj_invalidate(o);
    }
}

static void render(void) {
    if (!vis) return;
    char d1[200] = "", d2[300] = "", d3[300] = "", t[200], w[32];
    char run[160] = "";
    const char *msg = "";
    skin_fmt(v, "title", "%s  \xC2\xB7  %s", live.shown ? _("Live view") : _("Spectrum"), net_name);
    render_live();
    if (g_err[0]) msg = !strcmp(g_err, "noaccess") ? _("tvheadend refuses this: the user of TVF needs the admin right there")
                                                   : _("tvheadend does not answer");
    else if (!loaded) msg = _("Loading\xE2\x80\xA6");
    skin_str(v, "msg", live.shown ? "" : msg);
    skin_int(v, "graphs", !live.shown && !msg[0]);

    if (bs_running()) {
        /* (tvheadend counts the part that it sweeps from 1) */
        if (bs_pol) snprintf(run, sizeof(run), _("Blind scan runs: %c, part %d of %d"), bs_pol, bs_slice, bs_slices);
        else snprintf(run, sizeof(run), "%s", _("The blind scan begins"));
    } else if (!strcmp(bs_state, "failed")) {
        snprintf(t, sizeof(t), _("The blind scan failed: %s"), bs_error);
    } else if (!strcmp(bs_state, "cancelled")) {
        snprintf(t, sizeof(t), "%s", _("The blind scan was stopped"));
    } else {
        int known = pd[0].n || pd[1].n, neu = 0;
        for (int p = 0; p < 2; p++)
            for (int i = 0; i < nitems[p]; i++) neu += items[p][i].mux < 0;
        if (known) snprintf(t, sizeof(t), _("%d carriers, %d of them not in the network"), pd[0].ncar + pd[1].ncar, neu);
        else snprintf(t, sizeof(t), "%s", !loaded ? "" : TVF_FULL_REMOTE ? _("No blind scan yet: red starts one") : _("No blind scan yet"));
    }
    skin_str(v, "state", live.shown ? "" : t);
    skin_int(v, "run", run[0] && !live.shown);
    skin_str(v, "run.text", run);
    skin_str(v, "run.sub", ""); /* (the tuner in the answer is that of the result before) */
    skin_int(v, "run.bar", bs_pol && bs_slices > 0 ? LV_CLAMP(0, (bs_slice - 1) * 1000 / bs_slices, 1000) : 0);
    sweep_show();

    if (nitems[pol] && !live.shown) {
        const item *it = &items[pol][sel[pol]];
        carrier_line(it, pol, d1, sizeof(d1));
        if (it->mux >= 0) {
            const mux *m = &muxes[it->mux];
            snprintf(t, sizeof(t), _("Services: %d, channels: %d"), m->nsvc, m->nchn);
            snprintf(d2, sizeof(d2), "%s: %s  \xC2\xB7  %s", m->name, look_text(m), t);
        } else {
            snprintf(d2, sizeof(d2), "%s", _("Not in the network yet: OK tunes it"));
        }
    }
    if (pd[pol].time && !live.shown) {
        when_text(pd[pol].time, w, sizeof(w));
        snprintf(d3, sizeof(d3), pd[pol].element[0] ? _("Blind scan %s through %s") : _("Blind scan %s"), w, pd[pol].element);
    }
    skin_str(v, "d1", d1);
    skin_str(v, "d2", d2);
    skin_str(v, "d3", d3);

    if (live.shown) {
        skin_str(v, COLOR_HINT("red"), _("Forget the best"));
        skin_str(v, COLOR_HINT("green"), turn.on && live.car_khz <= 0 ? "" : live.lock ? _("C/N off") : _("C/N by a second tuner"));
        skin_str(v, COLOR_HINT("yellow"), _("Polarisation"));
        if (!turn.on) skin_str(v, COLOR_HINT("blue"), "");
        foot(_("Left/right frequency"), _("Up/down width"), _("CH+/- carrier"), _("Back ends it"));
        turn_texts();
    } else {
        skin_str(v, COLOR_HINT("red"), bs_running() ? _("Stop") : _("Blind scan"));
        skin_str(v, COLOR_HINT("green"), nitems[pol] ? _("Next new carrier") : "");
        skin_str(v, COLOR_HINT("yellow"), _("Live view"));
        skin_str(v, COLOR_HINT("blue"), zoomed() ? _("Whole band") : "");
        foot(_("Left/right carrier"), _("Up/down polarisation"), _("CH+/- zoom"), _("OK options"));
    }
    graphs_dirty();
}

static void note(const char *s) {
    skin_str(v, "note", s);
}

/* ---------------- asking tvheadend ---------------- */

static void window_changed(void) {
    pd[0].ncol = pd[1].ncol = 0;
}

static void on_result(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    if (err) {
        snprintf(g_err, sizeof(g_err), "%s", err);
        loaded = 0;
        due_state = lv_tick_get() + AGAIN_MS;
        render();
        return;
    }
    g_err[0] = 0;
    loaded = 1;
    snprintf(bs_state, sizeof(bs_state), "%s", jstr(j, "state"));
    snprintf(bs_error, sizeof(bs_error), "%s", jstr(j, "error"));
    bs_slice = (int) jnum(j, "slice");
    bs_slices = (int) jnum(j, "slices");
    bs_pol = jstr(j, "pol")[0];
    const cJSON *p = jget(j, "pols");
    static const char *const P[] = {"H", "V"};
    for (int i = 0; i < 2; i++) {
        const cJSON *x = jget(p, P[i]);
        if (x) pol_read(&pd[i], x);
        else pol_free(&pd[i]);
    }
    items_make();
    range_make();
    window_follow();
    window_changed();
    if (bs_running()) due_state = lv_tick_get() + 1000;
    render();
}

static void load_result(void) {
    due_state = 0;
    tvhapi_call("mpegts/network/blindscan_result", on_result, (void *) (uintptr_t) gen, "uuid", net_id, "points", POINTS, NULL);
}

/* only how far it is; the spectra when one of them is new */
static void on_progress(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    if (err) {
        due_state = lv_tick_get() + 3000;
        return;
    }
    int fresh = strcmp(bs_state, jstr(j, "state")) != 0, runs = !strcmp(jstr(j, "state"), "running");
    static const char *const P[] = {"H", "V"};
    for (int i = 0; i < 2; i++) {
        const cJSON *x = jget(jget(j, "pols"), P[i]);
        /* (while a scan runs, tvheadend tells its progress without the spectra it has) */
        if (x || !runs) fresh |= (long) jnum(x, "time") != pd[i].time;
    }
    snprintf(bs_state, sizeof(bs_state), "%s", jstr(j, "state"));
    snprintf(bs_error, sizeof(bs_error), "%s", jstr(j, "error"));
    bs_slice = (int) jnum(j, "slice");
    bs_slices = (int) jnum(j, "slices");
    bs_pol = jstr(j, "pol")[0];
    if (bs_running()) due_state = lv_tick_get() + 1000;
    if (fresh) {
        load_result();
        due_mux = lv_tick_get();
    }
    render();
}

static void turn_start(void);

static void on_muxes(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    if (err) {
        due_mux = lv_tick_get() + AGAIN_MS;
        return;
    }
    const cJSON *l = jget(j, "entries"), *e;
    int busy = 0;
    free(muxes);
    nmux = 0;
    muxes = calloc((size_t) cJSON_GetArraySize(l) + 1, sizeof(*muxes));
    if (!muxes) return;
    cJSON_ArrayForEach(e, l) {
        char p = jstr(e, "polarisation")[0];
        if (p != 'H' && p != 'V' && p != 'L' && p != 'R') continue;
        mux *m = &muxes[nmux++];
        snprintf(m->uuid, sizeof(m->uuid), "%s", jstr(e, "uuid"));
        ui_oneline(m->name, sizeof(m->name), jstr(e, "name"), sizeof(m->name) - 1);
        m->khz = jnum(e, "frequency");
        m->sr = jnum(e, "symbolrate");
        m->pol = p == 'V' || p == 'R'; /* circular: L is received as H, R as V */
        m->sub = jstr(e, "parent")[0] != 0;
        m->state = (int) jnum(e, "scan_state");
        m->result = (int) jnum(e, "scan_result");
        m->lock = (int) jnum(e, "scan_lock");
        m->enabled = (int) jnum(e, "enabled");
        m->nsvc = (int) jnum(e, "num_svc");
        m->nchn = (int) jnum(e, "num_chn");
        busy |= m->state == 1 || m->state == 3;
    }
    due_mux = busy && !(turn.on && !turn.own) ? lv_tick_get() + 2000 : 0;
    if (turn.wait) {
        turn_start();
        return;
    }
    items_make();
    range_make();
    window_follow();
    window_changed();
    render();
}

static void load_muxes(void) {
    char f[160];
    due_mux = 0;
    snprintf(f, sizeof(f), "[{\"field\":\"network_uuid\",\"type\":\"string\",\"value\":\"%s\"}]", net_id);
    tvhapi_call("mpegts/mux/grid", on_muxes, (void *) (uintptr_t) gen, "limit", "99999", "filter", f, "list",
                "uuid,parent,name,frequency,polarisation,symbolrate,enabled,scan_state,scan_result,scan_lock,num_svc,num_chn", NULL);
}

/* ---- blind scan ---- */

static struct {
    int kind[6];
    /* as it was when the question was asked: the view behind it may change */
    int pol;
    double khz0, khz1;
} bq;
enum { B_BOTH, B_BOTH_FIXED, B_ONE, B_RANGE, B_TUNE };

/* what a call that starts something answered: 1 = it goes */
static int started(const cJSON *j, const char *err) {
    char t[256];
    if (!err && jnum(j, "started")) return 1;
    if (!err) snprintf(t, sizeof(t), _("tvheadend did not start it: %s"), jstr(j, "error"));
    else snprintf(t, sizeof(t), "%s", !strcmp(err, "noaccess") ? _("tvheadend refuses this: the user of TVF needs the admin right there")
                                                               : _("tvheadend does not answer"));
    note(t);
    return 0;
}

static void on_bs_started(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    if (started(j, err)) {
        snprintf(bs_state, sizeof(bs_state), "running");
        bs_slice = 0;
        bs_slices = 0;
        bs_pol = 0;
    }
    due_state = lv_tick_get() + 300;
    render();
}

static void bs_go(void *user, int i) {
    (void) user;
    int k = bq.kind[i];
    char a[16] = "", b[16] = "", s[16];
    if (!vis) return;
    if (k == B_RANGE) {
        snprintf(a, sizeof(a), "%u", (unsigned) bq.khz0);
        snprintf(b, sizeof(b), "%u", (unsigned) bq.khz1);
    }
    snprintf(s, sizeof(s), "%d", NEW_FROM_DB * 100);
    mt_log("[spectrum] blind scan of %s, kind %d", net_name, k);
    tvhapi_call("mpegts/network/blindscan", on_bs_started, (void *) (uintptr_t) gen, "uuid", net_id, "pols",
                k == B_ONE ? bq.pol ? "V" : "H" : "HV", "start", a[0] ? a : NULL, "end", b[0] ? b : NULL, "lock_snr",
                k == B_TUNE ? s : NULL, "path", k == B_BOTH_FIXED ? "fixed" : NULL, NULL);
}

static void on_stop(void *user, const cJSON *j, const char *err) {
    (void) j;
    (void) err;
    if ((unsigned) (uintptr_t) user == gen && vis) due_state = lv_tick_get();
}

static void bs_ask(void) {
    if (bs_running()) {
        tvhapi_call("mpegts/network/blindscan_stop", on_stop, (void *) (uintptr_t) gen, "uuid", net_id, NULL);
        return;
    }
    char a[5][96], t[256], f0[24], f1[24];
    const char *l[5];
    int n = 0, two = !strcmp(net_ways, "fixed rotor"), turns = strstr(net_ways, "rotor") != NULL;
    bq.pol = pol;
    bq.khz0 = win0;
    bq.khz1 = win1;
    snprintf(a[n], sizeof(a[0]), "%s", two ? _("H and V, rotor") : _("H and V"));
    bq.kind[n++] = B_BOTH;
    if (two) {
        snprintf(a[n], sizeof(a[0]), "%s", _("H and V, fixed dish"));
        bq.kind[n++] = B_BOTH_FIXED;
    }
    snprintf(a[n], sizeof(a[0]), _("Only %s"), pol ? "V" : "H");
    bq.kind[n++] = B_ONE;
    if (zoomed()) {
        mhz_text(win0, 0, f0, sizeof(f0));
        mhz_text(win1, 0, f1, sizeof(f1));
        snprintf(a[n], sizeof(a[0]), _("Only %s to %s MHz"), f0, f1);
        bq.kind[n++] = B_RANGE;
    }
    snprintf(a[n], sizeof(a[0]), _("H and V, then tune new ones from %d dB"), NEW_FROM_DB);
    bq.kind[n++] = B_TUNE;
    for (int i = 0; i < n; i++) l[i] = a[i];
    snprintf(t, sizeof(t), _("Blind scan of %s"), net_name);
    server_ask(t,
               two     ? _("It takes a tuner. Through the rotor, the dish turns there.")
               : turns ? _("It takes a tuner and turns the dish there.")
                       : _("It takes a tuner."),
               l, n, n, bs_go, NULL);
}

/* ---- a carrier ---- */

static void on_tuned(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    if (started(j, err)) note(_("The transponder is being scanned"));
    due_mux = lv_tick_get() + 500;
}

/* the carrier a question was asked about: what is known of the network may change behind it, and the selection with it */
static struct {
    double khz, sr;
    int pol, is_car;         /* is_car: the blind scan found it */
    char path[8];            /* the way it was seen through */
    char mux[40], name[64];  /* the transponder there, "" = none */
} asked;

static void ask_about_selected(void) {
    memset(&asked, 0, sizeof(asked));
    asked.pol = pol;
    asked.khz = (win0 + win1) / 2;
    if (!nitems[pol]) return;
    const item *it = &items[pol][sel[pol]];
    const mux *m = it->mux >= 0 ? &muxes[it->mux] : NULL;
    asked.khz = it->khz;
    asked.is_car = it->car >= 0;
    asked.sr = it->car >= 0 ? pd[pol].car[it->car].sr : m ? m->sr : 0;
    snprintf(asked.path, sizeof(asked.path), "%s", pd[pol].path);
    if (!m) return;
    snprintf(asked.mux, sizeof(asked.mux), "%s", m->uuid);
    snprintf(asked.name, sizeof(asked.name), "%s", m->name);
}

static void tune(void) {
    char f[16], s[16];
    snprintf(f, sizeof(f), "%u", (unsigned) asked.khz);
    snprintf(s, sizeof(s), "%u", (unsigned) asked.sr);
    /* (the way the carrier was seen through, where there are two) */
    const char *path = !strcmp(net_ways, "fixed rotor") && asked.path[0] ? asked.path : NULL;
    int c = asked.is_car;
    tvhapi_call("mpegts/network/blindscan_tune", on_tuned, (void *) (uintptr_t) gen, "uuid", net_id, "mux",
                asked.mux[0] ? asked.mux : NULL, "freq", c ? f : NULL, "pol", c ? asked.pol ? "V" : "H" : NULL, "sr", c ? s : NULL,
                "path", path, NULL);
}

static void live_begin(const char *path);

static void on_option(void *user, int i) {
    (void) user;
    if (!vis) return;
    if (i == 0) tune();
    else if (i == 1) live_begin(asked.path);
    else if (asked.mux[0]) {
        spectrum_close();
        server_show_services(asked.mux, asked.name);
    }
}

static void options(void) {
    if (!nitems[pol]) return;
    const item *it = &items[pol][sel[pol]];
    char t[256], s[96];
    const char *l[3];
    int n = 0;
    ask_about_selected();
    carrier_line(it, pol, t, sizeof(t));
    l[n++] = it->mux >= 0 ? _("Tune and scan") : _("Tune and add it");
    l[n++] = _("Live view of this carrier");
    if (it->mux >= 0 && muxes[it->mux].nsvc) {
        snprintf(s, sizeof(s), _("Show its services (%d)"), muxes[it->mux].nsvc);
        l[n++] = s;
    }
    server_ask(t, strstr(net_ways, "rotor") ? _("Tuning takes a tuner, and the dish may turn for it.") : _("Tuning takes a tuner."), l,
               n, 2, on_option, NULL);
}

/* ---- live view ---- */

static void live_data_free(void) {
    free(live.freq);
    free(live.level);
    live.freq = live.level = NULL;
    live.n = 0;
}

static void live_forget(void) {
    live.hold_ok = 0;
    live.have_best = live.have_cnr = live.have_over = 0;
    live.best_cnr = live.best_over = 0;
    live.lo = live.hi = 0;
}

/* the carrier in the middle of the window: that of the blind scan or a transponder of the network */
static void live_carrier(void) {
    double bd = 1e12;
    live.car_khz = live.car_sr = 0;
    for (int i = 0; i < nitems[live.pol]; i++) {
        const item *t = &items[live.pol][i];
        double sr = t->car >= 0 ? pd[live.pol].car[t->car].sr : muxes[t->mux].sr, d = fabs(t->khz - live.center);
        if (d < bd && d < LV_MAX(live.span / 2, occupied(sr) / 2)) {
            bd = d;
            live.car_khz = t->khz;
            live.car_sr = sr;
        }
    }
}

static void live_ask(int with_lock);
static void live_window(double center, double span, int p);

/* the widest window up to this one that the tuner can fill: through Unicable it only gets a user band */
static double live_fit(double span) {
    if (live.span_max <= 0 || span <= live.span_max) return span;
    int k = N_SPANS - 1;
    while (k > 0 && SPANS[k] * 1000.0 > live.span_max) k--;
    return SPANS[k] * 1000.0;
}

static void on_live(void *user, const cJSON *j, const char *err) {
    if (!vis || (unsigned) (uintptr_t) user != gen) {
        /* (closed meanwhile: it would run on for nobody) */
        if (!err && jnum(j, "started")) {
            char r[16];
            snprintf(r, sizeof(r), "%u", (unsigned) jnum(j, "run"));
            tvhapi_call("mpegts/network/blindscan_stop", NULL, NULL, "uuid", net_id, "run", r, NULL);
        }
        return;
    }
    if (!live.on) return;
    live.busy = 0;
    if (!err && jnum(j, "ending") && live.tries++ < ENDING_TRIES) {
        live.due_retry = lv_tick_get() + ENDING_MS;
        return;
    }
    if (err || !jnum(j, "started")) {
        if (err && live.have_run && !strcmp(err, "offline")) { /* the next request may get there */
            if (live.with_lock) live.again |= 2;
            live.due_ping = lv_tick_get() + 1000;
            return;
        }
        started(j, err);
        live.on = 0;
        live.shown = 0;
        live.have_run = 0;
        if (turn.on) turn_over();
        else render();
        return;
    }
    int first = !live.have_run;
    live.run = (unsigned) jnum(j, "run");
    live.have_run = 1;
    live.tries = 0;
    if (!live.path[0]) snprintf(live.path, sizeof(live.path), "%s", jstr(j, "path"));
    if (live.with_lock) live.no_lock = jstr(j, "lock_error")[0] != 0;
    if (jstr(j, "lock_error")[0]) {
        const char *e = jstr(j, "lock_error");
        snprintf(live.status, sizeof(live.status), "%s", !strncmp(e, "no second tuner", 15) ? _("No second tuner is free for the C/N yet") : e);
        live.have_cnr = 0;
    }
    live.due_ping = lv_tick_get() + PING_MS;
    live.span_max = jnum(j, "span_max");
    if (live_fit(live.span) < live.span) {
        live_window(live.center, live_fit(live.span), live.pol);
        live.again |= 1;
    }
    if (first) {
        live.due_comet = lv_tick_get();
        if (live.lock && live.car_khz > 0) live.again |= 2;
    }
    if (live.again) live_ask(0);
    render();
}

/* One request at a time: they are sent side by side, and the last to arrive would be the window that is shown */
static void live_ask(int with_lock) {
    if (live.busy) {
        live.again |= with_lock ? 3 : 1;
        return;
    }
    with_lock |= live.again & 2;
    live.again = 0;
    live.busy = 1;
    live.with_lock = with_lock;
    char f[16], s[16], lf[16], ls[16];
    snprintf(f, sizeof(f), "%u", (unsigned) live.center);
    snprintf(s, sizeof(s), "%u", (unsigned) live.span);
    int lock = live.lock && live.car_khz > 0;
    snprintf(lf, sizeof(lf), "%u", lock ? (unsigned) live.car_khz : 0);
    snprintf(ls, sizeof(ls), "%u", lock ? (unsigned) live.car_sr : 0);
    live.due_ping = lv_tick_get() + PING_MS;
    tvhapi_call("mpegts/network/blindscan_live", on_live, (void *) (uintptr_t) gen, "uuid", net_id, "freq", f, "span", s, "pol",
                live.pol ? "V" : "H", "path", live.path[0] ? live.path : NULL, "lock", with_lock ? "1" : NULL, "lock_freq",
                with_lock ? lf : NULL, "lock_sr", with_lock ? ls : NULL, NULL);
}

/* the mean power around the carrier, of 80 % of its width (0.01 dB) */
static int band_mean(double khz, double half, double *out) {
    double sum = 0;
    int n = 0;
    for (int i = 0; i < live.n; i++) {
        if (fabs(live.freq[i] - khz) > half) continue;
        sum += pow(10, live.level[i] / 1000.0);
        n++;
    }
    if (n) *out = 1000 * log10(sum / n);
    return n;
}

static int cmp_int(const void *a, const void *b) { return *(const int *) a - *(const int *) b; }

static void sweep(const cJSON *m) {
    /* tvheadend sweeps the window before until it has the new one: dropped */
    if (fabs(jnum(m, "center") - live.center) > 1 || fabs(jnum(m, "span") - live.span) > 1) return;
    const char *p = jstr(m, "pol");
    if (p[0] && (p[0] == 'V') != live.pol) return;
    live_data_free();
    int a = numbers(jget(m, "freq"), &live.freq, NULL), b = numbers(jget(m, "level"), &live.level, NULL);
    live.n = LV_MIN(a, b);
    if (live.n < 4) return;

    /* the noise: the lowest tenth of the window; of a window its carrier fills that would be the carrier itself */
    int *s = malloc(sizeof(int) * (size_t) live.n);
    double noise = 0, car = 0;
    if (!s) return;
    memcpy(s, live.level, sizeof(int) * (size_t) live.n);
    qsort(s, (size_t) live.n, sizeof(int), cmp_int);
    noise = s[live.n / 10];
    int top = s[live.n - 1 - live.n / 50]; /* (without the peaks of the noise) */
    float lo = (float) s[0] / 100, hi = (float) s[live.n - 1] / 100;
    free(s);
    live.have_over = live.car_khz > 0 && live.span > occupied(live.car_sr) * 1.15 && band_mean(live.car_khz, live.car_sr * 0.4 / 1000, &car) > 0;
    if (turn.on && live.car_khz <= 0) { /* nothing is known here: the strongest there is, to turn the dish by */
        car = top;
        live.have_over = 1;
    }
    if (live.have_over) {
        live.over = (int) (car - noise);
        if (!live.best_over || live.over > live.best_over) live.best_over = live.over;
    }

    if (!live.hold_ok)
        for (int i = 0; i < COLS; i++) live.hold[i] = -1e6f;
    double f0 = live.center - live.span / 2;
    int last = -1;
    for (int i = 0; i < live.n; i++) {
        int c = (int) ((live.freq[i] - f0) / live.span * COLS);
        if (c < 0 || c >= COLS) continue;
        float l = (float) live.level[i] / 100;
        /* (all columns up to the next point) */
        for (int k = last < 0 ? c : LV_MIN(last + 1, c); k <= c; k++) live.hold[k] = LV_MAX(live.hold[k], l);
        last = c;
        hi = LV_MAX(hi, live.hold[c]);
    }
    live.hold_ok = 1;
    /* the scale only grows, so that a change of the level is seen as one */
    if (live.hi <= live.lo) {
        live.lo = lo - 2;
        live.hi = LV_MAX(hi + 4, live.lo + 12);
    } else {
        live.lo = LV_MIN(live.lo, lo - 1);
        live.hi = LV_MAX(live.hi, hi + 1);
    }

    const cJSON *k = jget(m, "lock");
    const char *st = jstr(k, "state");
    if (k && fabs(jnum(k, "freq") - live.car_khz) > 1) st = "waiting"; /* still on the carrier before */
    live.have_cnr = !strcmp(st, "locked") && jget(k, "cnr");
    if (live.have_cnr) {
        live.cnr = (int) jnum(k, "cnr");
        if (!live.have_best || live.cnr > live.best_cnr) live.best_cnr = live.cnr;
        live.have_best = 1;
    }
    if (!live.lock || live.car_khz <= 0) live.status[0] = 0;
    else if (!strcmp(st, "locked")) snprintf(live.status, sizeof(live.status), "%s %s", _("Lock:"), jstr(k, "found"));
    else if (!strcmp(st, "lost")) snprintf(live.status, sizeof(live.status), "%s", _("The lock is lost"));
    else if (!strcmp(st, "searching") || !strcmp(st, "waiting")) snprintf(live.status, sizeof(live.status), "%s", _("Second tuner searches"));
    else if (!strcmp(st, "failed")) snprintf(live.status, sizeof(live.status), "%s", jstr(k, "error"));
}

static void on_comet(void *user, const cJSON *j, const char *err) {
    if ((unsigned) (uintptr_t) user != gen || !vis) return;
    live.comet_busy = 0;
    if (!live.on) return;
    live.due_comet = lv_tick_get() + (err ? 1000 : COMET_MS);
    if (err) { /* a mailbox that is gone: a new one */
        live.boxid[0] = 0;
        return;
    }
    snprintf(live.boxid, sizeof(live.boxid), "%s", jstr(j, "boxid"));
    const cJSON *m;
    int any = 0;
    cJSON_ArrayForEach(m, jget(j, "messages")) {
        if (strcmp(jstr(m, "notificationClass"), "blindscan_live") || strcmp(jstr(m, "uuid"), net_id)) continue;
        if (!live.have_run || (unsigned) jnum(m, "run") != live.run) continue;
        if (!strcmp(jstr(m, "state"), "running")) {
            sweep(m);
            any = 1;
            continue;
        }
        /* ended by somebody else, or it could not go on */
        char t[256];
        snprintf(t, sizeof(t), jstr(m, "error")[0] ? _("The live view ended: %s") : _("The live view ended"), jstr(m, "error"));
        note(t);
        live.on = live.shown = live.have_run = 0;
        if (turn.on) turn_over();
        else render();
        return;
    }
    if (any) {
        render_live();
        graphs_dirty();
    }
}

static void live_window(double center, double span, int p) {
    live.center = LV_CLAMP(1000000, center, 30000000);
    live.span = span;
    live.pol = p;
    live_data_free();
    live_forget();
    live_carrier();
}

/* another window: the run goes on with it, the second tuner with its carrier */
static void live_changed(double center, double span, int p, int relock) {
    double was = live.car_khz;
    live_window(center, span, p);
    if (live.have_run) live_ask(relock || was != live.car_khz);
    else live.again |= 1; /* with the answer that is still to come */
    render();
}

/* around what the question was asked about */
static void live_begin(const char *path) {
    int k = 0;
    while (k < N_SPANS - 1 && SPANS[k] * 1000.0 < occupied(asked.sr) * 1.5) k++;
    if (!asked.sr && turn.on) k = N_SPANS - 2; /* (nothing is known of the satellite: something has to be found first) */
    live_data_free();
    memset(&live, 0, sizeof(live));
    live.shown = live.on = 1;
    live.lock = 1;
    snprintf(live.path, sizeof(live.path), "%s", path ? path : "");
    live_window(asked.khz, SPANS[k] * 1000.0, asked.pol);
    snprintf(live.status, sizeof(live.status), "%s", _("The live view starts"));
    mt_log("[spectrum] live view of %s", net_name);
    live_ask(0);
    render();
}

/* where the live view for turning the dish begins: at the widest carrier that was received, or in the middle of those of
 * the other network, which are not to be seen here */
static void turn_start(void) {
    const mux *best = NULL;
    turn.wait = 0;
    items_make();
    range_make();
    memset(&asked, 0, sizeof(asked));
    asked.khz = (full0 + full1) / 2;
    for (int i = 0; i < nmux && turn.own; i++) {
        const mux *m = &muxes[i];
        if (!m->sub && m->enabled && m->result == 1 && (!best || m->sr > best->sr)) best = m;
    }
    if (best) {
        asked.khz = best->khz;
        asked.sr = best->sr;
        asked.pol = best->pol;
    } else if (!turn.own) {
        double d = 1e12, mid = asked.khz;
        for (int i = 0; i < nmux; i++) /* (a band with a gap has no transponder in the middle) */
            if (!muxes[i].sub && fabs(muxes[i].khz - mid) < d) {
                d = fabs(muxes[i].khz - mid);
                asked.khz = muxes[i].khz;
                asked.pol = muxes[i].pol;
            }
        nmux = 0;
        items_make();
    }
    loaded = 1;
    live_begin("rotor");
}

/* the live view for turning the dish is over: back to the page it came from, with what was noted */
static void turn_over(void) {
    char t[256];
    snprintf(t, sizeof(t), "%s", skin_get(v, "note"));
    spectrum_close();
    if (t[0]) server_note(t);
}

static void on_live_way(void *user, int i) {
    (void) user;
    if (vis) live_begin(strcmp(net_ways, "fixed rotor") ? "" : i ? "fixed" : "rotor");
}

static void live_open(void) {
    char t[256];
    const char *l[2];
    int n = 0;
    if (!strcmp(net_ways, "fixed rotor")) {
        l[n++] = _("Rotor");
        l[n++] = _("Fixed dish");
    } else {
        l[n++] = _("Start the live view");
    }
    ask_about_selected();
    snprintf(t, sizeof(t), _("Live view of %s"), net_name);
    server_ask(t, _("It takes a tuner, and a second one for the C/N. The dish stays where it stands."), l, n, n,
               on_live_way, NULL);
}

static void live_stop(void) {
    if (live.on && live.have_run) {
        char r[16];
        snprintf(r, sizeof(r), "%u", live.run);
        tvhapi_call("mpegts/network/blindscan_stop", NULL, NULL, "uuid", net_id, "run", r, NULL);
    }
    /* an answer that is still on its way finds another gen and stops what it started */
    if (live.on) gen++;
    live.on = live.shown = live.have_run = 0;
    live.comet_busy = 0;
    live_data_free();
}

static void live_step(int d) { /* to the next carrier */
    double best = 0;
    for (int i = 0; i < nitems[live.pol]; i++) {
        double f = items[live.pol][i].khz;
        if (d > 0 && f > live.center + 1 && (!best || f < best)) best = f;
        if (d < 0 && f < live.center - 1 && f > best) best = f;
    }
    if (best) live_changed(best, live.span, live.pol, 1);
}

static void on_step(void *user, const char *err) {
    (void) user;
    if (vis && err) note(err);
}

static int turn_key(int key) {
    int east = key == KEY_LEFT ? 1 : key == KEY_RIGHT ? -1 : 0, north = key == KEY_UP ? 1 : key == KEY_DOWN ? -1 : 0;
    if (key == KEY_BACK) spectrum_close();
    else if (key == KEY_OK) turn.hand = !turn.hand;
    else if (key == KEY_BLUE) dish_step_next();
    else if (turn.hand && (east || north)) dish_step(east, north, on_step, NULL);
    else return 0;
    if (vis) turn_texts();
    return 1;
}

static void live_key(int key) {
    if (turn.on && turn_key(key)) return;
    int k = 0;
    while (k < N_SPANS - 1 && SPANS[k] * 1000.0 < live.span) k++;
    switch (key) {
    case KEY_LEFT: live_changed(live.center - live.span / 8, live.span, live.pol, 0); break;
    case KEY_RIGHT: live_changed(live.center + live.span / 8, live.span, live.pol, 0); break;
    case KEY_UP:
        if (k < N_SPANS - 1 && live_fit(SPANS[k + 1] * 1000.0) > live.span)
            live_changed(live.center, live_fit(SPANS[k + 1] * 1000.0), live.pol, 0);
        break;
    case KEY_DOWN:
        if (k > 0) live_changed(live.center, SPANS[k - 1] * 1000.0, live.pol, 0);
        break;
    case KEY_CH_UP: live_step(1); break;
    case KEY_CH_DOWN: live_step(-1); break;
    case KEY_YELLOW: live_changed(live.center, live.span, !live.pol, 1); break;
    case KEY_RED:
        live_forget();
        render();
        break;
    case KEY_GREEN:
        live.lock = !live.lock;
        live.have_cnr = live.have_best = 0;
        live.status[0] = 0;
        if (live.have_run) live_ask(1);
        render();
        break;
    case KEY_BACK: {
        int rotor = !strcmp(live.path, "rotor");
        live_stop();
        if (rotor) note(_("The next tune sends the dish back to its stored place"));
        load_result();
        load_muxes();
        render();
        break;
    }
    default: break;
    }
}

/* ---------------- keys ---------------- */

static void select_item(int p, int i) {
    pol = p;
    sel[p] = i;
    window_follow();
    window_changed();
    render();
}

int spectrum_key(int key) {
    if (!vis) return 0;
    note("");
    if (key == KEY_EXIT) {
        spectrum_close();
        return 1;
    }
    if (live.shown) {
        live_key(key);
        return 1;
    }
    switch (key) {
    case KEY_LEFT:
        if (nitems[pol] && sel[pol] > 0) select_item(pol, sel[pol] - 1);
        break;
    case KEY_RIGHT:
        if (nitems[pol] && sel[pol] < nitems[pol] - 1) select_item(pol, sel[pol] + 1);
        break;
    case KEY_UP:
    case KEY_DOWN: {
        /* the other polarisation, the carrier nearest to this one */
        int p = key == KEY_DOWN, at = 0;
        if (p == pol || !nitems[p]) break;
        double f = nitems[pol] ? items[pol][sel[pol]].khz : win0;
        for (int i = 1; i < nitems[p]; i++)
            if (fabs(items[p][i].khz - f) < fabs(items[p][at].khz - f)) at = i;
        select_item(p, at);
        break;
    }
    case KEY_CH_UP:
    case KEY_CH_DOWN:
        zoom(key == KEY_CH_UP);
        window_changed();
        render();
        break;
    case KEY_BLUE:
        win0 = full0;
        win1 = full1;
        window_changed();
        render();
        break;
    case KEY_GREEN: { /* the next carrier that is not in the network: here, then in the other polarisation */
        for (int k = 1, p = pol, i = nitems[p] ? sel[p] : 0; k <= nitems[0] + nitems[1]; k++) {
            if (++i >= nitems[p]) {
                p = !p;
                i = 0;
                if (!nitems[p]) {
                    p = !p;
                }
            }
            if (i < nitems[p] && items[p][i].mux < 0) {
                select_item(p, i);
                return 1;
            }
        }
        note(_("All carriers are in the network"));
        break;
    }
    case KEY_OK: options(); break;
    case KEY_RED: bs_ask(); break;
    case KEY_YELLOW: live_open(); break;
    case KEY_BACK: spectrum_close(); break;
    default: break;
    }
    return 1;
}

int spectrum_pointer(int ev, int x, int y) {
    if (!vis) return 0;
    if (live.shown) return 1;
    static const char *const id[] = {"graph.H", "graph.V"};
    for (int p = 0; p < 2; p++) {
        lv_obj_t *o = skin_obj(v, id[p]);
        lv_area_t a;
        if (!o || !ui_hit(o, x, y) || !nitems[p]) continue;
        lv_obj_get_content_coords(o, &a);
        double f = win0 + (win1 - win0) * (x - a.x1 - SCALE) / LV_MAX(lv_area_get_width(&a) - SCALE, 1);
        int at = 0;
        for (int i = 1; i < nitems[p]; i++)
            if (fabs(items[p][i].khz - f) < fabs(items[p][at].khz - f)) at = i;
        if (p != pol || at != sel[p]) {
            pol = p;
            sel[p] = at;
            render();
        }
        if (ev == PTR_UP) options();
        return 1;
    }
    return 1;
}

void spectrum_wheel(int dir) {
    if (vis && turn.on && turn.hand) return; /* (not the dish) */
    if (vis) spectrum_key(live.shown ? (dir > 0 ? KEY_UP : KEY_DOWN) : dir > 0 ? KEY_CH_UP : KEY_CH_DOWN);
}

/* ---------------- time ---------------- */

static int is_due(uint32_t *t) {
    if (!*t || (int32_t) (lv_tick_get() - *t) < 0) return 0;
    *t = 0;
    return 1;
}

static void tick(lv_timer_t *t) {
    (void) t;
    if (!vis || paused) return;
    if (is_due(&due_state)) {
        if (loaded) tvhapi_call("mpegts/network/blindscan_result", on_progress, (void *) (uintptr_t) gen, "uuid", net_id, "points", "1", NULL);
        else load_result();
    }
    if (is_due(&due_mux)) load_muxes();
    if (!live.on) return;
    if (is_due(&live.due_retry)) live_ask(0);
    /* (a second tuner may have become free: tvheadend keeps transponders ready for half a minute after the last viewer) */
    if (live.have_run && is_due(&live.due_ping)) live_ask(live.no_lock && live.lock);
    if (!live.comet_busy && is_due(&live.due_comet)) {
        live.comet_busy = 1;
        tvhapi_call("/comet/poll", on_comet, (void *) (uintptr_t) gen, "boxid", live.boxid[0] ? live.boxid : NULL, "immediate", "1", NULL);
    }
}

static void built(skin_view *x, void *user) {
    (void) user;
    lv_obj_t *o;
    static const char *const id[] = {"graph.H", "graph.V"};
    for (int p = 0; p < 2; p++) {
        glow[p] = NULL;
        if (!(o = skin_obj(x, id[p]))) continue;
        lv_obj_add_event_cb(o, draw_pol, LV_EVENT_DRAW_MAIN, (void *) (intptr_t) p);
        lv_obj_t *s = glow[p] = lv_obj_create(o);
        lv_obj_remove_style_all(s);
        lv_obj_add_flag(s, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_grad_dir(s, LV_GRAD_DIR_HOR, 0);
        lv_obj_set_style_bg_main_opa(s, 0, 0);
        lv_obj_set_style_bg_grad_opa(s, 130, 0);
        lv_obj_set_style_border_width(s, 3, 0);
        lv_obj_set_style_border_side(s, LV_BORDER_SIDE_RIGHT, 0);
        lv_obj_add_event_cb(s, sweep_gone, LV_EVENT_DELETE, NULL);
    }
    if ((o = skin_obj(x, "graph.live"))) lv_obj_add_event_cb(o, draw_live, LV_EVENT_DRAW_MAIN, NULL);
}

void spectrum_init(void) {
    v = skin_view_new("spectrum", lv_screen_active(), built, NULL);
    lv_timer_create(tick, TICK_MS, NULL);
}

static void open_for(const char *uuid, const char *name, const char *ways, unsigned khz, char p) {
    snprintf(net_id, sizeof(net_id), "%s", uuid);
    snprintf(net_name, sizeof(net_name), "%s", name);
    snprintf(net_ways, sizeof(net_ways), "%s", ways);
    gen++;
    vis = 1;
    loaded = 0;
    pol = 0;
    win0 = win1 = full0 = full1 = 0;
    want_khz = khz;
    want_pol = p == 'V' || p == 'R';
    bs_state[0] = bs_error[0] = g_err[0] = 0;
    due_state = due_mux = 0;
    for (int i = 0; i < 2; i++) {
        pol_free(&pd[i]);
        nitems[i] = sel[i] = 0;
    }
    nmux = 0;
    note("");
    server_front(0);
    skin_show(v, 1);
    skin_front(v);
    memset(&turn, 0, sizeof(turn));
    render();
    load_muxes();
    mt_log("[spectrum] %s", net_name);
}

void spectrum_open(const char *uuid, const char *name, const char *ways, unsigned khz, char p) {
    open_for(uuid, name, ways, khz, p);
    load_result();
}

void spectrum_turn(const char *uuid, const char *name, int own) {
    open_for(uuid, name, "rotor", 0, 0);
    turn.on = turn.wait = turn.hand = 1;
    turn.own = own;
}

void spectrum_scan(void) {
    if (vis) bs_ask();
}

void spectrum_dish_changed(void) { turn_texts(); }

void spectrum_close(void) {
    if (!vis) return;
    live_stop();
    vis = 0;
    gen++;
    due_state = due_mux = 0;
    turn.on = 0;
    skin_show(v, 0);
    server_front(1);
    for (int i = 0; i < 2; i++) pol_free(&pd[i]);
}

void spectrum_pause(int on) {
    paused = on;
    if (on && vis && turn.on) {
        spectrum_close();
        return;
    }
    if (vis) sweep_show();
    if (!on || !vis || !live.on) return;
    live_stop();
    due_state = due_mux = lv_tick_get(); /* (what was asked for before is not taken any more) */
    render();
}

void spectrum_note(const char *text) {
    if (vis) note(text);
}

int spectrum_visible(void) { return vis; }
int spectrum_live(void) { return vis && live.on; }
int spectrum_waits(void) { return vis && (live.on ? !live.n : bs_running() && !bs_pol); }
