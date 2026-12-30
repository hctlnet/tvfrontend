/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Emulation of smp_api for the test bench (host): a "decoder" with its own
 * clock from Play() on, which accepts data only up to some point ahead of the current frame
 * (otherwise BufferFull), reports FRAMEREADY with the frame's PTS every 40 ms,
 * ENDOFSTREAM at the end after pushEOS, and acknowledges Load/Unload like the real
 * pipeline. Its first picture is the one at ptsToDecode: with video that ends
 * before it, there is never one. Like the TV, it describes the picture (VIDEO_INFO) and
 * reports PLAYING when the first one is there. Every call ends up in the log ("[smp] ..."),
 * and so does a gap in the sound.
 *
 * FEED_US: a Feed() takes this long. AHEAD_MS: how far ahead of the current frame it
 * accepts data (default 2000); a real one may have taken all the sound that a page has loaded.
 * DECODE_MS: it takes this long until the first picture is there.
 * STUCK: so many pipelines stay on their first picture although they are told to play.
 * DECODERS: there are only so many. For one more, the oldest pipeline is asked to go: Feed() fails
 * ("Unloading"), and error 600 follows a little later. Load() waits until it is gone; after three
 * seconds it goes on with error 601.
 */
#include "smp_api.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MS 1000000LL

struct smp_api {
    smp_api *older; /* the one that was loaded before, in the list of those that have a decoder */
    pthread_mutex_t lock;
    pthread_t thread;
    int run, loaded, playing, eos, eos_sent;
    smp_event_fn cb;
    void *user;
    int64_t clock;        /* pipeline PTS of the frame (ns), -1 = none yet */
    int64_t last_tick;
    int64_t first_v, last_v, first_a, last_a; /* fed */
    int64_t ptd;
    int video;            /* the payload announces video */
    int pictures;         /* ... as decoded pictures, which come in the order in which they are shown */
    int stuck, told;      /* does not start to play; has reported PLAYING */
    int unloading;        /* has been asked for its decoder */
    int64_t shows_at;     /* not before this time */
    char info[160];       /* VIDEO_INFO, once the first picture is there */
    double rate;
    unsigned long long fv, fa, full;
};

static pthread_mutex_t decoders = PTHREAD_MUTEX_INITIALIZER;
static smp_api *newest;

static int take_decoder(smp_api *a) {
    int max = getenv("DECODERS") ? atoi(getenv("DECODERS")) : 100, free = 0;
    for (int ms = 0; ms <= 3000 && !free; ms += 10) {
        pthread_mutex_lock(&decoders);
        int n = 0;
        smp_api *oldest = NULL;
        for (smp_api *o = newest; o; o = o->older, n++) oldest = o;
        free = n < max;
        if (free) {
            a->older = newest;
            newest = a;
        } else if (!ms && oldest->cb) {
            mt_log("[smp] %p is asked for its decoder", (void *) oldest);
            __atomic_store_n(&oldest->unloading, 1, __ATOMIC_RELEASE);
            usleep(60000);
            smp_event_fn cb = oldest->cb; /* none if it has been unloaded by now */
            if (cb) cb(SMP_EV_INT_ERROR, 600, NULL, oldest->user);
        }
        pthread_mutex_unlock(&decoders);
        if (!free) usleep(10000);
    }
    return free;
}

static void give_decoder(smp_api *a) {
    pthread_mutex_lock(&decoders);
    for (smp_api **o = &newest; *o; o = &(*o)->older)
        if (*o == a) {
            *o = a->older;
            break;
        }
    pthread_mutex_unlock(&decoders);
}

/* the first picture (or sound) has come: where the clock starts, -1 = not yet */
static int64_t first_picture(const smp_api *a) {
    if (!a->video) return a->first_a;
    if (a->first_v < 0 || a->last_v < a->ptd) return -1;
    return a->first_v > a->ptd ? a->first_v : a->ptd;
}

static void *clock_main(void *arg) {
    smp_api *a = arg;
    while (1) {
        usleep(40000);
        pthread_mutex_lock(&a->lock);
        if (!a->run) {
            pthread_mutex_unlock(&a->lock);
            return NULL;
        }
        int64_t now = mt_now_ns();
        if (a->playing && a->clock >= 0) a->clock += (int64_t) ((double) (now - a->last_tick) * a->rate);
        a->last_tick = now;
        int first = a->clock < 0 && now >= a->shows_at; /* first frame (preroll) */
        if (first) {
            a->clock = first_picture(a);
            first = a->clock >= 0;
            if (first) mt_log("[smp] first picture at %.3f s, sound from %.3f s", a->clock / 1e9, a->first_a / 1e9);
        }
        int plays = a->clock >= 0 && a->playing && !a->told;
        if (plays) a->told = 1;
        int64_t end = a->last_v > a->last_a ? a->last_v : a->last_a;
        if (a->eos && a->clock >= end) a->clock = end;
        int64_t c = a->clock;
        int send_eos = a->eos && !a->eos_sent && c >= 0 && c >= end;
        if (send_eos) a->eos_sent = 1;
        smp_event_fn cb = a->cb;
        void *u = a->user;
        int loaded = a->loaded && a->video;
        pthread_mutex_unlock(&a->lock);
        if (first && loaded && cb && a->info[0]) cb(SMP_EV_STR_VIDEO_INFO, 0, a->info, u);
        if (plays && loaded && cb) cb(SMP_EV_PLAYING, 0, NULL, u);
        if (loaded && cb && c >= 0) cb(SMP_EV_FRAMEREADY, c, NULL, u);
        if (send_eos && cb) {
            mt_log("[smp] ENDOFSTREAM at %.3f s", c / 1e9);
            cb(SMP_EV_ENDOFSTREAM, 0, NULL, u);
        }
    }
}

