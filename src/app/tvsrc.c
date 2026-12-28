/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE /* memmem */
#include "tvsrc.h"
#include "tvrec.h"
#include "svcsrc.h"
#include "egress.h"
#include "i18n.h"

#include "htsp.h"
#include "log.h"
#include "osd.h"
#include "prefs.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EPG_WINDOW (12 * 3600) /* events pushed this far ahead */
#define PRUNE_S 300            /* clear out expired events every 5 min */
#define KEEP_PAST 7200         /* ... but keep the last 2 h */

/* ---------------- Hash table uint32 -> pointer ---------------- */

typedef struct {
    uint32_t *k;
    void **v;
    size_t cap, n, used; /* used = n + tombstones */
} u32map;

#define TOMB ((void *) 1)

static size_t h32(uint32_t k) {
    k ^= k >> 16;
    k *= 0x7feb352dU;
    k ^= k >> 15;
    k *= 0x846ca68bU;
    k ^= k >> 16;
    return k;
}

static void *map_get(const u32map *m, uint32_t k) {
    if (!m->cap) return NULL;
    for (size_t i = h32(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->v[i]) return NULL;
        if (m->v[i] != TOMB && m->k[i] == k) return m->v[i];
    }
}

static void map_put(u32map *m, uint32_t k, void *v);

static void map_grow(u32map *m) {
    u32map o = *m;
    m->cap = o.cap ? o.cap * 2 : 256;
    while (o.n * 2 > m->cap) m->cap *= 2;
    m->k = calloc(m->cap, sizeof(uint32_t));
    m->v = calloc(m->cap, sizeof(void *));
    m->n = m->used = 0;
    for (size_t i = 0; i < o.cap; i++)
        if (o.v[i] && o.v[i] != TOMB) map_put(m, o.k[i], o.v[i]);
    free(o.k);
    free(o.v);
}

static void map_put(u32map *m, uint32_t k, void *v) {
    if ((m->used + 1) * 10 >= m->cap * 7) map_grow(m);
    size_t tomb = (size_t) -1;
    for (size_t i = h32(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->v[i]) {
            if (tomb != (size_t) -1) i = tomb;
            else m->used++;
            m->k[i] = k;
            m->v[i] = v;
            m->n++;
            return;
        }
        if (m->v[i] == TOMB) {
            if (tomb == (size_t) -1) tomb = i;
        } else if (m->k[i] == k) {
            m->v[i] = v;
            return;
        }
    }
}

static void *map_del(u32map *m, uint32_t k) {
    if (!m->cap) return NULL;
    for (size_t i = h32(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->v[i]) return NULL;
        if (m->v[i] != TOMB && m->k[i] == k) {
            void *v = m->v[i];
            m->v[i] = TOMB;
            m->n--;
            return v;
        }
    }
}

#define MAP_EACH(m, i) for (size_t i = 0; i < (m).cap; i++) if ((m).v[i] && (m).v[i] != TOMB)

/* ---------------- Data state ---------------- */

typedef struct {
    uint32_t id, chid;
    int64_t start, stop;
    char *title, *subtitle, *plot;
    /* for the info window: short text (only if different from plot), image
     * ("imagecache/<n>" or URL), genre (DVB contentType), season/episode */
    char *summary, *image, *onscreen;
    uint16_t genre, year;
    uint8_t age;
    uint16_t season, episode;
    const char *variant; /* event of a regional variant (name owned by the channel), NULL = of the channel */
    uint8_t regional;    /* (in a schedule built) the variants differ here */
} tvev;

typedef struct {
    uint32_t id;
    int num;
    char *name, *icon;
    uint32_t now_id, next_id;
    int dvb;
    int iptv1; /* first service is IPTV (no DVB mux) */
    int radio; /* all its services are radio services (tvh service type "Radio") */
    uint16_t sid[4]; /* service ids of its services (tvh fork: "sid"; DAB: the SId), 0 = none */
    tvev **ev; /* sorted by start */
    int nev, cev;
    /* regional variants (our tvheadend fork): their names, the default one - ev is
     * its schedule -, and the events of all the others that differ from it */
    char **var;
    int nvar;
    char *defvar;
    int64_t vupd, vhave; /* "variantEventsUpdated" from tvh, and of what vev is */
    tvev **vev;
    int nvev;
    tvev *eff; /* the schedule of the variant chosen (copies; the texts belong to ev/vev) */
    int neff, eff_ok;
} tvch;

typedef struct {
    uint32_t id;
    char *name;
    int index;
    uint32_t *mem;
    int nmem;
    char *proxy; /* HbbTV proxy tag (egress.c): egress, not a channel group */
    int internal; /* internal tvh tag (fork extension): never a channel group */
} tvtag;

static int tag_is_group(const tvtag *t) { return !t->proxy && !t->internal; }

typedef struct {
    uint32_t id, event;
    uint32_t chid; /* channel, start and variant: an event of a regional */
    int64_t start; /* variant has no id in tvh */
    char variant[64];
    char state[16];
    char autorec[48];
} tvdvr;

static tvsrc_cfg cfg;
static tvsrc_actions act;
static u32map chans, events, tags, dvrs;
static u32map vevents; /* events of regional variants, by an id of our own */
static tvch **sorted;
static int nsorted, sorted_dirty = 1;
static int synced, played, cur, last;
static int64_t horizon;  /* events known up to here */
static int64_t grid_max; /* end time of the pending fetch-more request */
static int seq_grid = -1, seq_sched = -1, sched_ch;
static int sched_num; /* the schedule shown (recording dialog) is that of this region of the channel */
static char sched_region[64];
static int seq_var = -1; /* getVariantEvents on its way, for var_ch */
static int var_news;     /* ... brought something the EPG has not drawn yet */
static uint32_t var_ch;
static int64_t var_upd;
static time_t pruned_at;

/* the search in the guide of tvh: its text, and the events found, the earliest first */
#define FIND_MAX 200
static char find_text[256];
static int find_all; /* in all the texts, not only in the titles */
static int seq_find = -1;
static struct {
    uint32_t id;
    int seq; /* the event is asked for, -1 = known (or gone) */
} hits[FIND_MAX];
static int nhits, find_wait, find_total; /* listed, events still to come, found in all */
static u32map fevents; /* events found beyond those pushed: they stay out of the schedules, which would get gaps */

static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : NULL;
}

static int jhas(const cJSON *o, const char *k) { return cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(o, k)); }

static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : 0;
}

static void setstr(char **dst, const char *s) {
    if (!s) return;
    free(*dst);
    *dst = strdup(s);
}

/* like setstr, but NULL clears */
static void setstr_c(char **dst, const char *s) {
    free(*dst);
    *dst = s && *s ? strdup(s) : NULL;
}

/* a channel's events: insert sorted / remove */
static void ch_add_ev(tvch *c, tvev *e) {
    if (!c) return;
    c->eff_ok = 0;
    if (c->nev == c->cev) {
        int n = c->cev ? c->cev * 2 : 16;
        tvev **p = realloc(c->ev, (size_t) n * sizeof(*p));
        if (!p) return;
        c->ev = p;
        c->cev = n;
    }
    int lo = 0, hi = c->nev;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (c->ev[mid]->start < e->start) lo = mid + 1;
        else hi = mid;
    }
    memmove(c->ev + lo + 1, c->ev + lo, (size_t) (c->nev - lo) * sizeof(*c->ev));
    c->ev[lo] = e;
    c->nev++;
}

static void ch_del_ev(tvch *c, tvev *e) {
    if (!c) return;
    c->eff_ok = 0;
    for (int i = 0; i < c->nev; i++)
        if (c->ev[i] == e) {
            memmove(c->ev + i, c->ev + i + 1, (size_t) (c->nev - i - 1) * sizeof(*c->ev));
            c->nev--;
            return;
        }
}

static void ev_free(tvev *e) {
    free(e->title);
    free(e->subtitle);
    free(e->plot);
    free(e->summary);
    free(e->image);
    free(e->onscreen);
    free(e);
}

