/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tvhapi.h"

#include "fetch.h"
#include "http.h"
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    tvhapi_cb cb;
    void *user;
    char path[64];
} call;

static char g_base[640]; /* "http://user:pass@host:port", "" = no server */

void tvhapi_init(const char *host, const char *port, const char *user, const char *pass) {
    char ui[400];
    g_base[0] = 0;
    if (!host || !host[0]) return;
    http_url_userinfo(user, pass, ui, sizeof(ui));
    snprintf(g_base, sizeof(g_base), "http://%s%s:%s", ui, host, port && port[0] ? port : "9981");
}

int tvhapi_url(const char *path, char *out, size_t n) {
    int l = snprintf(out, n, "%s%s", g_base, path);
    return g_base[0] && l > 0 && (size_t) l < n ? 0 : -1;
}

static void on_answer(void *user, int status, const char *body, size_t len) {
    call *c = user;
    const char *err = NULL;
    cJSON *j = NULL;
    if (status == 401 || status == 403) err = "noaccess";
    else if (status == 404 || status == 501) err = "unknown";
    else if (status >= 400) err = "refused";
    else if (status < 200 || status >= 300) err = "offline";
    else {
        /* (some calls that only do something answer "{}", older ones nothing at all) */
        j = body && len ? cJSON_ParseWithLength(body, len) : cJSON_CreateObject();
        if (!j) err = "offline";
    }
    if (err) mt_log("[tvhapi] %s: %s (HTTP %d)", c->path, err, status);
    if (c->cb) c->cb(c->user, j, err);
    cJSON_Delete(j);
    free(c);
}

/* %XX for all but the unreserved characters; -1 = no room */
static int put_escaped(char *out, size_t n, size_t *o, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char ch = (unsigned char) *s;
        int plain = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || strchr("-_.~", ch);
        if (*o + 4 > n) return -1;
        if (plain) out[(*o)++] = (char) ch;
        else {
            out[(*o)++] = '%';
            out[(*o)++] = hex[ch >> 4];
            out[(*o)++] = hex[ch & 15];
        }
    }
    out[*o] = 0;
    return 0;
}

void tvhapi_call(const char *path, tvhapi_cb cb, void *user, ...) {
    char url[FETCH_URL_MAX];
    call *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->cb = cb;
    c->user = user;
    snprintf(c->path, sizeof(c->path), "%s", path);
    int l = snprintf(url, sizeof(url), "%s%s%s", g_base, path[0] == '/' ? "" : "/api/", path);
    int bad = l < 0 || (size_t) l >= sizeof(url);
    size_t o = bad ? 0 : (size_t) l;
    char sep = '?';
    va_list ap;
    va_start(ap, user);
    const char *name;
    while (!bad && (name = va_arg(ap, const char *)) != NULL) {
        const char *val = va_arg(ap, const char *);
        if (!val) continue;
        if (o + 2 > sizeof(url)) bad = 1;
        else url[o++] = sep;
        sep = '&';
        if (!bad) bad = put_escaped(url, sizeof(url), &o, name) != 0;
        if (!bad && o + 2 > sizeof(url)) bad = 1;
        if (!bad) url[o++] = '=';
        if (!bad) bad = put_escaped(url, sizeof(url), &o, val) != 0;
    }
    va_end(ap);
    if (bad) mt_log("[tvhapi] %s: the address is too long", path);
    /* (no address: answered as any call that does not get through, from fetch_poll) */
    fetch_get(bad || !g_base[0] ? "" : url, on_answer, c);
}
