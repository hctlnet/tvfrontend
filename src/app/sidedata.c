/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sidedata.h"

#include "dvbsubdec.h"
#include "fetch.h"
#include "log.h"
#include "strbuf.h"
#include "ttxdec.h"
#include "pmtinfo.h"
#include "rds.h"

#include <time.h>
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DVB 8

typedef struct {
    int index;
    char lang[4];
    int comp, anc;
    int type; /* subtitling_type (tvh with HTSP extension), 0 = unknown */
    dvbsubdec *dec;
} dvbstream;

/* teletext subtitle pages according to tvh (TEXTSUB streams with page and kind,
 * only tvh with HTSP extension) - without them, the PMT (pmtinfo.c) */
#define MAX_TTXSUB 8
typedef struct {
    int page; /* hex */
    int type; /* 2 subtitles, 5 for the hearing impaired */
    char lang[4];
} ttxsub;

/* feeder thread writes, main thread queries */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_channel; /* channel of the pages, 0 = none */
static int g_ttx_index = -1;
static ttxdec *g_ttx;
static dvbstream g_dvb[MAX_DVB];
static int g_ndvb;
static ttxsub g_ttxsub[MAX_TTXSUB];
static int g_nttxsub;
static int g_ttx_initial; /* broadcaster's start page (hex), 0 = unknown */

/* HbbTV AIT from the subscription (tvh delivers the raw sections for each new version):
 * per section number the apps as a JSON fragment, as with dvb-buffer
 * {"org","app","control","type","name","url","carousel"} */
#define AIT_SECTIONS 16
static int g_ait_index = -1;
/* RDS (tvh: type RDS): the stream and its RadioText (DAB: the dynamic label) */
static int g_rds_index = -1;
static char g_radiotext[RADIOTEXT_MAX];
static rds_rtplus g_rtplus; /* RT+: the title and the artist of the item that is on */
static int g_traffic; /* TP (bit 1) and TA (bit 0) of the RDS of the channel */
static int g_pty = -1;  /* the programme type of the RDS of the channel, -1 none */
static char g_ptyn[64]; /* the name of its programme type */
static uint16_t g_other_pi; /* EON: the station with a traffic announcement for it, 0 = none */
static long long g_other_at; /* when its group 14B (TA(ON) on) came last, ms */
#define OTHER_TRAFFIC_MS 10000 /* without the group for so long the announcement is over (sent every 3 s) */

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
/* the slideshow of a DAB service: the pieces being collected, the slide that
 * is on (the image file) and its serial number (0 = none) */
static rds_slide g_slide_parts = {.id = -1, .done = -1};
static uint8_t *g_slide;
static size_t g_slide_len;
static unsigned g_slide_serial;

static void slide_clear(void) {
    rds_slide_free(&g_slide_parts);
    free(g_slide);
    g_slide = NULL;
    g_slide_len = 0;
    g_slide_serial = 0;
}
static int g_ait_version = -1;
static int g_ait_last = -1;   /* its last_section_number */
static int g_ait_serial;      /* counts the complete AITs, "none" included */
static int g_ait_known;       /* the serial of the one that is there, 0 = not known (yet) */
static char *g_ait_sec[AIT_SECTIONS];

/* HbbTV stream events (tvh fork: DSMCC streams): the versions of each event
 * seen lately (a broadcaster repeats a section several times a second and may
 * alternate two of them), and the events for the main thread */
#define MAX_DSMCC 4
#define SE_IDS 16
#define SE_HIST 8
#define SE_QUEUE 32
typedef struct {
    int id;              /* event_id, -1 = free */
    int ver[SE_HIST];    /* section versions seen, -1 = none */
    int next;
} se_seen;
typedef struct {
    int index, tag;
    se_seen seen[SE_IDS];
} dsmccstream;
static dsmccstream g_dsmcc[MAX_DSMCC];
static int g_ndsmcc;
static sidedata_stream_event g_seq[SE_QUEUE];
static int g_seq_head, g_seq_n;

static void se_clear(void) {
    g_ndsmcc = 0;
    g_seq_head = g_seq_n = 0;
}

/* 1 = this version of the event is new */
static int se_new(dsmccstream *d, int id, int ver) {
    se_seen *s = NULL;
    for (int i = 0; i < SE_IDS && !s; i++)
        if (d->seen[i].id == id) s = &d->seen[i];
    if (!s) {
        for (int i = 0; i < SE_IDS && !s; i++)
            if (d->seen[i].id < 0) s = &d->seen[i];
        if (!s) s = &d->seen[id % SE_IDS]; /* full: reuse a slot */
        s->id = id;
        for (int i = 0; i < SE_HIST; i++) s->ver[i] = -1;
        s->next = 0;
    }
    for (int i = 0; i < SE_HIST; i++)
        if (s->ver[i] == ver) return 0;
    s->ver[s->next] = ver;
    s->next = (s->next + 1) % SE_HIST;
    return 1;
}

