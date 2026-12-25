/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * relaytest - who gets what from the relay (src/net/relay.c), on the PC.
 * The HTTP client is replaced, nothing goes to the network.
 *
 *   cc -O2 -Wall -Wextra -Isrc/net -Isrc/core tools/relaytest.c src/net/relay.c -lcrypto -lpthread -o relaytest && ./relaytest
 */
#include "http.h"
#include "log.h"
#include "relay.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failed, checks;

void mt_log(const char *fmt, ...) { (void) fmt; }

/* ---------------- The HTTP client: remembers what was asked, answers with `body` ---------------- */

static char asked[9000], moved_to[300];
static const char *body = "content", *type = "text/html";
static size_t off;
static enum { WHOLE, LENGTH, CHUNKS, KEPT_OPEN, SHORT, SHORT_CHUNK, TIMEOUT } end; /* how the answer ends */

static int answer(const char *method, const char *url, http_conn *c) {
    snprintf(asked, sizeof(asked), "%s %s", method, url);
    memset(c, 0, sizeof(*c));
    c->status = 200;
    c->content_length = end == LENGTH || end == KEPT_OPEN ? (long long) strlen(body) : end == SHORT ? 5000 : -1;
    c->chunked = end == CHUNKS || end == SHORT_CHUNK;
    snprintf(c->content_type, sizeof(c->content_type), "%s", type);
    snprintf(c->url, sizeof(c->url), "%s", moved_to[0] ? moved_to : url);
    off = 0;
    return 0;
}
int http_open_hdr(const char *url, const char *extra, const http_hook *h, http_conn *c) {
    (void) extra, (void) h;
    return answer("GET", url, c);
}
int http_request(const char *m, const char *url, const char *extra, const void *b, size_t n, const http_hook *h,
                 http_conn *c) {
    (void) extra, (void) b, (void) n, (void) h;
    return answer(m, url, c);
}
const char *http_last_head(void) { return ""; }
ssize_t http_read(http_conn *c, void *buf, size_t len) {
    size_t l = strlen(body) - off;
    if (!l && end == CHUNKS) c->chunk_eof = 1;
    if (!l && (end == KEPT_OPEN || end == TIMEOUT)) return -1;
    if (l > len) l = len;
    if (l > 1000) l = 1000;
    memcpy(buf, body + off, l);
    off += l;
    return (ssize_t) l;
}
void http_close(http_conn *c) { (void) c; }

static int tcp(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t) port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *) &a, sizeof(a)) == 0) return fd;
    close(fd);
    return -1;
}

/* a web server of another site: says what arrived */
static int site_port;
int http_upstream(const char *host, const char *port, int tunnel, int *via) {
    (void) tunnel;
    *via = 0;
    if (!strcmp(host, "localhost") || !strcmp(host, "0.0.0.0")) return tcp(atoi(port));
    return tcp(site_port);
}

/* ---------------- One request ---------------- */

static char reply[200000];

static int ask(const char *req, int bytes_ahead) {
    int fd = tcp(relay_port());
    if (fd < 0) return -1;
    size_t n = strlen(req), a = bytes_ahead && (size_t) bytes_ahead < n ? (size_t) bytes_ahead : n;
    if (send(fd, req, a, MSG_NOSIGNAL) < 0) perror("send");
    if (a < n) {
        usleep(20000);
        if (send(fd, req + a, n - a, MSG_NOSIGNAL) < 0) perror("send");
    }
    size_t o = 0;
    ssize_t r;
    while (o + 1 < sizeof(reply) && (r = recv(fd, reply + o, sizeof(reply) - 1 - o, 0)) > 0) o += (size_t) r;
    reply[o] = 0;
    close(fd);
    int st = 0;
    sscanf(reply, "HTTP/1.1 %d", &st);
    return st;
}

static int get(const char *method, const char *target) {
    static char req[20000];
    snprintf(req, sizeof(req), "%s %s HTTP/1.1\r\nHost: x\r\nOrigin: http://page.example\r\n\r\n", method, target);
    asked[0] = 0;
    return ask(req, 0);
}