/* texts and details of an event */
static void ev_texts(tvev *e, const cJSON *j) {
    setstr(&e->title, jstr(j, "title"));
    setstr(&e->subtitle, jstr(j, "subtitle"));
    /* description, otherwise summary; the
     * summary additionally if it says something different */
    const char *plot = jstr(j, "description"), *sum = jstr(j, "summary");
    setstr(&e->plot, plot ? plot : sum);
    setstr_c(&e->summary, plot && sum && strcmp(plot, sum) ? sum : NULL);
    setstr_c(&e->image, jstr(j, "image"));
    setstr_c(&e->onscreen, jstr(j, "episodeOnscreen"));
    e->genre = jhas(j, "contentType") ? (uint16_t) jnum(j, "contentType") : 0;
    e->year = jhas(j, "copyrightYear") ? (uint16_t) jnum(j, "copyrightYear") : 0;
    e->age = jhas(j, "ageRating") ? (uint8_t) jnum(j, "ageRating") : 0;
    e->season = jhas(j, "seasonNumber") ? (uint16_t) jnum(j, "seasonNumber") : 0;
    e->episode = jhas(j, "episodeNumber") ? (uint16_t) jnum(j, "episodeNumber") : 0;
}

static void ev_apply(const cJSON *j) {
    uint32_t id = (uint32_t) jnum(j, "eventId");
    if (!id) return;
    tvev *e = map_get(&events, id);
    int isnew = !e;
    if (isnew) {
        e = calloc(1, sizeof(*e));
        if (!e) return;
        e->id = id;
    }
    uint32_t chid = jhas(j, "channelId") ? (uint32_t) jnum(j, "channelId") : e->chid;
    int64_t start = jhas(j, "start") ? (int64_t) jnum(j, "start") : e->start;
    int relink = !isnew && (chid != e->chid || start != e->start);
    if (relink) ch_del_ev(map_get(&chans, e->chid), e);
    e->chid = chid;
    e->start = start;
    if (jhas(j, "stop")) e->stop = (int64_t) jnum(j, "stop");
    ev_texts(e, j);
    if (isnew) map_put(&events, id, e);
    tvch *c = map_get(&chans, chid);
    if (isnew || relink) ch_add_ev(c, e);
    else if (c) c->eff_ok = 0;
}

/* ---------------- Regional variants ----------------
 * The schedule of the channel is that of its default variant; the other
 * variants come as what differs from it (getVariantEvents: other start or
 * title). The schedule of a variant follows from both: where an event of the
 * channel starts within an event of the variant, the variant does not have it;
 * where such an event starts before it ends, it ends there. */

/* the name as the channel has it, NULL = it has no such variant */
static const char *ch_variant(const tvch *c, const char *name) {
    for (int i = 0; i < c->nvar; i++)
        if (!strcmp(c->var[i], name)) return c->var[i];
    return NULL;
}

/* the variant chosen on this TV, NULL = the default */
static const char *ch_chosen(const tvch *c) {
    if (!c->nvar) return NULL;
    char key[32];
    snprintf(key, sizeof(key), "variant.%d", c->num);
    const cJSON *v = prefs_get(key);
    return cJSON_IsString(v) ? ch_variant(c, v->valuestring) : NULL;
}

static int ev_covers(const tvev *e, int64_t t) { return e->start <= t && t < e->stop; }

static int cmp_ev(const void *a, const void *b) {
    const tvev *x = a, *y = b;
    return x->start != y->start ? (x->start < y->start ? -1 : 1) : (x->id < y->id ? -1 : x->id > y->id);
}

/* the schedule of a variant (NULL or the default one: of the channel), copies
 * whose texts belong to ev/vev; free() by the caller */
static tvev *variant_sched(const tvch *c, const char *variant, int *count) {
    int other = variant && c->defvar && strcmp(variant, c->defvar);
    tvev *o = malloc(sizeof(*o) * (size_t) (c->nev + c->nvev + 1));
    int n = 0;
    for (int i = 0; o && i < c->nev; i++) {
        tvev x = *c->ev[i];
        int gone = 0;
        x.regional = 0;
        for (int k = 0; k < c->nvev && !gone; k++) {
            const tvev *v = c->vev[k];
            int covers = ev_covers(v, x.start);
            x.regional |= covers;
            if (!other || strcmp(v->variant, variant)) continue;
            if (covers) gone = 1;
            else if (v->start > x.start && v->start < x.stop) x.stop = v->start;
        }
        if (!gone) o[n++] = x;
    }
    for (int k = 0; o && other && k < c->nvev; k++)
        if (!strcmp(c->vev[k]->variant, variant)) {
            o[n] = *c->vev[k];
            o[n++].regional = 1;
        }
    if (o && other) qsort(o, (size_t) n, sizeof(*o), cmp_ev);
    *count = n;
    return o;
}

/* the schedule shown for a channel: number of events, then each */
static int sched_n(const tvch *cc) {
    tvch *c = (tvch *) cc;
    if (!c->nvar) return c->nev;
    if (!c->eff_ok) {
        free(c->eff);
        c->eff = variant_sched(c, ch_chosen(c), &c->neff);
        c->eff_ok = 1;
    }
    return c->neff;
}

static const tvev *sched_at(const tvch *c, int i) { return c->nvar ? &c->eff[i] : c->ev[i]; }

/* an event by its id, as the schedule shown has it */
static const tvev *ev_by_id(uint32_t id) {
    const tvev *e = map_get(&events, id);
    if (!e) e = map_get(&vevents, id);
    if (!e) e = map_get(&fevents, id);
    const tvch *c = e ? map_get(&chans, e->chid) : NULL;
    for (int i = 0; c && c->nvar && i < sched_n(c); i++)
        if (sched_at(c, i)->id == id) return sched_at(c, i);
    return e;
}

static void vev_clear(tvch *c) {
    for (int i = 0; i < c->nvev; i++) {
        map_del(&vevents, c->vev[i]->id);
        ev_free(c->vev[i]);
    }
    free(c->vev);
    c->vev = NULL;
    c->nvev = 0;
    c->eff_ok = 0;
}

static void variants_clear(tvch *c) {
    vev_clear(c);
    for (int i = 0; i < c->nvar; i++) free(c->var[i]);
    free(c->var);
    free(c->defvar);
    free(c->eff);
    c->var = NULL;
    c->defvar = NULL;
    c->eff = NULL;
    c->nvar = c->neff = c->eff_ok = 0;
    c->vhave = 0;
}

/* names and default from channelAdd/channelUpdate; 1 = changed */
static int variants_apply(tvch *c, const cJSON *j) {
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(j, "variants"), *x;
    const char *def = jstr(j, "variant");
    int n = def && cJSON_IsArray(l) ? cJSON_GetArraySize(l) : 0, same = n == c->nvar, i = 0;
    c->vupd = (int64_t) jnum(j, "variantEventsUpdated");
    if (same && n) {
        same = !strcmp(def, c->defvar);
        cJSON_ArrayForEach(x, l) {
            same = same && cJSON_IsString(x) && !strcmp(x->valuestring, c->var[i]);
            i++;
        }
    }
    if (same) return 0;
    variants_clear(c);
    c->var = n ? calloc((size_t) n, sizeof(char *)) : NULL;
    if (!c->var) return 1;
    cJSON_ArrayForEach(x, l) c->var[c->nvar++] = strdup(cJSON_IsString(x) ? x->valuestring : "");
    c->defvar = strdup(def);
    return 1;
}

/* An id of our own for an event of a variant: the same again when it comes
 * again, out of the way of those of tvh (that count from 1) */
static uint32_t vev_id(const tvev *e) {
    uint32_t h = h32(e->chid) ^ (uint32_t) e->start;
    for (const char *p = e->variant; *p; p++) h = (h ^ (unsigned char) *p) * 16777619U;
    h = 0x40000000U | (h & 0x3FFFFFFFU);
    while (map_get(&vevents, h)) h = 0x40000000U | ((h + 1) & 0x3FFFFFFFU);
    return h;
}

