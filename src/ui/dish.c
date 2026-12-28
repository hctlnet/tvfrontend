/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "dish.h"

#include "cJSON.h"
#include "fetch.h"
#include "i18n.h"
#include "log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define POLL_IDLE_MS 2000
#define POLL_TURNING_MS 500
#define FRAME_MS 60          /* a step of the picture while the dish turns */
#define REST_MS 400          /* and of the timer while it does not */
#define NEAR_DEG 0.5         /* a satellite this close is the one the dish points to */
#define MAX_SATS 128
#define OVERLAY_AFTER_MS 700 /* the small picture: not for a dish that only corrects a little */
#define THERE 5              /* counts: a motor runs on a little after it was stopped */

typedef struct {
    double lon;
    int x, y;
    char name[40];
} sat;

static char g_url[160]; /* "http://host[:port]", "" = none */
static sat g_sats[MAX_SATS];
static int g_nsats, sats_asked;
static dish_place g_places[DISH_SLOTS];
static int g_nplaces, places_read; /* read: as the positioner has them now */
static unsigned g_who;
static dish_state st = {.left_s = -1};
static void (*g_change)(void);

/* the last answer, the speed between two of them (counts per second) and what the picture shows */
static int asking;
static uint32_t asked_at, got_at, turning_since;
static double px, py, vx, vy, shown_lon;
static int tx, ty, have_pos, shown_ok;
static unsigned commands; /* a status asked for before the last command tells nothing about it */

/* where a command sends the dish, and the steps by hand */
static int goal_x, goal_y, have_goal;
static struct {
    int on, x, y;    /* the place aimed at, while the dish turns there */
    int busy, again; /* a request is on its way, and the place changed since */
    int size;        /* of STEPS */
    dish_cb cb;
    void *user;
} hand;
static const int STEPS[] = {1, 2, 5, 10, 25};

static lv_timer_t *g_timer;

/* the small pictures: over the live picture, over the server page */
static struct {
    skin_view *v;
    int on, shown;
} g_over[2];

/* the boxes the sky is drawn into: those of the small pictures, and the large one of the server page */
enum { IN_PAGE = 2, IN_N };
static struct {
    skin_view *v;
    lv_obj_t *obj;
} g_in[IN_N];

int dish_configured(void) { return g_url[0] != 0; }
const dish_state *dish_get(void) { return &st; }
void dish_on_change(void (*cb)(void)) { g_change = cb; }

void dish_lon_text(double lon, char *out, size_t n) {
    double a = fabs(lon);
    snprintf(out, n, "%.1f\xC2\xB0%s", a, a < 0.05 ? "" : lon < 0 ? "W" : "E");
    char *p = strchr(out, '.');
    if (p) *p = i18n_decimal();
}

/* ---------------- where it points ---------------- */

static int by_x(const void *a, const void *b) { return ((const sat *) a)->x - ((const sat *) b)->x; }

/* the longitude of a count of the east-west axis: between the satellites stored on both sides of it, beyond the last
 * one by the slope of the outermost two */
static double lon_of(double x) {
    if (g_nsats < 2) return st.lon;
    int i = 1;
    while (i < g_nsats - 1 && g_sats[i].x < x) i++;
    const sat *a = &g_sats[i - 1], *b = &g_sats[i];
    if (a->x == b->x) return a->lon;
    return a->lon + (b->lon - a->lon) * (x - a->x) / (b->x - a->x);
}

static const sat *sat_at(double lon, double within) {
    const sat *best = NULL;
    for (int i = 0; i < g_nsats; i++)
        if (fabs(g_sats[i].lon - lon) <= within && (!best || fabs(g_sats[i].lon - lon) < fabs(best->lon - lon)))
            best = &g_sats[i];
    return best;
}

static double jnum(const cJSON *o, const char *k, double def) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : def;
}

static void changed(void) {
    if (g_change) g_change();
}

/* from the east to the west, those without a longitude last */
static int from_east(const void *a, const void *b) {
    const dish_place *p = a, *q = b;
    if (!isnan(p->lon) != !isnan(q->lon)) return isnan(p->lon) ? 1 : -1;
    if (!isnan(p->lon) && p->lon != q->lon) return p->lon > q->lon ? -1 : 1;
    return p->slot - q->slot;
}