/* one DSM-CC stream descriptor section (table 0x3D, ISO/IEC 13818-6 9.2.7):
 * its stream event descriptors (tag 0x1A) for the main thread */
static void se_section(dsmccstream *d, const uint8_t *s, size_t len) {
    if (len < 12 || s[0] != 0x3d) return;
    size_t sl = 3 + (((s[1] & 0x0f) << 8) | s[2]);
    if (sl > len || sl < 12) return;
    int ver = (s[5] >> 1) & 0x1f;
    size_t i = 8, end = sl - 4; /* without CRC32 / checksum */
    while (i + 2 <= end) {
        int tag = s[i], l = s[i + 1];
        const uint8_t *e = s + i + 2;
        if (i + 2 + (size_t) l > end) break;
        if (tag == 0x1a && l >= 10) {
            int id = (e[0] << 8) | e[1];
            if (se_new(d, id, ver)) {
                if (g_seq_n == SE_QUEUE) { /* main thread too slow: drop the oldest */
                    g_seq_head = (g_seq_head + 1) % SE_QUEUE;
                    g_seq_n--;
                }
                sidedata_stream_event *ev = &g_seq[(g_seq_head + g_seq_n++) % SE_QUEUE];
                ev->component_tag = d->tag;
                ev->event_id = id;
                ev->npt = ((unsigned long long) (e[5] & 1) << 32) | ((unsigned long long) e[6] << 24) |
                          ((unsigned long long) e[7] << 16) | ((unsigned long long) e[8] << 8) | e[9];
                ev->len = l - 10 < (int) sizeof(ev->data) ? l - 10 : (int) sizeof(ev->data);
                memcpy(ev->data, e + 10, (size_t) ev->len);
            }
        }
        i += 2 + (size_t) l;
    }
}

