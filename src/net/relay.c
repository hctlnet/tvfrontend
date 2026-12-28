/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE /* strcasestr */
#include "relay.h"

#include "http.h"
#include "log.h"
#include "mpdtime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define HEAD_MAX 16384
#define MPD_MAX (4u << 20)
#define ORIGIN_MAX 256  /* scheme://host:port */
#define ADDRESS_MAX 448 /* the relay's address for a server */
#define URL_MAX 4096    /* as in http.c */

static int g_port;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* files for /f/<name> (relay_add_file) */
#define FILES_MAX 8
static struct {
    char name[64], path[512], type[64];
} g_files[FILES_MAX];
static int g_nfiles;

/* ---------------- base64url ---------------- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static void b64url_enc(const char *in, char *out, size_t n) {
    size_t len = strlen(in), o = 0;
    for (size_t i = 0; i < len && o + 5 < n; i += 3) {
        uint32_t v = (uint32_t) (unsigned char) in[i] << 16;
        if (i + 1 < len) v |= (uint32_t) (unsigned char) in[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t) (unsigned char) in[i + 2];
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        if (i + 1 < len) out[o++] = B64[(v >> 6) & 63];
        if (i + 2 < len) out[o++] = B64[v & 63];
    }
    out[o] = 0;
}

static int b64val(char c) {
    const char *p = c ? strchr(B64, c) : NULL;
    return p ? (int) (p - B64) : -1;
}

static int b64url_dec(const char *in, size_t len, char *out, size_t n) {
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        int v = b64val(in[i]);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t) v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o + 1 >= n) return -1;
            out[o++] = (char) ((acc >> bits) & 0xFF);
        }
    }
    out[o] = 0;
    return 0;
}

/* The addresses for the media server and the DRM client contain a key:
 *   /r/<key>/<base64url(scheme://host)>/<path>
 * It is derived from a random number chosen at the start and from the server
 * that the address leads to, so an address is only good for that server. A page
 * cannot make one itself. It may get to see one, because a licence server finds
 * its own address in the request of the DRM client, but that one opens nothing
 * else. */
#define KEY_LEN 32
static unsigned char g_secret[32];

static void make_key(char kind, const char *origin, char key[KEY_LEN + 1]) {
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    char msg[ORIGIN_MAX + 2];
    int l = snprintf(msg, sizeof(msg), "%c%s", kind, origin);
    HMAC(EVP_sha256(), g_secret, sizeof(g_secret), (const unsigned char *) msg, (size_t) l, mac, &n);
    for (int i = 0; i < KEY_LEN / 2; i++) snprintf(key + 2 * i, 3, "%02x", mac[i]);
}

/* the relay's address for a server, without a slash at the end; 0 = ok */
static int origin_address(char kind, const char *origin, char *out, size_t n) {
    char enc[ORIGIN_MAX * 4 / 3 + 8], key[KEY_LEN + 1];
    b64url_enc(origin, enc, sizeof(enc));
    make_key(kind, origin, key);
    int l = snprintf(out, n, "http://127.0.0.1:%d/%c/%s/%s", g_port, kind, key, enc);
    return l > 0 && (size_t) l < n ? 0 : -1;
}

/* length of "scheme://host[:port]" at the start of an address, 0 = none */
static size_t origin_length(const char *url, size_t n) {
    size_t s = 0;
    if (n > 7 && !strncasecmp(url, "http://", 7)) s = 7;
    else if (n > 8 && !strncasecmp(url, "https://", 8)) s = 8;
    size_t i = s;
    while (i < n && url[i] != '/' && url[i] != '?' && url[i] != '#') i++;
    return s && i > s && i < ORIGIN_MAX ? i : 0;
}

static void address_for(char kind, const char *url, char *out, size_t n) {
    char origin[ORIGIN_MAX], pre[ADDRESS_MAX];
    size_t ol = origin_length(url, strlen(url));
    out[0] = 0;
    if (!g_port || !ol) return;
    memcpy(origin, url, ol);
    origin[ol] = 0;
    if (origin_address(kind, origin, pre, sizeof(pre)) != 0) return;
    int l = snprintf(out, n, "%s%s%s", pre, url[ol] == '/' ? "" : "/", url + ol);
    if (l < 0 || (size_t) l >= n) out[0] = 0; /* cut short, it would be the address of something else */
}

/* /r/<key>/<origin>/<path>, /l/...: the server that the address was made for, and the path on it; 0 = ok */
static int parse_address(const char *target, char origin[ORIGIN_MAX], const char **path) {
    const char *key = target + 3, *enc = key + KEY_LEN + 1;
    char want[KEY_LEN + 1];
    if (strlen(key) <= KEY_LEN || key[KEY_LEN] != '/') return -1;
    size_t el = strcspn(enc, "/");
    if (b64url_dec(enc, el, origin, ORIGIN_MAX) != 0) return -1;
    make_key(target[1], origin, want);
    if (CRYPTO_memcmp(want, key, KEY_LEN) != 0) return -1;
    *path = enc[el] ? enc + el : "/";
    return 0;
}