static void on_sats(void *user, int status, const char *body, size_t len) {
    (void) user;
    cJSON *j = status == 200 && body ? cJSON_ParseWithLength(body, len) : NULL;
    const cJSON *e;
    int n = 0, all = 0;
    if (!cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(j, "satellites"))) {
        cJSON_Delete(j);
        sats_asked = 0; /* once more with the next status */
        return;
    }
    cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j, "satellites")) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(e, "name"), *lon = cJSON_GetObjectItemCaseSensitive(e, "lon");
        if (all < DISH_SLOTS) {
            dish_place *p = &g_places[all++];
            p->slot = (int) jnum(e, "slot", -1);
            snprintf(p->name, sizeof(p->name), "%s", cJSON_IsString(name) ? name->valuestring : "");
            p->lon = cJSON_IsNumber(lon) ? lon->valuedouble : NAN;
            p->x = (int) jnum(e, "x", 0);
            p->y = (int) jnum(e, "y", 0);
            p->hv = (int) jnum(e, "pol_hv", -1);
            p->lr = (int) jnum(e, "pol_lr", -1);
        }
        if (n == MAX_SATS || !cJSON_IsNumber(lon)) continue;
        g_sats[n].lon = lon->valuedouble;
        g_sats[n].x = (int) jnum(e, "x", 0);
        g_sats[n].y = (int) jnum(e, "y", 0);
        snprintf(g_sats[n].name, sizeof(g_sats[n].name), "%s", cJSON_IsString(name) ? name->valuestring : "");
        n++;
    }
    cJSON_Delete(j);
    qsort(g_sats, (size_t) n, sizeof(*g_sats), by_x);
    g_nsats = n;
    qsort(g_places, (size_t) all, sizeof(*g_places), from_east);
    g_nplaces = all;
    places_read = 1;
    mt_log("[dish] %d places, %d with a longitude", all, n);
    changed();
}

static void redraw(void) {
    for (int i = 0; i < IN_N; i++)
        if (g_in[i].obj && (i == IN_PAGE || g_over[i].shown)) lv_obj_invalidate(g_in[i].obj);
}

static void on_status(void *user, int status, const char *body, size_t len) {
    asking = 0;
    if ((unsigned) (uintptr_t) user != commands) {
        asked_at = 0;
        return;
    }
    cJSON *j = status == 200 && body ? cJSON_ParseWithLength(body, len) : NULL;
    const cJSON *x = cJSON_GetObjectItemCaseSensitive(j, "x");
    if (!cJSON_IsNumber(x)) {
        if (!st.failed) mt_log("[dish] the positioner does not answer (HTTP %d)", status);
        st.failed = 1;
        st.turning = 0;
        cJSON_Delete(j);
        changed();
        return;
    }
    if (!sats_asked) { /* (the first answer: it is there) */
        char u[200];
        sats_asked = 1;
        snprintf(u, sizeof(u), "%s/api/satellites", g_url);
        fetch_get(u, on_sats, NULL);
    }
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(j, "status");
    const char *what = cJSON_IsString(s) ? s->valuestring : "";
    int going = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "auto"));
    int turning = going || (what[0] && strcmp(what, "Idle") && strcmp(what, "Error"));
    double nx = x->valuedouble, ny = jnum(j, "y", 0);
    uint32_t now = lv_tick_get(), dt = now - got_at;
    if (turning && st.turning && have_pos && dt > 200 && dt < 5000) {
        vx = (nx - px) * 1000 / dt;
        vy = (ny - py) * 1000 / dt;
    } else {
        vx = vy = 0;
    }
    int was = st.turning;
    if (turning && !was) turning_since = now;
    px = nx;
    py = ny;
    got_at = now;
    have_pos = 1;
    st.known = 1;
    st.failed = 0;
    st.turning = turning;
    st.x = (int) px;
    st.y = (int) py;
    st.uncertain = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "position_uncertain"));
    if (!turning && !hand.busy) hand.on = 0;
    st.lon = g_nsats > 1 ? lon_of(px) : jnum(j, "lon", 0);
    const sat *a = turning ? NULL : sat_at(st.lon, NEAR_DEG);
    snprintf(st.at, sizeof(st.at), "%s", a ? a->name : "");
    const cJSON *jx = cJSON_GetObjectItemCaseSensitive(j, "target_x");
    st.going = going && cJSON_IsNumber(jx);
    st.left_s = -1;
    if (st.going) {
        tx = jx->valueint;
        ty = (int) jnum(j, "target_y", py);
        st.to_lon = lon_of(tx);
        const sat *b = sat_at(st.to_lon, NEAR_DEG);
        snprintf(st.to, sizeof(st.to), "%s", b ? b->name : "");
        double sx = fabs(vx) > 1 ? fabs((tx - px) / vx) : 0, sy = fabs(vy) > 1 ? fabs((ty - py) / vy) : 0;
        if (sx > 0 || sy > 0) st.left_s = (int) (LV_MAX(sx, sy) + 0.5);
    } else {
        st.to[0] = 0;
    }
    cJSON_Delete(j);
    /* the colours tell whether it turns, and nothing moves any more once it stands */
    if (turning != was) redraw();
    changed();
}