int sidedata_stream_event_next(sidedata_stream_event *ev) {
    int r = 0;
    pthread_mutex_lock(&g_lock);
    if (g_seq_n > 0) {
        *ev = g_seq[g_seq_head];
        g_seq_head = (g_seq_head + 1) % SE_QUEUE;
        g_seq_n--;
        r = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

static void ait_clear(void) {
    for (int i = 0; i < AIT_SECTIONS; i++) {
        free(g_ait_sec[i]);
        g_ait_sec[i] = NULL;
    }
    g_ait_version = g_ait_last = -1;
    g_ait_known = 0;
}

/* the AIT is complete, or the service has none */
static void ait_known(void) { g_ait_known = ++g_ait_serial; }

static void json_char(strbuf *j, unsigned c) {
    if (c == '"' || c == '\\') sb_addf(j, "\\%c", (int) c);
    else if (c >= 0x20 && c < 0x7F) sb_addc(j, (char) c);
    else if (c >= 0xA0) sb_addf(j, "\\u%04x", c);
}

/* the text of an AIT is UTF-8 (TS 102 809 5.3.4.8); characters beyond the BMP do not occur in it */
static void json_utf8(strbuf *j, const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned c = s[i];
        size_t more = c >= 0xC2 && c < 0xE0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : 0;
        if (more) {
            c &= more == 1 ? 0x1F : 0x0F;
            while (more && i + 1 < n && (s[i + 1] & 0xC0) == 0x80) {
                c = c << 6 | (s[++i] & 0x3F);
                more--;
            }
            if (more || (c >= 0xD800 && c < 0xE000)) continue;
        } else if (c >= 0x80) continue;
        json_char(j, c);
    }
}

/* ... only the name of the app is in one of the DVB character sets (EN 300 468 annex A). Those that are
 * neither UTF-8 nor Latin give no name: then TVF shows the one of the channel */
static void json_name(strbuf *j, const uint8_t *s, size_t n) {
    static const struct {
        uint8_t accent;
        const char *letters;
        uint16_t to[20];
    } combined[] = {
        {0xC1, "AEIOUaeiou", {0xC0, 0xC8, 0xCC, 0xD2, 0xD9, 0xE0, 0xE8, 0xEC, 0xF2, 0xF9}},
        {0xC2, "AEIOUYaeiouyCNSZcnsz", {0xC1, 0xC9, 0xCD, 0xD3, 0xDA, 0xDD, 0xE1, 0xE9, 0xED, 0xF3,
                                        0xFA, 0xFD, 0x106, 0x143, 0x15A, 0x179, 0x107, 0x144, 0x15B, 0x17A}},
        {0xC3, "AEIOUaeiou", {0xC2, 0xCA, 0xCE, 0xD4, 0xDB, 0xE2, 0xEA, 0xEE, 0xF4, 0xFB}},
        {0xC4, "ANOano", {0xC3, 0xD1, 0xD5, 0xE3, 0xF1, 0xF5}},
        {0xC7, "Zz", {0x17B, 0x17C}},
        {0xC8, "AEIOUYaeiouy", {0xC4, 0xCB, 0xCF, 0xD6, 0xDC, 0x178, 0xE4, 0xEB, 0xEF, 0xF6, 0xFC, 0xFF}},
        {0xCA, "AUau", {0xC5, 0x16E, 0xE5, 0x16F}},
        {0xCB, "CSTcst", {0xC7, 0x15E, 0x162, 0xE7, 0x15F, 0x163}},
        {0xCD, "OUou", {0x150, 0x170, 0x151, 0x171}},
        {0xCE, "AEae", {0x104, 0x118, 0x105, 0x119}},
        {0xCF, "CDENRSTZcdenrstz", {0x10C, 0x10E, 0x11A, 0x147, 0x158, 0x160, 0x164, 0x17D, 0x10D, 0x10F,
                                    0x11B, 0x148, 0x159, 0x161, 0x165, 0x17E}},
    };
    static const struct {
        uint8_t from;
        uint16_t to;
    } single[] = {{0xA4, 0x20AC}, {0xE1, 0xC6}, {0xE2, 0x110}, {0xE8, 0x141}, {0xE9, 0xD8}, {0xEA, 0x152},
                  {0xF1, 0xE6}, {0xF2, 0x111}, {0xF5, 0x131}, {0xF8, 0x142}, {0xF9, 0xF8}, {0xFA, 0x153}, {0xFB, 0xDF}};
    if (!n) return;
    if (s[0] == 0x15) {
        json_utf8(j, s + 1, n - 1);
        return;
    }
    if (s[0] < 0x20) {
        int part = s[0] < 0x10 ? s[0] + 4 : s[0] == 0x10 && n >= 3 && !s[1] ? s[2] : 0; /* of ISO 8859 */
        if (part != 1 && part != 9 && part != 15) return;
        for (size_t i = s[0] == 0x10 ? 3 : 1; i < n; i++) json_char(j, s[i] == 0xA4 && part == 15 ? 0x20AC : s[i]);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned c = s[i], to = c < 0x7F ? c : 0;
        for (size_t k = 0; k < sizeof(single) / sizeof(*single); k++)
            if (single[k].from == c) to = single[k].to;
        if (c >= 0xC1 && c <= 0xCF && i + 1 < n) {
            to = c = s[++i]; /* without the accent if there is no such character */
            for (size_t k = 0; k < sizeof(combined) / sizeof(*combined); k++) {
                const char *l = combined[k].accent == s[i - 1] && c ? strchr(combined[k].letters, (int) c) : NULL;
                if (l) to = combined[k].to[l - combined[k].letters];
            }
        }
        json_char(j, to);
    }
}

/* transport_protocol_descriptor (0x02): HTTP base or object carousel */
#define AIT_TRANSPORTS 8
typedef struct {
    int n, carousel;
    struct {
        uint8_t label;
        const uint8_t *base;
        size_t len;
    } http[AIT_TRANSPORTS];
} ait_transports;

static void ait_transport(const uint8_t *d, size_t l, ait_transports *t) {
    if (l < 3) return;
    unsigned proto = (unsigned) (d[0] << 8 | d[1]);
    if (proto == 1) t->carousel = 1;
    if (proto != 3 || l < 4 || 4u + d[3] > l || t->n >= AIT_TRANSPORTS) return;
    t->http[t->n].label = d[2];
    t->http[t->n].base = d + 4;
    t->http[t->n++].len = d[3];
}

/* The one that the app names first in its application_descriptor (TS 102 796 6.2.2.5.1). TVF has no
 * object carousel, so one of those does not count. -1 = none */
static int ait_choose(const ait_transports *t, const uint8_t *labels, size_t n) {
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < t->n; k++)
            if (t->http[k].label == labels[i]) return k;
    return t->n - 1; /* without a label that is there: the closest one */
}

/* application_descriptor (0x00): does one of its profiles fit (TS 102 796 7.2.3.1: the basic
 * profile, versions up to 1.7.1), is the app bound to the service, its priority. The labels of its
 * transport protocols follow */