static void check(const char *what, int ok) {
    checks++;
    if (!ok) failed++, printf("FAILED %s: %.200s | asked: %.200s\n", what, reply, asked);
}

/* the manifest `in` of http://cdn.example, with | around each address the relay has to replace */
static void manifest(const char *what, const char *in, const char *from) {
    static char src[4000], want[9000], rel[1000];
    size_t s = 0, w = 0;
    for (const char *p = in; *p;) {
        if (*p != '|') {
            src[s++] = want[w++] = *p++;
            continue;
        }
        const char *e = strchr(p + 1, '|');
        char url[300], full[400];
        snprintf(url, sizeof(url), "%.*s", (int) (e - p - 1), p + 1);
        if (!strncmp(url, "//", 2)) snprintf(full, sizeof(full), "http:%s", url);
        else snprintf(full, sizeof(full), "%s%s", url[0] == '/' ? from : "", url);
        relay_url(full, rel, sizeof(rel));
        s += (size_t) sprintf(src + s, "%s", url);
        w += (size_t) sprintf(want + w, "%s", rel);
        p = e + 1;
    }
    src[s] = want[w] = 0;
    body = src;
    type = "application/dash+xml";
    relay_url("http://cdn.example/a/x.mpd", rel, sizeof(rel));
    int st = get("GET", strstr(rel, "/r/"));
    const char *b = strstr(reply, "\r\n\r\n");
    checks++;
    if (st != 200 || !b || strcmp(b + 4, want)) failed++, printf("FAILED %s:\n  %s\n  %s\n", what, b ? b + 4 : reply, want);
    body = "content";
    type = "text/html";
}

