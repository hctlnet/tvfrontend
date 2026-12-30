/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tsmux.h"

#include <stdlib.h>
#include <string.h>

enum { PID_PMT = 0x100, PID_CLOCK = 0x110, PID_VIDEO = 0x111, PID_AUDIO = 0x112 };
enum { CC_PAT, CC_PMT, CC_CLOCK, CC_VIDEO, CC_AUDIO };

#define PSI_EVERY90 (90 * 200)
#define CLOCK_BEHIND90 (90 * 3000) /* a stream that stops does not hold the clock longer */

static uint32_t crc32_mpeg(const uint8_t *p, size_t n) {
    uint32_t c = 0xffffffff;
    while (n--) {
        c ^= (uint32_t) *p++ << 24;
        for (int i = 0; i < 8; i++) c = c & 0x80000000u ? c << 1 ^ 0x04c11db7 : c << 1;
    }
    return c;
}

int tsmux_audio_ok(es_codec c) {
    return c == ES_MPA || c == ES_AC3 || c == ES_EAC3 || c == ES_AAC_ADTS || c == ES_AAC_LATM || c == ES_DTS;
}

void tsmux_init(tsmux *m, es_codec video, es_codec audio) {
    uint8_t *buf = m->buf;
    size_t cap = m->cap;
    memset(m, 0, sizeof(*m));
    m->buf = buf;
    m->cap = cap;
    m->video = video;
    m->audio = tsmux_audio_ok(audio) ? audio : ES_NONE;
    m->last90[0] = m->last90[1] = -1;
}

void tsmux_free(tsmux *m) {
    free(m->buf);
    memset(m, 0, sizeof(*m));
}

static uint8_t *packet(tsmux *m, int pid, int start, int cc, int payload, int adapt) {
    uint8_t *p = m->buf + m->len;
    m->len += 188;
    p[0] = 0x47;
    p[1] = (uint8_t) ((start ? 0x40 : 0) | pid >> 8);
    p[2] = (uint8_t) pid;
    p[3] = (uint8_t) ((adapt ? 0x20 : 0) | (payload ? 0x10 : 0) | (m->cc[cc] & 15));
    if (payload) m->cc[cc]++;
    return p + 4;
}

/* a table section in one packet */
static void section(tsmux *m, int pid, int cc, uint8_t *s, size_t n) {
    s[1] = (uint8_t) (0xb0 | (n + 1) >> 8); /* length: from byte 3 on, with the CRC */
    s[2] = (uint8_t) (n + 1);
    uint32_t c = crc32_mpeg(s, n);
    for (int i = 0; i < 4; i++) s[n++] = (uint8_t) (c >> (24 - 8 * i));
    uint8_t *p = packet(m, pid, 1, cc, 1, 0);
    p[0] = 0;
    memcpy(p + 1, s, n);
    memset(p + 1 + n, 0xff, 184 - 1 - n);
}

static size_t es_entry(uint8_t *s, int type, int pid, int tag) {
    size_t n = 0;
    s[n++] = (uint8_t) type;
    s[n++] = (uint8_t) (0xe0 | pid >> 8);
    s[n++] = (uint8_t) pid;
    s[n++] = 0xf0;
    s[n++] = tag ? 3 : 0;
    if (tag) { /* DVB descriptor of a codec in private data */
        s[n++] = (uint8_t) tag;
        s[n++] = 1;
        s[n++] = 0;
    }
    return n;
}

static void tables(tsmux *m) {
    uint8_t s[184] = {0x00, 0, 0, 0, 1, 0xc1, 0, 0, 0, 1, 0xe0 | PID_PMT >> 8, PID_PMT & 255};
    section(m, 0, CC_PAT, s, 12);
    uint8_t t[184] = {0x02, 0, 0, 0, 1, 0xc1, 0, 0, 0xe0 | PID_CLOCK >> 8, PID_CLOCK & 255, 0xf0, 0};
    size_t n = 12;
    if (m->video != ES_NONE) /* (a player waits for every stream that is named here) */
        n += es_entry(t + n, m->video == ES_MPEG2V ? 0x02 : m->video == ES_HEVC ? 0x24 : 0x1b, PID_VIDEO, 0);
    switch (m->audio) {
    case ES_MPA: n += es_entry(t + n, 0x04, PID_AUDIO, 0); break;
    case ES_AAC_ADTS: n += es_entry(t + n, 0x0f, PID_AUDIO, 0); break;
    case ES_AAC_LATM: n += es_entry(t + n, 0x11, PID_AUDIO, 0); break;
    case ES_AC3: n += es_entry(t + n, 0x06, PID_AUDIO, 0x6a); break;
    case ES_EAC3: n += es_entry(t + n, 0x06, PID_AUDIO, 0x7a); break;
    case ES_DTS: n += es_entry(t + n, 0x06, PID_AUDIO, 0x7b); break;
    default: break;
    }
    section(m, PID_PMT, CC_PMT, t, n);
}