static void ait_descriptor(const uint8_t *d, size_t l, int *fits, int *bound, int *prio) {
    if (l < 1 || 1u + d[0] + 2 > l) return;
    size_t pl = d[0];
    int ok = pl < 5;
    for (size_t i = 1; i + 5 <= 1 + pl; i += 5) {
        unsigned profile = (unsigned) ((d[i] & 0x1F) << 8 | d[i + 1]);
        unsigned v = (unsigned) (d[i + 2] << 16 | d[i + 3] << 8 | d[i + 4]);
        ok |= profile == 0 && v <= 0x010701;
    }
    *fits &= ok;
    *bound = d[1 + pl] >> 7;
    *prio = d[2 + pl];
}

/* one AIT section (ETSI TS 102 809), as in dvb-buffer src/hbbtv/ait.cpp */
static void ait_section(const uint8_t *s, size_t len) {
    if (len < 12 || s[0] != 0x74 || !(s[5] & 1)) return;
    /* tvh sends the section without CRC (already checked) */
    size_t total = (size_t) ((s[1] & 0x0F) << 8 | s[2]) + 3, end;
    if (len == total - 4) end = len;
    else if (len == total) end = len - 4;
    else return;
    int version = (s[5] >> 1) & 0x1F, secno = s[6];
    if (secno >= AIT_SECTIONS) return;
    unsigned app_type = (unsigned) ((s[3] & 0x7F) << 8 | s[4]);
    if (app_type != 0x10) return; /* of another system (TS 102 796 7.2.3.1) */
    size_t p = 8;
    size_t cl = (size_t) ((s[p] & 0x0F) << 8 | s[p + 1]);
    p += 2;
    ait_transports common = {0};
    for (size_t q = p; q + 2 <= p + cl && q + 2 <= end;) {
        size_t l = s[q + 1];
        if (q + 2 + l > end) break;
        if (s[q] == 0x02) ait_transport(s + q + 2, l, &common);
        q += 2 + l;
    }
    p += cl;
    if (p + 2 > end) return;
    size_t al = (size_t) ((s[p] & 0x0F) << 8 | s[p + 1]);
    p += 2;
    size_t aend = p + al < end ? p + al : end;
    strbuf j = {0};
    int n = 0;
    while (p + 9 <= aend) {
        uint32_t org = (uint32_t) s[p] << 24 | (uint32_t) s[p + 1] << 16 | (uint32_t) s[p + 2] << 8 | s[p + 3];
        unsigned app = (unsigned) (s[p + 4] << 8 | s[p + 5]), control = s[p + 6];
        size_t dl = (size_t) ((s[p + 7] & 0x0F) << 8 | s[p + 8]);
        p += 9;
        const uint8_t *name = NULL, *path = NULL, *labels = NULL;
        size_t nl = 0, pl = 0, ll = 0;
        ait_transports t = common;
        int bound = 0, prio = 0, usage = 0, shift = 0, fits = 1;
        for (size_t q = p; q + 2 <= p + dl && q + 2 <= aend;) {
            size_t l = s[q + 1];
            if (q + 2 + l > aend) break;
            const uint8_t *d = s + q + 2;
            if (s[q] == 0x01 && l >= 4 && !name && 4u + d[3] <= l) { /* application_name: language, length, name */
                name = d + 4;
                nl = d[3];
            } else if (s[q] == 0x02) {
                ait_transport(d, l, &t);
            } else if (s[q] == 0x15) { /* simple_application_location */
                path = d;
                pl = l;
            } else if (s[q] == 0x00) {
                ait_descriptor(d, l, &fits, &bound, &prio);
                if (l > 3u + d[0]) {
                    labels = d + 3 + d[0];
                    ll = l - 3 - d[0];
                }
            } else if (s[q] == 0x06 && l >= 1) { /* application_recording: safe to run in timeshift */
                shift = (d[0] & 0x60) == 0x60;
            } else if (s[q] == 0x14 && l >= 1) { /* graphics_constraints: 3 = 1280x720 */
                int hd = 0;
                for (size_t i = 1; i < l; i++) hd |= d[i] == 3;
                fits &= hd;
            } else if (s[q] == 0x16 && l >= 1) { /* application_usage: 1 = digital teletext */
                usage = d[0];
            }
            q += 2 + l;
        }
        p += dl;
        sb_addf(&j, "%s{\"org\":%u,\"app\":%u,\"control\":%u,\"priority\":%d,\"name\":\"", n++ ? "," : "", org, app,
                control, prio);
        json_name(&j, name, nl);
        sb_add(&j, "\",\"url\":\"");
        int http = ait_choose(&t, labels, ll);
        if (http >= 0) {
            json_utf8(&j, t.http[http].base, t.http[http].len);
            json_utf8(&j, path, pl);
        }
        sb_addf(&j, "\",\"carousel\":%s,\"bound\":%s,\"teletext\":%s,\"timeshift\":%s,\"unsupported\":%s}",
                t.carousel && http < 0 ? "true" : "false", bound ? "true" : "false", usage == 1 ? "true" : "false",
                shift ? "true" : "false", fits ? "false" : "true");
    }
    char *frag = sb_take(&j, NULL);
    if (!frag) frag = strdup("");
    if (version != g_ait_version || s[7] != g_ait_last) {
        ait_clear();
        g_ait_version = version;
        g_ait_last = s[7];
        mt_log("[side] AIT version %d from the subscription", version);
    } else if (g_ait_known && g_ait_sec[secno] && frag && !strcmp(g_ait_sec[secno], frag)) {
        free(frag);
        return; /* the same again */
    }
    free(g_ait_sec[secno]);
    g_ait_sec[secno] = frag;
    for (int i = 0; i <= g_ait_last && i < AIT_SECTIONS; i++)
        if (!g_ait_sec[i]) return;
    ait_known();
}