/* reply to getVariantEvents: all of the channel */
static void vev_apply(tvch *c, const cJSON *j) {
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(j, "events"), *x;
    int n = cJSON_GetArraySize(l);
    vev_clear(c);
    c->vev = n ? calloc((size_t) n, sizeof(*c->vev)) : NULL;
    cJSON_ArrayForEach(x, l) {
        const char *v = jstr(x, "variant");
        const char *name = NULL;
        for (int i = 0; v && i < c->nvar; i++)
            if (!strcmp(c->var[i], v)) name = c->var[i];
        tvev *e = c->vev && name ? calloc(1, sizeof(*e)) : NULL;
        if (!e) continue;
        e->chid = c->id;
        e->variant = name;
        e->start = (int64_t) jnum(x, "start");
        e->stop = (int64_t) jnum(x, "stop");
        ev_texts(e, x);
        e->id = vev_id(e);
        map_put(&vevents, e->id, e);
        c->vev[c->nvev++] = e;
    }
    mt_log("[tvsrc] %s: %d events of its regional variants differ", c->name ? c->name : "", c->nvev);
}

/* one channel at a time, the one on first */
static void vev_request(void) {
    if (!synced || seq_var >= 0) return;
    const tvch *w = NULL;
    MAP_EACH(chans, i) {
        const tvch *c = chans.v[i];
        if (c->nvar && c->vupd != c->vhave && (!w || c->num == cur)) w = c;
    }
    if (!w) return;
    cJSON *a = cJSON_CreateObject();
    cJSON_AddNumberToObject(a, "channelId", w->id);
    seq_var = htsp_request("getVariantEvents", a);
    cJSON_Delete(a);
    var_ch = w->id;
    var_upd = w->vupd;
}

static void ev_delete(uint32_t id) {
    tvev *e = map_del(&events, id);
    if (!e) return;
    ch_del_ev(map_get(&chans, e->chid), e);
    ev_free(e);
}

/* "network/mux/service": DVB if one part is a frequency (578MHz, 11302.75H,
 * 12341V) - IPTV muxes are named after their source */
static int svc_is_dvb(const char *name) {
    const char *p = name;
    while (p && *p) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t) (e - p) : strlen(p);
        size_t i = 0, digits = 0;
        while (i < n && ((p[i] >= '0' && p[i] <= '9') || p[i] == '.')) digits += p[i++] != '.';
        if (digits && ((n - i == 3 && (!strncmp(p + i, "MHz", 3) || !strncmp(p + i, "kHz", 3))) ||
                       (n - i == 1 && strchr("HVLR", p[i]))))
            return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}

static void ch_apply(const cJSON *j) {
    uint32_t id = (uint32_t) jnum(j, "channelId");
    if (!id) return;
    tvch *c = map_get(&chans, id);
    if (!c) {
        c = calloc(1, sizeof(*c));
        if (!c) return;
        c->id = id;
        map_put(&chans, id, c);
        /* link in events that arrived before the channel (resync) */
        MAP_EACH(events, i) {
            tvev *e = events.v[i];
            if (e->chid == id) ch_add_ev(c, e);
        }
    }
    if (jhas(j, "channelNumber")) {
        c->num = (int) jnum(j, "channelNumber");
        sorted_dirty = 1;
    }
    setstr(&c->name, jstr(j, "channelName"));
    setstr(&c->icon, jstr(j, "channelIcon"));
    if (jhas(j, "eventId")) c->now_id = (uint32_t) jnum(j, "eventId");
    if (jhas(j, "nextEventId")) c->next_id = (uint32_t) jnum(j, "nextEventId");
    const cJSON *sv = cJSON_GetObjectItemCaseSensitive(j, "services");
    if (cJSON_IsArray(sv)) {
        c->dvb = 0;
        int nsv = 0, nradio = 0;
        const cJSON *s;
        memset(c->sid, 0, sizeof(c->sid));
        cJSON_ArrayForEach(s, sv) {
            const char *n = jstr(s, "name");
            const char *ty = jstr(s, "type");
            if (n && svc_is_dvb(n)) c->dvb = 1;
            if (nsv < 4 && jhas(s, "sid")) c->sid[nsv] = (uint16_t) jnum(s, "sid");
            nsv++;
            if (ty && !strcmp(ty, "Radio")) nradio++;
        }
        c->radio = nsv > 0 && nradio == nsv;
        const char *n0 = jstr(cJSON_GetArrayItem(sv, 0), "name");
        c->iptv1 = n0 && !svc_is_dvb(n0);
        variants_apply(c, j);
    }
}

static void ch_delete(uint32_t id) {
    tvch *c = map_del(&chans, id);
    if (!c) return;
    for (int i = 0; i < c->nev; i++) {
        map_del(&events, c->ev[i]->id);
        ev_free(c->ev[i]);
    }
    variants_clear(c);
    free(c->ev);
    free(c->name);
    free(c->icon);
    free(c);
    sorted_dirty = 1;
}

static void tag_apply(const cJSON *j) {
    uint32_t id = (uint32_t) jnum(j, "tagId");
    if (!id) return;
    tvtag *t = map_get(&tags, id);
    if (!t) {
        t = calloc(1, sizeof(*t));
        if (!t) return;
        t->id = id;
        map_put(&tags, id, t);
    }
    setstr(&t->name, jstr(j, "tagName"));
    /* tagAdd/tagUpdate carry the whole tag: without tagInternal it is not (or no longer) internal */
    if (cJSON_GetObjectItemCaseSensitive(j, "tagName")) t->internal = jnum(j, "tagInternal") != 0;
    if (cJSON_GetObjectItemCaseSensitive(j, "tagName") || cJSON_GetObjectItemCaseSensitive(j, "tagIcon")) {
        free(t->proxy);
        t->proxy = egress_tag_proxy(t->name, jstr(j, "tagIcon"));
    }
    if (jhas(j, "tagIndex")) t->index = (int) jnum(j, "tagIndex");
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(j, "members");
    if (cJSON_IsArray(m)) {
        free(t->mem);
        t->nmem = 0;
        t->mem = malloc(sizeof(uint32_t) * (size_t) (cJSON_GetArraySize(m) + 1));
        const cJSON *x;
        cJSON_ArrayForEach(x, m) if (t->mem && cJSON_IsNumber(x)) t->mem[t->nmem++] = (uint32_t) x->valuedouble;
    }
}

static void tag_free(tvtag *t) {
    free(t->name);
    free(t->proxy);
    free(t->mem);
    free(t);
}

/* channels of the HbbTV proxy tags to egress.c (channel name -> egress) */
static void proxy_tags_push(void) {
    size_t cap = 0;
    MAP_EACH(tags, i) if (((tvtag *) tags.v[i])->proxy) cap += (size_t) ((tvtag *) tags.v[i])->nmem;
    const char **cn = cap ? malloc(cap * sizeof(*cn)) : NULL, **pv = cap ? malloc(cap * sizeof(*pv)) : NULL;
    int n = 0;
    MAP_EACH(tags, i) {
        const tvtag *t = tags.v[i];
        if (!t->proxy) continue;
        int k = 0;
        for (int m = 0; cn && pv && m < t->nmem; m++) {
            const tvch *c = map_get(&chans, t->mem[m]);
            if (!c || !c->name) continue;
            cn[n] = c->name;
            pv[n++] = t->proxy;
            k++;
        }
        mt_log("[tvsrc] proxy tag '%s': %s, %d channel(s)", t->name ? t->name : "", t->proxy[0] ? t->proxy : "direct", k);
    }
    egress_set_tag_rules(cn, pv, n);
    free(cn);
    free(pv);
}

/* 1 = the EPG shows something else with it. A running recording sends its
 * size every few seconds, that is nothing to draw the EPG again for */
