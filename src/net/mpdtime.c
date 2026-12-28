/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE /* memmem */
#include "mpdtime.h"

#include "http.h"
#include "log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SETS_MAX 24
#define URL_MAX 4096
#define HEAD_BYTES 8192 /* the decode time stands before the media data */

typedef struct {
    size_t at; /* where the attribute belongs: behind "<SegmentTemplate" */
    unsigned long long scale, duration, number, time, offset;
    char media[1024];
    char base[URL_MAX];
    char id[256], bandwidth[32];
    int rep; /* number of the representation these belong to, 0 = still to come */
} set;

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* the value of an attribute of the tag s..e, 0 = it is not there or too long */
static int attr(const char *s, const char *e, const char *name, char *out, size_t n) {
    size_t l = strlen(name);
    out[0] = 0;
    while (s < e && !is_space(*s)) s++; /* the name of the tag */
    while (s < e) {
        while (s < e && is_space(*s)) s++;
        const char *a = s;
        while (s < e && *s != '=' && !is_space(*s)) s++;
        size_t al = (size_t) (s - a);
        while (s < e && *s != '"' && *s != '\'') s++;
        if (s >= e) return 0;
        const char *v = s + 1, *q = memchr(v, *s, (size_t) (e - v));
        if (!q) return 0;
        s = q + 1;
        if (al != l || strncmp(a, name, l)) continue;
        size_t o = 0;
        for (; v < q; v++) {
            if (o + 1 >= n) {
                out[0] = 0;
                return 0;
            }
            out[o++] = *v;
            if (*v == '&' && q - v >= 5 && !strncmp(v, "&amp;", 5)) v += 4;
        }
        out[o] = 0;
        return 1;
    }
    return 0;
}

static unsigned long long number(const char *s, const char *e, const char *name, unsigned long long missing) {
    char t[32];
    return attr(s, e, name, t, sizeof(t)) && t[0] >= '0' && t[0] <= '9' ? strtoull(t, NULL, 10) : missing;
}

static int is_tag(const char *s, const char *e, const char *name) {
    size_t l = strlen(name);
    return (size_t) (e - s) >= l && !strncmp(s, name, l) && (s + l == e || is_space(s[l]) || s[l] == '/');
}

/* The levels of a manifest. Each can have an address of its own for what is in it */
enum { MPD, PERIOD, ADAPTATION, REPRESENTATION, LEVELS };

typedef struct {
    char base[URL_MAX];
    int own; /* it has named an address, further ones are alternatives */
} scope;

/* The text of the <BaseURL> that begins at p is the address for this level */
static void base_url(scope *l, const char *p, const char *end) {
    const char *z = memchr(p, '<', (size_t) (end - p));
    char ref[URL_MAX], base[URL_MAX];
    size_t o = 0;
    if (!z || l->own) return;
    while (p < z && is_space(*p)) p++;
    for (; p < z && !is_space(*p) && o + 1 < sizeof(ref); p++) {
        ref[o++] = *p;
        if (z - p >= 5 && !strncmp(p, "&amp;", 5)) p += 4;
    }
    ref[o] = 0;
    if (!o) return;
    memcpy(base, l->base, sizeof(base));
    http_join_url(base, ref, l->base, sizeof(l->base));
    l->own = 1;
}