static void drop_dvb(void) {
    for (int i = 0; i < g_ndvb; i++) dvbsubdec_free(g_dvb[i].dec);
    g_ndvb = 0;
}

static void on_start(void *user, unsigned long channel, const player_side_stream *s, int n) {
    (void) user;
    pthread_mutex_lock(&g_lock);
    int ttx_index = -1, ait_index = -1, rds_index = -1;
    g_nttxsub = 0;
    g_ttx_initial = 0;
    int ntextsub = 0;
    for (int i = 0; i < n; i++) {
        ntextsub += s[i].textsub;
        if (s[i].teletext && ttx_index < 0) {
            ttx_index = s[i].index;
            g_ttx_initial = s[i].ttx_initial;
        }
        if (s[i].ait && ait_index < 0) ait_index = s[i].index;
        if (s[i].rds && rds_index < 0) rds_index = s[i].index;
        if (s[i].textsub && s[i].ttx_page && g_nttxsub < MAX_TTXSUB) {
            ttxsub *t = &g_ttxsub[g_nttxsub++];
            t->page = s[i].ttx_page;
            t->type = s[i].sub_type;
            snprintf(t->lang, sizeof(t->lang), "%s", s[i].lang);
        }
    }
    if (channel != g_channel || ait_index < 0) ait_clear(); /* same channel: tvh only sends new versions */
    if (ait_index < 0) ait_known(); /* the service has none */
    g_ait_index = ait_index;
    if (channel != g_channel || rds_index < 0) {
        g_radiotext[0] = 0;
        rds_rtplus_init(&g_rtplus);
        g_traffic = 0;
        g_pty = -1;
        g_ptyn[0] = 0;
        g_other_pi = 0;
        slide_clear();
    }
    g_rds_index = rds_index;
    /* stream events: on the same channel (reconnect) the versions seen stay,
     * nothing fires twice */
    if (channel != g_channel) se_clear();
    int ndsmcc = 0;
    for (int i = 0; i < n && ndsmcc < MAX_DSMCC; i++) {
        if (!s[i].dsmcc) continue;
        dsmccstream *d = &g_dsmcc[ndsmcc];
        if (ndsmcc >= g_ndsmcc || d->index != s[i].index) {
            memset(d, 0, sizeof(*d));
            for (int k = 0; k < SE_IDS; k++) d->seen[k].id = -1;
        }
        d->index = s[i].index;
        d->tag = s[i].component_tag;
        ndsmcc++;
    }
    g_ndsmcc = ndsmcc;
    if (channel != g_channel || ttx_index < 0) {
        ttxdec_free(g_ttx);
        g_ttx = NULL;
    } else if (g_ttx) {
        /* same channel reconnected: keep pages, new time base */
        ttxdec_reset_input(g_ttx);
        ttxdec_clear_events(g_ttx);
    }
    if (ttx_index >= 0 && !g_ttx) g_ttx = ttxdec_new();
    g_ttx_index = ttx_index;
    g_channel = channel;
    drop_dvb();
    for (int i = 0; i < n && g_ndvb < MAX_DVB; i++) {
        if (s[i].teletext || s[i].ait || s[i].textsub || s[i].dsmcc || s[i].rds) continue;
        dvbstream *d = &g_dvb[g_ndvb];
        d->index = s[i].index;
        snprintf(d->lang, sizeof(d->lang), "%s", s[i].lang);
        d->comp = s[i].composition;
        d->anc = s[i].ancillary;
        d->type = s[i].sub_type;
        d->dec = dvbsubdec_new(d->comp, d->anc);
        if (d->dec) g_ndvb++;
    }
    int pages = ttxdec_page_count(g_ttx), ndvb = g_ndvb, nttxsub = g_nttxsub, initial = g_ttx_initial;
    char se[64] = "";
    for (int i = 0; i < g_ndsmcc; i++) {
        size_t o = strlen(se);
        snprintf(se + o, sizeof(se) - o, "%s%d", i ? "," : "", g_dsmcc[i].tag);
    }
    pthread_mutex_unlock(&g_lock);
    /* subtitle pages from the PMT only if tvh does not name their pages (tvh
     * without HTSP extension: TEXTSUB streams without page) */
    if (ttx_index >= 0 && ntextsub > nttxsub) pmtinfo_lookup(channel, 1);
    mt_log("[side] channel %lu: teletext %s%s, initial page %03X, %d subtitle page(s) from tvh, %d DVB subtitle "
           "stream(s)%s%s",
           channel, ttx_index >= 0 ? "yes" : "no", pages ? " (pages kept)" : "", initial, nttxsub, ndvb,
           se[0] ? ", stream events tag " : "", se);
}