static int dvr_apply(const cJSON *j) {
    uint32_t id = (uint32_t) jnum(j, "id");
    if (!id) return 0;
    tvdvr *d = map_get(&dvrs, id), old = {0};
    if (d) old = *d;
    else {
        d = calloc(1, sizeof(*d));
        if (!d) return 0;
        d->id = id;
        map_put(&dvrs, id, d);
    }
    if (jhas(j, "eventId")) d->event = (uint32_t) jnum(j, "eventId");
    if (jhas(j, "channel")) d->chid = (uint32_t) jnum(j, "channel");
    if (jhas(j, "start")) d->start = (int64_t) jnum(j, "start");
    if (jstr(j, "variant")) snprintf(d->variant, sizeof(d->variant), "%s", jstr(j, "variant"));
    const char *s = jstr(j, "state");
    if (s) snprintf(d->state, sizeof(d->state), "%s", s);
    s = jstr(j, "autorecId");
    if (s) snprintf(d->autorec, sizeof(d->autorec), "%s", s);
    return old.id != d->id || old.event != d->event || old.chid != d->chid || old.start != d->start ||
           strcmp(old.variant, d->variant) != 0 || strcmp(old.state, d->state) != 0 ||
           strcmp(old.autorec, d->autorec) != 0;
}

/* forget what the search found (not what it looks for) */
static void find_clear(void) {
    MAP_EACH(fevents, i) ev_free(fevents.v[i]);
    free(fevents.k);
    free(fevents.v);
    memset(&fevents, 0, sizeof(fevents));
    seq_find = -1;
    nhits = find_wait = find_total = 0;
}

/* the connection is gone: what was asked on it stays without a reply */
static void requests_lost(void) {
    seq_grid = seq_sched = seq_var = -1;
    find_clear(); /* (asked again after the next sync) */
}

static void clear_all(void) {
    MAP_EACH(chans, i) ch_delete(chans.k[i]);
    MAP_EACH(events, i) ev_free(events.v[i]); /* without a channel */
    MAP_EACH(tags, i) tag_free(tags.v[i]);
    MAP_EACH(dvrs, i) free(dvrs.v[i]);
    u32map *maps[] = {&chans, &events, &tags, &dvrs, &vevents};
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
        free(maps[i]->k);
        free(maps[i]->v);
        memset(maps[i], 0, sizeof(u32map));
    }
    sorted_dirty = 1;
    horizon = 0;
    requests_lost();
}

static int cmp_num(const void *a, const void *b) {
    const tvch *x = *(tvch *const *) a, *y = *(tvch *const *) b;
    return x->num != y->num ? (x->num < y->num ? -1 : 1) : (x->id < y->id ? -1 : x->id > y->id);
}

static void sort_channels(void) {
    if (!sorted_dirty) return;
    free(sorted);
    sorted = malloc(sizeof(tvch *) * (chans.n + 1));
    nsorted = 0;
    MAP_EACH(chans, i) if (sorted) sorted[nsorted++] = chans.v[i];
    if (sorted) qsort(sorted, (size_t) nsorted, sizeof(*sorted), cmp_num);
    sorted_dirty = 0;
}