/* ---------------- the picture ---------------- */

typedef struct {
    float x, y;
} pt;

/* a longitude in the box: east is on the left, as for somebody who looks south */
typedef struct {
    float cx, half, top, drop, mid, span;
} sky;

static pt belt(const sky *k, double lon) {
    float t = (float) (k->mid - lon) / k->span; /* -1 the east end, 1 the west end */
    pt p = {k->cx + t * k->half, k->top + t * t * k->drop};
    return p;
}

static void line(lv_layer_t *l, const pt *p, int n, lv_color_t c, int w, lv_opa_t opa) {
    lv_draw_line_dsc_t d;
    lv_point_precise_t q[80];
    if (n > 80) n = 80;
    for (int i = 0; i < n; i++) {
        q[i].x = (lv_value_precise_t) lroundf(p[i].x);
        q[i].y = (lv_value_precise_t) lroundf(p[i].y);
    }
    lv_draw_line_dsc_init(&d);
    d.points = q;
    d.point_cnt = n;
    d.color = c;
    d.width = w;
    d.opa = opa;
    d.round_start = d.round_end = 1;
    lv_draw_line(l, &d);
}

static void disc(lv_layer_t *l, pt c, float r, lv_color_t col, lv_opa_t opa, int ring) {
    lv_draw_rect_dsc_t d;
    lv_area_t a = {(int32_t) lroundf(c.x - r), (int32_t) lroundf(c.y - r), (int32_t) lroundf(c.x + r),
                   (int32_t) lroundf(c.y + r)};
    lv_draw_rect_dsc_init(&d);
    d.radius = LV_RADIUS_CIRCLE;
    d.bg_opa = ring ? 0 : opa;
    d.bg_color = col;
    if (ring) {
        d.border_width = ring;
        d.border_color = col;
        d.border_opa = opa;
    }
    lv_draw_rect(l, &d, &a);
}

static void text(lv_layer_t *l, lv_obj_t *o, float cx, float y, const char *s, lv_color_t c, lv_opa_t opa) {
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = lv_obj_get_style_text_font(o, 0);
    d.text = s;
    d.text_local = 1; /* it is on the stack */
    d.color = c;
    d.opa = opa;
    d.align = LV_TEXT_ALIGN_CENTER;
    lv_area_t a = {(int32_t) cx - 80, (int32_t) y, (int32_t) cx + 80, (int32_t) y + lv_font_get_line_height(d.font)};
    lv_draw_label(l, &d, &a);
}