void relay_url(const char *url, char *out, size_t n) { address_for('r', url, out, n); }

void relay_license_url(const char *url, char *out, size_t n) { address_for('l', url, out, n); }

int relay_port(void) { return g_port; }

/* ---------------- Helpers ---------------- */

static int send_all(int fd, const void *b, size_t n) {
    const char *p = b;
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t) w;
    }
    return 0;
}

static void reply(int fd, int status, const char *text) {
    char b[160];
    int n = snprintf(b, sizeof(b), "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", status, text);
    send_all(fd, b, (size_t) n);
}

/* The connection leads back to the relay, because a page has used another name
 * for this computer. The request would arrive here again in the form that the
 * media server and the DRM client use, and would look like one of theirs. */
static int leads_back(int up) {
    struct sockaddr_in a;
    socklen_t l = sizeof(a);
    if (getpeername(up, (struct sockaddr *) &a, &l) != 0) return 1; /* gone already */
    return a.sin_family == AF_INET && (int) ntohs(a.sin_port) == g_port && ntohl(a.sin_addr.s_addr) >> 24 == 127;
}

/* Whoever asks may not use this address. A page may keep trying, so the log gets
 * one line a minute at most */
static void refuse(int fd, const char *target) {
    static time_t last;
    time_t now = time(NULL);
    pthread_mutex_lock(&g_lock);
    int tell = !last || now < last || now - last >= 60;
    if (tell) last = now;
    pthread_mutex_unlock(&g_lock);
    if (tell) mt_log("[relay] refused: %.120s", target);
    reply(fd, 403, "Forbidden");
}