static tvch *ch_by_num(int num) {
    sort_channels();
    int lo = 0, hi = nsorted - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (sorted[mid]->num == num) return sorted[mid];
        if (sorted[mid]->num < num) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

/* ---------------- Messages to the app ---------------- */

/* logo directly from tvh's image cache (channelIcon "imagecache/<n>"); the UI
 * trims the border when loading (ui.c) */
static void icon_url(const tvch *c, char *out, size_t n) {
    out[0] = 0;
    if (!c->icon || !c->icon[0]) return;
    if (!strncmp(c->icon, "http://", 7)) snprintf(out, n, "%s", c->icon);
    else if (!strstr(c->icon, "://")) snprintf(out, n, "http://%s:%d/%s", cfg.tvh_host, cfg.http_port, c->icon);
}

/* the same variant of the channel ("" or NULL = its default; so is a name the
 * channel does not have, as tvh records the default one for it) */
static int same_variant(uint32_t chid, const char *a, const char *b) {
    const tvch *c = map_get(&chans, chid);
    const char *def = c && c->defvar ? c->defvar : "";
    if (c && a && *a && !ch_variant(c, a)) a = def;
    if (c && b && *b && !ch_variant(c, b)) b = def;
    return !strcmp(a && *a ? a : def, b && *b ? b : def);
}

/* the timer of an event; region: only one that records this region (an event
 * that all regions share can have one for each), "" = the default one, NULL = any */
static const tvdvr *dvr_for(const tvev *e, const char *region) {
    MAP_EACH(dvrs, i) {
        const tvdvr *d = dvrs.v[i];
        int same = e->variant ? d->chid == e->chid && d->start == e->start && !strcmp(d->variant, e->variant)
                              : d->event == e->id && (!region || same_variant(e->chid, d->variant, region));
        if (same && (!strcmp(d->state, "scheduled") || !strcmp(d->state, "recording"))) return d;
    }
    return NULL;
}

static cJSON *broadcast(const tvev *e, const char *region) {
    cJSON *b = cJSON_CreateObject();
    cJSON_AddNumberToObject(b, "id", e->id);
    cJSON_AddStringToObject(b, "title", e->title ? e->title : "");
    cJSON_AddStringToObject(b, "subtitle", e->subtitle ? e->subtitle : "");
    cJSON_AddStringToObject(b, "plot", e->plot ? e->plot : "");
    cJSON_AddNumberToObject(b, "start", (double) e->start);
    cJSON_AddNumberToObject(b, "stop", (double) e->stop);
    cJSON_AddBoolToObject(b, "regional", e->regional);
    const tvdvr *d = dvr_for(e, region);
    if (d) {
        cJSON_AddStringToObject(b, "rec", d->state);
        cJSON_AddBoolToObject(b, "series", d->autorec[0] != 0);
        cJSON_AddNumberToObject(b, "timerId", d->id);
        if (d->autorec[0]) cJSON_AddStringToObject(b, "autorecId", d->autorec);
        else cJSON_AddNullToObject(b, "autorecId");
    } else {
        cJSON_AddNullToObject(b, "rec");
        cJSON_AddBoolToObject(b, "series", 0);
        cJSON_AddNullToObject(b, "timerId");
        cJSON_AddNullToObject(b, "autorecId");
    }
    return b;
}

/* current and next event */
static void now_next(const tvch *c, const tvev **now, const tvev **next) {
    time_t t = time(NULL);
    *now = *next = NULL;
    int count = sched_n(c);
    for (int i = 0; i < count && !*now; i++)
        if (c->now_id && sched_at(c, i)->id == c->now_id && ev_covers(sched_at(c, i), t)) *now = sched_at(c, i);
    for (int i = 0; i < count && !*now; i++)
        if (ev_covers(sched_at(c, i), t)) *now = sched_at(c, i);
    for (int i = 0; i < count; i++)
        if (sched_at(c, i)->start >= (*now ? (*now)->stop : t)) {
            *next = sched_at(c, i);
            break;
        }
}

static void fill_event(const tvev *e, tvsrc_event *out) {
    memset(out, 0, sizeof(*out));
    out->id = e->id;
    out->start = e->start;
    out->stop = e->stop;
    out->title = e->title ? e->title : "";
    out->subtitle = e->subtitle ? e->subtitle : "";
    out->text = e->plot ? e->plot : "";
    out->summary = e->summary ? e->summary : "";
    out->onscreen = e->onscreen ? e->onscreen : "";
    out->genre = e->genre;
    out->year = e->year;
    out->age = e->age;
    out->season = e->season;
    out->episode = e->episode;
    out->regional = e->regional;
    /* image like the logos: "imagecache/<n>" from tvh's web server, otherwise the URL */
    if (e->image) {
        if (!strncmp(e->image, "http://", 7) || !strncmp(e->image, "https://", 8))
            snprintf(out->image, sizeof(out->image), "%s", e->image);
        else if (!strstr(e->image, "://"))
            snprintf(out->image, sizeof(out->image), "http://%s:%d/%s", cfg.tvh_host, cfg.http_port,
                     e->image[0] == '/' ? e->image + 1 : e->image);
    }
}

int tvsrc_event_info(int num, int next, tvsrc_event *out) {
    memset(out, 0, sizeof(*out));
    const tvch *c = ch_by_num(num);
    if (!c) return 0;
    const tvev *n, *x;
    now_next(c, &n, &x);
    const tvev *e = next ? x : n;
    if (!e) return 0;
    fill_event(e, out);
    return 1;
}

/* ---------------- For Kodi/Kore (kodi.c) ---------------- */

static int cmp_tag(const void *a, const void *b); /* further below (grid) */

int tvsrc_groups(uint32_t *ids, const char **names, int max) {
    const tvtag **v = tags.n ? malloc(sizeof(tvtag *) * tags.n) : NULL;
    int n = 0;
    MAP_EACH(tags, i) if (v && tag_is_group(tags.v[i])) v[n++] = tags.v[i];
    if (n > 1) qsort(v, (size_t) n, sizeof(*v), cmp_tag);
    int k = 0;
    for (int i = 0; i < n && k < max; i++, k++) {
        ids[k] = v[i]->id;
        names[k] = v[i]->name ? v[i]->name : "";
    }
    free(v);
    return k;
}

int tvsrc_group_name(uint32_t tag, char *out, size_t n) {
    const tvtag *t = map_get(&tags, tag);
    if (!t) return 0;
    snprintf(out, n, "%s", t->name ? t->name : "");
    return 1;
}

int tvsrc_channels_kind(uint32_t tag, int radio, int *nums, int max) {
    sort_channels();
    const tvtag *t = tag ? map_get(&tags, tag) : NULL;
    if (tag && !t) return 0;
    int k = 0;
    for (int i = 0; i < nsorted; i++) {
        const tvch *c = sorted[i];
        if (!c->radio != !radio) continue;
        int in = !t;
        for (int m = 0; t && m < t->nmem && !in; m++) in = t->mem[m] == c->id;
        if (!in) continue;
        if (k < max) nums[k] = c->num;
        k++;
    }
    return k;
}

int tvsrc_channel_by_sid(unsigned sid) {
    if (!sid) return 0;
    int best = 0;
    MAP_EACH(chans, i) {
        const tvch *c = chans.v[i];
        if (!c->radio || !c->num) continue;
        for (int k = 0; k < 4; k++)
            if (c->sid[k] == sid && (!best || c->num < best)) best = c->num;
    }
    return best;
}

int tvsrc_channel_radio(int num) {
    const tvch *c = ch_by_num(num);
    return c && c->radio;
}

int tvsrc_channel_meta(int num, char *name, size_t nn, char *icon, size_t ni) {
    const tvch *c = ch_by_num(num);
    if (!c) return 0;
    if (name) snprintf(name, nn, "%s", c->name ? c->name : "");
    if (icon) icon_url(c, icon, ni);
    return 1;
}

int tvsrc_events(int num, tvsrc_event *out, int max) {
    const tvch *c = ch_by_num(num);
    if (!c) return 0;
    int k = 0;
    int count = sched_n(c);
    for (int i = 0; i < count && k < max; i++) fill_event(sched_at(c, i), &out[k++]);
    return k;
}

int tvsrc_event_by_id(uint32_t id, tvsrc_event *out, int *num) {
    const tvev *e = ev_by_id(id);
    if (!e) return 0;
    const tvch *c = map_get(&chans, e->chid);
    if (num) *num = c ? c->num : 0;
    fill_event(e, out);
    return 1;
}

static void epg_of(const tvev *e, int with_plot, epg_entry *o) {
    memset(o, 0, sizeof(*o));
    if (!e) return;
    snprintf(o->title, sizeof(o->title), "%s", e->title ? e->title : "");
    snprintf(o->subtitle, sizeof(o->subtitle), "%s", e->subtitle ? e->subtitle : "");
    if (with_plot) snprintf(o->plot, sizeof(o->plot), "%s", e->plot ? e->plot : "");
    o->start = (long) e->start;
    o->stop = (long) e->stop;
}

static void now_next_of(const tvch *c, epg_entry *now, epg_entry *next) {
    const tvev *n, *x;
    now_next(c, &n, &x);
    epg_of(n, 1, now);
    epg_of(x, 0, next);
}

static void save_state(void) {
    prefs_set("tv.channel", cJSON_CreateNumber(cur));
    prefs_set("tv.last", cJSON_CreateNumber(last));
}

uint32_t tvsrc_status_channel(int num) {
    tvch *c = ch_by_num(num);
    return c && c->dvb && !c->iptv1 ? c->id : 0;
}

/* add a parameter to a URL, percent-encoded */
static void url_param(char *url, size_t n, const char *name, const char *val) {
    size_t o = strlen(url);
    o += (size_t) snprintf(url + o, n - o, "%c%s=", strchr(url, '?') ? '&' : '?', name);
    for (const unsigned char *p = (const unsigned char *) val; *p && o + 4 < n; p++) {
        int plain = (*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                    strchr("-_.", *p);
        o += (size_t) snprintf(url + o, n - o, plain ? "%c" : "%%%02X", *p);
    }
}

static void play(int num, int initial) {
    tvch *c = ch_by_num(num);
    if (!c) {
        char t[64];
        snprintf(t, sizeof(t), _("Channel %d does not exist"), num);
        osd_message(t, 3000, 0);
        return;
    }
    if (num != cur) {
        if (cur) last = cur;
        cur = num;
        save_state();
    }
    tvsrc_play_info p;
    char url[1200], icon[1200];
    snprintf(url, sizeof(url), "htsp://%s:%d/%u", cfg.tvh_host, cfg.htsp_port, c->id);
    /* radio: a profile of its own - one that makes PCM-able FLAC of the AAC
     * of DAB+, which the TV does not decode */
    if (c->radio && cfg.radio_profile[0])
        snprintf(url + strlen(url), sizeof(url) - strlen(url), "?profile=%s", cfg.radio_profile);
    const char *variant = ch_chosen(c);
    if (variant) url_param(url, sizeof(url), "variant", variant);
    icon_url(c, icon, sizeof(icon));
    p.channel = c->num;
    p.name = c->name ? c->name : "";
    p.url = url;
    p.icon = icon;
    p.initial = initial;
    p.variant = variant ? variant : "";
    now_next_of(c, &p.now, &p.next);
    mt_log("[tvsrc] play %d %s%s%s%s", c->num, c->name ? c->name : "", variant ? ", variant " : "",
           variant ? variant : "", initial ? " (startup)" : "");
    if (act.play) act.play(&p);
}

static void step(int dir) {
    sort_channels();
    if (!nsorted) return;
    int idx = -1;
    for (int i = 0; i < nsorted; i++)
        if (sorted[i]->num == cur) idx = i;
    int next = idx < 0 ? 0 : (idx + dir + nsorted) % nsorted;
    play(sorted[next]->num, 0);
}

static void send_now_next(void) {
    tvch *c = ch_by_num(cur);
    if (!c || !act.now_next) return;
    epg_entry now, next;
    now_next_of(c, &now, &next);
    act.now_next(&now, &next);
}

/* groups or recording markers changed: reload the open EPG */
static void send_groups(void) {
    if (act.groups_changed) act.groups_changed();
}

static cJSON *grid_row(const tvch *c, int64_t ws, int64_t we) {
    char icon[1200];
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "id", c->num);
    cJSON_AddStringToObject(r, "name", c->name ? c->name : "");
    icon_url(c, icon, sizeof(icon));
    cJSON_AddStringToObject(r, "icon", icon);
    const char *variant = ch_chosen(c);
    if (variant) cJSON_AddStringToObject(r, "variant", variant);
    if (c->nvar) cJSON_AddNumberToObject(r, "regions", c->nvar);
    cJSON *b = cJSON_AddArrayToObject(r, "broadcasts");
    int count = sched_n(c);
    for (int i = 0; i < count; i++) {
        const tvev *e = sched_at(c, i);
        if (e->start >= we) break;
        if (e->stop > ws) cJSON_AddItemToArray(b, broadcast(e, variant ? variant : ""));
    }
    return r;
}

static int cmp_tag(const void *a, const void *b) {
    const tvtag *x = *(tvtag *const *) a, *y = *(tvtag *const *) b;
    return x->index != y->index ? (x->index < y->index ? -1 : 1) : (x->id < y->id ? -1 : x->id > y->id);
}

/* groupid "groups": groups by tagIndex, within them by
 * number; channels without a group at the end under "Other channels" */
static void send_grid(int64_t ws, int64_t dur) {
    int64_t we = ws + dur;
    sort_channels();
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "groupid", "groups");
    cJSON *groups = cJSON_AddArrayToObject(j, "groups");
    cJSON_AddNumberToObject(j, "start", (double) ws);
    cJSON_AddNumberToObject(j, "duration", (double) dur);
    cJSON_AddNumberToObject(j, "currentChannel", cur);
    cJSON *rows = cJSON_AddArrayToObject(j, "channels");
    tvtag **tl = malloc(sizeof(tvtag *) * (tags.n + 1));
    size_t nt = 0;
    MAP_EACH(tags, i) if (tl && tag_is_group(tags.v[i])) tl[nt++] = tags.v[i];
    if (tl) qsort(tl, nt, sizeof(*tl), cmp_tag);
    u32map grouped = {0};
    int nrows = 0;
    for (size_t t = 0; tl && t < nt; t++) {
        int start = nrows;
        for (int i = 0; i < nsorted; i++) { /* members in number order */
            const tvch *c = sorted[i];
            int member = 0;
            for (int m = 0; m < tl[t]->nmem && !member; m++) member = tl[t]->mem[m] == c->id;
            if (!member) continue;
            cJSON_AddItemToArray(rows, grid_row(c, ws, we));
            map_put(&grouped, c->id, (void *) c);
            nrows++;
        }
        if (nrows == start) continue;
        char id[16];
        snprintf(id, sizeof(id), "%u", tl[t]->id);
        cJSON *g = cJSON_CreateObject();
        cJSON_AddStringToObject(g, "id", id);
        cJSON_AddStringToObject(g, "label", tl[t]->name ? tl[t]->name : "");
        cJSON_AddNumberToObject(g, "start", start);
        cJSON_AddItemToArray(groups, g);
    }
    int start = nrows;
    for (int i = 0; i < nsorted; i++) {
        if (map_get(&grouped, sorted[i]->id)) continue;
        cJSON_AddItemToArray(rows, grid_row(sorted[i], ws, we));
        nrows++;
    }
    if (nrows > start) {
        cJSON *g = cJSON_CreateObject();
        cJSON_AddStringToObject(g, "id", "other");
        cJSON_AddStringToObject(g, "label", "Other channels");
        cJSON_AddNumberToObject(g, "start", start);
        cJSON_AddItemToArray(groups, g);
    }
    free(grouped.k);
    free(grouped.v);
    free(tl);
    if (act.grid) act.grid(j);
    else cJSON_Delete(j);
}