static void draw(lv_event_t *e) {
    int which = (int) (intptr_t) lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target_obj(e);
    lv_layer_t *l = lv_event_get_layer(e);
    skin_view *v = g_in[which].v;
    int small = which != IN_PAGE;
    lv_area_t a;
    lv_obj_get_content_coords(o, &a);
    float w = (float) lv_area_get_width(&a), h = (float) lv_area_get_height(&a), x0 = (float) a.x1, y0 = (float) a.y1;
    lv_color_t cline = skin_color(v, "dim"), ctext = skin_color(v, "text"), chere = skin_color(v, "accent"),
               cgood = skin_color(v, "good");

    double lo = -45, hi = 45;
    if (g_nsats > 1) {
        lo = g_sats[0].lon;
        hi = g_sats[g_nsats - 1].lon;
        if (lo > hi) {
            double t = lo;
            lo = hi;
            hi = t;
        }
    }
    double lon = shown_ok ? shown_lon : st.lon;
    lo = LV_MIN(lo, lon);
    hi = LV_MAX(hi, lon);
    sky k = {x0 + w / 2, w * 0.46f, y0 + h * (small ? 0.14f : 0.16f), h * (small ? 0.30f : 0.34f), (float) (lo + hi) / 2,
             (float) LV_MAX(hi - lo, 10) / 2};

    /* the ground and the belt */
    pt g[2] = {{x0 + w * 0.04f, y0 + h * 0.93f}, {x0 + w * 0.96f, y0 + h * 0.93f}};
    lv_color_t cfaint = lv_color_mix(cline, lv_color_black(), 100); /* (not opacity: the joints would show) */
    line(l, g, 2, cfaint, small ? 2 : 3, 255);
    pt arc[65];
    for (int i = 0; i <= 64; i++) arc[i] = belt(&k, hi - (hi - lo) * i / 64);
    line(l, arc, 65, cfaint, small ? 2 : 3, 255);

    /* the way that is left */
    if (st.turning && st.going) {
        pt way[33];
        for (int i = 0; i <= 32; i++) way[i] = belt(&k, lon + (st.to_lon - lon) * i / 32);
        line(l, way, 33, lv_color_mix(chere, lv_color_black(), 170), small ? 4 : 6, 255);
    }

    pt here = belt(&k, lon), dish = {k.cx, y0 + h * (small ? 0.72f : 0.74f)};
    float dx = here.x - dish.x, dy = here.y - dish.y, dl = sqrtf(dx * dx + dy * dy);
    if (dl < 1) dl = 1;
    dx /= dl; /* where it looks */
    dy /= dl;
    float R = h * (small ? 0.17f : 0.13f), depth = R * 0.42f, focus = R * 0.95f;

    /* the beam: from the rim to the satellite, breathing while the dish turns */
    lv_opa_t bo = st.turning ? (lv_opa_t) (34 + 22 * sinf((float) lv_tick_get() / 180.0f)) : 46;
    lv_draw_triangle_dsc_t td;
    lv_draw_triangle_dsc_init(&td);
    td.color = chere;
    td.opa = bo;
    td.p[0].x = (lv_value_precise_t) (dish.x - dy * R);
    td.p[0].y = (lv_value_precise_t) (dish.y + dx * R);
    td.p[1].x = (lv_value_precise_t) (dish.x + dy * R);
    td.p[1].y = (lv_value_precise_t) (dish.y - dx * R);
    td.p[2].x = (lv_value_precise_t) here.x;
    td.p[2].y = (lv_value_precise_t) here.y;
    lv_draw_triangle(l, &td);

    /* the satellites; as many of them with a label as there is room for */
    float label_end = -1e9f, label_w = 84;
    const sat *at = st.turning ? NULL : sat_at(lon, NEAR_DEG), *to = st.going ? sat_at(st.to_lon, NEAR_DEG) : NULL;
    int east_last = g_nsats > 1 && g_sats[g_nsats - 1].lon > g_sats[0].lon;
    for (int i = 0; i < g_nsats; i++) { /* from the east: left to right */
        const sat *s = &g_sats[east_last ? g_nsats - 1 - i : i];
        pt p = belt(&k, s->lon);
        int is = s == at || s == to;
        disc(l, p, is ? (small ? 7 : 10) : (small ? 2.5f : 4), s == at ? cgood : is ? chere : ctext, is ? 255 : 170, 0);
        if (small || is || p.x - label_w / 2 < label_end) continue;
        /* (not over the one of the satellite in use) */
        int near = 0;
        if (at && fabsf(belt(&k, at->lon).x - p.x) < label_w) near = 1;
        if (to && fabsf(belt(&k, to->lon).x - p.x) < label_w) near = 1;
        if (near) continue;
        char b[24];
        dish_lon_text(s->lon, b, sizeof(b));
        text(l, o, p.x, p.y - 46, b, cline, 200);
        label_end = p.x + label_w / 2;
    }
    if (to) {
        pt p = belt(&k, to->lon);
        float f = (float) (lv_tick_get() % 1200) / 1200.0f;
        disc(l, p, (small ? 9 : 13) + f * (small ? 10 : 22), chere, (lv_opa_t) (200 * (1 - f)), small ? 2 : 3);
    }
    if (!small && (at || to)) {
        char b[24];
        const sat *s = at ? at : to;
        dish_lon_text(s->lon, b, sizeof(b));
        text(l, o, belt(&k, s->lon).x, belt(&k, s->lon).y - 54, b, at ? cgood : chere, 255);
    }

    /* mast, bowl, arms and the LNB */
    int lw = small ? 5 : 9;
    pt mast[2] = {dish, {dish.x, y0 + h * 0.93f}};
    line(l, mast, 2, cline, lw, 255);
    pt bowl[25];
    for (int i = 0; i <= 24; i++) {
        float u = -R + 2 * R * (float) i / 24, z = depth * (u * u / (R * R) - 1);
        bowl[i].x = dish.x - dy * u + dx * z;
        bowl[i].y = dish.y + dx * u + dy * z;
    }
    pt lnb = {dish.x + dx * (focus - depth), dish.y + dy * (focus - depth)};
    pt arm1[2] = {bowl[2], lnb}, arm2[2] = {bowl[22], lnb};
    line(l, arm1, 2, cline, small ? 2 : 3, 255);
    line(l, arm2, 2, cline, small ? 2 : 3, 255);
    line(l, bowl, 25, ctext, lw, 255);
    disc(l, lnb, small ? 5 : 9, st.turning ? chere : cgood, 255, 0);
}

