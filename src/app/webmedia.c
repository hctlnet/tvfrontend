/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Media server for WebKit's own playback, see webmedia.h.
 *
 * Course of a session (both sinks of a WebKit pipeline, HELLO key):
 * as soon as the announced streams have their caps and data (video from a
 * keyframe on), the main thread creates the pipeline (live picture off first), the
 * feeder loads it (BUFFERSTREAM, PTS base: first keyframe at margin as in the
 * live player) and feeds the queues alternately by PTS. What the
 * decoder takes goes back as an ACK - only then does the sink send more
 * (back-pressure via credit, the connection itself is always read
 * immediately). Position from FRAMEREADY, end from ENDOFSTREAM after pushEOS.
 * FLUSH (seek): unload the pipeline and reload it from the data of the new
 * epoch.
 *
 * Where a pipeline starts: the decoder needs video from a keyframe on, but the
 * picture that WebKit wants (SEGMENT: the target of the seek) usually comes
 * after it. The PTS base is the keyframe, and the TV decodes up to the target
 * without showing anything (ptsToDecode).
 *
 * WebKit can also flush one stream alone, for example when a page replaces
 * buffered video with a better quality. The other stream goes on, but what the
 * old pipeline had taken from it and not played yet would be lost. The units
 * therefore stay here until their time has been shown, and a reload puts them
 * back at the head of the queue.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* accept4, struct ucred */
#endif
#include "webmedia.h"

#include "cJSON.h"
#include "cdm.h"
#include "log.h"
#include "platform.h"
#include "smp_api.h"
#include "webdrm.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NO_TIME INT64_MIN
#define MS 1000000LL

enum { M_HELLO = 1, M_CAPS, M_DATA, M_FLUSH, M_EOS, M_STATE, M_RECT, M_VOLUME, M_SEGMENT };
enum { T_WINDOW = 101, T_ACK, T_POS, T_EOSDONE, T_ERROR };

#define WINDOW_VIDEO (4u << 20)
#define WINDOW_AUDIO (512u << 10)
#define MARGIN_MS 1000   /* first keyframe at this PTS (like the live player) */
#define GRACE_MS 150     /* after the first HELLO, wait this long for the second stream */
#define TARGET_MS 1000   /* wait this long for the video to reach the seek target */
#define POS_MS 200       /* report the position this often */
#define NO_PICTURE_MS 10000 /* everything is fed, but no picture ever came */
#define ENOUGH_MS 2000   /* with this much of every stream a pipeline can play */
#define STUCK_MS 1500    /* ... and does so at most 80 ms after its first picture, or never */
#define STUCK_MAX 2      /* load again this often before giving up */
#define BAD_MAX 100      /* units in a row that nothing can play: an error for the page */
#define ACK_STEP (64u << 10)
#define KEEP_VIDEO (24u << 20) /* units kept for a reload, at most */
#define KEEP_AUDIO (4u << 20)

#define DATA_KEY 1
#define DATA_CRYPTO 4

typedef struct item {
    struct item *next;
    int64_t pts, dur;
    uint32_t flags, len;
    uint32_t epoch;  /* of the stream when the unit arrived */
    int fed;         /* a pipeline has already had it: its bytes are in "consumed" */
    uint8_t *crypto; /* crypto block (DATA_CRYPTO), NULL = clear */
    uint32_t clen;
    uint8_t *svp;    /* from the CDM for the secure path (fed instead of data) */
    uint32_t svplen;
    uint8_t data[];
} item;

static void item_free(item *it) {
    free(it->crypto);
    free(it->svp);
    free(it);
}

struct wm_session;

typedef struct {
    struct wm_session *s;
    int gen;
    int unloaded; /* flag_set/flag_get */
} cbctx;

typedef struct wm_stream {
    struct wm_session *sess;
    struct wm_stream *zombie; /* replaced streams of the session (freed only on teardown) */
    int fd;
    int video;
    pthread_mutex_t wlock; /* writing to fd */
    /* under sess->lock */
    char codec[8];
    int width, height, rate, channels, aot;
    double fps;
    int have_caps;
    uint32_t epoch;
    item *qh, *qt;
    size_t qbytes;
    item *kh, *kt;       /* fed, but not shown yet: for a reload without a flush */
    size_t kbytes;
    uint64_t consumed, acked, frames;
    int eos, closed, key_seen;
    int eos_told;        /* this end has been confirmed without a pipeline */
    int64_t last_end, full_until;
    int64_t target;      /* SEGMENT: stream time WebKit wants to play from, NO_TIME = not known */
    double speed;        /* SEGMENT: how fast */
    int64_t max_pts;     /* the latest unit of this epoch, NO_TIME = none */
    int64_t t_first;     /* when its first unit came */
    int in_epoch;        /* the last pipeline played this epoch */
    /* EME: system ID from the caps ("" = unknown), the stream is encrypted;
     * the last crypto info for its clear samples */
    char protection[48];
    int drm;
    int last_scheme;
    uint8_t last_kid[16];
    uint32_t last_kid_len;
    char last_sid[256];
    int bad; /* units in a row that the decoder or the CDM has refused */
    int64_t drm_wait_since; /* its next unit has been waiting for a key since then, 0 = it is not */
} wm_stream;

typedef struct wm_session {
    struct wm_session *next;
    char key[96];
    pthread_mutex_t lock;
    pthread_cond_t cond;
    wm_stream *st[2]; /* [0] audio, [1] video */
    wm_stream *zombies;
    int readers;      /* reader threads still attached to the session */
    int playing;      /* WebKit is playing (STATE) */
    int volume;       /* the sound as the page wants it (VOLUME): 0 (silent) to 100 */
    int64_t t_hello, t_flush;
    int gone, need_reload, failed;
    int taken; /* the TV has given the decoder of this paused video to another one */
    /* main thread */
    int req_api, req_release, finished;
    smp_api *api;
    cbctx *ctx;
    char window[128];
    int rect[4], rect_dirty;
    char *video_info; /* VIDEO_INFO that webOS 4 has not been told yet, NULL = none */
    int video_w, video_h;
    /* Feeder */
    pthread_t thread;
    int gen, loaded, play_issued, fed_any, eos_pushed, ended, loads;
    int in_pipe[2];    /* the pipeline has audio, video (not a stream that is already over) */
    int64_t from;      /* stream time of the first picture the decoder shows */
    int64_t wanted;    /* ... and the one that WebKit wants: never report an earlier one */
    int64_t resume;    /* position at the end of the last pipeline, NO_TIME = none */
    int64_t end;       /* with ended: end of the last unit */
    int64_t played_at; /* when Play() was called */
    int64_t ready_at;  /* since when nothing has kept the pipeline from playing, 0 = something does */
    int stuck;         /* pipelines in a row that did not start although nothing kept them from it */
    char drm_ks[48];   /* key system of the loaded pipeline, "" = without DRM */
    int decode;        /* the CDM returns the video of this pipeline as pictures only (cdm_decode) */
    uint32_t decode_run;
    int decode_over;   /* ... and has returned the last of them */
    cdm_picture *pics; /* those that the pipeline has not taken yet */
    int64_t drm_note;  /* last "waiting for CDM/keys" message */
    uint64_t drm_errors;
    int64_t base, eos_pushed_at;
    int volume_set;    /* what the pipeline has been told */
    /* pipeline events */
    int64_t frame_pts; /* atomic: PTS of the last shown frame (pipeline time), -1 = none */
    int64_t frame_at;  /* atomic: when frame_pts last changed (ns), 0 = not yet */
    int load_completed, has_picture, has_played, got_eos; /* flag_set/flag_get */
} wm_session;

static struct {
    webmedia_actions act;
    void (*wake)(void);
    int view_w, lfd, live_taken;
    char name[64];
    char ctype[16];
    pthread_mutex_t lock; /* session list */
    wm_session *sessions;
    int64_t idle_since;
} W = {.lfd = -1, .lock = PTHREAD_MUTEX_INITIALIZER, .ctype = "LIVE"};

static int64_t now_ns(void) { return mt_now_ns(); }

/* what the pipeline's callbacks report from a thread of the TV's library */
static void flag_set(int *f, int v) { __atomic_store_n(f, v, __ATOMIC_RELEASE); }
static int flag_get(const int *f) { return __atomic_load_n(f, __ATOMIC_ACQUIRE); }

static void wake(void) {
    if (W.wake) W.wake();
}

static void timed_wait(pthread_cond_t *c, pthread_mutex_t *m, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long) ms * 1000000L;
    ts.tv_sec += ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(c, m, &ts);
}

/* ------------------------------------------------------------------ */
/* Connection                                                          */
/* ------------------------------------------------------------------ */

static int read_all(int fd, void *buf, size_t n) {
    char *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return 0;
        p += r;
        n -= (size_t) r;
    }
    return 1;
}