/* copy both directions until one side closes */
static void pump(int a, int b) {
    char buf[32768];
    struct pollfd p[2] = {{a, POLLIN, 0}, {b, POLLIN, 0}};
    for (;;) {
        int r = poll(p, 2, 120000);
        if (r <= 0) break;
        for (int i = 0; i < 2; i++) {
            if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t n = recv(p[i].fd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            if (send_all(p[1 - i].fd, buf, (size_t) n) != 0) return;
        }
    }
}

/* header line (without colon) from the request header, out empty if none */
static void header(const char *head, const char *name, char *out, size_t n) {
    out[0] = 0;
    size_t nl = strlen(name);
    for (const char *l = strstr(head, "\r\n"); l; l = strstr(l + 2, "\r\n")) {
        if (!strncasecmp(l + 2, name, nl) && l[2 + nl] == ':') {
            const char *v = l + 3 + nl;
            while (*v == ' ') v++;
            size_t i = 0;
            while (v[i] && v[i] != '\r' && i + 1 < n) {
                out[i] = v[i];
                i++;
            }
            out[i] = 0;
            return;
        }
    }
}

/* ---------------- Proxy for WebKit ---------------- */

static void do_connect(int fd, const char *target) {
    char host[256], port[16] = "443";
    const char *c = strrchr(target, ':');
    snprintf(host, sizeof(host), "%.*s", (int) (c ? c - target : (long) strlen(target)), target);
    if (c) snprintf(port, sizeof(port), "%s", c + 1);
    int vp = 0, up = http_upstream(host, port, 1, &vp);
    if (up < 0) {
        reply(fd, 502, "Bad Gateway");
        return;
    }
    static const char ok[] = "HTTP/1.1 200 Connection established\r\n\r\n";
    if (leads_back(up)) refuse(fd, target);
    else if (send_all(fd, ok, sizeof(ok) - 1) == 0) pump(fd, up);
    close(up);
}

/* The answer of a server on its way to the browser. The server may leave its connection
 * open, so the end has to be found in the answer itself (RFC 9112, 6.3). */
typedef struct {
    int fd;           /* the browser */
    int head_only;    /* the request was HEAD */
    char *head;       /* the header so far, NULL when it is through */
    size_t len;
    enum { UNTIL_CLOSE, LENGTH, CHUNK_SIZE, CHUNK_DATA, CHUNK_END, TRAILER } body;
    long long left;   /* bytes of the body or of the chunk */
    int extension;    /* CHUNK_SIZE: behind the number; TRAILER: the line is not empty */
} answer;

/* Sends the header on. The browser gets `Connection: close`, because its next request may
 * be for another server. Returns 1 if the answer has no body, -1 on failure. */
static int answer_head(answer *r, size_t headlen) {
    char v[64];
    int status = 0;
    r->head[headlen - 2] = 0; /* without the blank line */
    sscanf(r->head, "HTTP/%*s %d", &status);
    r->body = UNTIL_CLOSE;
    if (status != 101) {
        header(r->head, "Content-Length", v, sizeof(v));
        if (v[0] >= '0' && v[0] <= '9') r->body = LENGTH, r->left = atoll(v);
        header(r->head, "Transfer-Encoding", v, sizeof(v));
        if (v[0]) r->body = strcasestr(v, "chunked") ? CHUNK_SIZE : UNTIL_CLOSE;
        if (r->body == CHUNK_SIZE) r->left = 0;
    }
    char *o = r->head;
    for (char *l = r->head, *e; (e = strstr(l, "\r\n")); l = e + 2) {
        if (status >= 200 && (!strncasecmp(l, "Connection:", 11) || !strncasecmp(l, "Keep-Alive:", 11) ||
                              !strncasecmp(l, "Proxy-Connection:", 17)))
            continue;
        memmove(o, l, (size_t) (e - l) + 2);
        o += (e - l) + 2;
    }
    o += sprintf(o, status >= 200 ? "Connection: close\r\n\r\n" : "\r\n");
    if (send_all(r->fd, r->head, (size_t) (o - r->head)) != 0) return -1;
    if (status >= 100 && status < 200 && status != 101) return 0; /* another header follows */
    free(r->head);
    r->head = NULL;
    return r->head_only || status == 204 || status == 304 || (r->body == LENGTH && r->left == 0);
}

/* The next bytes of the body. Returns 1 at its end, -1 on failure */
static int answer_body(answer *r, const char *p, size_t n) {
    if (n && send_all(r->fd, p, n) != 0) return -1;
    for (size_t i = 0; i < n && r->body != UNTIL_CLOSE;) {
        char c = p[i];
        if (r->body == LENGTH || r->body == CHUNK_DATA) {
            size_t k = (long long) (n - i) < r->left ? n - i : (size_t) r->left;
            i += k;
            r->left -= (long long) k;
            if (r->left) return 0;
            if (r->body == LENGTH) return 1;
            r->body = CHUNK_END;
            continue;
        }
        i++;
        if (r->body == CHUNK_END) {
            if (c == '\n') r->body = CHUNK_SIZE, r->extension = 0;
        } else if (r->body == TRAILER) {
            if (c == '\n' && !r->extension) return 1;
            if (c != '\r') r->extension = c != '\n';
        } else if (c == '\n') {
            r->body = r->left ? CHUNK_DATA : TRAILER;
            r->extension = 0;
        } else if (!r->extension) {
            int d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
            if (d < 0) r->extension = 1;
            else if (r->left > 1ll << 50) r->body = UNTIL_CLOSE; /* not a size */
            else r->left = r->left * 16 + d;
        }
    }
    return 0;
}

static int answer_data(answer *r, const char *p, size_t n) {
    while (r->head) {
        size_t k = n < HEAD_MAX - r->len ? n : HEAD_MAX - r->len, had = r->len;
        memcpy(r->head + r->len, p, k);
        r->len += k;
        const char *e = memmem(r->head, r->len, "\r\n\r\n", 4);
        if (!e) {
            if (r->len < HEAD_MAX) return 0;
            /* too long to look at: as it is, until the server closes */
            int ok = send_all(r->fd, r->head, r->len) == 0;
            free(r->head);
            r->head = NULL;
            r->body = UNTIL_CLOSE;
            return ok ? answer_body(r, p + k, n - k) : -1;
        }
        size_t headlen = (size_t) (e - r->head) + 4;
        p += headlen - had;
        n -= headlen - had;
        int end = answer_head(r, headlen);
        if (end) return end;
        r->len = 0;
    }
    return answer_body(r, p, n);
}

/* the rest of the request to the server, its answer to the browser */
static void forward(int fd, int up, int head_only) {
    answer r = {.fd = fd, .head_only = head_only, .head = malloc(HEAD_MAX + 64)}; /* + Connection: close */
    if (!r.head) return;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); /* the header goes ahead of the body */
    char buf[32768];
    struct pollfd p[2] = {{fd, POLLIN, 0}, {up, POLLIN, 0}};
    while (poll(p, 2, 120000) > 0) {
        if (p[1].revents) {
            ssize_t n = recv(up, buf, sizeof(buf), 0);
            if (n <= 0 || answer_data(&r, buf, (size_t) n) != 0) break;
        }
        if (p[0].revents) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0 || send_all(up, buf, (size_t) n) != 0) break;
        }
    }
    free(r.head);
}

/* "GET http://host[:port]/path HTTP/1.1": on to the proxy (full URL)
 * or direct (path); header without proxy lines. The server is asked to keep the connection
 * open, as a browser does: there are servers that cut their files short if they are to close it. */