static void gone(lv_event_t *e) {
    int which = (int) (intptr_t) lv_event_get_user_data(e);
    if (g_in[which].obj == lv_event_get_target_obj(e)) g_in[which].obj = NULL;
}

static void draw_in(int i, skin_view *v, lv_obj_t *obj) {
    if (g_in[i].obj == obj) return;
    g_in[i].v = v;
    g_in[i].obj = obj;
    if (!obj) return;
    lv_obj_add_event_cb(obj, draw, LV_EVENT_DRAW_MAIN, (void *) (intptr_t) i);
    lv_obj_add_event_cb(obj, gone, LV_EVENT_DELETE, (void *) (intptr_t) i);
}

void dish_draw_in(skin_view *v, lv_obj_t *obj) { draw_in(IN_PAGE, v, obj); }

/* ---------------- time ---------------- */

static void overlay_update(void) {
    for (int i = 0; i < 2; i++) {
        skin_view *v = g_over[i].v;
        int on = g_over[i].on && st.turning && lv_tick_elaps(turning_since) > OVERLAY_AFTER_MS;
        if (on) {
            char b[24], t[80];
            if (st.going) {
                dish_lon_text(st.to_lon, b, sizeof(b));
                snprintf(t, sizeof(t), "%s", st.to[0] ? st.to : b);
                skin_fmt(v, "title", _("The dish turns to %s"), t);
            } else {
                skin_str(v, "title", _("The dish turns"));
            }
            if (st.left_s >= 0) skin_fmt(v, "sub", _("about %d s left"), st.left_s);
            else skin_str(v, "sub", "");
        }
        if (on == g_over[i].shown) continue;
        g_over[i].shown = on;
        if (on) skin_front(v);
        skin_show(v, on);
    }
}

/* the place shown runs ahead of the last answer by the speed measured, and glides to where the dish stands */
static int glide(void) {
    if (!have_pos) return 0;
    double x = px;
    if (st.turning && vx) {
        double s = LV_MIN((double) lv_tick_elaps(got_at) / 1000, 1.5);
        x = px + vx * s;
        if (st.going && ((vx > 0 && x > tx) || (vx < 0 && x < tx))) x = tx;
    }
    double want = g_nsats > 1 ? lon_of(x) : st.lon;
    if (!shown_ok) {
        shown_lon = want;
        shown_ok = 1;
        return 1;
    }
    double d = want - shown_lon;
    if (fabs(d) < 0.02) {
        shown_lon = want;
        return st.turning;
    }
    shown_lon += d * 0.25;
    return 1;
}