static void send_schedule(int num) {
    tvch *c = ch_by_num(num);
    if (!c) return;
    char icon[1200];
    time_t t = time(NULL);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "channel", c->num);
    cJSON_AddStringToObject(j, "name", c->name ? c->name : "");
    icon_url(c, icon, sizeof(icon));
    cJSON_AddStringToObject(j, "icon", icon);
    const char *variant = ch_chosen(c), *region = num == sched_num ? ch_variant(c, sched_region) : NULL;
    if (region) variant = region;
    if (variant) cJSON_AddStringToObject(j, "variant", variant);
    cJSON *b = cJSON_AddArrayToObject(j, "broadcasts");
    int n = 0, count = 0;
    tvev *s = region ? variant_sched(c, region, &count) : NULL;
    if (!s) count = sched_n(c);
    for (int i = 0; i < count && n < 12; i++) {
        const tvev *e = s ? &s[i] : sched_at(c, i);
        if (e->stop <= t) continue;
        if (e->start > t + 24 * 3600) break;
        cJSON_AddItemToArray(b, broadcast(e, variant ? variant : ""));
        n++;
    }
    free(s);
    if (act.schedule) act.schedule(j);
    else cJSON_Delete(j);
}

/* fetch more events (all channels or one) */
static int get_events(uint32_t chid, int64_t max_time) {
    cJSON *a = cJSON_CreateObject();
    if (chid) cJSON_AddNumberToObject(a, "channelId", chid);
    cJSON_AddNumberToObject(a, "maxTime", (double) max_time);
    int seq = htsp_request("getEvents", a);
    cJSON_Delete(a);
    return seq;
}

/* ---------------- Search ----------------
 * tvh looks through its whole guide (epgQuery). It names the events found, and only the first ones are asked for:
 * a short word is in thousands of them. */

static void send_found(const char *error) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "text", find_text);
    cJSON_AddNumberToObject(j, "total", find_total);
    if (error) cJSON_AddStringToObject(j, "error", error);
    cJSON *l = cJSON_AddArrayToObject(j, "events");
    time_t now = time(NULL);
    for (int i = 0; i < nhits; i++) {
        const tvev *e = ev_by_id(hits[i].id);
        const tvch *c = e ? map_get(&chans, e->chid) : NULL;
        if (!c || e->stop <= now) continue;
        const char *variant = ch_chosen(c);
        char icon[1200];
        cJSON *b = broadcast(e, variant ? variant : "");
        icon_url(c, icon, sizeof(icon));
        cJSON_AddNumberToObject(b, "channel", c->num);
        cJSON_AddStringToObject(b, "name", c->name ? c->name : "");
        cJSON_AddStringToObject(b, "icon", icon);
        cJSON_AddItemToArray(l, b);
    }
    if (act.found) act.found(j);
    else cJSON_Delete(j);
}

static void find_run(void) {
    find_clear();
    if (!synced || !find_text[0]) return;
    /* tvh takes a regular expression: the text as it stands */
    char re[2 * sizeof(find_text)];
    size_t o = 0;
    for (const char *p = find_text; *p; p++) {
        if (strchr("\\^$.[]|()?*+{}", *p)) re[o++] = '\\';
        re[o++] = *p;
    }
    re[o] = 0;
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "query", re);
    if (find_all) cJSON_AddNumberToObject(a, "fulltext", 1);
    seq_find = htsp_request("epgQuery", a);
    cJSON_Delete(a);
}

/* the events found: those not known yet are asked for */
static void find_ids(const cJSON *j) {
    const char *err = jstr(j, "error");
    if (!err && jhas(j, "noaccess")) err = "access";
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(j, "eventIds"), *x;
    seq_find = -1;
    find_total = cJSON_GetArraySize(l);
    cJSON_ArrayForEach(x, l) {
        if (nhits == FIND_MAX) break;
        hits[nhits].id = (uint32_t) x->valuedouble;
        hits[nhits].seq = -1;
        if (!map_get(&events, hits[nhits].id)) {
            cJSON *a = cJSON_CreateObject();
            cJSON_AddNumberToObject(a, "eventId", hits[nhits].id);
            hits[nhits].seq = htsp_request("getEvent", a);
            cJSON_Delete(a);
            find_wait += hits[nhits].seq >= 0;
        }
        nhits++;
    }
    mt_log("[tvsrc] search in %s: %d found, %d listed, %d of them asked for%s%s", find_all ? "all texts" : "titles",
           find_total, nhits, find_wait, err ? ", error: " : "", err ? err : "");
    if (!find_wait) send_found(err);
}

/* an event asked for by the search; 1 = the reply was that */
static int find_event(int seq, const cJSON *j) {
    if (!find_wait) return 0;
    for (int i = 0; i < nhits; i++) {
        if (hits[i].seq != seq) continue;
        hits[i].seq = -1;
        uint32_t id = (uint32_t) jnum(j, "eventId");
        tvev *e = id == hits[i].id && !map_get(&fevents, id) ? calloc(1, sizeof(*e)) : NULL;
        if (e) { /* (otherwise it is gone meanwhile) */
            e->id = id;
            e->chid = (uint32_t) jnum(j, "channelId");
            e->start = (int64_t) jnum(j, "start");
            e->stop = (int64_t) jnum(j, "stop");
            ev_texts(e, j);
            map_put(&fevents, id, e);
        }
        if (!--find_wait) send_found(NULL);
        return 1;
    }
    return 0;
}