static void send_msg(wm_stream *st, uint32_t type, const void *a, size_t an) {
    uint32_t h[2] = {type, (uint32_t) an};
    struct iovec iov[2] = {{h, sizeof(h)}, {(void *) a, an}};
    int n = 2;
    struct iovec *v = iov;
    pthread_mutex_lock(&st->wlock);
    while (n > 0) {
        struct msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = v;
        m.msg_iovlen = (size_t) n;
        ssize_t r = sendmsg(st->fd, &m, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) break;
        while (n > 0 && (size_t) r >= v->iov_len) {
            r -= (ssize_t) v->iov_len;
            v++;
            n--;
        }
        if (n > 0) {
            v->iov_base = (char *) v->iov_base + r;
            v->iov_len -= (size_t) r;
        }
    }
    pthread_mutex_unlock(&st->wlock);
}

static void send_ack(wm_stream *st) {
    uint8_t b[16] = {0};
    memcpy(b, &st->epoch, 4);
    memcpy(b + 8, &st->consumed, 8);
    st->acked = st->consumed;
    send_msg(st, T_ACK, b, sizeof(b));
}

static void send_all_streams(wm_session *s, uint32_t type, const void *a, size_t an) {
    for (int i = 0; i < 2; i++)
        if (s->st[i] && !s->st[i]->closed) send_msg(s->st[i], type, a, an);
}

static void send_error(wm_session *s, const char *text) {
    mt_log("[webmedia] %s: error to page: %s", s->key, text);
    send_all_streams(s, T_ERROR, text, strlen(text));
}

static void drop_list(item **head, item **tail, size_t *bytes) {
    while (*head) {
        item *n = (*head)->next;
        item_free(*head);
        *head = n;
    }
    *tail = NULL;
    *bytes = 0;
}

static void drop_queue(wm_stream *st) {
    drop_list(&st->qh, &st->qt, &st->qbytes);
    drop_list(&st->kh, &st->kt, &st->kbytes);
}

static item *take_head(wm_stream *st) {
    item *it = st->qh;
    st->qh = it->next;
    if (!st->qh) st->qt = NULL;
    st->qbytes -= it->len;
    it->next = NULL;
    return it;
}

/* The decoder does not need the first unit of the queue. It counts as taken,
 * otherwise the sink would wait for its credit forever */
static void skip_head(wm_stream *st) {
    item *it = take_head(st);
    if (!it->fed) st->consumed += it->len;
    item_free(it);
}

/* The decoder has taken the unit; it stays here until it has been shown */
static void keep(wm_stream *st, item *it) {
    it->fed = 1;
    free(it->svp); /* the CDM creates it again if necessary */
    it->svp = NULL;
    it->svplen = 0;
    if (st->kt) st->kt->next = it;
    else st->kh = it;
    st->kt = it;
    st->kbytes += it->len;
}

/* The picture at pos is on screen: a reload would need audio from there on and
 * video from the last keyframe before it. (Without a position, or with a
 * decoder that takes everything at once, the oldest units are dropped.) */
static void trim_kept(wm_stream *st, int64_t pos) {
    const item *first = NULL;
    size_t most = st->video ? KEEP_VIDEO : KEEP_AUDIO;
    if (pos != NO_TIME)
        for (const item *i = st->kh; i && i->pts <= pos; i = i->next)
            if (!st->video || (i->flags & DATA_KEY)) first = i;
    while (st->kh && ((first && st->kh != first) || st->kbytes > most)) {
        item *it = st->kh;
        if (it == first) first = NULL;
        st->kh = it->next;
        if (!st->kh) st->kt = NULL;
        st->kbytes -= it->len;
        item_free(it);
    }
}

/* The pipeline is gone: what it has not shown yet goes back into the queue */
static void refill(wm_stream *st) {
    if (!st->kh) return;
    st->kt->next = st->qh;
    if (!st->qt) st->qt = st->kt;
    st->qh = st->kh;
    st->qbytes += st->kbytes;
    st->kh = st->kt = NULL;
    st->kbytes = 0;
}

/* the stream does not exist (any more) or is closed */
static int open_stream(const wm_stream *st) { return st && !st->closed; }

/* the stream has ended and nothing of it is left to play */
static int over(const wm_stream *st) { return st->eos && !st->qh; }

/* under W.lock; locks the session, so that it cannot end before the new stream is there */
static wm_session *find_session(const char *key) {
    for (wm_session *s = W.sessions; s; s = s->next) {
        if (strcmp(s->key, key)) continue;
        pthread_mutex_lock(&s->lock);
        if (!s->finished && !s->gone) return s;
        pthread_mutex_unlock(&s->lock);
    }
    return NULL;
}

static void *feeder_main(void *arg);

/* HELLO: attach the stream to its session (new session = new feeder) */
static wm_stream *attach(int fd, const char *json) {
    cJSON *j = cJSON_Parse(json);
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(j, "session");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(j, "stream");
    if (!cJSON_IsString(k) || !cJSON_IsString(t)) {
        cJSON_Delete(j);
        return NULL;
    }
    int video = !strcmp(t->valuestring, "video");
    pthread_mutex_lock(&W.lock);
    wm_session *s = find_session(k->valuestring);
    if (!s) {
        s = calloc(1, sizeof(*s));
        if (!s) {
            pthread_mutex_unlock(&W.lock);
            cJSON_Delete(j);
            return NULL;
        }
        snprintf(s->key, sizeof(s->key), "%s", k->valuestring);
        pthread_mutex_init(&s->lock, NULL);
        pthread_cond_init(&s->cond, NULL);
        s->t_hello = now_ns();
        s->frame_pts = -1;
        s->resume = s->end = NO_TIME;
        s->volume = s->volume_set = 100;
        if (pthread_create(&s->thread, NULL, feeder_main, s) != 0) {
            free(s);
            pthread_mutex_unlock(&W.lock);
            cJSON_Delete(j);
            return NULL;
        }
        s->next = W.sessions;
        W.sessions = s;
        pthread_mutex_lock(&s->lock);
        mt_log("[webmedia] new session %s", s->key);
    }
    wm_stream *st = calloc(1, sizeof(*st));
    if (st) {
        st->sess = s;
        st->fd = fd;
        st->video = video;
        st->last_end = st->target = st->max_pts = NO_TIME;
        st->speed = 1;
        pthread_mutex_init(&st->wlock, NULL);
        wm_stream *old = s->st[video];
        if (old) { /* same stream reconnected: the old one is done (freed on teardown) */
            old->closed = 1;
            drop_queue(old);
            shutdown(old->fd, SHUT_RDWR);
            old->zombie = s->zombies;
            s->zombies = old;
        }
        s->st[video] = st;
        s->readers++;
        s->need_reload = 1; /* a pipeline that is there, or being loaded, does not know it */
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);
        mt_log("[webmedia] %s: %s connected", s->key, video ? "video" : "audio");
        char w[48];
        int n = snprintf(w, sizeof(w), "{\"window\":%u}", video ? WINDOW_VIDEO : WINDOW_AUDIO);
        send_msg(st, T_WINDOW, w, (size_t) n);
    } else {
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&W.lock);
    cJSON_Delete(j);
    return st;
}

static double jnum(const cJSON *o, const char *k, double def) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static void on_caps(wm_stream *st, const char *json) {
    cJSON *j = cJSON_Parse(json);
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(j, "codec");
    if (cJSON_IsString(c)) {
        wm_session *s = st->sess;
        if (st->have_caps && strcmp(st->codec, c->valuestring)) {
            /* the units of the old codec are not for the new pipeline */
            while (st->qh) skip_head(st);
            drop_queue(st);
            st->key_seen = 0;
            send_ack(st);
            s->need_reload = 1;
        }
        snprintf(st->codec, sizeof(st->codec), "%s", c->valuestring);
        st->width = (int) jnum(j, "width", 0);
        st->height = (int) jnum(j, "height", 0);
        st->fps = jnum(j, "fps", 0);
        st->rate = (int) jnum(j, "rate", 0);
        st->channels = (int) jnum(j, "channels", 0);
        st->aot = (int) jnum(j, "aot", 2);
        const cJSON *pr = cJSON_GetObjectItemCaseSensitive(j, "protection");
        snprintf(st->protection, sizeof(st->protection), "%s", cJSON_IsString(pr) ? pr->valuestring : "");
        if (cJSON_IsString(pr)) {
            if (!st->drm && !s->drm_ks[0]) s->need_reload = 1;
            st->drm = 1;
        }
        st->have_caps = 1;
        mt_log("[webmedia] %s: %s %s %dx%d %.2f fps %d Hz %d ch%s%s", s->key, st->video ? "video" : "audio", st->codec,
               st->width, st->height, st->fps, st->rate, st->channels, cJSON_IsString(pr) ? ", encrypted " : "",
               cJSON_IsString(pr) ? pr->valuestring : "");
    }
    cJSON_Delete(j);
}

