/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ttxtest - what the coloured keys of teletext are called: the links and row 24 of a page (src/core/ttxdec.c), on the PC.
 *
 *   cc -O2 -Wall -Wextra -Isrc/core -Ithird_party/cJSON tools/ttxtest.c src/core/ttxdec.c third_party/cJSON/cJSON.c -lm -lpthread -o ttxtest && ./ttxtest
 */
#include "cJSON.h"
#include "ttxdec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed, checks;

static uint8_t ham(int d) {
    int d1 = d & 1, d2 = d >> 1 & 1, d3 = d >> 2 & 1, d4 = d >> 3 & 1;
    int p1 = 1 ^ d1 ^ d3 ^ d4, p2 = 1 ^ d1 ^ d2 ^ d4, p3 = 1 ^ d1 ^ d2 ^ d3, p4 = 1 ^ p1 ^ d1 ^ p2 ^ d2 ^ p3 ^ d3 ^ d4;
    return (uint8_t) (p1 | d1 << 1 | p2 << 2 | d2 << 3 | p3 << 4 | d3 << 5 | p4 << 6 | d4 << 7);
}

/* packet y of magazine 1, as tvheadend delivers it */
static void packet(ttxdec *t, int y, const uint8_t *data) {
    uint8_t pk[44] = {0xE7, 0xE4, ham(1 | (y & 1) << 3), ham(y >> 1)}, d[47] = {0x10, 0x02, 0x2C};
    memcpy(pk + 4, data, 40);
    for (int i = 0; i < 44; i++)
        for (int b = 0; b < 8; b++)
            if (pk[i] >> b & 1) d[3 + i] |= (uint8_t) (0x80 >> b);
    ttxdec_feed(t, d, sizeof(d), 0);
}

static void text(ttxdec *t, int y, const char *s) {
    uint8_t d[40];
    for (int i = 0, end = 0; i < 40; i++) {
        end = end || !s[i];
        d[i] = end ? ' ' : (uint8_t) s[i];
        if (!(__builtin_popcount(d[i]) & 1)) d[i] |= 0x80;
    }
    packet(t, y, d);
}

/* page 1F0 or one of its tables, rows as they are */
static void table(ttxdec *t, int page) {
    uint8_t head[40];
    memset(head, 0x20, sizeof(head));
    for (int i = 0; i < 8; i++) head[i] = ham(i == 0 ? page & 15 : i == 1 ? page >> 4 & 15 : i == 7 ? 8 : 0);
    packet(t, 0, head);
}

/* the basic table: 100 and 300 blocks, 110 and 112 groups, 311 a programme page, the last rows only if whole */
static void basic(ttxdec *t, int whole) {
    table(t, 0x1F0);
    for (int y = 1; y <= (whole ? 21 : 19); y++) {
        uint8_t d[40];
        for (int i = 0; i < 40; i++) {
            const int n = 60 + 40 * y + i, link = i < 8 ? "\1\17\1\0\0\0\0\1"[i] : i < 16 ? "\1\17\2\0\0\0\0\2"[i - 8] : 15;
            d[i] = ham(y == 21 ? link : n == 100 ? 4 : n == 300 ? 5 : n == 110 ? 6 : n == 112 ? 7 : n == 311 ? 3 : n < 320 ? 8 : 0);
        }
        packet(t, y, d);
    }
}

/* two titles of the table 1F2 */
static void titles(ttxdec *t, int y, int page1, const char *s1, int page2, const char *s2) {
    uint8_t d[40];
    for (int k = 0; k < 2; k++) {
        const int p = k ? page2 : page1;
        const char *s = k ? s2 : s1;
        for (int i = 0; i < 8; i++) d[20 * k + i] = ham(i < 3 ? p >> (8 - 4 * i) & 15 : 0);
        for (int i = 0; i < 12; i++) {
            const uint8_t c = i < (int) strlen(s) ? (uint8_t) s[i] : ' ';
            d[20 * k + 8 + i] = __builtin_popcount(c) & 1 ? c : c | 0x80;
        }
    }
    packet(t, y, d);
}

/* page 100 with links to 101, 300, 110 and 200 (each only if its bit is set) */
static void page(ttxdec *t, int links, int fastext, const char *row23, const char *row24) {
    static const int to[4] = {0x101, 0x300, 0x110, 0x200};
    uint8_t head[40], x27[40];
    memset(head, 0x20, sizeof(head));
    for (int i = 0; i < 8; i++) head[i] = ham(i == 3 ? 8 : i == 7 ? 8 : 0); /* C4 erases, German */
    packet(t, 0, head);
    if (row23) text(t, 23, row23);
    if (row24) text(t, 24, row24);
    x27[0] = ham(0);
    for (int i = 0; i < 6; i++) {
        int p = i < 4 && links >> i & 1 ? to[i] : 0x1FF, rel = 1 ^ p >> 8;
        const int v[6] = {p & 15, p >> 4 & 15, 15, 7 | (rel & 1) << 3, 15, 3 | (rel >> 1 & 3) << 2};
        for (int k = 0; k < 6; k++) x27[1 + 6 * i + k] = ham(v[k]);
    }
    x27[37] = ham(fastext ? 8 : 0);
    x27[38] = x27[39] = 0;
    packet(t, 27, x27);
}