/* The templates of the only period of a recording, -1 = a manifest of another kind */
static int read_sets(const char *mpd, size_t len, const char *url, set *sets) {
    static const char *const tags[LEVELS] = {"MPD", "Period", "AdaptationSet", "Representation"};
    scope *in = calloc(LEVELS, sizeof(*in));
    char t[64], id[256] = "", bandwidth[32] = "";
    int level = MPD, n = 0, first = 0, periods = 0, reps = 0;
    if (!in) return -1;
    snprintf(in[MPD].base, sizeof(in[MPD].base), "%s", url);
    for (const char *p = mpd, *end = mpd + len; n >= 0 && (p = memchr(p, '<', (size_t) (end - p))) != NULL;) {
        if (end - p >= 4 && !strncmp(p, "<!--", 4)) {
            const char *c = memmem(p, (size_t) (end - p), "-->", 3);
            if (!c) break;
            p = c + 3;
            continue;
        }
        const char *s = p + 1, *e = s;
        for (char q = 0; e < end && (q || *e != '>'); e++) { /* a '>' may stand in a value */
            if (q) q = *e == q ? 0 : q;
            else if (*e == '"' || *e == '\'') q = *e;
        }
        if (e >= end) break;
        int closed = e > s && e[-1] == '/'; /* no contents */
        p = e + 1;
        for (int l = PERIOD; l < LEVELS; l++) {
            if (*s == '/' && is_tag(s + 1, e, tags[l])) level = l - 1;
            if (!is_tag(s, e, tags[l])) continue;
            in[l] = in[l - 1];
            in[l].own = 0;
            level = closed ? l - 1 : l;
            if (l == PERIOD) periods++;
            if (l == ADAPTATION) first = n;
            if (l != REPRESENTATION) continue;
            attr(s, e, "id", id, sizeof(id));
            attr(s, e, "bandwidth", bandwidth, sizeof(bandwidth));
            reps++;
            for (int i = first; i < n; i++) { /* the template of the set, with its first representation */
                if (sets[i].rep) continue;
                sets[i].rep = reps;
                memcpy(sets[i].id, id, sizeof(id));
                memcpy(sets[i].bandwidth, bandwidth, sizeof(bandwidth));
                memcpy(sets[i].base, in[l].base, sizeof(in[l].base));
            }
        }
        if (periods > 1 || is_tag(s, e, "SegmentTimeline") || /* (a timeline names the times itself) */
            (is_tag(s, e, "MPD") && attr(s, e, "type", t, sizeof(t)) && strcmp(t, "static"))) {
            n = -1;
        } else if (is_tag(s, e, "BaseURL") && !closed) {
            base_url(&in[level], p, end);
            for (int i = first; i < n && level == REPRESENTATION; i++)
                if (sets[i].rep == reps) memcpy(sets[i].base, in[level].base, sizeof(in[level].base));
        } else if (is_tag(s, e, "SegmentTemplate")) {
            set *a = &sets[n];
            if (level < ADAPTATION || n >= SETS_MAX || attr(s, e, "presentationTimeOffset", t, sizeof(t)) ||
                !attr(s, e, "media", a->media, sizeof(a->media)) || !strstr(a->media, "$Number")) {
                n = -1;
                break;
            }
            a->at = (size_t) (s - mpd) + strlen("SegmentTemplate");
            a->scale = number(s, e, "timescale", 1);
            a->duration = number(s, e, "duration", 0);
            a->number = number(s, e, "startNumber", 1);
            if (level == REPRESENTATION) {
                a->rep = reps;
                memcpy(a->id, id, sizeof(id));
                memcpy(a->bandwidth, bandwidth, sizeof(bandwidth));
                memcpy(a->base, in[level].base, sizeof(in[level].base));
            }
            n = a->scale && a->duration ? n + 1 : -1;
        }
    }
    free(in);
    return n;
}

/* the address of the first segment */
static int segment_url(const set *a, char *out, size_t n) {
    char ref[URL_MAX];
    size_t o = 0;
    for (const char *p = a->media; *p;) {
        const char *q = *p == '$' ? strchr(p + 1, '$') : NULL;
        char v[300];
        if (!q) {
            snprintf(v, sizeof(v), "%c", *p++);
        } else {
            size_t l = (size_t) (q - p - 1);
            int width = 1;
            if (!l) snprintf(v, sizeof(v), "$");
            else if (l == 16 && !strncmp(p + 1, "RepresentationID", l)) snprintf(v, sizeof(v), "%s", a->id);
            else if (l == 9 && !strncmp(p + 1, "Bandwidth", l)) snprintf(v, sizeof(v), "%s", a->bandwidth);
            else if (l == 6 && !strncmp(p + 1, "Number", l)) snprintf(v, sizeof(v), "%llu", a->number);
            else if (sscanf(p + 1, "Number%%0%dd$", &width) == 1 && width > 0 && width < 20)
                snprintf(v, sizeof(v), "%0*llu", width, a->number);
            else return -1;
            p = q + 1;
        }
        size_t l = strlen(v);
        if (o + l >= sizeof(ref)) return -1;
        memcpy(ref + o, v, l + 1);
        o += l;
    }
    if (!o) return -1;
    http_join_url(a->base, ref, out, n);
    return 0;
}