smp_api *smp_api_create(void) {
    smp_api *a = calloc(1, sizeof(*a));
    pthread_mutex_init(&a->lock, NULL);
    a->clock = -1;
    a->first_v = a->last_v = a->first_a = a->last_a = -1;
    a->rate = 1;
    a->run = 1;
    a->last_tick = mt_now_ns();
    pthread_create(&a->thread, NULL, clock_main, a);
    mt_log("[smp] create %p", (void *) a);
    return a;
}

void smp_api_destroy(smp_api *a) {
    if (!a) return;
    pthread_mutex_lock(&a->lock);
    a->run = 0;
    pthread_mutex_unlock(&a->lock);
    pthread_join(a->thread, NULL);
    mt_log("[smp] destroy %p (fed video %llu, audio %llu, full %llu times)", (void *) a, a->fv, a->fa, a->full);
    free(a);
}

bool smp_api_notify_foreground(smp_api *a) { (void) a; return true; }
const char *smp_api_media_id(smp_api *a) { (void) a; return "fake"; }

bool smp_api_load(smp_api *a, const char *payload, smp_event_fn cb, void *user) {
    const char *p = strstr(payload, "\"ptsToDecode\":");
    if (getenv("LOAD_MS")) usleep((useconds_t) atoi(getenv("LOAD_MS")) * 1000);
    if (!take_decoder(a)) cb(SMP_EV_INT_ERROR, 601, NULL, user);
    pthread_mutex_lock(&a->lock);
    a->cb = cb;
    a->user = user;
    a->loaded = 1;
    a->ptd = p ? atoll(p + 14) : 0;
    a->video = strstr(payload, "\"codec\":{\"video\"") != NULL;
    a->pictures = strstr(payload, "\"decodedPictures\":true") != NULL;
    a->shows_at = mt_now_ns() + (getenv("DECODE_MS") ? atoll(getenv("DECODE_MS")) : 0) * MS;
    /* the picture size; here the upper limit from adaptiveStreaming */
    const char *mw = strstr(payload, "\"maxWidth\":"), *mh = strstr(payload, "\"maxHeight\":");
    if (mw && mh)
        snprintf(a->info, sizeof(a->info), "{\"video\":{\"width\":%d,\"height\":%d,\"frameRate\":25}}", atoi(mw + 11),
                 atoi(mh + 12));
    pthread_mutex_unlock(&a->lock);
    mt_log("[smp] load ptsToDecode %.3f s%s%s", a->ptd / 1e9, strstr(payload, "\"drm\"") ? " DRM " : "",
           strstr(payload, "\"svpVersion\":40") ? "svpVersion 40" : "");
    cb(SMP_EV_LOADCOMPLETED, 0, NULL, user);
    return true;
}

bool smp_api_play(smp_api *a) {
    static int stuck = -1;
    if (getenv("PLAY_FAIL")) {
        mt_log("[smp] play FAILS");
        return false;
    }
    if (stuck < 0) stuck = getenv("STUCK") ? atoi(getenv("STUCK")) : 0;
    pthread_mutex_lock(&a->lock);
    if (a->stuck || stuck > 0) {
        if (!a->stuck) stuck--;
        a->stuck = 1;
        pthread_mutex_unlock(&a->lock);
        mt_log("[smp] play - and nothing happens");
        return true;
    }
    a->playing = 1;
    a->last_tick = mt_now_ns();
    smp_event_fn cb = a->cb;
    void *u = a->user;
    int plays = !a->told && (a->clock >= 0 || !a->video); /* otherwise with the first picture */
    if (plays) a->told = 1;
    pthread_mutex_unlock(&a->lock);
    mt_log("[smp] play");
    if (plays && cb) cb(SMP_EV_PLAYING, 0, NULL, u);
    return true;
}

bool smp_api_pause(smp_api *a) {
    pthread_mutex_lock(&a->lock);
    a->playing = a->told = 0;
    smp_event_fn cb = a->cb;
    void *u = a->user;
    pthread_mutex_unlock(&a->lock);
    mt_log("[smp] pause");
    if (cb) cb(SMP_EV_PAUSED, 0, NULL, u);
    return true;
}

bool smp_api_seek(smp_api *a, const char *millis) { (void) a; (void) millis; return false; }