int main(void) {
    char u[1000], v[1000], t[9000], big[7000];
    FILE *f = fopen("relaytest.tmp", "w");
    if (f) fputs("var file;", f), fclose(f);
    if (relay_start(0) != 0) return 1;
    relay_add_file("dash.js", "relaytest.tmp", "text/javascript");

    /* the other web site */
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET};
    socklen_t al = sizeof(a);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *) &a, sizeof(a)) || listen(ls, 5) || getsockname(ls, (struct sockaddr *) &a, &al))
        return 1;
    site_port = ntohs(a.sin_port);
    pid_t site = fork();
    if (site == 0) {
        for (;;) {
            int fd = accept(ls, NULL, NULL);
            static char b[30000];
            size_t n = 0;
            ssize_t r;
            while (n < sizeof(b) - 1 && (r = recv(fd, b + n, sizeof(b) - 1 - n, 0)) > 0) {
                n += (size_t) r;
                b[n] = 0;
                if (strstr(b, "\r\n\r\n")) break;
            }
            dprintf(fd, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\ngot %s", b);
            close(fd);
        }
    }

    /* what the media server and the DRM client ask for */
    relay_url("https://cdn.example:444/a/b.mp4?x=1", u, sizeof(u));
    check("media", get("GET", strstr(u, "/r/")) == 200 && !strcmp(asked, "GET https://cdn.example:444/a/b.mp4?x=1"));
    relay_url("http://cdn.example", u, sizeof(u));
    check("server without a path", get("GET", strstr(u, "/r/")) == 200 && !strcmp(asked, "GET http://cdn.example/"));
    relay_url("http://cdn.example?x", u, sizeof(u));
    check("query without a path", get("GET", strstr(u, "/r/")) == 200 && !strcmp(asked, "GET http://cdn.example/?x"));
    relay_license_url("https://lic.example/rights", v, sizeof(v));
    check("licence", get("POST", strstr(v, "/l/")) == 200 && !strcmp(asked, "POST https://lic.example/rights"));
    relay_license_url("https://lic.example/rights?a=1&b=2&c", t, sizeof(t));
    check("licence, plain query", get("POST", strstr(t, "/l/")) == 200 &&
                                      !strcmp(asked, "POST https://lic.example/rights?a=1&b=2&c"));
    /* webOS 4 leaves the address as it was in the XML */
    relay_license_url("https://lic.example/rights?a=1&amp;b=2&amp;c", t, sizeof(t));
    check("licence, query as in the XML", get("POST", strstr(t, "/l/")) == 200 &&
                                              !strcmp(asked, "POST https://lic.example/rights?a=1&b=2&c"));
    relay_url("ftp://cdn.example/x", u, sizeof(u));
    check("no address for another scheme", !u[0]);
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    snprintf(t, sizeof(t), "http://cdn.example/%.3000s", big);
    relay_url(t, u, sizeof(u));
    check("no address that is cut short", !u[0]);

    /* a page: the relay is its proxy */
    int p = relay_port();
    snprintf(t, sizeof(t), "http://127.0.0.1:%d/f/dash.js", p);
    check("page: file", get("GET", t) == 200 && strstr(reply, "var file;"));
    snprintf(t, sizeof(t), "http://127.0.0.1:%d/f/other.js", p);
    check("page: unknown file", get("GET", t) == 404);
    relay_url("http://192.0.2.10/status", u, sizeof(u));
    check("page: media address", get("GET", u) == 403 && !asked[0]);
    check("page: licence address", get("POST", v) == 403 && !asked[0]);
    static const char *const names[] = {"localhost", "0.0.0.0"};
    for (int i = 0; i < 2; i++) {
        snprintf(t, sizeof(t), "http://%s:%d%s", names[i], p, strstr(u, "/r/"));
        check("page: media address, other name", get("GET", t) == 403 && !asked[0]);
        snprintf(t, sizeof(t), "http://%s:%d%s", names[i], p, strstr(v, "/l/"));
        check("page: licence address, other name", get("POST", t) == 403 && !asked[0]);
        snprintf(t, sizeof(t), "http://%s:%d/some/path", names[i], p);
        check("page: other path, other name", get("GET", t) == 403 && !asked[0]);
        snprintf(t, sizeof(t), "%s:%d", names[i], p);
        check("page: tunnel to the relay", get("CONNECT", t) == 403);
    }
    snprintf(t, sizeof(t), "http://127.0.0.1:%d/some/path", p);
    check("page: other path", get("GET", t) == 403 && !asked[0]);
    check("page: other site", get("GET", "http://site.example/x?y") == 200 && strstr(reply, "got GET /x?y HTTP/1.1\r\n") &&
                                  strstr(reply, "Origin: http://page.example"));
    snprintf(t, sizeof(t), "http://site.example/%s", big);
    check("page: long address", get("GET", t) == 200 && strstr(reply, big));

    /* somebody else on this computer: a path without the right key */
    check("path of nobody", get("GET", "/some/path") == 404 && !asked[0]);
    check("no key", get("GET", "/r/aHR0cDovLzE5Mi4wLjIuMTA/status") == 403 && !asked[0]);
    check("short", get("GET", "/r/") == 403 && get("GET", "/r/x") == 403 && get("GET", "/l/") == 403 && !asked[0]);
    relay_url("http://192.0.2.11/status", t, sizeof(t));
    snprintf(big, sizeof(big), "/r/%.32s/%s", strstr(u, "/r/") + 3, strstr(t, "/r/") + 36);
    check("key of another server", get("GET", big) == 403 && !asked[0]);
    snprintf(big, sizeof(big), "/l/%s", strstr(u, "/r/") + 3);
    check("key of a media address for a licence", get("GET", big) == 403 && !asked[0]);
    snprintf(big, sizeof(big), "/r/%s", strstr(v, "/l/") + 3);
    check("key of a licence address for media", get("GET", big) == 403 && !asked[0]);

    check("no request", ask("nonsense\r\n\r\n", 0) == 400 && ask("GET /f/dash.js\r\n\r\n", 0) == 400);
    check("request in two parts", ask("GET /f/dash.js HTTP/1.1\r\nHost: x\r\n\r\n", 9) == 200);

    /* manifests */
    const char *cdn = "http://cdn.example";
    manifest("BaseURL", "<MPD><BaseURL>|https://s.example/v/|</BaseURL></MPD>", cdn);
    manifest("BaseURL with attributes and blanks",
             "<BaseURL serviceLocation=\"a\" x='/y'>\n  |http://s.example/v/?a=1&amp;b=2|\n </BaseURL>", cdn);
    manifest("BaseURL from the root", "<BaseURL>|/v/|</BaseURL><BaseURL>v/</BaseURL><BaseURL>../v</BaseURL>", cdn);
    manifest("BaseURL without a scheme", "<BaseURL>|//s.example/v/|</BaseURL>", cdn);
    manifest("BaseURL in CDATA", "<BaseURL><![CDATA[|http://s.example/v/|]]></BaseURL>", cdn);
    manifest("empty BaseURL", "<BaseURL/>/x<BaseURL></BaseURL>/x", cdn);
    manifest("Location", "<Location>|http://s.example/x.mpd|</Location>", cdn);
    manifest("names stay", "<MPD xmlns=\"http://x.example/ns\"\n\txmlns:xlink='http://y.example'><Role "
                           "schemeIdUri=\"http://z.example/\">http://t.example</Role></MPD>",
             cdn);
    manifest("template", "<SegmentTemplate\n\tmedia=\"|http://s.example/$Number$.m4s|\"\n\tinitialization='|/i.mp4|' "
                         "timescale=\"1\" index = \"|/x|\"/>",
             cdn);
    manifest("relative template", "<SegmentTemplate media=\"$Number$.m4s\" initialization=\"i.mp4\"/>", cdn);
    manifest("segment list", "<Initialization sourceURL=\"|http://s.example/i|\"/><SegmentURL media=\"|/1|\" "
                             "mediaRange=\"0-1\"/><AdaptationSet bitstreamSwitching=\"true\"/>",
             cdn);
    manifest("remote period", "<Period xlink:href=\"|http://ads.example/p?a='b'|\" xlink:actuate=\"onLoad\"/>", cdn);
    manifest("comment", "<!-- <BaseURL>http://s.example/</BaseURL> media=\"/x\" --><BaseURL>|/x|</BaseURL>", cdn);
    manifest("cut off", "<BaseURL>|http://s.example/x|", cdn);
    manifest("cut off in a tag", "<SegmentTemplate media=\"|/x|", cdn);
    manifest("cut off in a name", "<BaseURL", cdn);
    manifest("cut off in a comment", "<!-- x", cdn);
    manifest("cut off in CDATA", "<BaseURL><![CDATA[|/x|", cdn);
    snprintf(moved_to, sizeof(moved_to), "https://other.example:8443/m/x.mpd");
    manifest("manifest moved", "<BaseURL>|/v/|</BaseURL>", "https://other.example:8443");
    moved_to[0] = 0;

    /* the server does not send everything */
    static const struct {
        const char *what;
        int end, status;
    } ends[] = {{"manifest with its length", LENGTH, 200},
                {"manifest in chunks", CHUNKS, 200},
                {"manifest, connection kept open", KEPT_OPEN, 200},
                {"manifest shorter than announced", SHORT, 502},
                {"manifest without the last chunk", SHORT_CHUNK, 502},
                {"manifest with a timeout", TIMEOUT, 502}};
    body = "<MPD></MPD>";
    type = "application/dash+xml";
    relay_url("http://cdn.example/a/x.mpd", u, sizeof(u));
    for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        end = ends[i].end;
        check(ends[i].what, get("GET", strstr(u, "/r/")) == ends[i].status);
    }
    end = WHOLE;

    unlink("relaytest.tmp");
    printf("%d checks, %d failed\n", checks, failed);
    kill(site, SIGKILL);
    return failed != 0;
}