static void on_data(void *user, int index, const uint8_t *d, size_t len, long long pts) {
    (void) user;
    pthread_mutex_lock(&g_lock);
    if (index == g_ttx_index) {
        ttxdec_feed(g_ttx, d, len, pts);
    } else if (index == g_ait_index) {
        ait_section(d, len); /* followed by an htsmsg with the same apps: discarded */
    } else if (index == g_rds_index) {
        char t[sizeof(g_radiotext)];
        if (rds_uecp_radiotext(d, len, t, sizeof(t))) snprintf(g_radiotext, sizeof(g_radiotext), "%s", t);
        if (rds_uecp_rtplus(&g_rtplus, d, len))
            mt_log("[side] RDS: RT+ %s, artist \"%s\", title \"%s\"", g_rtplus.running ? "running" : "not running",
                   g_rtplus.artist, g_rtplus.title);
        int pty = g_pty;
        char ptyn[sizeof(g_ptyn)];
        snprintf(ptyn, sizeof(ptyn), "%s", g_ptyn);
        if (rds_uecp_pty(d, len, &pty, ptyn, sizeof(ptyn)) && (pty != g_pty || strcmp(ptyn, g_ptyn))) {
            mt_log("[side] RDS: PTY %d, PTYN \"%s\"", pty, ptyn);
            g_pty = pty;
            snprintf(g_ptyn, sizeof(g_ptyn), "%s", ptyn);
        }
        int traffic = rds_uecp_traffic(d, len);
        if (traffic >= 0 && traffic != g_traffic) {
            mt_log("[side] RDS: TP %d, TA %d", traffic >> 1, traffic & 1);
            g_traffic = traffic;
        }
        uint16_t pi = 0;
        int other = rds_uecp_other_traffic(d, len, &pi);
        if (other == 1) {
            if (pi != g_other_pi) mt_log("[side] RDS: traffic announcement at PI %04X", pi);
            g_other_pi = pi;
            g_other_at = now_ms();
        } else if (other == 0 && pi == g_other_pi) {
            mt_log("[side] RDS: traffic announcement at PI %04X over", pi);
            g_other_pi = 0;
        }
        uint8_t *img;
        size_t n;
        if (rds_uecp_slide(&g_slide_parts, d, len, &img, &n)) {
            free(g_slide);
            g_slide = img;
            g_slide_len = n;
            static unsigned serial;
            if (++serial == 0) serial = 1;
            g_slide_serial = serial;
        }
    } else {
        for (int i = 0; i < g_ndsmcc; i++)
            if (g_dsmcc[i].index == index) {
                se_section(&g_dsmcc[i], d, len);
                pthread_mutex_unlock(&g_lock);
                return;
            }
        for (int i = 0; i < g_ndvb; i++)
            if (g_dvb[i].index == index) dvbsubdec_feed(g_dvb[i].dec, d, len, pts);
    }
    pthread_mutex_unlock(&g_lock);
}

static void on_skip(void *user) {
    (void) user;
    pthread_mutex_lock(&g_lock);
    if (g_ttx) {
        ttxdec_reset_input(g_ttx);
        ttxdec_clear_events(g_ttx);
    }
    for (int i = 0; i < g_ndvb; i++) dvbsubdec_reset(g_dvb[i].dec);
    pthread_mutex_unlock(&g_lock);
}

void sidedata_reset(void) {
    pthread_mutex_lock(&g_lock);
    ttxdec_free(g_ttx);
    g_ttx = NULL;
    g_ttx_index = -1;
    g_channel = 0;
    g_nttxsub = 0;
    g_ttx_initial = 0;
    drop_dvb();
    ait_clear();
    g_ait_index = -1;
    g_rds_index = -1;
    g_radiotext[0] = 0;
    rds_rtplus_init(&g_rtplus);
    g_traffic = 0;
    g_pty = -1;
    g_ptyn[0] = 0;
    g_other_pi = 0;
    slide_clear();
    se_clear();
    pthread_mutex_unlock(&g_lock);
}