static void tick(lv_timer_t *t) {
    if (!g_who) {
        overlay_update();
        lv_timer_pause(t);
        return;
    }
    uint32_t every = st.turning ? POLL_TURNING_MS : POLL_IDLE_MS;
    if (!asking && (!asked_at || lv_tick_elaps(asked_at) >= every)) {
        char u[200];
        asking = 1;
        asked_at = lv_tick_get() ? lv_tick_get() : 1;
        snprintf(u, sizeof(u), "%s/api/status", g_url);
        fetch_get(u, on_status, (void *) (uintptr_t) commands);
    }
    int busy = glide();
    if (busy) redraw();
    overlay_update();
    lv_timer_set_period(t, busy || st.turning ? FRAME_MS : REST_MS);
}

void dish_watch(int who, int on) {
    if (!g_url[0]) return;
    unsigned was = g_who;
    if (on) g_who |= (unsigned) who;
    else g_who &= ~(unsigned) who;
    if (g_who && !was) {
        /* (what was known is old: the picture starts where the dish stands now) */
        asked_at = 0;
        shown_ok = have_pos = 0;
        st.turning = st.going = 0;
        lv_timer_resume(g_timer);
        lv_timer_ready(g_timer);
    } else if (!g_who && was) {
        st.turning = 0;
        lv_timer_ready(g_timer); /* takes the small picture away */
    }
}

void dish_overlay(int who, int on) {
    int i = who == DISH_SCAN;
    if (!g_url[0] || on == g_over[i].on) return;
    g_over[i].on = on;
    dish_watch(who, on);
}

static void built(skin_view *v, void *user) { draw_in((int) (intptr_t) user, v, skin_obj(v, "sky")); }

void dish_init(const char *addr) {
    g_url[0] = 0;
    if (addr && addr[0])
        snprintf(g_url, sizeof(g_url), "%s%s", strncmp(addr, "http://", 7) ? "http://" : "", addr);
    size_t l = strlen(g_url);
    if (l && g_url[l - 1] == '/') g_url[l - 1] = 0;
    if (!g_url[0]) return;
    g_over[0].v = skin_view_new("dish", lv_screen_active(), built, (void *) 0);
    g_over[1].v = skin_view_new("dish_page", lv_screen_active(), built, (void *) (intptr_t) 1);
    g_timer = lv_timer_create(tick, REST_MS, NULL);
    lv_timer_pause(g_timer);
}

/* ---------------- the stored places, commands ---------------- */

int dish_places(const dish_place **list) {
    *list = g_places;
    return g_nplaces;
}

int dish_places_read(void) { return places_read; }

void dish_reload(void) {
    sats_asked = places_read = 0;
    asked_at = 0;
}

const dish_place *dish_place_of(int slot) {
    for (int i = 0; i < g_nplaces; i++)
        if (g_places[i].slot == slot) return &g_places[i];
    return NULL;
}

enum { MOVES = 1, STORES = 2 };
typedef struct {
    int what;
    dish_cb cb;
    void *user;
} command;

static void on_command(void *user, int status, const char *body, size_t len) {
    command *c = user;
    cJSON *j = body && len ? cJSON_ParseWithLength(body, len) : NULL;
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "error");
    const char *err = NULL;
    if (status == 401) err = _("The positioner wants its password: give its address as admin:password@address");
    else if (!status) err = _("The positioner does not answer");
    else if (status < 200 || status >= 300 || !j || cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(j, "success")))
        err = cJSON_IsString(e) ? e->valuestring : _("The positioner refuses this");
    commands++;
    asked_at = 0; /* at once: where it stands now */
    if (err) {
        mt_log("[dish] the positioner refuses (HTTP %d): %s", status, err);
    } else if (c->what == MOVES) {
        have_goal = cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(j, "x"));
        goal_x = (int) jnum(j, "x", 0);
        goal_y = (int) jnum(j, "y", 0);
        if (!st.turning) turning_since = lv_tick_get();
        st.turning = 1; /* (until the first answer says that it stands) */
    } else if (c->what == STORES) {
        sats_asked = places_read = 0;
    }
    if (g_timer) lv_timer_ready(g_timer);
    if (c->cb) c->cb(c->user, err);
    cJSON_Delete(j);
    free(c);
    changed();
}

static command *command_new(int what, dish_cb cb, void *user) {
    command *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->what = what;
    c->cb = cb;
    c->user = user;
    return c;
}

static const char *url_of(const char *path) {
    static char u[200];
    snprintf(u, sizeof(u), "%s%s", g_url, path);
    return u;
}