/* Reader of a connection: accepts everything immediately (back-pressure only via ACK) */
static void *reader_main(void *arg) {
    int fd = (int) (intptr_t) arg;
    wm_stream *st = NULL;
    for (;;) {
        uint32_t h[2];
        if (!read_all(fd, h, sizeof(h)) || h[1] > (32u << 20)) break;
        uint32_t type = h[0], len = h[1];
        if (type == M_DATA && st && len >= 32) {
            uint8_t head[32];
            if (!read_all(fd, head, sizeof(head))) break;
            uint32_t flags, epoch, rest = len - 32, clen = 0;
            memcpy(&flags, head + 24, 4);
            memcpy(&epoch, head + 28, 4);
            /* encrypted: crypto block before the unit */
            uint8_t *crypto = NULL;
            if (flags & DATA_CRYPTO) {
                if (rest < 4 || !read_all(fd, &clen, 4) || clen > rest - 4 || clen > 65536) break;
                crypto = malloc(clen ? clen : 1);
                if (!crypto || !read_all(fd, crypto, clen)) {
                    free(crypto);
                    break;
                }
                rest -= 4 + clen;
            }
            item *it = malloc(sizeof(item) + rest);
            if (!it) {
                free(crypto);
                break;
            }
            memcpy(&it->pts, head, 8);
            memcpy(&it->dur, head + 16, 8);
            it->flags = flags;
            it->epoch = epoch;
            it->fed = 0;
            it->len = rest;
            it->crypto = crypto;
            it->clen = clen;
            it->svp = NULL;
            it->svplen = 0;
            it->next = NULL;
            if (!read_all(fd, it->data, it->len)) {
                item_free(it);
                break;
            }
            wm_session *s = st->sess;
            pthread_mutex_lock(&s->lock);
            int keep = epoch == st->epoch && it->pts != NO_TIME && !st->closed;
            /* video from a keyframe on */
            if (keep && st->video && !st->key_seen) keep = st->key_seen = (it->flags & DATA_KEY) != 0;
            if (keep) {
                if (it->crypto) {
                    st->drm = 1;
                    /* loaded without DRM (no hint in the caps): now reload with DRM */
                    if (s->loads && (!s->drm_ks[0] || (!TVF_LG_CDM && st->video && !s->decode)) && !s->need_reload) {
                        s->need_reload = 1;
                        mt_log("[webmedia] %s: %s encrypted - new pipeline with DRM", s->key,
                               st->video ? "video" : "audio");
                    }
                }
                if (st->qt) st->qt->next = it;
                else st->qh = it;
                st->qt = it;
                st->qbytes += it->len;
                st->frames++;
                if (st->max_pts == NO_TIME) st->t_first = now_ns();
                if (it->pts > st->max_pts) st->max_pts = it->pts;
                pthread_cond_broadcast(&s->cond);
            } else {
                /* discarded counts as taken, otherwise the sink waits forever */
                if (epoch == st->epoch) {
                    st->consumed += it->len;
                    send_ack(st);
                }
                item_free(it);
            }
            pthread_mutex_unlock(&s->lock);
            continue;
        }
        char *b = malloc((size_t) len + 1);
        if (!b) break;
        if (len && !read_all(fd, b, len)) {
            free(b);
            break;
        }
        b[len] = 0;
        if (!st) {
            if (type == M_HELLO && strstr(b, "\"drm\"")) { /* OpenCDM client (EME) */
                free(b);
                webdrm_serve(fd);
                return NULL;
            }
            if (type == M_HELLO) st = attach(fd, b);
            free(b);
            if (!st) break;
            continue;
        }
        wm_session *s = st->sess;
        int rect_changed = 0;
        pthread_mutex_lock(&s->lock);
        if (type == M_CAPS) {
            on_caps(st, b);
        } else if (type == M_FLUSH && len >= 4) {
            memcpy(&st->epoch, b, 4);
            drop_queue(st);
            st->consumed = st->acked = 0;
            st->eos = st->eos_told = st->key_seen = st->in_epoch = 0;
            st->last_end = st->target = st->max_pts = NO_TIME;
            st->speed = 1;
            s->need_reload = 1;
            s->t_flush = now_ns();
            mt_log("[webmedia] %s: %s FLUSH -> epoch %u", s->key, st->video ? "video" : "audio", st->epoch);
        } else if (type == M_EOS && len >= 4) {
            uint32_t e;
            memcpy(&e, b, 4);
            if (e == st->epoch) {
                st->eos = 1;
                st->eos_told = 0;
            }
            mt_log("[webmedia] %s: %s EOS after %llu units", s->key, st->video ? "video" : "audio",
                   (unsigned long long) st->frames);
        } else if (type == M_SEGMENT && len >= 20) {
            int64_t start;
            double speed;
            uint32_t e;
            memcpy(&start, b, 8);
            memcpy(&speed, b + 8, 8);
            memcpy(&e, b + 16, 4);
            if (e == st->epoch) {
                st->target = start >= 0 ? start : NO_TIME;
                st->speed = speed;
                mt_log("[webmedia] %s: %s from %.3f s, speed %g", s->key, st->video ? "video" : "audio", start / 1e9, speed);
            }
        } else if (type == M_STATE) {
            s->playing = strstr(b, "true") != NULL;
        } else if (type == M_RECT && st->video) {
            cJSON *j = cJSON_Parse(b);
            if (j) {
                s->rect[0] = (int) jnum(j, "x", 0);
                s->rect[1] = (int) jnum(j, "y", 0);
                s->rect[2] = (int) jnum(j, "w", 0);
                s->rect[3] = (int) jnum(j, "h", 0);
                s->rect_dirty = rect_changed = 1;
                cJSON_Delete(j);
            }
        } else if (type == M_VOLUME) {
            cJSON *j = cJSON_Parse(b);
            if (j && !st->video) {
                double v = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "mute")) ? 0 : jnum(j, "volume", 1);
                s->volume = v >= 1 ? 100 : v > 0 ? (int) (v * 100 + 0.5) : 0;
            }
            cJSON_Delete(j);
        }
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);
        free(b);
        if (rect_changed) wake();
    }
    if (!st) {
        close(fd);
        return NULL;
    }
    /* closed: the stream has ended; fd stays open until the session is torn down
     * (no reuse of the number while someone is still writing) */
    wm_session *s = st->sess;
    pthread_mutex_lock(&s->lock);
    if (s->st[st->video] == st && !st->closed) {
        st->closed = 1;
        drop_queue(st);
        mt_log("[webmedia] %s: %s disconnected", s->key, st->video ? "video" : "audio");
        if (!open_stream(s->st[0]) && !open_stream(s->st[1])) s->gone = 1;
    }
    s->readers--; /* touch nothing after this: the main thread cleans up */
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

static void *accept_main(void *arg) {
    (void) arg;
    for (;;) {
        int fd = accept4(W.lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            mt_log("[webmedia] accept: %s", strerror(errno));
            return NULL;
        }
        struct ucred cr;
        socklen_t cl = sizeof(cr);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) != 0 || cr.uid != getuid()) {
            mt_log("[webmedia] foreign connection rejected");
            close(fd);
            continue;
        }
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, reader_main, (void *) (intptr_t) fd) != 0) close(fd);
        pthread_attr_destroy(&at);
    }
}

/* ------------------------------------------------------------------ */
/* Pipeline                                                            */
/* ------------------------------------------------------------------ */

/* The TV unloads the pipeline because another one needs the decoder, whose Load() waits for that
 * (for 20 s, then it fails with 601). A video that the page has paused gets a new pipeline when it
 * plays again. Either a Feed() or error 600 tells, whichever comes first; with s->lock held */
static void lose_decoder(wm_session *s) {
    if (s->taken || s->failed) return;
    if (s->playing) {
        send_error(s, "decoder unloaded");
        s->failed = 1;
    } else s->taken = s->need_reload = 1;
}