static uint64_t be(const unsigned char *b, int n) {
    uint64_t v = 0;
    while (n--) v = v << 8 | *b++;
    return v;
}

/* the first decode time (tfdt) in the boxes of b, -1 = none */
static int decode_time(const unsigned char *b, size_t n, unsigned long long *time) {
    while (n >= 8) {
        uint64_t l = be(b, 4);
        size_t h = 8;
        if (l == 1 && n >= 16) {
            l = be(b + 8, 8);
            h = 16;
        }
        if (l < h) return -1;
        size_t in = l < n ? (size_t) l : n; /* the end may be missing */
        if (!memcmp(b + 4, "moof", 4) || !memcmp(b + 4, "traf", 4)) return decode_time(b + h, in - h, time);
        if (!memcmp(b + 4, "tfdt", 4)) {
            int wide = in > h && b[h] == 1;
            if (in < h + (wide ? 12 : 8)) return -1;
            *time = be(b + h + 4, wide ? 8 : 4);
            return 0;
        }
        if (l >= n) return -1;
        b += l;
        n -= (size_t) l;
    }
    return -1;
}

/* Seconds; a segment that begins later than its length after 0 contradicts a manifest without an offset */
static double begins(const set *a) { return (double) a->time / (double) a->scale; }
static int is_late(const set *a) { return a->time > a->duration; }

char *mpdtime_fix(const char *mpd, size_t len, const char *url, mpdtime_head_fn head, size_t *outlen) {
    set *sets = calloc(SETS_MAX + 1, sizeof(*sets));
    unsigned char *buf = malloc(HEAD_BYTES);
    char *out = NULL, *seg = malloc(URL_MAX);
    int n = sets && buf && seg ? read_sets(mpd, len, url, sets) : -1, late = 0;
    const set *start = NULL;
    for (int i = 0; i < n; i++) {
        size_t got = segment_url(&sets[i], seg, URL_MAX) == 0 ? head(seg, buf, HEAD_BYTES) : 0;
        if (decode_time(buf, got, &sets[i].time) != 0) {
            mt_log("[mpd] the first segment does not say its time - manifest unchanged");
            n = -1;
        } else if (is_late(&sets[i])) {
            late++;
            if (!start || begins(&sets[i]) < begins(start)) start = &sets[i];
        } else if (!i) {
            break; /* the usual case: nothing is missing */
        }
    }
    if (n > 0 && late) {
        /* All sets get the same moment, so that picture and sound stay together */
        size_t o = 0, from = 0;
        out = malloc(len + (size_t) n * 64 + 1);
        for (int i = 0; out && i < n; i++) {
            set *a = &sets[i];
            if (!is_late(a)) continue;
            a->offset = a == start ? a->time : (unsigned long long) (begins(start) * (double) a->scale + 0.5);
            memcpy(out + o, mpd + from, a->at - from);
            o += a->at - from;
            from = a->at;
            o += (size_t) sprintf(out + o, " presentationTimeOffset=\"%llu\"", a->offset);
        }
        if (out) {
            memcpy(out + o, mpd + from, len - from);
            *outlen = o + len - from;
            out[*outlen] = 0;
            mt_log("[mpd] the segments begin at %.3f s, but the manifest does not say so: added to %d of %d sets", begins(start),
                   late, n);
        }
    }
    free(seg);
    free(buf);
    free(sets);
    return out;
}