static void is(ttxdec *t, const char *what, const char *links, const char *labels) {
    char *s = ttxdec_page_json(t, 0x100, -1);
    cJSON *j = cJSON_Parse(s);
    char *a = cJSON_PrintUnformatted(cJSON_GetObjectItem(j, "links")), *b = cJSON_PrintUnformatted(cJSON_GetObjectItem(j, "labels"));
    int rows = cJSON_GetArraySize(cJSON_GetObjectItem(j, "rows"));
    checks++;
    if (!a || !b || strcmp(a, links) || strcmp(b, labels) || rows != 25) {
        failed++;
        printf("FAILED %s\n  got  %s %s, %d rows\n  want %s %s\n", what, a ? a : "-", b ? b : "-", rows, links, labels);
    }
    free(a), free(b), free(s);
    cJSON_Delete(j);
}

static void row24(ttxdec *t, const char *what, const char *want) {
    char *s = ttxdec_page_json(t, 0x100, -1);
    cJSON *j = cJSON_Parse(s);
    const cJSON *r = cJSON_GetArrayItem(cJSON_GetObjectItem(j, "rows"), 24);
    const char *got = cJSON_GetStringValue(cJSON_GetObjectItem(r, "t"));
    checks++;
    if (!got || strcmp(got, want)) {
        failed++;
        printf("FAILED %s\n  got  \"%s\"\n  want \"%s\"\n", what, got ? got : "-", want);
    }
    free(s);
    cJSON_Delete(j);
}

#define FOUR "[\"101\",\"300\",\"110\",\"200\",null,null]"

int main(void) {
    ttxdec *t = ttxdec_new();
    page(t, 15, 1, NULL, "\1Index   \2Programm  \3 News 24 \6Sport");
    is(t, "four labels", FOUR, "[\"Index\",\"Programm\",\"News 24\",\"Sport\"]");
    page(t, 15, 0, NULL, "\1Index   \2Programm  \3 News 24 \6Sport");
    is(t, "row 24 is not about the links", FOUR, "null");
    page(t, 0, 1, NULL, "\1Index   \2Programm  \3 News 24 \6Sport");
    is(t, "no links", "null", "null");
    page(t, 5, 1, NULL, "\1Index   \3News");
    is(t, "two links", "[\"101\",null,\"110\",null,null,null]", "[\"Index\",null,\"News\",null]");
    page(t, 15, 1, NULL, "\1Index\7+\1more \2Programm");
    is(t, "a colour with two texts", FOUR, "[null,\"Programm\",null,null]");
    page(t, 15, 1, NULL, "\1Index\1more \1  \2Programm\7 \2");
    is(t, "a colour set again is one text", FOUR, "[\"Index more\",\"Programm\",null,null]");
    page(t, 15, 1, NULL, "\1K}se {ber \2\"A\\B\"");
    is(t, "national characters and quotes", FOUR, "[\"K\xC3\xBCse \xC3\xA4" "ber\",\"\\\"A\xC3\x96" "B\\\"\",null,null]");
    page(t, 15, 1, NULL, "\21\x7F\x7F\1Index\22\x73\2Programm \x18TIP \3\x1D\1Red \3 \x1CNews");
    is(t, "mosaic, concealed and coloured ground", FOUR, "[null,\"Programm\",\"News\",null]");
    page(t, 15, 1, NULL, "\1\x1DIndex \7Text");
    is(t, "red on red", FOUR, "[null,null,null,null]");
    page(t, 15, 1, "\15Tall", "\1Index");
    is(t, "row 24 under a tall row", FOUR, "null");
    page(t, 15, 1, NULL, "  In white  ");
    is(t, "no colours", FOUR, "[null,null,null,null]");
    page(t, 15, 1, NULL, NULL);
    is(t, "no row 24", FOUR, "[null,null,null,null]");
    page(t, 15, 1, NULL, "\6The whole row up to its very last cell!");
    is(t, "a full row", FOUR, "[null,null,null,\"The whole row up to its very last cell!\"]");

    /* TOP */
    page(t, 0, 0, NULL, NULL);
    basic(t, 0);
    is(t, "a table that has not come in whole", "null", "null");
    ttxdec_reset_input(t);
    basic(t, 1);
    is(t, "no titles yet", "[null,null,\"110\",\"300\",null,null]", "[null,null,null,null]");
    row24(t, "pages instead of titles", "   -     +     110          300         ");
    table(t, 0x1F2);
    titles(t, 1, 0x100, "Start", 0x110, "K}se & mehr1");
    titles(t, 2, 0x300, " TV", 0x311, "Heute");
    is(t, "the next group and the next block", "[null,null,\"110\",\"300\",null,null]", "[null,null,\"K\xC3\xBCse & mehr1\",\"TV\"]");
    row24(t, "the row of the keys", "   -     +     K\xC3\xBCse & mehr1  TV         ");
    page(t, 0, 0, NULL, "\3 Own text");
    is(t, "a row 24 of its own keeps the links", "[null,null,\"110\",\"300\",null,null]", "[null,null,\"K\xC3\xBCse & mehr1\",\"TV\"]");
    row24(t, "a row 24 of its own stays", "  Own text                              ");
    page(t, 15, 1, NULL, "\1Index   \2Programm  \3 News 24 \6Sport");
    is(t, "links of the page come first", FOUR, "[\"Index\",\"Programm\",\"News 24\",\"Sport\"]");
    page(t, 0, 0, NULL, NULL);
    titles(t, 1, 0x110, "Late", 0x300, "Late");
    is(t, "a row after the end of the table", "[null,null,\"110\",\"300\",null,null]", "[null,null,\"K\xC3\xBCse & mehr1\",\"TV\"]");
    ttxdec_free(t);
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
