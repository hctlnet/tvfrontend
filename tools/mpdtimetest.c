/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mpdtimetest - manifests without the time of their first segment (src/net/mpdtime.c), on the PC.
 * The segments are made up, nothing goes to the network.
 *
 *   cc -O2 -Wall -Wextra -Isrc/net -Isrc/core tools/mpdtimetest.c src/net/mpdtime.c -o mpdtimetest && ./mpdtimetest
 */
#include "http.h"
#include "log.h"
#include "mpdtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed, checks;

void mt_log(const char *fmt, ...) { (void) fmt; }

/* enough for the addresses here: absolute or next to the manifest */
void http_join_url(const char *base, const char *ref, char *out, size_t n) {
    const char *sl = strrchr(base, '/');
    if (strstr(ref, "://")) snprintf(out, n, "%s", ref);
    else snprintf(out, n, "%.*s%s", (int) (sl - base + 1), base, ref);
}

/* ---------------- Segments: address, time, 1 = 64 bits ---------------- */

static const struct {
    const char *url;
    unsigned long long time;
    int wide;
} segments[] = {
    {"http://a/v/V1-90000001.m4s", 9000000005ull, 1}, {"http://a/v/A1-90000001.m4s", 17280000010560ull, 1},
    {"http://b/x/V1/00001.m4s", 900000, 0},           {"http://a/v/zero-1.m4s", 0, 0},
    {"http://a/v/edge-1.m4s", 100, 0},                {"http://a/v/late-1.m4s", 101, 0},
};
static int asked;

static size_t box(unsigned char *b, const char *type, size_t n) {
    b[0] = 0, b[1] = 0, b[2] = (unsigned char) (n >> 8), b[3] = (unsigned char) n;
    memcpy(b + 4, type, 4);
    return 8;
}
static size_t head(const char *url, unsigned char *b, size_t n) {
    asked++;
    memset(b, 0, n);
    for (size_t i = 0; i < sizeof(segments) / sizeof(segments[0]); i++) {
        if (strcmp(url, segments[i].url)) continue;
        size_t o = 24, time = segments[i].wide ? 8 : 4;
        box(b, "styp", 24);
        o += box(b + o, "moof", 5000); /* it ends behind what is read */
        o += box(b + o, "mfhd", 16) + 8;
        o += box(b + o, "traf", 4000);
        o += box(b + o, "tfhd", 16) + 8;
        o += box(b + o, "tfdt", 12 + time);
        b[o] = (unsigned char) segments[i].wide;
        for (size_t k = 0; k < time; k++) b[o + 4 + k] = (unsigned char) (segments[i].time >> 8 * (time - 1 - k));
        return o + 4 + time;
    }
    return !strcmp(url, "http://a/v/broken-1.m4s") ? 40 : 0;
}

/* `|n|` in the manifest: the offset that is expected there; without one the manifest has to stay as it is */
static void manifest(const char *what, const char *text, int requests) {
    char in[4000], want[4000];
    size_t i = 0, w = 0, out_len = 0;
    int fixed = 0;
    for (const char *p = text; *p; p++) {
        if (*p != '|') {
            in[i++] = want[w++] = *p;
            continue;
        }
        w += (size_t) sprintf(want + w, " presentationTimeOffset=\"");
        while (*++p != '|') want[w++] = *p;
        want[w++] = '"';
        fixed = 1;
    }
    want[w] = 0;
    char *exact = malloc(i); /* (for the address sanitizer) */
    memcpy(exact, in, i);
    asked = 0;
    char *out = mpdtime_fix(exact, i, "http://a/v/x.mpd?t=1", head, &out_len);
    int ok = asked == requests && (fixed ? out && out_len == w && !strcmp(out, want) : !out);
    checks++;
    if (!ok) {
        failed++;
        printf("FAILED %s (%d requests)\n   %.*s\n", what, asked, out ? (int) out_len : 4, out ? out : "none");
    }
    free(out);
    free(exact);
}