static void clock_packet(tsmux *m) {
    uint8_t *p = packet(m, PID_CLOCK, 0, CC_CLOCK, 0, 1);
    int64_t c = m->clock90 & ((1LL << 33) - 1);
    p[0] = 183;
    p[1] = 0x10;
    p[2] = (uint8_t) (c >> 25);
    p[3] = (uint8_t) (c >> 17);
    p[4] = (uint8_t) (c >> 9);
    p[5] = (uint8_t) (c >> 1);
    p[6] = (uint8_t) ((c & 1) << 7 | 0x7e);
    p[7] = 0;
    memset(p + 8, 0xff, 176);
}

/* behind both streams by TSMUX_LEAD90, never back */
static void clock_to(tsmux *m, int video, int64_t pts90) {
    m->last90[video] = pts90;
    int64_t a = m->last90[0], v = m->last90[1];
    int64_t lo = a < 0 ? v : v < 0 ? a : a < v ? a : v, hi = a > v ? a : v;
    if (lo < hi - CLOCK_BEHIND90) lo = hi - CLOCK_BEHIND90;
    int64_t c = lo - TSMUX_LEAD90;
    if (c < 0) c = 0;
    if (!m->started) {
        m->started = 1;
        m->first90 = m->clock90 = c;
    } else if (c <= m->clock90) {
        return;
    }
    m->clock90 = c;
    if (!m->cc[CC_PAT] || c - m->psi90 >= PSI_EVERY90) {
        tables(m);
        m->psi90 = c;
    }
    clock_packet(m);
}

/* In a transport stream every H.264 picture has to begin with an access unit delimiter: a player may tell the pictures
 * apart by it (ISO/IEC 13818-1, 2.14.1) */
static int delimited(const uint8_t *d, size_t n) {
    size_t i = 0;
    while (i < n && !d[i]) i++;
    return i >= 2 && i + 1 < n && d[i] == 1 && (d[i + 1] & 31) == 9;
}

const uint8_t *tsmux_pes(tsmux *m, int video, const uint8_t *data, size_t len, int64_t pts90, size_t *out) {
    size_t need = (len / 184 + 6) * 188;
    if (need > m->cap) {
        uint8_t *b = realloc(m->buf, need * 3 / 2);
        if (!b) return NULL;
        m->buf = b;
        m->cap = need * 3 / 2;
    }
    m->len = 0;
    clock_to(m, video, pts90);

    int mpeg_audio = m->audio == ES_MPA || m->audio == ES_AAC_ADTS || m->audio == ES_AAC_LATM;
    /* the header, and a delimiter where there is none */
    uint8_t h[20] = {0, 0, 1, (uint8_t) (video ? 0xe0 : mpeg_audio ? 0xc0 : 0xbd), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 9, 0xf0};
    size_t hl = video && m->video == ES_H264 && !delimited(data, len) ? 20 : 14, pl = len + hl - 6;
    if (pl > 65535) pl = 0; /* (video only: open length) */
    int64_t t = pts90 & ((1LL << 33) - 1);
    h[4] = (uint8_t) (pl >> 8);
    h[5] = (uint8_t) pl;
    h[6] = 0x84; /* the data begins with an access unit */
    h[7] = 0x80;
    h[8] = 5;
    h[9] = (uint8_t) (0x21 | (t >> 29 & 0x0e));
    h[10] = (uint8_t) (t >> 22);
    h[11] = (uint8_t) (0x01 | (t >> 14 & 0xfe));
    h[12] = (uint8_t) (t >> 7);
    h[13] = (uint8_t) (0x01 | (t << 1 & 0xfe));

    size_t left = hl + len;
    for (int first = 1; left; first = 0) {
        size_t n = left < 184 ? left : 184, fill = 184 - n;
        uint8_t *p = packet(m, video ? PID_VIDEO : PID_AUDIO, first, video ? CC_VIDEO : CC_AUDIO, 1, fill > 0);
        if (fill) {
            p[0] = (uint8_t) (fill - 1);
            if (fill > 1) {
                p[1] = 0;
                memset(p + 2, 0xff, fill - 2);
            }
            p += fill;
        }
        left -= n;
        if (hl) {
            memcpy(p, h, hl);
            p += hl;
            n -= hl;
            hl = 0;
        }
        memcpy(p, data, n);
        data += n;
    }
    *out = m->len;
    return m->buf;
}