/* ---------------- For tvrec (recordings, timers) ---------------- */

static int rec_channel(uint32_t chid, int *num, char *name, size_t nn, char *icon, size_t ni) {
    const tvch *c = map_get(&chans, chid);
    if (!c) return 0;
    *num = c->num;
    snprintf(name, nn, "%s", c->name ? c->name : "");
    icon_url(c, icon, ni);
    return 1;
}

/* the variant to record an event with, NULL = the default of tvh. An event of
 * a variant: that one. One all regions share: region, "" = the default, NULL =
 * the one chosen for the channel on this TV */
static const char *rec_variant(const tvev *e, const char *region) {
    const tvch *c = map_get(&chans, e->chid);
    if (e->variant || !c) return e->variant;
    if (!region) return ch_chosen(c);
    const char *v = ch_variant(c, region);
    return v && c->defvar && strcmp(v, c->defvar) ? v : NULL;
}

static int rec_event(uint32_t id, const char *region, char *title, size_t n, uint32_t *chid,
                     const char **variant) {
    const tvev *e = ev_by_id(id);
    if (!e) return 0;
    snprintf(title, n, "%s", e->title ? e->title : "");
    *chid = e->chid;
    *variant = rec_variant(e, region);
    return 1;
}

/* The arguments of addDvrEntry for an event: its id and the variant to record;
 * an event of a variant has no id in tvh, so its time and texts */
static int rec_args(uint32_t id, const char *region, cJSON *a) {
    const tvev *e = ev_by_id(id);
    if (!e) return 0;
    const char *variant = rec_variant(e, region);
    if (variant) cJSON_AddStringToObject(a, "variant", variant);
    if (!e->variant) {
        cJSON_AddNumberToObject(a, "eventId", id);
        return 1;
    }
    cJSON_AddNumberToObject(a, "channelId", e->chid);
    cJSON_AddNumberToObject(a, "start", (double) e->start);
    cJSON_AddNumberToObject(a, "stop", (double) e->stop);
    cJSON_AddStringToObject(a, "title", e->title ? e->title : "");
    if (e->subtitle) cJSON_AddStringToObject(a, "subtitle", e->subtitle);
    if (e->summary) cJSON_AddStringToObject(a, "summary", e->summary);
    if (e->plot) cJSON_AddStringToObject(a, "description", e->plot);
    return 1;
}

/* the event of a variant that a dvrEntry without an eventId is for, 0 = none */
static uint32_t rec_variant_event(const cJSON *m) {
    const tvch *c = map_get(&chans, (uint32_t) jnum(m, "channel"));
    const char *v = jstr(m, "variant");
    for (int i = 0; c && v && i < c->nvev; i++)
        if (c->vev[i]->start == (int64_t) jnum(m, "start") && !strcmp(c->vev[i]->variant, v)) return c->vev[i]->id;
    return 0;
}

/* ---------------- Interface ---------------- */

void tvsrc_start(const tvsrc_cfg *c, const tvsrc_actions *a, const tvrec_actions *ra, int channel, int last_ch) {
    cfg = *c;
    if (!cfg.htsp_port) cfg.htsp_port = 9982;
    if (!cfg.http_port) cfg.http_port = 9981;
    act = *a;
    cur = channel;
    last = last_ch;
    tvrec_cfg rc = {.act = *ra, .channel = rec_channel, .event = rec_event,
                    .record_args = rec_args, .variant_event = rec_variant_event, .same_variant = same_variant,
                    .schedule = send_schedule,
                    .http_port = cfg.http_port, .read_only = cfg.dvr_read_only};
    snprintf(rc.host, sizeof(rc.host), "%s", cfg.tvh_host);
    snprintf(rc.user, sizeof(rc.user), "%s", cfg.user);
    snprintf(rc.pass, sizeof(rc.pass), "%s", cfg.pass);
    tvrec_init(&rc);
    htsp_cfg h = {.port = cfg.htsp_port, .epg_window = EPG_WINDOW};
    snprintf(h.host, sizeof(h.host), "%s", cfg.tvh_host);
    snprintf(h.user, sizeof(h.user), "%s", cfg.user);
    snprintf(h.pass, sizeof(h.pass), "%s", cfg.pass);
    mt_log("[tvsrc] HTSP %s:%d as %s, channel %d (previous %d)", h.host, h.port, h.user[0] ? h.user : "anonymous",
           cur, last);
    htsp_start(&h);
}

int tvsrc_variants(int num, const char **names, int max, const char **def, int *chosen) {
    const tvch *c = ch_by_num(num);
    if (!c || !c->nvar) return 0;
    const char *w = ch_chosen(c);
    int n = 0;
    *chosen = -1;
    *def = c->defvar;
    for (; n < c->nvar && n < max; n++) {
        names[n] = c->var[n];
        if (w == c->var[n]) *chosen = n;
    }
    return n;
}

void tvsrc_set_variant(int num, const char *name) {
    tvch *c = ch_by_num(num);
    if (!c) return;
    char key[32];
    snprintf(key, sizeof(key), "variant.%d", num);
    prefs_set(key, name ? cJSON_CreateString(name) : NULL);
    c->eff_ok = 0;
    mt_log("[tvsrc] %s: variant %s", c->name ? c->name : "", name ? name : "default");
    send_groups(); /* the schedule is another one */
    if (num == cur) play(num, 0);
}

cJSON *tvsrc_regions(int num, int64_t ws, int64_t dur) {
    const tvch *c = ch_by_num(num);
    if (!c || !c->nvar) return NULL;
    const char *chosen = ch_chosen(c);
    if (!chosen) chosen = c->defvar;
    cJSON *l = cJSON_CreateArray();
    for (int i = 0; i < c->nvar; i++) {
        cJSON *r = cJSON_CreateObject();
        cJSON_AddNumberToObject(r, "id", c->num);
        cJSON_AddStringToObject(r, "region", c->var[i]);
        cJSON_AddBoolToObject(r, "chosen", !strcmp(c->var[i], chosen));
        cJSON *b = cJSON_AddArrayToObject(r, "broadcasts");
        int count = 0;
        tvev *s = variant_sched(c, c->var[i], &count);
        for (int k = 0; s && k < count && s[k].start < ws + dur; k++)
            if (s[k].stop > ws) cJSON_AddItemToArray(b, broadcast(&s[k], c->var[i]));
        free(s);
        cJSON_AddItemToArray(l, r);
    }
    return l;
}


int tvsrc_other_regions(uint32_t id, char *out, size_t n) {
    out[0] = 0;
    const tvev *e = ev_by_id(id);
    const tvch *c = e ? map_get(&chans, e->chid) : NULL;
    if (!c || !c->nvar || !e->regional) return 0;
    const char *shown = ch_chosen(c);
    if (!shown) shown = c->defvar;
    tvev ev = *e; /* (e is in the schedule built) */
    int lines = 0;
    size_t o = 0;
    for (int i = 0; i < c->nvar; i++) {
        if (!strcmp(c->var[i], shown)) continue;
        int count = 0;
        tvev *s = variant_sched(c, c->var[i], &count);
        const tvev *at = NULL; /* what shares the most time with the event */
        int64_t most = 0;
        for (int k = 0; s && k < count; k++) {
            int64_t from = s[k].start > ev.start ? s[k].start : ev.start;
            int64_t to = s[k].stop < ev.stop ? s[k].stop : ev.stop;
            if (to - from > most) most = to - from, at = &s[k];
        }
        if (at && o < n) {
            time_t t = (time_t) at->start;
            struct tm tm;
            localtime_r(&t, &tm);
            o += (size_t) snprintf(out + o, n - o, "%s%s: %02d:%02d %s", lines ? "\n" : "", c->var[i], tm.tm_hour,
                                   tm.tm_min, at->title ? at->title : "");
            lines++;
        }
        free(s);
    }
    return lines;
}

