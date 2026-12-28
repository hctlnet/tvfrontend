/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "muxhold.h"

#include "http.h"
#include "log.h"
#include "tvhapi.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define RETRY_US 500000 /* the pause before the next try while tvheadend does not answer */
#define PATIENCE_S 60   /* tvheadend answers with the first data: not before a dish has turned and the receiver has locked */

/* one connection; freed by whoever is last, the thread or the owner */
typedef struct {
    pthread_mutex_t lock;
    char url[1024];
    int fd, stop, refs, status;
    muxhold_state state;
} hold;

static hold *cur;

static void release(hold *h) {
    pthread_mutex_lock(&h->lock);
    int left = --h->refs;
    pthread_mutex_unlock(&h->lock);
    if (left) return;
    pthread_mutex_destroy(&h->lock);
    free(h);
}

/* the socket of the connection: known here, so that stop can wake whatever waits on it */
static int on_fd(void *user, int fd) {
    hold *h = user;
    pthread_mutex_lock(&h->lock);
    h->fd = fd;
    int stop = h->stop;
    pthread_mutex_unlock(&h->lock);
    struct timeval tv = {.tv_sec = PATIENCE_S, .tv_usec = 0};
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return stop;
}

static int set(hold *h, muxhold_state s, int status) {
    pthread_mutex_lock(&h->lock);
    h->state = s;
    h->status = status;
    int stop = h->stop;
    pthread_mutex_unlock(&h->lock);
    return stop;
}

static void *run(void *arg) {
    hold *h = arg;
    http_hook hook = {on_fd, h};
    char buf[4096];
    int stop = 0;
    while (!stop) {
        http_conn c;
        int rc = http_open_ex(h->url, NULL, NULL, -1, &hook, &c);
        if (rc == 0) {
            int first = 1;
            while (http_read(&c, buf, sizeof(buf)) > 0) {
                if (first && set(h, MUXHOLD_RUNNING, c.status)) break;
                first = 0;
            }
            on_fd(h, -1);
            http_close(&c);
            stop = set(h, MUXHOLD_WAITING, 0); /* (no data for a long time, or the end of the stream: asked for again) */
        } else if (c.status) {
            stop = set(h, MUXHOLD_ENDED, c.status);
            break;
        } else {
            stop = set(h, MUXHOLD_WAITING, 0);
        }
        if (!stop) usleep(RETRY_US);
        pthread_mutex_lock(&h->lock);
        stop = h->stop;
        pthread_mutex_unlock(&h->lock);
    }
    release(h);
    return NULL;
}

void muxhold_start(const char *mux_uuid) {
    muxhold_stop();
    char path[80];
    hold *h = calloc(1, sizeof(*h));
    if (!h) return;
    pthread_mutex_init(&h->lock, NULL);
    snprintf(path, sizeof(path), "/stream/mux/%s?pids=0", mux_uuid);
    h->fd = -1;
    h->refs = 2;
    h->state = MUXHOLD_WAITING;
    pthread_t t;
    if (tvhapi_url(path, h->url, sizeof(h->url)) != 0 || pthread_create(&t, NULL, run, h) != 0) {
        h->refs = 1;
        h->state = MUXHOLD_ENDED;
    } else {
        pthread_detach(t);
    }
    cur = h;
    mt_log("[muxhold] on transponder %s", mux_uuid);
}

void muxhold_stop(void) {
    hold *h = cur;
    if (!h) return;
    cur = NULL;
    pthread_mutex_lock(&h->lock);
    h->stop = 1;
    if (h->fd >= 0) shutdown(h->fd, SHUT_RDWR);
    pthread_mutex_unlock(&h->lock);
    release(h);
    mt_log("[muxhold] let go");
}

muxhold_state muxhold_get(void) {
    if (!cur) return MUXHOLD_NONE;
    pthread_mutex_lock(&cur->lock);
    muxhold_state s = cur->state;
    pthread_mutex_unlock(&cur->lock);
    return s;
}

int muxhold_status(void) {
    if (!cur) return 0;
    pthread_mutex_lock(&cur->lock);
    int s = cur->status;
    pthread_mutex_unlock(&cur->lock);
    return s;
}