static void event_cb(int type, int64_t num, const char *str, void *user) {
    cbctx *ctx = user;
    wm_session *s = ctx->s;
    if (type == SMP_EV_UNLOADCOMPLETED) {
        flag_set(&ctx->unloaded, 1);
        return;
    }
    if (ctx->gen != __atomic_load_n(&s->gen, __ATOMIC_ACQUIRE)) return;
    switch (type) {
    case SMP_EV_FRAMEREADY:
        if (num != __atomic_load_n(&s->frame_pts, __ATOMIC_RELAXED)) __atomic_store_n(&s->frame_at, mt_now_ns(), __ATOMIC_RELAXED);
        __atomic_store_n(&s->frame_pts, num, __ATOMIC_RELAXED);
        return;
    case SMP_EV_LOADCOMPLETED:
        flag_set(&s->load_completed, 1);
        mt_log("[webmedia] %s: LOADCOMPLETED", s->key);
        break;
    case SMP_EV_PLAYING:
        flag_set(&s->has_played, 1);
        mt_log("[webmedia] %s: PLAYING", s->key);
        break;
    case SMP_EV_PAUSED:
        mt_log("[webmedia] %s: PAUSED", s->key);
        break;
    case SMP_EV_ENDOFSTREAM:
        flag_set(&s->got_eos, 1);
        mt_log("[webmedia] %s: ENDOFSTREAM", s->key);
        break;
    case SMP_EV_STR_VIDEO_INFO: {
        mt_log("[webmedia] %s: VIDEO_INFO %s", s->key, str ? str : "");
        /* picture size for the exported window (source): otherwise the size of the
         * last live picture would apply - with a different size (768x432 after
         * a 720p channel) the crop is wrong. Changes with the quality level */
        const char *w = str ? strstr(str, "\"width\"") : NULL, *h = str ? strstr(str, "\"height\"") : NULL;
        const char *wc = w ? strchr(w, ':') : NULL, *hc = h ? strchr(h, ':') : NULL;
        int vw = wc ? atoi(wc + 1) : 0, vh = hc ? atoi(hc + 1) : 0;
        if (vw <= 0 || vh <= 0) return;
        flag_set(&s->has_picture, 1);
        if (W.act.source) W.act.source(vw, vh);
        /* webOS 4 keeps the video plane closed until it knows the picture: the main
         * thread, which owns the pipeline, passes this on */
        char *info = strdup(str);
        pthread_mutex_lock(&s->lock);
        free(s->video_info);
        s->video_info = info;
        s->video_w = vw;
        s->video_h = vh;
        pthread_mutex_unlock(&s->lock);
        wake();
        return;
    }
    case SMP_EV_STR_AUDIO_INFO: /* the TV has recognized the sound */
        mt_log("[webmedia] %s: AUDIO_INFO %.200s", s->key, str ? str : "");
        return;
    case SMP_EV_INT_ERROR:
    case SMP_EV_STR_ERROR:
        mt_log("[webmedia] %s: PIPELINE ERROR %d %lld %s", s->key, type, (long long) num,
               type == SMP_EV_STR_ERROR && str ? str : "");
        if (num == 601) mt_log("[webmedia] 601 = decoder busy");
        if (num != 600) return;
        pthread_mutex_lock(&s->lock);
        lose_decoder(s);
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);
        return;
    default:
        return;
    }
    pthread_mutex_lock(&s->lock);
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static const char *starfish_audio(const wm_stream *a) {
    if (!strcmp(a->codec, "AAC")) return "AAC";
    if (!strcmp(a->codec, "AC3")) return "AC3";
    if (!strcmp(a->codec, "EAC3")) return "AC3 PLUS";
    if (!strcmp(a->codec, "MPA")) return "MP3"; /* all layers, see the live player */
    return NULL;
}

static int build_payload(wm_session *s, char *out, size_t cap) {
    const wm_stream *v = s->in_pipe[1] ? s->st[1] : NULL, *a = s->in_pipe[0] ? s->st[0] : NULL;
    const char *vname = v ? (!strcmp(v->codec, "H265") ? "H265" : !strcmp(v->codec, "H264") ? "H264" : NULL) : NULL;
    const char *aname = a ? starfish_audio(a) : NULL;
    if (v && !vname) return -1;
    if (!v && !aname) return -1;
    const char *appid = getenv("APPID");
    if (!appid || !*appid) appid = "com.lsd.tvf";
    int n = snprintf(out, cap, "{\"args\":[{\"mediaTransportType\":\"BUFFERSTREAM\",\"option\":{\"appId\":\"%s\"", appid);
#define ADD(...) n += snprintf(out + n, n < (int) cap ? cap - (size_t) n : 0, __VA_ARGS__)
    if (s->window[0]) ADD(",\"windowId\":\"%s\"", s->window);
    ADD(",\"needAudio\":%s,\"queryPosition\":false,\"useDroppedFrameEvent\":true,\"seekMode\":\"keep-rate\"",
        aname ? "true" : "false");
    /* EME: the samples come from the CDM for the secure video path (like LG's
     * browser and Kodi: drm.type + svpVersion) */
    const char *drm = s->drm_ks[0] ? cdm_drm_type(s->drm_ks) : NULL;
    if (drm) ADD(",\"drm\":{\"type\":\"%s\"}", drm);
    if (strcmp(W.ctype, "none"))
        ADD(",\"transmission\":{\"contentsType\":\"%s\",\"trickType\":\"client-side\"}", W.ctype);
    ADD(",\"externalStreamingInfo\":{\"contents\":{\"codec\":{");
    if (vname) ADD("\"video\":\"%s\"", vname);
    if (aname) ADD("%s\"audio\":\"%s\"", vname ? "," : "", aname);
    ADD("},\"esInfo\":{\"pauseAtDecodeTime\":true,\"seperatedPTS\":true,\"ptsToDecode\":%lld",
        (long long) (MARGIN_MS * MS + s->from - s->base));
    if (v && v->fps > 0) ADD(",\"videoFpsValue\":%d,\"videoFpsScale\":1", (int) (v->fps + 0.5));
    ADD("},\"format\":\"RAW\",\"provider\":\"%s\"", appid);
    if (s->decode) ADD(",\"decodedPictures\":true"); /* (for smp_api of a PC) */
    if (aname && !strcmp(a->codec, "AAC"))
        ADD(",\"aacInfo\":{\"channels\":%d,\"profile\":%d,\"format\":\"adts\",\"frequency\":%g}", a->channels,
            a->aot ? a->aot : 2, a->rate / 1000.0);
    if (aname && !strcmp(a->codec, "EAC3"))
        ADD(",\"ac3PlusInfo\":{\"channels\":%d,\"frequency\":%g}", a->channels, a->rate / 1000.0);
    ADD("},\"streamQualityInfo\":true,\"streamQualityInfoNonFlushable\":true,"
        "\"streamQualityInfoCorruptedFrame\":true,\"restartStreaming\":false");
    if (drm) ADD(",\"svpVersion\":%d", cdm_svp_version(s->drm_ks));
    ADD(",\"bufferingCtrInfo\":{\"preBufferByte\":0,\"bufferMinLevel\":0,\"bufferMaxLevel\":0,"
        "\"qBufferLevelVideo\":0,\"qBufferLevelAudio\":0,"
        "\"srcBufferLevelVideo\":{\"minimum\":0,\"maximum\":%d},\"srcBufferLevelAudio\":{\"minimum\":0,\"maximum\":%d}}",
        8 << 20, 2 << 20);
    ADD("}");
    int hevc = vname && !strcmp(vname, "H265");
    ADD(",\"adaptiveStreaming\":{\"adaptiveResolution\":true,\"maxWidth\":%d,\"maxHeight\":%d,\"maxFrameRate\":60}",
        hevc ? 3840 : 1920, hevc ? 2160 : 1080);
    ADD("}}]}");
#undef ADD
    return n < (int) cap ? 0 : -1;
}

/* the second stream has had a moment to announce itself. The same goes for a
 * FLUSH: the second stream is flushed a few ms later, and until then there is
 * still data of the old epoch in its queue */
static int settled(const wm_session *s, int64_t now) {
    return now - s->t_hello >= GRACE_MS * MS && now - s->t_flush >= GRACE_MS * MS;
}

/* The video data reaches the seek target. Only then is it certain that there is
 * a picture to start with, because the video may end before the target. Do not
 * wait longer than a moment, though, nor if the credit is too small for that */
static int reaches_target(const wm_stream *st, int64_t now) {
    return !st->video || st->target == NO_TIME || st->max_pts >= st->target || st->eos ||
           st->qbytes >= WINDOW_VIDEO / 2 || now - st->t_first > TARGET_MS * MS;
}

/* ready to load: all announced streams with caps and data (video from a
 * keyframe on). One that has ended without any does not hold up the other:
 * after a seek beyond the end of the sound, only video is left */
static int ready_to_load(const wm_session *s) {
    int64_t now = now_ns();
    int any = 0;
    for (int i = 0; i < 2; i++) {
        const wm_stream *st = s->st[i];
        if (!open_stream(st) || over(st)) continue;
        if (!st->have_caps || !st->qh || !reaches_target(st, now)) return 0;
        any = 1;
    }
    return any && settled(s, now);
}

/* Nothing left to play in any stream (seek to the very end): confirm the end,
 * there is no pipeline that would do so */
static void tell_over(wm_session *s) {
    if (!settled(s, now_ns())) return;
    for (int i = 0; i < 2; i++)
        if (open_stream(s->st[i]) && !over(s->st[i])) return;
    for (int i = 0; i < 2; i++) {
        wm_stream *st = s->st[i];
        if (!open_stream(st) || st->eos_told) continue;
        st->eos_told = 1;
        send_msg(st, T_EOSDONE, &st->epoch, 4);
        mt_log("[webmedia] %s: %s is over, nothing to play", s->key, st->video ? "video" : "audio");
    }
}

/* What the next pipeline plays and from where (after ready_to_load);
 * 0 = something is still missing */