int sidedata_playing(char *out, size_t n, int *covered) {
    pthread_mutex_lock(&g_lock);
    const char *a = g_rtplus.artist, *t = g_rtplus.title;
    if (!g_rtplus.running || (!a[0] && !t[0])) out[0] = 0;
    else if (a[0] && t[0]) snprintf(out, n, "%s \u2013 %s", a, t);
    else snprintf(out, n, "%s", a[0] ? a : t);
    /* (the RadioText shown is the one the tags are of - not the whole label
     * of DAB that is shown in its place) */
    *covered = out[0] && g_rtplus.covered && !strcmp(g_radiotext, g_rtplus.covers);
    pthread_mutex_unlock(&g_lock);
    return out[0] != 0;
}

int sidedata_radiotext(char *out, size_t n) {
    pthread_mutex_lock(&g_lock);
    snprintf(out, n, "%s", g_radiotext);
    pthread_mutex_unlock(&g_lock);
    return out[0] != 0;
}

unsigned sidedata_other_traffic(void) {
    pthread_mutex_lock(&g_lock);
    unsigned pi = g_other_pi && now_ms() - g_other_at < OTHER_TRAFFIC_MS ? g_other_pi : 0;
    pthread_mutex_unlock(&g_lock);
    return pi;
}

int sidedata_pty(char *ptyn, size_t n) {
    pthread_mutex_lock(&g_lock);
    int p = g_pty;
    snprintf(ptyn, n, "%s", g_ptyn);
    pthread_mutex_unlock(&g_lock);
    return p;
}

void sidedata_traffic_lost(void) {
    pthread_mutex_lock(&g_lock);
    g_traffic = 0;
    g_other_pi = 0;
    pthread_mutex_unlock(&g_lock);
}

int sidedata_traffic(void) {
    pthread_mutex_lock(&g_lock);
    int t = g_traffic;
    pthread_mutex_unlock(&g_lock);
    return t;
}

unsigned sidedata_slide(unsigned have, uint8_t **data, size_t *len) {
    pthread_mutex_lock(&g_lock);
    unsigned serial = g_slide_serial;
    *data = NULL;
    *len = 0;
    if (serial && serial != have && (*data = malloc(g_slide_len)) != NULL) {
        memcpy(*data, g_slide, g_slide_len);
        *len = g_slide_len;
    }
    pthread_mutex_unlock(&g_lock);
    return serial;
}

int sidedata_has_teletext(void) {
    pthread_mutex_lock(&g_lock);
    int r = g_ttx != NULL;
    pthread_mutex_unlock(&g_lock);
    return r;
}