int tvsrc_channel(void) { return cur; }
int tvsrc_last(void) { return last; }

void tvsrc_tune(int num) { play(num, 0); }

void tvsrc_step(int dir) { step(dir); }

void tvsrc_tune_last(void) {
    if (last) play(last, 0);
}

void tvsrc_tune_keep_last(int num) {
    int l = last;
    play(num, 0);
    if (l) last = l;
    save_state();
}

void tvsrc_tune_current(void) {
    if (cur) play(cur, 0);
}

void tvsrc_refresh_now_next(void) { send_now_next(); }

void tvsrc_grid(int64_t ws, int64_t dur) {
    if (dur <= 0) dur = 10800;
    if (!ws) ws = time(NULL);
    send_grid(ws, dur);
    /* further ahead than known: fetch more, the reply triggers a reload */
    if (synced && ws + dur > horizon && seq_grid < 0) {
        grid_max = ws + dur + 3600;
        seq_grid = get_events(0, grid_max);
    }
}

void tvsrc_search(const char *text, int all) {
    snprintf(find_text, sizeof(find_text), "%s", text ? text : "");
    find_all = all;
    find_run();
}

void tvsrc_schedule(int num, const char *region) {
    sched_num = num;
    snprintf(sched_region, sizeof(sched_region), "%s", region ? region : "");
    send_schedule(num);
    tvch *c = ch_by_num(num);
    if (c && synced && time(NULL) + 24 * 3600 > horizon) {
        seq_sched = get_events(c->id, time(NULL) + 24 * 3600);
        sched_ch = num;
    }
}

static void prune(void) {
    time_t t = time(NULL);
    if (t - pruned_at < PRUNE_S) return;
    pruned_at = t;
    int n = 0;
    MAP_EACH(events, i) {
        tvev *e = events.v[i];
        if (e->stop < t - KEEP_PAST) {
            ev_delete(e->id);
            n++;
        }
    }
    MAP_EACH(chans, i) {
        tvch *c = chans.v[i];
        int k = 0;
        for (int v = 0; v < c->nvev; v++) {
            tvev *e = c->vev[v];
            if (e->stop >= t - KEEP_PAST) {
                c->vev[k++] = e;
                continue;
            }
            map_del(&vevents, e->id);
            ev_free(e);
            c->eff_ok = 0;
            n++;
        }
        c->nvev = k;
    }
    if (n) mt_log("[tvsrc] %d old events purged, %zu remain", n, events.n);
}

static void merge_events(const cJSON *r) {
    const cJSON *e;
    cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(r, "events")) ev_apply(e);
}

void tvsrc_poll(void) {
    int changed_dvr = 0;
    for (int budget = 4000; budget > 0; budget--) {
        cJSON *j = htsp_next();
        if (!j) break;
        const char *m = jstr(j, "method");
        if (!m) m = "";
        if (!strcmp(m, "_sync")) {
            clear_all();
            tvrec_clear();
            synced = 0;
        } else if (!strcmp(m, "_down")) {
            synced = 0; /* nothing can be asked until the next sync */
            requests_lost();
            tvrec_lost();
            svcsrc_lost();
            if (act.connected) act.connected(0);
        } else if (!strcmp(m, "_noaccess")) {
            if (act.noaccess) act.noaccess();
        } else if (!strcmp(m, "channelAdd") || !strcmp(m, "channelUpdate")) {
            int id = (int) jnum(j, "channelId");
            tvch *c = map_get(&chans, (uint32_t) id);
            int now_changed = c && c->num == cur && jhas(j, "eventId") && (uint32_t) jnum(j, "eventId") != c->now_id;
            ch_apply(j);
            if (synced && now_changed) send_now_next();
        } else if (!strcmp(m, "channelDelete")) ch_delete((uint32_t) jnum(j, "channelId"));
        else if (!strcmp(m, "tagAdd") || !strcmp(m, "tagUpdate")) {
            tag_apply(j);
            const tvtag *t = map_get(&tags, (uint32_t) jnum(j, "tagId"));
            if (synced && t && t->proxy) proxy_tags_push();
        } else if (!strcmp(m, "tagDelete")) {
            tvtag *t = map_del(&tags, (uint32_t) jnum(j, "tagId"));
            int px = t && t->proxy;
            if (t) tag_free(t);
            if (synced && px) proxy_tags_push();
        } else if (!strcmp(m, "eventAdd") || !strcmp(m, "eventUpdate")) {
            ev_apply(j);
        } else if (!strcmp(m, "eventDelete")) {
            ev_delete((uint32_t) jnum(j, "eventId"));
        } else if (!strcmp(m, "dvrEntryAdd") || !strcmp(m, "dvrEntryUpdate")) {
            if (dvr_apply(j)) changed_dvr = 1;
            tvrec_htsp(j);
        } else if (!strcmp(m, "dvrEntryDelete")) {
            free(map_del(&dvrs, (uint32_t) jnum(j, "id")));
            tvrec_htsp(j);
            changed_dvr = 1;
        } else if (!strncmp(m, "autorecEntry", 12)) {
            tvrec_htsp(j);
        } else if (!strcmp(m, "initialSyncCompleted")) {
            synced = 1;
            horizon = (int64_t) time(NULL) + EPG_WINDOW;
            sort_channels();
            /* events with an image (tvh EPG) and the first channels that have them */
            size_t nimg = 0;
            char with[96] = "";
            MAP_EACH(events, i) {
                const tvev *e = events.v[i];
                if (!e->image) continue;
                nimg++;
                const tvch *c = map_get(&chans, e->chid);
                char t[12];
                snprintf(t, sizeof(t), " %d", c ? c->num : 0);
                if (c && c->num && !strstr(with, t) && strlen(with) + strlen(t) < sizeof(with)) strcat(with, t);
            }
            proxy_tags_push();
            size_t ngroups = 0;
            MAP_EACH(tags, i) ngroups += tag_is_group(tags.v[i]);
            mt_log("[tvsrc] ready: %d channels, %zu groups, %zu events (%zu with image, channels%s), %zu DVR entries",
                   nsorted, ngroups, events.n, nimg, with[0] ? with : " none", dvrs.n);
            if (act.connected) act.connected(1);
            if (!played) {
                played = 1;
                if (!ch_by_num(cur) && nsorted) cur = sorted[0]->num;
                play(cur, 1);
            } else {
                send_now_next();
            }
            send_groups(); /* reload the open EPG */
            find_run();
        } else if (cJSON_GetObjectItemCaseSensitive(j, "seq")) {
            int seq = (int) jnum(j, "seq");
            if (seq == seq_grid) {
                merge_events(j);
                seq_grid = -1;
                if (grid_max > horizon) horizon = grid_max;
                send_groups(); /* the EPG reloads the window */
            } else if (seq == seq_sched) {
                merge_events(j);
                seq_sched = -1;
                send_schedule(sched_ch);
            } else if (seq == seq_var) {
                tvch *c = map_get(&chans, var_ch);
                seq_var = -1;
                if (c && c->nvar) {
                    /* (an error is not asked for again until tvh has new events) */
                    c->vhave = var_upd;
                    if (cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(j, "events"))) vev_apply(c, j);
                    if (c->num == cur) send_now_next();
                    var_news = 1;
                }
            } else if (seq == seq_find) {
                find_ids(j);
            } else if (find_event(seq, j)) {
                /* (done) */
            } else if (!svcsrc_reply(seq, j)) {
                tvrec_reply(seq, j);
            }
        }
        cJSON_Delete(j);
    }
    if (synced && changed_dvr) {
        send_groups(); /* recording markers in the open EPG */
        if (nhits && !find_wait) send_found(NULL);
    }
    vev_request();
    if (var_news && seq_var < 0) { /* once, after the last region asked for */
        var_news = 0;
        send_groups();
    }
    tvrec_poll(synced);
    prune();
}