static int plan_load(wm_session *s) {
    wm_stream *a = s->st[0], *v = s->st[1];
    if (!open_stream(a) || over(a)) a = NULL;
    if (!open_stream(v) || over(v)) v = NULL;
    if (v && !(v->qh->flags & DATA_KEY)) {
        /* reloaded in the middle of the stream: from the next keyframe */
        while (v->qh && !(v->qh->flags & DATA_KEY)) skip_head(v);
        send_ack(v);
        if (!v->qh) return 0;
    }
    int64_t wanted = NO_TIME;
    for (int i = 0; i < 2; i++) {
        const wm_stream *st = i ? v : a;
        if (!st) continue;
        if (st->target > wanted) wanted = st->target;
        /* not flushed since the last pipeline: continue where that one stopped */
        if (st->in_epoch && s->resume > wanted) wanted = s->resume;
    }
    int64_t base = v ? v->qh->pts : NO_TIME;
    if (a && a->qh->pts < (wanted > base ? wanted : base)) {
        /* sound before the first picture */
        while (a->qh && a->qh->pts < (wanted > base ? wanted : base)) skip_head(a);
        send_ack(a);
        /* The sound at the target is still to come. If the video has used up its
         * credit (see reaches_target), the page cannot send any more until the
         * decoder takes some of it: load now, feed_one drops the sound before
         * the target */
        int full = v && v->qbytes >= WINDOW_VIDEO / 2;
        if (!a->qh && !a->eos && !full) return 0;
        if (!a->qh && a->eos) a = NULL;
    }
    if (!a && !v) return 0;
    if (!v) base = a->qh->pts;
    s->base = base;
    s->wanted = s->from = wanted > base ? wanted : base;
    /* the video ends before the target: its last picture */
    if (v && v->eos && v->max_pts < s->from) s->from = v->max_pts > base ? v->max_pts : base;
    s->in_pipe[0] = a != NULL;
    s->in_pipe[1] = v != NULL;
    return 1;
}

/* Feeder side: get the pipeline from the main thread or hand it back (under s->lock) */
static int get_api(wm_session *s) {
    s->req_api = 1;
    pthread_mutex_unlock(&s->lock);
    wake();
    pthread_mutex_lock(&s->lock);
    while (s->req_api && !s->gone) timed_wait(&s->cond, &s->lock, 100);
    s->req_api = 0;
    return s->api != NULL;
}

static void put_api(wm_session *s) {
    if (!s->api) return;
    s->req_release = 1;
    pthread_mutex_unlock(&s->lock);
    wake();
    pthread_mutex_lock(&s->lock);
    while (s->req_release) timed_wait(&s->cond, &s->lock, 100);
    s->loaded = s->play_issued = s->fed_any = s->eos_pushed = s->ended = 0;
    s->volume_set = 100;
    flag_set(&s->load_completed, 0);
    flag_set(&s->has_picture, 0);
    flag_set(&s->has_played, 0);
    flag_set(&s->got_eos, 0);
    s->end = NO_TIME;
    __atomic_store_n(&s->frame_pts, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->frame_at, 0, __ATOMIC_RELAXED);
}

/* The epoch says which data the position belongs to, so the position has to come
 * from the pipeline that plays this data. Only call this while no FLUSH is
 * waiting for a reload */
static void send_pos(wm_session *s, int64_t pos) {
    for (int i = 0; i < 2; i++) {
        wm_stream *st = s->st[i];
        if (!open_stream(st)) continue;
        uint8_t b[16] = {0};
        memcpy(b, &pos, 8);
        memcpy(b + 8, &st->epoch, 4);
        send_msg(st, T_POS, b, sizeof(b));
    }
}

/* Stream time of the picture on screen, NO_TIME = none yet */
static int64_t position(wm_session *s) {
    int64_t f = __atomic_load_n(&s->frame_pts, __ATOMIC_RELAXED);
    if (f < 0 && !s->in_pipe[1] && s->api) f = smp_api_current_playtime(s->api); /* audio only */
    if (f < 0) return NO_TIME;
    f += s->base - MARGIN_MS * MS;
    return f > s->wanted ? f : s->wanted;
}

/* ---------------- EME: samples for the secure path ---------------- */

typedef struct {
    cdm_sample cs;
    uint8_t iv[16], kid[16];
    uint32_t *subs;
    char sid[256];
} svp_job;

/* Crypto info of a unit (under s->lock); 0 = block broken */
static int svp_prepare(wm_stream *st, const item *it, svp_job *j) {
    memset(j, 0, sizeof(*j));
    if (!it->crypto) {
        /* clear sample of an encrypted stream (lead-in): also through the CDM,
         * the secure path takes everything in its own format. LG's Widevine wrapper
         * only accepts it as cenc with a zero IV and one fully clear subsample
         * (without IV or as "unencrypted": error 4, on the TV on 2 Nov) */
        j->subs = malloc(8);
        if (!j->subs) return 0;
        j->subs[0] = it->len;
        j->subs[1] = 0;
        j->cs.scheme = 1;
        memcpy(j->kid, st->last_kid, sizeof(j->kid));
        j->cs.kid = st->last_kid_len ? j->kid : NULL; /* otherwise cdm.cpp takes a usable one */
        j->cs.kid_len = st->last_kid_len;
        j->cs.iv = j->iv; /* zeros */
        j->cs.iv_len = 16;
        j->cs.subs = j->subs;
        j->cs.nsubs = 1;
        snprintf(j->sid, sizeof(j->sid), "%s", st->last_sid);
        return 1;
    }
    const uint8_t *p = it->crypto;
    if (it->clen < 16) return 0;
    uint32_t ivl = p[1], kidl = p[2], sidl = p[3], nsubs;
    memcpy(&j->cs.crypt, p + 4, 4);
    memcpy(&j->cs.skip, p + 8, 4);
    memcpy(&nsubs, p + 12, 4);
    if (ivl > 16 || kidl > 16 || nsubs > 4096 || it->clen < 16 + ivl + kidl + sidl + nsubs * 8) return 0;
    p += 16;
    memcpy(j->iv, p, ivl); /* 8-byte IV zero-padded to 16 (like Chromium) */
    p += ivl;
    memcpy(j->kid, p, kidl);
    p += kidl;
    snprintf(j->sid, sizeof(j->sid), "%.*s", (int) sidl, (const char *) p);
    p += sidl;
    /* the map comes from the page's media file: it must cover the unit exactly,
     * because the CDM's library relies on that */
    uint64_t covered = 0;
    for (uint32_t i = 0; i < nsubs * 2; i++) {
        uint32_t n;
        memcpy(&n, p + i * 4, 4);
        covered += n;
    }
    if (!nsubs || covered != it->len) return 0;
    j->subs = malloc(nsubs * 8);
    if (!j->subs) return 0;
    memcpy(j->subs, p, nsubs * 8);
    j->cs.scheme = it->crypto[0] == 2 ? 2 : 1;
    j->cs.kid = j->kid;
    j->cs.kid_len = kidl;
    j->cs.iv = j->iv;
    j->cs.iv_len = 16;
    j->cs.subs = j->subs;
    j->cs.nsubs = nsubs;
    st->last_scheme = j->cs.scheme;
    memcpy(st->last_kid, j->kid, sizeof(st->last_kid));
    st->last_kid_len = kidl;
    snprintf(st->last_sid, sizeof(st->last_sid), "%s", j->sid);
    return 1;
}

enum { SVP_OK, SVP_WAIT, SVP_FAIL };

/* Unit -> the CDM's SVP data (without s->lock) */
static int svp_run(const char *drm_ks, int video, svp_job *j, item *it, char *why, size_t wn) {
    tvf_cdm *c = j->sid[0] ? cdm_find_session(j->sid) : NULL;
    if (!c && !it->crypto) c = cdm_find_system(drm_ks);
    if (!c) {
        if (it->crypto) snprintf(why, wn, "session %.100s missing", j->sid);
        else snprintf(why, wn, "no CDM for %s", drm_ks);
        return SVP_WAIT;
    }
    uint8_t *out = NULL;
    uint32_t n = 0;
    int rc = cdm_decrypt(c, video, &j->cs, it->data, it->len, &out, &n);
    cdm_unref(c);
    if (rc == 2) {
        snprintf(why, wn, "no key");
        return SVP_WAIT;
    }
    if (rc) {
        snprintf(why, wn, "Decrypt -> %d", rc);
        return SVP_FAIL;
    }
    it->svp = out;
    it->svplen = n;
    return SVP_OK;
}

/* Unit -> the pictures that the CDM's decoder has ready now (without s->lock) */
static int svp_decode(const char *drm_ks, uint32_t run, svp_job *j, const item *it, cdm_picture **out, char *why, size_t wn) {
    tvf_cdm *c = j->sid[0] ? cdm_find_session(j->sid) : NULL;
    if (!c && !it->crypto) c = cdm_find_system(drm_ks);
    if (!c) {
        snprintf(why, wn, "no session yet");
        return SVP_WAIT;
    }
    j->cs.pts_us = it->pts / 1000;
    int rc = cdm_decode(c, run, &j->cs, it->data, it->len, out);
    cdm_unref(c);
    if (!rc) return SVP_OK;
    if (rc == 2) snprintf(why, wn, "no key");
    else snprintf(why, wn, "DecryptAndDecodeFrame -> %d", rc);
    return rc == 2 ? SVP_WAIT : SVP_FAIL;
}