int sidedata_ait_serial(void) {
    pthread_mutex_lock(&g_lock);
    int r = g_ait_known;
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* ---------------- Queries ("local:ttx/...") ---------------- */

/* value of a query parameter (without decoding - numbers only) */
static int qparam(const char *q, const char *name, char *out, size_t n) {
    size_t nl = strlen(name);
    while (q && *q) {
        if (!strncmp(q, name, nl) && q[nl] == '=') {
            const char *v = q + nl + 1;
            size_t l = strcspn(v, "&");
            if (l >= n) l = n - 1;
            memcpy(out, v, l);
            out[l] = 0;
            return 1;
        }
        q = strchr(q, '&');
        if (q) q++;
    }
    return 0;
}

static int reply(char **body, size_t *len, char *json, int missing_status) {
    if (!json) {
        *body = strdup(missing_status == 404 ? "not found" : "error");
        *len = *body ? strlen(*body) : 0;
        return missing_status;
    }
    *body = json;
    *len = strlen(json);
    return 200;
}

static int local_get(const char *path, char **body, size_t *len) {
    *body = NULL;
    *len = 0;
    if (strncmp(path, "ttx/", 4)) return 404;
    char what[32];
    const char *p = path + 4, *q = strchr(p, '?');
    size_t wl = q ? (size_t) (q - p) : strlen(p);
    if (wl >= sizeof(what)) return 404;
    memcpy(what, p, wl);
    what[wl] = 0;
    if (q) q++;
    char v[32];
    int status;
    pthread_mutex_lock(&g_lock);
    if (!strcmp(what, "hbbtv")) {
        if (!g_ait_known) { /* 404: it is still coming */
            status = reply(body, len, NULL, 404);
        } else {
            strbuf j = {0};
            sb_add(&j, "{\"apps\":[");
            int first = 1;
            for (int i = 0; i < AIT_SECTIONS; i++)
                if (g_ait_sec[i] && *g_ait_sec[i]) {
                    sb_addf(&j, "%s%s", first ? "" : ",", g_ait_sec[i]);
                    first = 0;
                }
            sb_add(&j, "]}");
            status = reply(body, len, sb_take(&j, NULL), 500);
        }
    } else if (!strcmp(what, "dvbsub")) {
        if (qparam(q, "pid", v, sizeof(v))) {
            int pid = atoi(v), page = qparam(q, "page", v, sizeof(v)) ? atoi(v) : 1;
            uint64_t since = qparam(q, "since", v, sizeof(v)) ? strtoull(v, NULL, 10) : 0;
            char *j = NULL;
            for (int i = 0; i < g_ndvb && !j; i++)
                if (g_dvb[i].index == pid && g_dvb[i].comp == page) j = dvbsubdec_events_json(g_dvb[i].dec, since);
            status = reply(body, len, j, 404);
        } else {
            strbuf j = {0};
            sb_add(&j, "{\"streams\":[");
            for (int i = 0; i < g_ndvb; i++) {
                char lang[4] = "";
                size_t o = 0;
                for (const char *c = g_dvb[i].lang; *c && o < 3; c++)
                    if (isalnum((unsigned char) *c)) lang[o++] = *c;
                lang[o] = 0;
                /* kind (0x20.. hearing impaired): only tvh with HTSP extension, otherwise 0 */
                sb_addf(&j, "%s{\"pid\":%d,\"lang\":\"%s\",\"type\":%d,\"page\":%d}", i ? "," : "", g_dvb[i].index,
                        lang, g_dvb[i].type, g_dvb[i].comp);
            }
            sb_add(&j, "]}");
            status = reply(body, len, sb_take(&j, NULL), 500);
        }
    } else if (!g_ttx) {
        status = reply(body, len, NULL, 404);
    } else if (!strcmp(what, "subtitles")) {
        if (qparam(q, "page", v, sizeof(v))) {
            int page = (int) strtoul(v, NULL, 16);
            uint64_t since = qparam(q, "since", v, sizeof(v)) ? strtoull(v, NULL, 10) : 0;
            status = reply(body, len, ttxdec_subtitles_json(g_ttx, page, since), 500);
        } else {
            /* only the pages tvh or the PMT announce: a shared teletext (ORF)
             * carries the subtitle bit on other programmes' pages too, and Das
             * Erste announces DVB subtitles only (bit on 150 German, 799
             * Danish, 775 empty) */
            pmtinfo_page pp[MAX_TTXSUB];
            int np = g_nttxsub;
            const char *source = "tvh";
            for (int i = 0; i < np; i++) {
                pp[i].page = g_ttxsub[i].page;
                pp[i].type = g_ttxsub[i].type;
                snprintf(pp[i].lang, sizeof(pp[i].lang), "%s", g_ttxsub[i].lang);
            }
            if (!np) {
                np = pmtinfo_pages(g_channel, pp, MAX_TTXSUB); /* -1: not known (yet) */
                source = "pmt";
            }
            strbuf j = {0};
            sb_add(&j, "{\"pages\":[");
            for (int i = 0; i < np; i++) sb_addf(&j, "%s\"%03X\"", i ? "," : "", pp[i].page);
            sb_add(&j, "],\"info\":[");
            for (int i = 0; i < np; i++)
                sb_addf(&j, "%s{\"page\":\"%03X\",\"lang\":\"%s\",\"type\":%d}", i ? "," : "", pp[i].page,
                        pp[i].lang, pp[i].type);
            sb_addf(&j, "],\"source\":\"%s\"}", source);
            status = reply(body, len, sb_take(&j, NULL), 500);
        }
    } else if (!strcmp(what, "pages")) {
        status = reply(body, len, ttxdec_pages_json(g_ttx), 500);
    } else {
        char *end = NULL;
        unsigned long page = strtoul(what, &end, 16);
        if (strlen(what) != 3 || !end || *end || page < 0x100 || page > 0x8FF) {
            status = reply(body, len, NULL, 404);
        } else {
            int sub = qparam(q, "sub", v, sizeof(v)) ? (int) strtoul(v, NULL, 16) : -1;
            status = reply(body, len, ttxdec_page_json(g_ttx, (int) page, sub), 404);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return status;
}

void sidedata_set_ttx_initial(int page) {
    pthread_mutex_lock(&g_lock);
    if (page && !g_ttx_initial) g_ttx_initial = page;
    pthread_mutex_unlock(&g_lock);
}

int sidedata_ttx_initial_page(void) {
    pthread_mutex_lock(&g_lock);
    int p = g_ttx ? g_ttx_initial : 0;
    pthread_mutex_unlock(&g_lock);
    return p;
}

void sidedata_init(player *p) {
    player_side s = {.start = on_start, .data = on_data, .skip = on_skip, .user = NULL};
    player_set_side(p, &s);
    fetch_set_local(local_get);
}