#define T(media, more) "<SegmentTemplate media=\"" media "\" duration=\"100\"" more "/>"
#define SET(media) "<MPD><Period><AdaptationSet>" T(media, "") "<Representation id=\"r\"/></AdaptationSet></Period></MPD>"

int main(void) {
    manifest("recording of a live channel, picture and sound",
             "<?xml version=\"1.0\"?><MPD type=\"static\"><Period><AdaptationSet><SegmentTemplate|9000000005| timescale=\"25\" "
             "duration=\"100\" startNumber=\"90000001\" media=\"$RepresentationID$-$Number$.m4s\"/>"
             "<Representation id=\"V1\" bandwidth=\"1\"/><Representation id=\"V2\"/></AdaptationSet><AdaptationSet>"
             "<SegmentTemplate|17280000009600| timescale=\"48000\" duration=\"192000\" startNumber=\"90000001\" "
             "media=\"$RepresentationID$-$Number$.m4s\"/><Representation id=\"A1\"/></AdaptationSet></Period></MPD>",
             2);
    manifest("template of a representation, addresses, digits",
             "<MPD><BaseURL>\n http://b/x/m.mpd </BaseURL><BaseURL>http://c/</BaseURL><Period><!-- <Period> --><AdaptationSet>"
             "<Representation bandwidth='7' id='V1'><BaseURL>V1/</BaseURL><SegmentTemplate|900000| timescale='90000' "
             "media='$Number%05d$.m4s' duration='360000'/></Representation></AdaptationSet></Period></MPD>",
             1);
    manifest("address behind the template",
             "<MPD><Period><AdaptationSet><SegmentTemplate|900000| timescale=\"90000\" duration=\"360000\" "
             "media=\"$Number%05d$.m4s\"/><Representation id=\"V1\"><BaseURL>http://b/x/V1/</BaseURL></Representation>"
             "</AdaptationSet></Period></MPD>",
             1);
    manifest("later than one segment",
             "<MPD><Period><AdaptationSet><SegmentTemplate|101| media=\"late-$Number$.m4s\" duration=\"100\"/>"
             "<Representation id=\"r\"/></AdaptationSet></Period></MPD>",
             1);
    manifest("begins at 0", SET("zero-$Number$.m4s"), 1);
    manifest("not later than one segment", SET("edge-$Number$.m4s"), 1);
    manifest("segment is missing", SET("nothing-$Number$.m4s"), 1);
    manifest("segment without a time", SET("broken-$Number$.m4s"), 1);
    manifest("the offset is there",
             "<MPD><Period><AdaptationSet>" T("late-$Number$.m4s", " presentationTimeOffset=\"0\"") "</AdaptationSet></Period></MPD>", 0);
    manifest("live", "<MPD type=\"dynamic\"><Period><AdaptationSet>" T("late-$Number$.m4s", "") "</AdaptationSet></Period></MPD>", 0);
    manifest("two periods", "<MPD><Period/><Period><AdaptationSet>" T("late-$Number$.m4s", "") "</AdaptationSet></Period></MPD>", 0);
    manifest("template of the period", "<MPD><Period>" T("late-$Number$.m4s", "") "</Period></MPD>", 0);
    manifest("times instead of numbers", SET("late-$Time$.m4s"), 0);
    manifest("timeline",
             "<MPD><Period><AdaptationSet><SegmentTemplate media=\"late-$Number$.m4s\" duration=\"1\"><SegmentTimeline><S d=\"1\"/>"
             "</SegmentTimeline></SegmentTemplate></AdaptationSet></Period></MPD>",
             0);
    manifest("one file", "<MPD><Period><AdaptationSet><Representation id=\"r\"><BaseURL>v.mp4</BaseURL></Representation>"
                         "</AdaptationSet></Period></MPD>", 0);
    static const char *const cut[] = {"", "<", "<MPD", "<MPD type=\"", "<!-- ", "<MPD><BaseURL>", "<MPD><BaseURL>x",
                                      "<MPD><Period><AdaptationSet><SegmentTemplate media=\"a", "</Period></MPD>"};
    for (size_t i = 0; i < sizeof(cut) / sizeof(cut[0]); i++) manifest("cut off", cut[i], 0);
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