static void add_pictures(wm_session *s, cdm_picture *p) {
    cdm_picture **at = &s->pics;
    while (*at) at = &(*at)->next;
    *at = p;
}

/* a picture of the CDM into the pipeline (under s->lock): 1 = taken (or not needed), 0 = full */
static int feed_picture(wm_session *s, wm_stream *st) {
    cdm_picture *p = s->pics;
    int64_t at = p->pts_us * 1000, pts = at - s->base + MARGIN_MS * MS;
    int before = at + MS < s->from; /* the decoder needed it, but the page starts later */
    smp_feed_result r = SMP_FEED_OK;
    char reply[160] = "";
    if (!before) {
        smp_api *api = s->api;
        s->pics = p->next; /* (nobody else feeds, but a FLUSH may come) */
        p->next = NULL;
        pthread_mutex_unlock(&s->lock);
        r = smp_api_feed(api, p->data, p->len, pts, SMP_ES_VIDEO, reply, sizeof(reply));
        pthread_mutex_lock(&s->lock);
        p->next = s->pics;
        s->pics = p;
    }
    if (r == SMP_FEED_FULL || r == SMP_FEED_PENDING) {
        st->full_until = now_ns() + 10 * MS;
        return 0;
    }
    if (r == SMP_FEED_ERROR) {
        mt_log("[webmedia] %s: Feed(picture) error: %s", s->key, reply);
        if (strstr(reply, "Unloading")) lose_decoder(s);
    } else s->fed_any = 1;
    s->pics = p->next;
    p->next = NULL;
    cdm_picture_free(p);
    return 1;
}

/* The video is over: the pictures that the CDM's decoder still has */
static void last_pictures(wm_session *s) {
    cdm_picture *p = NULL;
    char sid[sizeof(s->st[1]->last_sid)];
    snprintf(sid, sizeof(sid), "%s", s->st[1] ? s->st[1]->last_sid : "");
    uint32_t run = s->decode_run;
    pthread_mutex_unlock(&s->lock);
    tvf_cdm *c = cdm_find_session(sid); /* the one that has decoded the others */
    if (c) {
        cdm_decode(c, run, NULL, NULL, 0, &p);
        cdm_unref(c);
    }
    pthread_mutex_lock(&s->lock);
    add_pictures(s, p);
    s->decode_over = 1;
}

/* Unit back to the head of the queue (under s->lock) */
static void requeue(wm_stream *st, item *it, int64_t retry_ms) {
    it->next = st->qh;
    st->qh = it;
    if (!st->qt) st->qt = it;
    st->qbytes += it->len;
    st->full_until = now_ns() + retry_ms * MS;
}

/* one unit into the decoder: 1 = taken (or discarded), 0 = full */
static int feed_one(wm_session *s, wm_stream *st) {
    if (st->video && s->pics) return feed_picture(s, st);
    item *it = take_head(st);
    int64_t pts = it->pts - s->base + MARGIN_MS * MS;
    smp_api *api = s->api;
    int video = st->video;
    smp_feed_result r = SMP_FEED_OK;
    char reply[160] = "";
    int drop = !video && it->pts < s->from; /* audio before the first frame: discard */
    /* DRM pipeline: samples of encrypted streams go through the CDM */
    svp_job job;
    int cdm = !drop && s->drm_ks[0] && st->drm && !it->svp;
    int prep = cdm ? svp_prepare(st, it, &job) : 1;
    char ks[48];
    snprintf(ks, sizeof(ks), "%s", s->drm_ks);
    cdm_picture *pics = NULL;
    int decode = video && s->decode;
    uint32_t run = s->decode_run;
    pthread_mutex_unlock(&s->lock);
    int sv = SVP_OK;
    char why[192] = "";
    if (cdm) {
        sv = !prep    ? SVP_FAIL
             : decode ? svp_decode(ks, run, &job, it, &pics, why, sizeof(why))
                      : svp_run(ks, video, &job, it, why, sizeof(why));
        if (!prep) snprintf(why, sizeof(why), "crypto block broken");
        free(job.subs);
    }
    if (sv == SVP_OK && !drop && !decode)
        r = smp_api_feed(api, it->svp ? it->svp : it->data, it->svp ? it->svplen : it->len, pts,
                         video ? SMP_ES_VIDEO : SMP_ES_AUDIO, reply, sizeof(reply));
    pthread_mutex_lock(&s->lock);
    if (it->epoch != st->epoch) {
        /* WebKit has flushed the stream in the meantime (seek): the unit
         * belongs to the old position and must not get into the new queue */
        cdm_picture_free(pics);
        item_free(it);
        return 1;
    }
    add_pictures(s, pics);
    int64_t now = now_ns();
    if (sv == SVP_WAIT) {
        /* session/key not there yet (the page is fetching the licence) */
        if (st->closed) {
            item_free(it);
            return 1;
        }
        if (!st->drm_wait_since) st->drm_wait_since = now;
        if (now - s->drm_note > 2000 * MS) {
            s->drm_note = now;
            mt_log("[webmedia] %s: %s waiting (%s)", s->key, video ? "video" : "audio", why);
        }
        if (now - st->drm_wait_since > 20000 * MS) {
            send_error(s, "DRM: no key");
            s->failed = 1;
        }
        requeue(st, it, 50);
        return 0;
    }
    st->drm_wait_since = 0;
    if (sv == SVP_FAIL && s->drm_errors++ % 100 == 0)
        mt_log("[webmedia] %s: %s dropped: %s (%llu)", s->key, video ? "video" : "audio", why,
               (unsigned long long) s->drm_errors);
    if (r == SMP_FEED_FULL || r == SMP_FEED_PENDING) {
        if (st->closed) { /* closed in the meantime */
            item_free(it);
            return 1;
        }
        requeue(st, it, 10); /* with the SVP data: not through the CDM again */
        return 0;
    }
    if (r == SMP_FEED_ERROR) {
        if (st->bad % 100 == 0) mt_log("[webmedia] %s: Feed(%s) error: %s", s->key, video ? "V" : "A", reply);
        if (strstr(reply, "Unloading")) lose_decoder(s);
    }
    if (r != SMP_FEED_ERROR && sv != SVP_FAIL) st->bad = 0;
    else if (++st->bad == BAD_MAX && !st->closed && !s->failed && !s->taken) {
        send_error(s, video ? "the video cannot be decoded" : "the sound cannot be decoded");
        s->failed = 1;
    }
    s->fed_any = 1;
    int64_t end = it->pts + (it->dur > 0 ? it->dur : 0);
    if (st->last_end == NO_TIME || end > st->last_end) st->last_end = end;
    if (!it->fed) st->consumed += it->len;
    if (st->consumed - st->acked >= ACK_STEP || (!st->qh && st->consumed != st->acked)) send_ack(st);
    if (st->closed) item_free(it);
    else keep(st, it);
    return 1;
}

/* The pipeline has all it needs to play (asked when it takes nothing more at the moment) */
static int enough_to_play(const wm_session *s) {
    for (int i = 0; i < 2; i++) {
        const wm_stream *st = s->st[i];
        if (!s->in_pipe[i] || !open_stream(st)) continue;
        if (st->drm_wait_since) return 0; /* the page is still fetching the licence */
        if (st->eos || st->qh) continue; /* complete, or full */
        if (st->last_end == NO_TIME || st->last_end < s->wanted + ENOUGH_MS * MS) return 0;
    }
    return 1;
}