bool smp_api_unload(smp_api *a) {
    pthread_mutex_lock(&a->lock);
    a->loaded = 0;
    smp_event_fn cb = a->cb;
    void *u = a->user;
    a->cb = NULL;
    pthread_mutex_unlock(&a->lock);
    give_decoder(a);
    mt_log("[smp] unload");
    if (cb) cb(SMP_EV_UNLOADCOMPLETED, 0, NULL, u);
    return true;
}

bool smp_api_push_eos(smp_api *a) {
    pthread_mutex_lock(&a->lock);
    a->eos = 1;
    pthread_mutex_unlock(&a->lock);
    mt_log("[smp] pushEOS");
    return true;
}

bool smp_api_flush(smp_api *a) { (void) a; return false; }
bool smp_api_set_time_to_decode(smp_api *a, const char *p) { (void) a; (void) p; return false; }
bool smp_api_has_rates(void) { return true; }
bool smp_api_set_volume(smp_api *a, int percent) {
    mt_log("[smp] %p volume %d%s", (void *) a, percent, a->playing ? " while playing" : "");
    return true;
}

bool smp_api_set_rate(smp_api *a, double rate) {
    if (!(rate > 0)) return false;
    pthread_mutex_lock(&a->lock);
    a->rate = rate;
    pthread_mutex_unlock(&a->lock);
    mt_log("[smp] speed %g", rate);
    return true;
}

smp_feed_result smp_api_feed(smp_api *a, const void *data, unsigned size, int64_t pts_ns, int es, char *reply,
                             unsigned reply_len) {
    static int us = -1, ahead = 2000;
    if (us < 0) {
        us = getenv("FEED_US") ? atoi(getenv("FEED_US")) : 0;
        if (getenv("AHEAD_MS")) ahead = atoi(getenv("AHEAD_MS"));
    }
    if (us) usleep((useconds_t) us);
    if (getenv("FEED_FAIL")) {
        a->fv += es == SMP_ES_VIDEO;
        if (reply && reply_len) snprintf(reply, reply_len, "{\"returnValue\": false}");
        return SMP_FEED_ERROR;
    }
    if (__atomic_load_n(&a->unloading, __ATOMIC_ACQUIRE)) {
        if (reply && reply_len) snprintf(reply, reply_len, "{\"returnValue\": \"Unloading\"}");
        return SMP_FEED_ERROR;
    }
    pthread_mutex_lock(&a->lock);
    int64_t c = a->clock >= 0 ? a->clock : (a->first_v >= 0 ? a->first_v : pts_ns);
    if (a->clock < 0 && c < a->ptd) c = a->ptd; /* takes everything up to the first picture */
    if (pts_ns > c + ahead * MS) { /* too far ahead of the frame: full */
        a->full++;
        pthread_mutex_unlock(&a->lock);
        if (reply && reply_len) reply[0] = 0;
        return SMP_FEED_FULL;
    }
    /* EME: data from the (emulated) CDM carries "FAKESVP!" + number of subsamples */
    if (size >= 12 && !memcmp((const char *) data + size - 12, "FAKESVP!", 8)) {
        static unsigned svp;
        unsigned nsubs;
        memcpy(&nsubs, (const char *) data + size - 4, 4);
        if (svp++ < 3)
            mt_log("[smp] SVP data %s %u bytes (%u subsamples)", es == SMP_ES_VIDEO ? "video" : "audio", size, nsubs);
    }
    if (es == SMP_ES_VIDEO) {
        if (a->first_v < 0) {
            a->first_v = pts_ns;
            mt_log("[smp] first frame pts %.3f s", pts_ns / 1e9);
        }
        if (a->pictures && pts_ns <= a->last_v) mt_log("[smp] picture OUT OF ORDER: %.3f after %.3f s", pts_ns / 1e9, a->last_v / 1e9);
        if (pts_ns > a->last_v) a->last_v = pts_ns;
        a->fv++;
    } else {
        if (a->first_a < 0) a->first_a = pts_ns;
        else if (pts_ns > a->last_a + 200 * MS)
            mt_log("[smp] GAP in the sound: %.3f -> %.3f s", a->last_a / 1e9, pts_ns / 1e9);
        if (pts_ns > a->last_a) a->last_a = pts_ns;
        a->fa++;
    }
    pthread_mutex_unlock(&a->lock);
    if (reply && reply_len) reply[0] = 0;
    return SMP_FEED_OK;
}

int smp_api_render_queue_length(smp_api *a) { (void) a; return -1; }
int64_t smp_api_current_playtime(smp_api *a) {
    pthread_mutex_lock(&a->lock);
    int64_t c = a->clock;
    pthread_mutex_unlock(&a->lock);
    return c;
}

bool smp_api_acb_enable(const char *app_id, const smp_acb_opts *opts) { (void) app_id; (void) opts; return false; }
/* webOS 4 shows nothing without the first, and leaves the picture where it was without the second */
void smp_api_video_info(smp_api *a, const char *json, int width, int height) {
    mt_log("[smp] %p told about the picture: %dx%d%s", (void *) a, width, height, json && *json ? "" : ", without details");
}
void smp_api_set_rect(smp_api *a, int x, int y, int w, int h) {
    mt_log("[smp] %p window %d,%d %dx%d", (void *) a, x, y, w, h);
}