void dish_goto_slot(int slot, dish_cb cb, void *user) {
    char s[16];
    command *c = command_new(MOVES, cb, user);
    if (!c) return;
    snprintf(s, sizeof(s), "%d", slot);
    hand.on = have_goal = 0;
    mt_log("[dish] to place %d", slot);
    fetch_post(url_of("/api/goto"), on_command, c, "slot", s, NULL);
}

void dish_goto_lon(double lon, dish_cb cb, void *user) {
    char s[24];
    command *c = command_new(MOVES, cb, user);
    if (!c) return;
    snprintf(s, sizeof(s), "%.2f", lon);
    hand.on = have_goal = 0;
    mt_log("[dish] to %s degrees", s);
    fetch_post(url_of("/api/goto"), on_command, c, "lon", s, NULL);
}

void dish_stop(dish_cb cb, void *user) {
    command *c = command_new(0, cb, user);
    if (!c) return;
    hand.on = hand.again = 0;
    mt_log("[dish] stop");
    fetch_post(url_of("/api/stop"), on_command, c, NULL);
}

int dish_arrived(void) {
    if (st.turning) return 0;
    return !have_goal || (abs(st.x - goal_x) <= THERE && abs(st.y - goal_y) <= THERE) ? 1 : -1;
}

int dish_step_size(void) { return STEPS[hand.size]; }
void dish_step_next(void) { hand.size = (hand.size + 1) % (int) (sizeof(STEPS) / sizeof(STEPS[0])); }

static void hand_send(void);

static void on_hand(void *user, const char *err) {
    (void) user;
    hand.busy = 0;
    if (err) hand.on = hand.again = 0;
    if (hand.again) hand_send();
    else if (hand.cb) hand.cb(hand.user, err);
}

static void hand_send(void) {
    char x[16], y[16];
    command *c = command_new(MOVES, on_hand, NULL);
    if (!c) return;
    hand.busy = 1;
    hand.again = 0;
    snprintf(x, sizeof(x), "%d", hand.x);
    snprintf(y, sizeof(y), "%d", hand.y);
    fetch_post(url_of("/api/goto"), on_command, c, "x", x, "y", y, NULL);
}

void dish_step(int east, int north, dish_cb cb, void *user) {
    if (!have_pos) return;
    if (!hand.on) { /* from where it stands, or is going to */
        hand.x = st.turning && st.going ? tx : st.x;
        hand.y = st.turning && st.going ? ty : st.y;
        hand.on = 1;
    }
    hand.x = LV_CLAMP(0, hand.x + east * dish_step_size(), 65535);
    hand.y = LV_CLAMP(0, hand.y + north * dish_step_size(), 65535);
    hand.cb = cb;
    hand.user = user;
    if (hand.busy) hand.again = 1;
    else hand_send();
}

void dish_store(int slot, const char *name, double lon, const dish_place *at, dish_cb cb, void *user) {
    char s[16], l[24], x[16], y[16], hv[16], lr[16];
    command *c = command_new(STORES, cb, user);
    if (!c) return;
    snprintf(s, sizeof(s), "%d", slot);
    snprintf(l, sizeof(l), "%g", lon);
    if (at) {
        snprintf(x, sizeof(x), "%d", at->x);
        snprintf(y, sizeof(y), "%d", at->y);
        snprintf(hv, sizeof(hv), "%d", at->hv);
        snprintf(lr, sizeof(lr), "%d", at->lr);
    }
    mt_log("[dish] stores place %d: %s", slot, at ? "with given counts" : "where the dish stands");
    fetch_post(url_of("/api/satellite"), on_command, c, "slot", s, "name", name, "lon", isnan(lon) ? NULL : l, "x", at ? x : NULL,
               "y", at ? y : NULL, "pol_hv", at && at->hv >= 0 ? hv : NULL, "pol_lr", at && at->lr >= 0 ? lr : NULL, NULL);
}

void dish_delete(int slot, dish_cb cb, void *user) {
    char s[16];
    command *c = command_new(STORES, cb, user);
    if (!c) return;
    snprintf(s, sizeof(s), "%d", slot);
    mt_log("[dish] deletes place %d", slot);
    fetch_post(url_of("/api/satellite/delete"), on_command, c, "slot", s, NULL);
}