/* feed until the session ends or has to be reloaded (under s->lock) */
static void feed_loop(wm_session *s) {
    int64_t next_pos = 0, next_play = 0, next_volume = 0;
    for (int i = 0; i < 2; i++)
        if (s->st[i]) s->st[i]->drm_wait_since = s->st[i]->bad = 0;
    while (!s->gone && !s->need_reload && !s->failed) {
        int64_t now = now_ns();
        /* the position, also while the decoder is still being filled. (The
         * lock has been held since the check above, so no FLUSH is waiting.) */
        if (now >= next_pos) {
            int64_t pos = s->ended && s->end != NO_TIME ? s->end : position(s);
            for (int i = 0; i < 2; i++)
                if (open_stream(s->st[i])) trim_kept(s->st[i], pos);
            if (pos != NO_TIME) send_pos(s, pos);
            next_pos = now + POS_MS * MS;
        }
        /* the volume, before the first sound */
        if (s->in_pipe[0] && s->volume != s->volume_set && now >= next_volume &&
            (flag_get(&s->load_completed) || s->fed_any)) {
            int v = s->volume, last = flag_get(&s->load_completed);
            pthread_mutex_unlock(&s->lock);
            int ok = smp_api_set_volume(s->api, v);
            pthread_mutex_lock(&s->lock);
            if (ok || last) s->volume_set = v; /* a loaded pipeline that refuses it does so again */
            else next_volume = now + 100 * MS;
            continue;
        }
        /* play/pause like WebKit */
        if (s->playing && !s->play_issued && now >= next_play && (flag_get(&s->load_completed) || s->fed_any)) {
            double speed = s->st[s->in_pipe[1]]->speed;
            pthread_mutex_unlock(&s->lock);
            int ok = smp_api_play(s->api);
            if (ok && speed != 1 && !smp_api_set_rate(s->api, speed))
                mt_log("[webmedia] %s: the TV does not play at speed %g", s->key, speed);
            pthread_mutex_lock(&s->lock);
            if (ok) {
                s->play_issued = 1;
                s->played_at = now_ns();
                s->ready_at = 0;
            } else next_play = now + 100 * MS;
            continue;
        }
        if (!s->playing && s->play_issued) {
            pthread_mutex_unlock(&s->lock);
            smp_api_pause(s->api);
            pthread_mutex_lock(&s->lock);
            s->play_issued = 0;
            continue;
        }
        /* next unit: the stream with the smallest PTS that is not full */
        wm_stream *pick = NULL;
        int64_t pick_pts = 0;
        for (int i = 0; i < 2; i++) {
            wm_stream *st = s->st[i];
            if (!s->in_pipe[i] || !open_stream(st) || st->full_until > now) continue;
            if (!st->qh && !(i && s->pics)) continue;
            int64_t pts = i && s->pics ? s->pics->pts_us * 1000 : st->qh->pts;
            if (!pick || pts < pick_pts) pick = st, pick_pts = pts;
        }
        if (pick && (feed_one(s, pick) || s->need_reload)) continue;
        /* A pipeline that is told to play does so with its first picture. On webOS 4, one with a
         * UHD video did not and stayed on that picture for good. The next pipeline plays */
        int played = flag_get(&s->has_played);
        if (played) s->stuck = 0;
        if (played || !s->play_issued || !flag_get(&s->has_picture) || !enough_to_play(s)) s->ready_at = 0;
        else if (!s->ready_at) s->ready_at = now;
        else if (s->stuck < STUCK_MAX && now - s->ready_at > STUCK_MS * MS &&
                 now - __atomic_load_n(&s->frame_at, __ATOMIC_RELAXED) > STUCK_MS * MS) {
            s->stuck++;
            mt_log("[webmedia] %s: the TV does not start to play - loading again", s->key);
            s->need_reload = 1;
            continue;
        }
        const wm_stream *v = s->st[1];
        if (s->in_pipe[1] && open_stream(v) && over(v) && v->max_pts < s->from &&
            !__atomic_load_n(&s->frame_at, __ATOMIC_RELAXED)) {
            /* The video has ended before the target, which was not known yet when
             * the pipeline was loaded. It would never show a picture, so load it
             * again, starting with the last picture there is */
            s->need_reload = 1;
            continue;
        }
        /* end: all streams finished and fed -> pushEOS, then ENDOFSTREAM */
        int all_eos = 1, any = 0;
        int64_t end = NO_TIME;
        for (int i = 0; i < 2; i++) {
            wm_stream *st = s->st[i];
            if (!open_stream(st)) continue;
            any = 1;
            if (!st->eos || st->qh) all_eos = 0;
            if (st->last_end != NO_TIME && (end == NO_TIME || st->last_end > end)) end = st->last_end;
        }
        if (any && all_eos && !s->eos_pushed && s->decode && open_stream(v) && (s->pics || !s->decode_over)) {
            if (!s->decode_over) last_pictures(s);
            else timed_wait(&s->cond, &s->lock, 10); /* the pipeline is full */
            continue;
        }
        if (any && all_eos && !s->eos_pushed) {
            pthread_mutex_unlock(&s->lock);
            smp_api_push_eos(s->api);
            pthread_mutex_lock(&s->lock);
            s->eos_pushed = 1;
            s->eos_pushed_at = now;
            mt_log("[webmedia] %s: pushEOS (end at %.3f s)", s->key, end / 1e9);
            continue;
        }
        int64_t pos = position(s);
        /* end: the pipeline's ENDOFSTREAM. Fallback in case it sends none:
         * while playing no new frame has come for 2 s and it is at the end
         * (the decoder often takes everything at once - pushEOS then comes long
         * before the end, that does not count) */
        int64_t frame_at = __atomic_load_n(&s->frame_at, __ATOMIC_RELAXED);
        int stalled = s->playing && s->play_issued && frame_at && now - frame_at > 2000 * MS &&
                      now - s->eos_pushed_at > 2000 * MS;
        int at_end = pos != NO_TIME && end != NO_TIME && pos >= end - 1500 * MS;
        /* ... or it has everything and still never shows a picture */
        int blank = s->in_pipe[1] && s->playing && s->play_issued && !frame_at &&
                    now - s->eos_pushed_at > NO_PICTURE_MS * MS && now - s->played_at > NO_PICTURE_MS * MS;
        int eos = flag_get(&s->got_eos);
        if (s->eos_pushed && !s->ended && (eos || (stalled && at_end) || blank)) {
            s->ended = 1;
            if (end != NO_TIME) pos = end > s->wanted ? end : s->wanted;
            s->end = pos;
            if (pos != NO_TIME) send_pos(s, pos);
            for (int i = 0; i < 2; i++)
                if (open_stream(s->st[i])) send_msg(s->st[i], T_EOSDONE, &s->st[i]->epoch, 4);
            mt_log("[webmedia] %s: end at %.3f s%s", s->key, pos / 1e9, eos ? "" : " (without ENDOFSTREAM)");
        }
        timed_wait(&s->cond, &s->lock, 10);
    }
}