static void do_forward(int fd, const char *method, const char *target, const char *ver, char *head, size_t headlen,
                       const char *extra, size_t extralen) {
    char host[256], port[16] = "80";
    const char *h = target + 7, *path = strchr(h, '/');
    size_t hl = path ? (size_t) (path - h) : strlen(h);
    if (hl >= sizeof(host)) {
        reply(fd, 400, "Bad Request");
        return;
    }
    snprintf(host, sizeof(host), "%.*s", (int) hl, h);
    char *colon = strrchr(host, ':');
    if (colon) {
        snprintf(port, sizeof(port), "%s", colon + 1);
        *colon = 0;
    }
    int vp = 0, up = http_upstream(host, port, 0, &vp);
    if (up < 0) {
        reply(fd, 502, "Bad Gateway");
        return;
    }
    if (leads_back(up)) {
        close(up);
        refuse(fd, target);
        return;
    }
    /* new header: request line + remaining lines without proxy/connection lines */
    char *nh = malloc(2 * headlen + 64); /* the first line is part of the header, too */
    if (!nh) {
        close(up);
        return;
    }
    int o = snprintf(nh, headlen + 8, "%s %s %s\r\n", method, vp ? target : (path ? path : "/"), ver);
    const char *l = strstr(head, "\r\n");
    while (l && l[2] && strncmp(l, "\r\n\r\n", 4)) {
        const char *s = l + 2, *e = strstr(s, "\r\n");
        if (!e) break;
        if (strncasecmp(s, "Proxy-", 6) && strncasecmp(s, "Connection:", 11) && strncasecmp(s, "Keep-Alive:", 11)) {
            memcpy(nh + o, s, (size_t) (e - s) + 2);
            o += (int) (e - s) + 2;
        }
        l = e;
    }
    o += snprintf(nh + o, 64, "Connection: keep-alive\r\n\r\n");
    if (send_all(up, nh, (size_t) o) == 0 && send_all(up, extra, extralen) == 0)
        forward(fd, up, !strcasecmp(method, "HEAD"));
    free(nh);
    close(up);
}

/* ---------------- Media for the media server ---------------- */

typedef struct {
    char *p;
    size_t n, cap;
    int failed;
} strbuf;