static void *feeder_main(void *arg) {
    wm_session *s = arg;
    pthread_mutex_lock(&s->lock);
    while (!s->gone) {
        if (!ready_to_load(s)) {
            tell_over(s);
            timed_wait(&s->cond, &s->lock, 20);
            continue;
        }
        if (!s->api && !get_api(s)) continue;
        /* during get_api the lock was free: a FLUSH may have emptied the queues
         * (a seek while the live picture was being handed over: v->qh was NULL) -
         * so check again */
        if (!ready_to_load(s)) continue;
        if (!plan_load(s)) {
            timed_wait(&s->cond, &s->lock, 20);
            continue;
        }
        /* DRM: an encrypted stream (hint in the caps or already
         * encrypted samples) -> pipeline for the secure path */
        s->drm_ks[0] = 0;
        for (int i = 0; i < 2 && !s->drm_ks[0]; i++) {
            wm_stream *x = s->in_pipe[i] ? s->st[i] : NULL;
            if (!x || !x->drm) continue;
            const char *ks = cdm_key_system_for_uuid(x->protection);
            if (ks) {
                snprintf(s->drm_ks, sizeof(s->drm_ks), "%s", ks);
                break;
            }
            for (item *q = x->qh; q; q = q->next) {
                svp_job j;
                if (!q->crypto || !svp_prepare(x, q, &j)) continue;
                free(j.subs);
                tvf_cdm *c = cdm_find_session(j.sid);
                if (c) {
                    snprintf(s->drm_ks, sizeof(s->drm_ks), "%s", cdm_key_system(c));
                    cdm_unref(c);
                }
                break;
            }
        }
        s->need_reload = 0;
        for (int i = 0; i < 2; i++)
            if (s->st[i]) s->st[i]->in_epoch = s->in_pipe[i];
        static uint32_t runs;
        s->decode = !TVF_LG_CDM && s->drm_ks[0] && s->in_pipe[1] && s->st[1]->drm;
        s->decode_run = __atomic_add_fetch(&runs, 1, __ATOMIC_RELAXED);
        s->decode_over = 0;
        cdm_picture_free(s->pics);
        s->pics = NULL;
        char payload[4096];
        cbctx *ctx = calloc(1, sizeof(*ctx));
        if (!ctx || build_payload(s, payload, sizeof(payload)) != 0) {
            free(ctx);
            send_error(s, "format not supported");
            s->failed = 1;
            while (!s->gone && !s->need_reload) timed_wait(&s->cond, &s->lock, 100);
            s->failed = 0;
            continue;
        }
        ctx->s = s;
        ctx->gen = __atomic_add_fetch(&s->gen, 1, __ATOMIC_RELEASE);
        free(s->ctx);
        s->ctx = ctx;
        smp_api *api = s->api;
        s->loads++;
        pthread_mutex_unlock(&s->lock);
        mt_log("[webmedia] %s: Load #%d from %.3f s, first picture at %.3f s: %s", s->key, s->loads, s->base / 1e9,
               s->from / 1e9, payload);
        int64_t t = now_ns();
        int ok = smp_api_load(api, payload, event_cb, ctx);
        mt_log("[webmedia] %s: Load() -> %s after %.1f ms", s->key, ok ? "ok" : "FAILED", (now_ns() - t) / 1e6);
        pthread_mutex_lock(&s->lock);
        if (!ok) {
            send_error(s, "decoder not available");
            put_api(s);
            while (!s->gone && !s->need_reload) timed_wait(&s->cond, &s->lock, 100);
            continue;
        }
        s->loaded = 1;
        feed_loop(s);
        s->resume = position(s);
        /* While the page is paused the sinks deliver nothing, not even after a
         * seek: until it plays again the old picture is better than none */
        while (!s->gone && !s->failed && !s->taken && !s->playing && !ready_to_load(s)) {
            tell_over(s);
            timed_wait(&s->cond, &s->lock, 20);
        }
        put_api(s);
        for (int i = 0; i < 2; i++) {
            if (!open_stream(s->st[i])) continue;
            if (s->failed) drop_list(&s->st[i]->kh, &s->st[i]->kt, &s->st[i]->kbytes);
            else refill(s->st[i]);
        }
        /* the page knows about the error: nothing more until it plays something else, or seeks */
        while (s->failed && !s->gone && !s->need_reload) timed_wait(&s->cond, &s->lock, 100);
        s->failed = 0;
        if (s->taken) mt_log("[webmedia] %s: without a decoder until it plays again", s->key);
        while (!s->gone && s->taken && !s->playing) {
            tell_over(s);
            timed_wait(&s->cond, &s->lock, 20);
        }
        s->taken = 0;
    }
    if (s->api) put_api(s);
    cdm_picture_free(s->pics);
    s->pics = NULL;
    s->finished = 1;
    pthread_mutex_unlock(&s->lock);
    mt_log("[webmedia] session %s ended", s->key);
    wake();
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Main thread                                                         */
/* ------------------------------------------------------------------ */

static void release_api(wm_session *s) {
    pthread_mutex_lock(&s->lock);
    smp_api *api = s->api;
    cbctx *ctx = s->ctx;
    int loaded = s->loaded;
    s->ctx = NULL;
    pthread_mutex_unlock(&s->lock);
    if (api) {
        int64_t t = now_ns();
        if (loaded) {
            smp_api_unload(api);
            while (ctx && !flag_get(&ctx->unloaded) && now_ns() - t < 1000 * MS) usleep(5000);
        }
        smp_api_destroy(api);
        mt_log("[webmedia] %s: pipeline torn down after %.1f ms%s", s->key, (now_ns() - t) / 1e6,
               loaded && ctx && !flag_get(&ctx->unloaded) ? " (without UNLOADCOMPLETED)" : "");
    }
    free(ctx);
    pthread_mutex_lock(&s->lock);
    free(s->video_info); /* of the pipeline that is gone */
    s->video_info = NULL;
    s->api = NULL;
    s->req_release = 0;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static void create_api(wm_session *s) {
    /* the decoder now belongs to the page: live picture off (unloads synchronously) */
    W.act.live(0);
    W.live_taken = 1;
    W.idle_since = 0;
    smp_api *api = smp_api_create();
    if (api) smp_api_notify_foreground(api);
    const char *win = W.act.window_id ? W.act.window_id() : "";
    pthread_mutex_lock(&s->lock);
    snprintf(s->window, sizeof(s->window), "%s", win ? win : "");
    s->api = api;
    s->req_api = 0;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    if (!api) mt_log("[webmedia] %s: no pipeline", s->key);
}

static void apply_rect(smp_api *api, const int r[4]) {
    int x = 0, y = 0, w = 0, h = 0; /* full screen */
    if (W.view_w > 0 && r[2] > 0 && r[3] > 0 && r[2] < W.view_w * 0.95) {
        double k = 1920.0 / W.view_w;
        x = (int) (r[0] * k + 0.5);
        y = (int) (r[1] * k + 0.5);
        w = (int) (r[2] * k + 0.5);
        h = (int) (r[3] * k + 0.5);
    }
    W.act.video(x, y, w, h);
    /* webOS 4 has a window for each pipeline, and the live player only moves its own */
    smp_api_set_rect(api, x, y, w, h);
}

static void free_stream(wm_stream *st) {
    drop_queue(st);
    close(st->fd);
    pthread_mutex_destroy(&st->wlock);
    free(st);
}

/* Feeder is done: get the readers out of their read(), wait for them, free everything */
static void free_session(wm_session *s) {
    pthread_join(s->thread, NULL);
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < 2; i++)
        if (s->st[i]) shutdown(s->st[i]->fd, SHUT_RDWR);
    int64_t t = now_ns();
    while (s->readers > 0 && now_ns() - t < 2000 * MS) timed_wait(&s->cond, &s->lock, 50);
    int left = s->readers;
    pthread_mutex_unlock(&s->lock);
    mt_log("[webmedia] session %s cleaned up (%d loads)%s", s->key, s->loads, left ? " - reader stuck, kept" : "");
    if (left) return; /* better a small leak than a use-after-free */
    for (int i = 0; i < 2; i++)
        if (s->st[i]) free_stream(s->st[i]);
    if (s->api) smp_api_destroy(s->api); /* created while the page has left */
    while (s->zombies) {
        wm_stream *z = s->zombies;
        s->zombies = z->zombie;
        free_stream(z);
    }
    free(s->ctx);
    free(s->video_info);
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->cond);
    free(s);
}

void webmedia_poll(void) {
    if (W.lfd < 0) return;
    wm_session *list[16];
    int n = 0;
    pthread_mutex_lock(&W.lock);
    for (wm_session **pp = &W.sessions; *pp;) {
        wm_session *s = *pp;
        if (s->finished) { /* feeder is done: remove from the list */
            *pp = s->next;
            pthread_mutex_unlock(&W.lock);
            free_session(s);
            pthread_mutex_lock(&W.lock);
            continue;
        }
        if (n < 16) list[n++] = s;
        pp = &s->next;
    }
    pthread_mutex_unlock(&W.lock);
    for (int i = 0; i < n; i++) {
        wm_session *s = list[i];
        pthread_mutex_lock(&s->lock);
        int want_api = s->req_api && !s->api, want_release = s->req_release;
        pthread_mutex_unlock(&s->lock);
        if (want_release) release_api(s);
        /* a page that nobody sees must not take the decoder from the
         * live picture: its playback waits until the app is shown */
        if (want_api && (!W.act.may_play || W.act.may_play())) create_api(s);
        /* the same goes for the video window: it belongs to the live picture until
         * the session has its pipeline */
        pthread_mutex_lock(&s->lock);
        int dirty = s->rect_dirty && s->api;
        int r[4] = {s->rect[0], s->rect[1], s->rect[2], s->rect[3]};
        if (dirty) s->rect_dirty = 0;
        smp_api *api = s->api; /* only this thread replaces it */
        char *info = api ? s->video_info : NULL;
        int vw = s->video_w, vh = s->video_h;
        if (info) s->video_info = NULL;
        pthread_mutex_unlock(&s->lock);
        if (dirty) apply_rect(api, r);
        if (info) smp_api_video_info(api, info, vw, vh);
        free(info);
    }
    /* no playback any more: live picture back after a short quiet period (ad ->
     * programme item without a live interlude) */
    if (W.live_taken && !n) {
        int64_t now = now_ns();
        if (!W.idle_since) W.idle_since = now;
        else if (now - W.idle_since > 800 * MS) {
            W.live_taken = 0;
            W.idle_since = 0;
            mt_log("[webmedia] no more playback - live video back");
            W.act.video(0, 0, 0, 0);
            if (W.act.source) W.act.source(0, 0);
            W.act.live(1);
        }
    } else {
        W.idle_since = 0;
    }
}

int webmedia_has_rates(void) { return smp_api_has_rates(); }

int webmedia_active(void) { return W.live_taken; }

void webmedia_set_ctype(const char *ctype) {
    snprintf(W.ctype, sizeof(W.ctype), "%s", ctype && *ctype ? ctype : "LIVE");
}

const char *webmedia_socket(void) { return W.lfd >= 0 ? W.name : ""; }

int webmedia_init(const webmedia_actions *a, void (*wakefn)(void), int view_w) {
    if (W.lfd >= 0) return 0;
    W.act = *a;
    W.wake = wakefn;
    W.view_w = view_w;
    /* TVF_WEBMEDIA_NAME: fixed name (test rig tools/webmedia-test) */
    const char *nm = getenv("TVF_WEBMEDIA_NAME");
    if (nm && nm[0] == '@' && nm[1]) snprintf(W.name, sizeof(W.name), "%s", nm);
    else snprintf(W.name, sizeof(W.name), "@tvf-media-%d", (int) getpid());
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    size_t nl = strlen(W.name + 1);
    if (nl > sizeof(sa.sun_path) - 2) nl = sizeof(sa.sun_path) - 2;
    memcpy(sa.sun_path + 1, W.name + 1, nl);
    socklen_t len = (socklen_t) (offsetof(struct sockaddr_un, sun_path) + 1 + nl);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *) &sa, len) != 0 || listen(fd, 8) != 0) {
        mt_log("[webmedia] socket %s: %s", W.name, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    W.lfd = fd;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&t, &at, accept_main, NULL);
    pthread_attr_destroy(&at);
    if (r != 0) {
        close(fd);
        W.lfd = -1;
        return -1;
    }
    mt_log("[webmedia] ready on %s (contentsType %s)", W.name, W.ctype);
    return 0;
}