static void put(strbuf *b, const char *s, size_t n) {
    if (b->failed) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *p = realloc(b->p, cap);
        if (!p) {
            b->failed = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

/* An address in a manifest that came from `origin`. Relative ones can stay as
 * they are. An absolute one would lead past the relay, and one that starts at
 * the root of its server would lead to the relay itself, so both are replaced
 * by the relay's address. */
static void put_address(strbuf *b, const char *s, size_t n, const char *origin) {
    char o[ORIGIN_MAX], pre[ADDRESS_MAX];
    size_t skip = 0;
    o[0] = 0;
    if (n > 2 && s[0] == '/' && s[1] == '/') { /* the scheme of the manifest, another server */
        size_t h = 2;
        while (h < n && s[h] != '/' && s[h] != '?') h++;
        int l = snprintf(o, sizeof(o), "%.*s%.*s", (int) strcspn(origin, "/"), origin, (int) h, s);
        if (l < 0 || (size_t) l >= sizeof(o)) o[0] = 0;
        skip = h;
    } else if (n && s[0] == '/') {
        snprintf(o, sizeof(o), "%s", origin);
    } else if ((skip = origin_length(s, n)) != 0) {
        memcpy(o, s, skip);
        o[skip] = 0;
    }
    if (o[0] && origin_address('r', o, pre, sizeof(pre)) == 0) {
        put(b, pre, strlen(pre));
        if (skip == n || s[skip] != '/') put(b, "/", 1);
        s += skip;
        n -= skip;
    }
    put(b, s, n);
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static int one_of(const char *s, size_t n, const char *const *names) {
    for (; *names; names++)
        if (strlen(*names) == n && !strncmp(s, *names, n)) return 1;
    return 0;
}

/* position behind `end`, or the end of the text */
static size_t behind(const char *in, size_t i, size_t len, const char *end) {
    size_t n = strlen(end);
    for (; i + n <= len; i++)
        if (!memcmp(in + i, end, n)) return i + n;
    return len;
}

/* The manifest with the relay's addresses: the text of <BaseURL> and
 * <Location>, and the attributes that name segments or other parts of the
 * manifest. Everything else stays, including the addresses that are only names
 * (xmlns, schemeIdUri). NULL = out of memory. */
static char *rewrite_mpd(const char *in, size_t len, const char *origin, size_t *outlen) {
    static const char *const elements[] = {"BaseURL", "Location", "PatchLocation", NULL};
    static const char *const attributes[] = {"media",     "initialization",     "index",
                                             "sourceURL", "bitstreamSwitching", "xlink:href", NULL};
    strbuf b = {0};
    int address = 0; /* the text that follows is an address */
    put(&b, "", 0);
    for (size_t i = 0; i < len && !b.failed;) {
        size_t e = i;
        if (in[i] != '<') { /* text */
            while (e < len && in[e] != '<') e++;
            size_t s = i, t = e;
            while (address && s < t && is_space(in[s])) s++;
            while (address && t > s && is_space(in[t - 1])) t--;
            put(&b, in + i, s - i);
            if (address) put_address(&b, in + s, t - s, origin);
            else put(&b, in + s, t - s);
            put(&b, in + t, e - t);
            i = e;
            continue;
        }
        if (len - i >= 4 && !memcmp(in + i, "<!--", 4)) {
            e = behind(in, i + 4, len, "-->");
            put(&b, in + i, e - i);
            i = e;
            continue;
        }
        if (len - i >= 9 && !memcmp(in + i, "<![CDATA[", 9)) {
            e = behind(in, i + 9, len, "]]>");
            size_t t = e >= i + 12 && !memcmp(in + e - 3, "]]>", 3) ? e - 3 : e;
            put(&b, in + i, 9);
            if (address) put_address(&b, in + i + 9, t - i - 9, origin);
            else put(&b, in + i + 9, t - i - 9);
            put(&b, in + t, e - t);
            i = e;
            continue;
        }
        /* a tag: its name, then the attributes */
        e = i + 1;
        while (e < len && !is_space(in[e]) && in[e] != '>' && in[e] != '/') e++;
        address = one_of(in + i + 1, e - i - 1, elements);
        put(&b, in + i, e - i);
        i = e;
        while (i < len && in[i] != '>') {
            e = i;
            while (e < len && in[e] != '>' && in[e] != '"' && in[e] != '\'') e++;
            put(&b, in + i, e - i);
            if (e >= len || in[e] == '>') {
                i = e;
                break;
            }
            /* name="value" */
            size_t ne = e, v = e + 1, ve = v;
            while (ne > i && (is_space(in[ne - 1]) || in[ne - 1] == '=')) ne--;
            size_t ns = ne;
            while (ns > i && !is_space(in[ns - 1])) ns--;
            while (ve < len && in[ve] != in[e]) ve++;
            put(&b, in + e, 1);
            if (one_of(in + ns, ne - ns, attributes)) put_address(&b, in + v, ve - v, origin);
            else put(&b, in + v, ve - v);
            i = ve;
            if (i < len) put(&b, in + i++, 1);
        }
        if (i < len) {
            if (i && in[i - 1] == '/') address = 0; /* an empty element has no text */
            put(&b, in + i++, 1);
        }
    }
    if (b.failed) {
        free(b.p);
        return NULL;
    }
    *outlen = b.n;
    return b.p;
}

/* the beginning of a segment (mpdtime) */
static size_t segment_head(const char *url, unsigned char *buf, size_t n) {
    char range[48];
    http_conn c;
    size_t got = 0;
    snprintf(range, sizeof(range), "Range: bytes=0-%zu\r\n", n - 1);
    if (http_open_hdr(url, range, NULL, &c) != 0) return 0;
    while (got < n) { /* (a server may ignore the range) */
        ssize_t r = http_read(&c, buf + got, n - got);
        if (r <= 0) break;
        got += (size_t) r;
    }
    http_close(&c);
    return got;
}

static void do_media(int fd, const char *method, const char *target, const char *head) {
    char origin[ORIGIN_MAX], url[URL_MAX];
    const char *rest;
    if (parse_address(target, origin, &rest) != 0) {
        refuse(fd, target);
        return;
    }
    int ul = snprintf(url, sizeof(url), "%s%s", origin, rest);
    if (ul < 0 || (size_t) ul >= sizeof(url)) {
        reply(fd, 414, "URI Too Long");
        return;
    }
    char range[128], ua[256], extra[512];
    header(head, "Range", range, sizeof(range));
    header(head, "User-Agent", ua, sizeof(ua));
    int n = 0;
    extra[0] = 0;
    if (range[0]) n += snprintf(extra + n, sizeof(extra) - (size_t) n, "Range: %s\r\n", range);
    if (ua[0]) snprintf(extra + n, sizeof(extra) - (size_t) n, "User-Agent: %s\r\n", ua);
    http_conn c;
    if (http_open_hdr(url, extra, NULL, &c) != 0) {
        int st = c.status ? c.status : 502;
        reply(fd, st, st == 404 ? "Not Found" : "Upstream Error");
        return;
    }
    int is_mpd = strcasestr(c.content_type, "dash+xml") != NULL || strstr(rest, ".mpd") != NULL;
    char hd[1024];
    if (is_mpd && strcasecmp(method, "HEAD") != 0) {
        size_t cap = 256 * 1024, len = 0;
        int whole = 0;
        char *b = malloc(cap);
        while (b) {
            if (len + 8192 > cap) {
                if (cap >= MPD_MAX) break;
                char *nb = realloc(b, cap * 2);
                if (!nb) break;
                b = nb;
                cap *= 2;
            }
            ssize_t r = http_read(&c, b + len, cap - len - 1);
            if (r <= 0) {
                /* the end, or the connection has broken off or timed out */
                whole = c.chunked              ? c.chunk_eof
                        : c.content_length >= 0 ? (long long) len >= c.content_length
                                                : r == 0;
                break;
            }
            len += (size_t) r;
        }
        size_t ol = 0;
        /* after a redirect to another server, the root of that server counts */
        size_t fl = origin_length(c.url, strlen(c.url));
        if (fl) snprintf(origin, sizeof(origin), "%.*s", (int) fl, c.url);
        size_t tl = 0;
        char *timed = whole ? mpdtime_fix(b, len, c.url, segment_head, &tl) : NULL;
        if (timed) {
            free(b);
            b = timed;
            len = tl;
        }
        char *mpd = whole ? rewrite_mpd(b, len, origin, &ol) : NULL;
        free(b);
        if (mpd) {
            int hn = snprintf(hd, sizeof(hd),
                              "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                              c.content_type[0] ? c.content_type : "application/dash+xml", ol);
            if (send_all(fd, hd, (size_t) hn) == 0) send_all(fd, mpd, ol);
            free(mpd);
        } else {
            reply(fd, 502, "Upstream Error");
        }
        http_close(&c);
        return;
    }
    int hn = snprintf(hd, sizeof(hd), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nAccept-Ranges: bytes\r\n", c.status,
                      c.status == 206 ? "Partial Content" : "OK", c.content_type[0] ? c.content_type : "application/octet-stream");
    if (c.content_length >= 0) hn += snprintf(hd + hn, sizeof(hd) - (size_t) hn, "Content-Length: %lld\r\n", c.content_length);
    if (c.content_range[0]) hn += snprintf(hd + hn, sizeof(hd) - (size_t) hn, "Content-Range: %s\r\n", c.content_range);
    hn += snprintf(hd + hn, sizeof(hd) - (size_t) hn, "Connection: close\r\n\r\n");
    if (send_all(fd, hd, (size_t) hn) == 0 && strcasecmp(method, "HEAD") != 0) {
        char buf[65536];
        long long got = 0;
        for (;;) {
            ssize_t r = http_read(&c, buf, sizeof(buf));
            if (r <= 0) {
                if (c.content_length > got)
                    mt_log("[relay] %s broke off after %lld of %lld bytes", origin, got, c.content_length);
                break;
            }
            got += r;
            if (send_all(fd, buf, (size_t) r) != 0) break; /* the player does not want the rest */
        }
    }
    http_close(&c);
}

/* ---------------- License requests (diagnostics) ---------------- */

#define LIC_MAX (256u << 10)

static int g_lic_dump; /* request and response in full in the log */

void relay_license_dump(int on) { g_lic_dump = on; }

/* text in pieces into the log (lines up to 2 KB), line breaks as spaces */
static void log_block(const char *tag, const char *data, size_t len) {
    char buf[1201];
    for (size_t i = 0; i < len; i += 1200) {
        size_t k = len - i < 1200 ? len - i : 1200;
        memcpy(buf, data + i, k);
        buf[k] = 0;
        for (size_t j = 0; j < k; j++)
            if (buf[j] == '\r' || buf[j] == '\n' || buf[j] == 0) buf[j] = ' ';
        mt_log("[lic] %s %zu/%zu %s", tag, i, len, buf);
    }
}

/* The DRM client of webOS 4 takes the license address out of the initiator as it stands in
 * the XML, with "&amp;" for every "&". The license server would then find only the first
 * parameter of the query (ORF: 403 "Token missing"). */
static void plain_ampersands(char *s) {
    char *o = s;
    for (; *s; s++) {
        *o++ = *s;
        if (!strncmp(s, "&amp;", 5)) s += 4;
    }
    *o = 0;
}

/* http://127.0.0.1:<port>/l/<key>/<base64url(scheme://host)>/<path>: POST of the
 * TV's DRM client (PlayReady challenge) to scheme://host/<path> according to the
 * egress rules, request (header, body) and response (status, header, body)
 * in full in the log - for capturing and reproducing on a PC */
static void do_license(int fd, const char *method, const char *target, const char *head, const char *pre,
                       size_t prelen) {
    char origin[ORIGIN_MAX], url[URL_MAX];
    const char *rest;
    if (parse_address(target, origin, &rest) != 0) {
        refuse(fd, target);
        return;
    }
    int ul = snprintf(url, sizeof(url), "%s%s", origin, rest);
    if (ul < 0 || (size_t) ul >= sizeof(url)) {
        reply(fd, 414, "URI Too Long");
        return;
    }
    plain_ampersands(url);
    char clen_s[32], ctype[160], soap[300], ua[300], accept[160];
    header(head, "Content-Length", clen_s, sizeof(clen_s));
    header(head, "Content-Type", ctype, sizeof(ctype));
    header(head, "SOAPAction", soap, sizeof(soap));
    header(head, "User-Agent", ua, sizeof(ua));
    header(head, "Accept", accept, sizeof(accept));
    long long clen = clen_s[0] ? atoll(clen_s) : 0;
    if (clen < 0 || (unsigned long long) clen > LIC_MAX) {
        reply(fd, 413, "Payload Too Large");
        return;
    }
    char *body = malloc((size_t) clen + 1);
    if (!body) {
        reply(fd, 500, "Internal Error");
        return;
    }
    size_t have = prelen < (size_t) clen ? prelen : (size_t) clen;
    memcpy(body, pre, have);
    while (have < (size_t) clen) {
        ssize_t r = recv(fd, body + have, (size_t) clen - have, 0);
        if (r <= 0) break;
        have += (size_t) r;
    }
    body[have] = 0;
    /* request header without the first line, on one line */
    const char *hl = strstr(head, "\r\n");
    char hcopy[2048];
    snprintf(hcopy, sizeof(hcopy), "%s", hl ? hl + 2 : "");
    for (char *p = hcopy; *p; p++)
        if (*p == '\r' || *p == '\n') *p = ' ';
    if (g_lic_dump) {
        mt_log("[lic] %s %s (%zu bytes)", method, url, have);
        mt_log("[lic] header: %s", hcopy);
        log_block(">", body, have);
    } else {
        mt_log("[lic] %s %.160s (%zu bytes)", method, url, have);
    }
    char extra[1200];
    int n = 0;
    extra[0] = 0;
    if (ctype[0]) n += snprintf(extra + n, sizeof(extra) - (size_t) n, "Content-Type: %s\r\n", ctype);
    if (soap[0]) n += snprintf(extra + n, sizeof(extra) - (size_t) n, "SOAPAction: %s\r\n", soap);
    if (ua[0]) n += snprintf(extra + n, sizeof(extra) - (size_t) n, "User-Agent: %s\r\n", ua);
    if (accept[0]) snprintf(extra + n, sizeof(extra) - (size_t) n, "Accept: %s\r\n", accept);
    http_conn c;
    if (http_request(method, url, extra, body, have, NULL, &c) != 0) {
        mt_log("[lic] no response (status %d)", c.status);
        reply(fd, c.status ? c.status : 502, "Upstream Error");
        free(body);
        return;
    }
    free(body);
    char *resp = malloc(LIC_MAX + 1);
    size_t rl = 0;
    while (resp && rl < LIC_MAX) {
        ssize_t r = http_read(&c, resp + rl, LIC_MAX - rl);
        if (r <= 0) break;
        rl += (size_t) r;
    }
    char rhead[4096];
    snprintf(rhead, sizeof(rhead), "%s", http_last_head());
    for (char *p = rhead; *p; p++)
        if (*p == '\r' || *p == '\n') *p = ' ';
    mt_log("[lic] response %d %s, %zu bytes", c.status, c.content_type, rl);
    if (g_lic_dump) {
        mt_log("[lic] response header: %s", rhead);
        if (resp) log_block("<", resp, rl);
    } else if (resp && (c.status < 200 || c.status >= 300)) {
        log_block("<", resp, rl < 1200 ? rl : 1200); /* error text of the license server */
    }
    char hd[512];
    int hn = snprintf(hd, sizeof(hd), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                      c.status, c.status == 200 ? "OK" : "Error", c.content_type[0] ? c.content_type : "text/xml", rl);
    if (send_all(fd, hd, (size_t) hn) == 0 && resp && rl) send_all(fd, resp, rl);
    free(resp);
    http_close(&c);
}

/* ---------------- Files ---------------- */

void relay_add_file(const char *name, const char *path, const char *type) {
    pthread_mutex_lock(&g_lock);
    if (g_nfiles < FILES_MAX && name && path) {
        snprintf(g_files[g_nfiles].name, sizeof(g_files[g_nfiles].name), "%s", name);
        snprintf(g_files[g_nfiles].path, sizeof(g_files[g_nfiles].path), "%s", path);
        snprintf(g_files[g_nfiles].type, sizeof(g_files[g_nfiles].type), "%s", type ? type : "application/octet-stream");
        g_nfiles++;
    }
    pthread_mutex_unlock(&g_lock);
}

/* GET /f/<name>: the whole file (the pages load it via <script>), may be cached */
static void do_file(int fd, const char *method, const char *name) {
    char path[512] = "", type[64] = "";
    size_t nl = strcspn(name, "?#");
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfiles; i++)
        if (strlen(g_files[i].name) == nl && !strncmp(g_files[i].name, name, nl)) {
            snprintf(path, sizeof(path), "%s", g_files[i].path);
            snprintf(type, sizeof(type), "%s", g_files[i].type);
        }
    pthread_mutex_unlock(&g_lock);
    FILE *f = path[0] ? fopen(path, "rb") : NULL;
    if (!f) {
        reply(fd, 404, "Not Found");
        return;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char hd[300];
    int hn = snprintf(hd, sizeof(hd),
                      "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\nCache-Control: max-age=86400\r\n"
                      "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                      type, n > 0 ? n : 0);
    int ok = send_all(fd, hd, (size_t) hn) == 0;
    if (ok && strcasecmp(method, "HEAD")) {
        char buf[16384];
        size_t r;
        while (ok && (r = fread(buf, 1, sizeof(buf), f)) > 0) ok = send_all(fd, buf, r) == 0;
    }
    fclose(f);
}

/* ---------------- Connections ---------------- */

static void *serve(void *arg) {
    int fd = (int) (intptr_t) arg;
    struct timeval tv = {30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char *head = malloc(HEAD_MAX + 1);
    size_t hl = 0;
    char *end = NULL;
    while (head && !end && hl < HEAD_MAX) {
        ssize_t r = recv(fd, head + hl, HEAD_MAX - hl, 0);
        if (r <= 0) break;
        hl += (size_t) r;
        head[hl] = 0;
        end = strstr(head, "\r\n\r\n");
    }
    if (end) {
        size_t headlen = (size_t) (end - head) + 4;
        char *line = strndup(head, strcspn(head, "\r\n")), *sp = NULL;
        char *method = line ? strtok_r(line, " ", &sp) : NULL, *target = method ? strtok_r(NULL, " ", &sp) : NULL;
        char *ver = target ? strtok_r(NULL, " ", &sp) : NULL;
        if (ver) {
            /* The pages come through WebKit, which uses the relay as its proxy and
             * sends a full address. From the relay itself they only get the files.
             * The media server and the DRM client cannot use a proxy and send a
             * path. */
            char self[48];
            int sl = snprintf(self, sizeof(self), "http://127.0.0.1:%d/", g_port);
            if (!strcasecmp(method, "CONNECT")) {
                do_connect(fd, target);
            } else if (!strncasecmp(target, self, (size_t) sl)) {
                if (!strncmp(target + sl, "f/", 2)) do_file(fd, method, target + sl + 2);
                else refuse(fd, target);
            } else if (!strncasecmp(target, "http://", 7)) {
                head[headlen - 2] = 0; /* header without the blank line for the line loop */
                do_forward(fd, method, target, ver, head, headlen, head + headlen, hl - headlen);
            } else if (!strncmp(target, "/f/", 3)) {
                do_file(fd, method, target + 3);
            } else if (!strncmp(target, "/r/", 3)) {
                do_media(fd, method, target, head);
            } else if (!strncmp(target, "/l/", 3)) {
                do_license(fd, method, target, head, head + headlen, hl - headlen);
            } else {
                reply(fd, 404, "Not Found");
            }
        } else {
            reply(fd, 400, "Bad Request");
        }
        free(line);
    }
    free(head);
    close(fd);
    return NULL;
}

static void *acceptor(void *arg) {
    int ls = (int) (intptr_t) arg;
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 256 * 1024);
        if (pthread_create(&t, &at, serve, (void *) (intptr_t) fd) != 0) close(fd);
        pthread_attr_destroy(&at);
    }
    return NULL;
}

int relay_start(int port) {
    if (g_port) return 0;
    if (RAND_bytes(g_secret, sizeof(g_secret)) != 1) {
        mt_log("[relay] no random numbers, not started");
        return -1;
    }
    int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls < 0) return -1;
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t) port);
    if (bind(ls, (struct sockaddr *) &a, sizeof(a)) != 0) {
        a.sin_port = 0; /* in use: any port */
        if (bind(ls, (struct sockaddr *) &a, sizeof(a)) != 0) {
            close(ls);
            return -1;
        }
    }
    socklen_t l = sizeof(a);
    getsockname(ls, (struct sockaddr *) &a, &l);
    if (listen(ls, 32) != 0) {
        close(ls);
        return -1;
    }
    g_port = ntohs(a.sin_port);
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, acceptor, (void *) (intptr_t) ls);
    pthread_attr_destroy(&at);
    mt_log("[relay] listening on 127.0.0.1:%d", g_port);
    return 0;
}
