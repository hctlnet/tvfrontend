/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osk.h"

#include "i18n.h"
#include "keys.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* a row is a string of UTF-8, the keys with a function are characters of their own */
enum { K_SHIFT = 1, K_SPACE, K_DEL, K_CLEAR, K_DONE };

const char *const osk_layout_id[OSK_LAYOUTS] = {"auto", "qwerty", "qwertz", "azerty"};
const char *const osk_layout_name[OSK_LAYOUTS] = {N_("Automatic (TV)"), "QWERTY", "QWERTZ", "AZERTY"};
static const char *const LETTERS[][3] = {{"qwertyuiop", "asdfghjkl-", "zxcvbnm._@"},
                                         {"qwertzuiop", "asdfghjkl-", "yxcvbnm._@"},
                                         {"azertyuiop", "qsdfghjklm", "wxcvbn-._@"}};
/* (for words the last keys of the letters are these signs) */
static const char *const LETTERS_W[][3] = {{"qwertyuiop", "asdfghjkl-", "zxcvbnm.,'"},
                                           {"qwertzuiop", "asdfghjkl-", "yxcvbnm.,'"},
                                           {"azertyuiop", "qsdfghjklm", "wxcvbn-.,'"}};
static const char *const ACCENTS[] = {"\xC3\xA4\xC3\xB6\xC3\xBC\xC3\x9F\xC3\xA9\xC3\xA8\xC3\xAA\xC3\xA0\xC3\xA1\xC3\xA7",
                                      "\xC3\xB1\xC3\xAD\xC3\xAC\xC3\xB3\xC3\xB2\xC3\xBA\xC3\xB9\xC3\xA6\xC3\xB8\xC3\xA5"};
static const char *const PAD[] = {"123", "456", "789", "\003" "0\004", "\005"}; /* for numbers */

int osk_letters(const char *setting, const char *tv_language) {
    for (int i = 1; setting && i < OSK_LAYOUTS; i++)
        if (!strcmp(setting, osk_layout_id[i])) return i - 1;
    const char *l = tv_language && *tv_language ? tv_language : i18n_lang();
    static const char *const QWERTZ[] = {"de", "cs", "hr", "hu", "sk", "sl", "sq"};
    for (size_t i = 0; i < sizeof(QWERTZ) / sizeof(QWERTZ[0]); i++)
        if (!strncmp(l, QWERTZ[i], 2)) return 1;
    return !strncmp(l, "fr", 2) ? 2 : 0;
}

/* ---------------- the keys ---------------- */

static int rows(const osk *k) { return k->kind == OSK_NUMBER ? 5 : k->kind == OSK_WORDS ? 7 : 6; }

static const char *row_keys(const osk *k, int r) {
    if (k->kind == OSK_NUMBER) return PAD[r];
    if (r == 0) return "1234567890";
    if (k->kind == OSK_WORDS) return r < 4 ? LETTERS_W[k->letters][r - 1] : r < 6 ? ACCENTS[r - 4] : "\002\003\004\005";
    return r < 4 ? LETTERS[k->letters][r - 1] : r == 4 ? ":/?=&+!#%~" : "\001\002\003\004\005";
}

static int more(char c) { return ((unsigned char) c & 0xC0) == 0x80; } /* a further byte of a character */

static int row_len(const osk *k, int r) {
    int n = 0;
    for (const char *p = row_keys(k, r); *p; p++) n += !more(*p);
    return n;
}

/* the character of a key, as a string */
static void key_char(const osk *k, int r, int c, char out[5]) {
    const char *p = row_keys(k, r);
    int n = 0;
    for (; *p && c > 0; p++) c -= !more(p[1]);
    if (*p) out[n++] = *p++;
    while (n < 4 && more(*p)) out[n++] = *p++;
    out[n] = 0;
    if (k->shift && n == 1 && out[0] >= 'a' && out[0] <= 'z') out[0] = (char) (out[0] - 'a' + 'A');
}

static const char *key_label(const osk *k, const char *ch) {
    switch (ch[0]) {
    case K_SHIFT: return k->shift ? _("abc") : _("ABC");
    case K_SPACE: return _("Space");
    case K_DEL: return _("Delete");
    case K_CLEAR: return _("Clear");
    case K_DONE: return k->done;
    default: return ch;
    }
}

/* the rows once, then what is on the keys and which is chosen */
void osk_show(osk *k) {
    const char *list = k->kind == OSK_NUMBER ? "padrows" : "keyrows";
    int bit = k->kind == OSK_NUMBER ? 2 : 1, make = !(k->made & bit);
    if (make) {
        skin_list_begin(k->view, list);
        for (int r = 0; r < rows(k); r++) skin_list_add(k->view, list, r == rows(k) - 1 ? "wide" : "keys");
        skin_list_end(k->view, list);
    }
    for (int r = 0; r < rows(k); r++) {
        char key[32], ch[5];
        snprintf(key, sizeof(key), "%s.%d.keys", list, r);
        int n = row_len(k, r); /* (the letters of all layouts have the same places) */
        if (make) {
            skin_list_begin(k->view, key);
            for (int c = 0; c < n; c++) skin_list_add(k->view, key, "key");
            skin_list_end(k->view, key);
        }
        for (int c = 0; c < n; c++) {
            key_char(k, r, c, ch);
            skin_item_str(k->view, key, c, "label", key_label(k, ch));
            skin_item_int(k->view, key, c, "sel", !k->away && r == k->row && c == k->col);
        }
    }
    k->made |= bit;
}

void osk_start(osk *k, skin_view *view, int kind, int letters, const char *text, const char *done) {
    k->view = view;
    k->kind = kind;
    k->letters = letters;
    k->done = done;
    k->row = kind == OSK_NUMBER ? 0 : 1;
    k->col = k->shift = k->away = 0;
    k->x = -1;
    snprintf(k->text, sizeof(k->text), "%s", text ? text : "");
    osk_show(k);
}

/* ---------------- typing ---------------- */

void osk_type(osk *k, const char *s) {
    size_t l = strlen(k->text);
    if (k->kind == OSK_NUMBER && (s[0] < '0' || s[0] > '9' || l >= 5)) return;
    if (l + strlen(s) < sizeof(k->text) - 1) strcat(k->text, s);
}

void osk_delete(osk *k) {
    size_t l = strlen(k->text);
    while (l && more(k->text[l - 1])) l--;
    if (l) l--;
    k->text[l] = 0;
}

int osk_typed(osk *k, const char *s) {
    if (s[0] == '\n') return OSK_DONE;
    if (s[0] == '\b') osk_delete(k);
    else osk_type(k, s);
    osk_show(k);
    return OSK_OPEN;
}

static int press(osk *k) {
    char ch[5];
    key_char(k, k->row, k->col, ch);
    switch (ch[0]) {
    case K_SHIFT: k->shift = !k->shift; break;
    case K_SPACE: osk_type(k, " "); break;
    case K_DEL: osk_delete(k); break;
    case K_CLEAR: k->text[0] = 0; break;
    case K_DONE: return OSK_DONE;
    default: osk_type(k, ch); break;
    }
    osk_show(k);
    return OSK_OPEN;
}

/* the middle of a key on the screen */
static int key_x(osk *k, int row, int col) {
    char key[32];
    snprintf(key, sizeof(key), "%s.%d.keys", k->kind == OSK_NUMBER ? "padrows" : "keyrows", row);
    lv_obj_t *o = skin_item_obj(k->view, key, col, NULL);
    if (!o) return 0;
    lv_area_t a;
    lv_obj_update_layout(o);
    lv_obj_get_coords(o, &a);
    return (a.x1 + a.x2) / 2;
}

/* up or down: the key right there, however wide the keys of that row are */
static void go_row(osk *k, int row) {
    if (k->x < 0) k->x = key_x(k, k->row, k->col);
    int best = 0, dist = 0;
    for (int c = 0; c < row_len(k, row); c++) {
        int d = abs(key_x(k, row, c) - k->x);
        if (!c || d < dist) best = c, dist = d;
    }
    k->row = row;
    k->col = best;
}

int osk_at_end(const osk *k) { return k->col == row_len(k, k->row) - 1; }

int osk_key(osk *k, int key) {
    if (KEY_IS_DIGIT(key)) {
        char d[2] = {(char) ('0' + key - KEY_DIGIT0), 0};
        osk_type(k, d);
        if (k->kind == OSK_NUMBER) { /* typed on the remote: OK takes the number then, it does not type the selected digit */
            k->row = rows(k) - 1;
            k->col = row_len(k, k->row) - 1;
            k->x = -1;
        }
        osk_show(k);
        return OSK_OPEN;
    }
    int nr = rows(k), n = row_len(k, k->row);
    switch (key) {
    case KEY_LEFT:
    case KEY_RIGHT:
        k->col = (k->col + (key == KEY_RIGHT ? 1 : n - 1)) % n;
        k->x = -1;
        break;
    case KEY_UP:
    case KEY_DOWN:
        go_row(k, (k->row + (key == KEY_DOWN ? 1 : nr - 1)) % nr);
        break;
    case KEY_OK: return press(k);
    case KEY_BACK:
    case KEY_EXIT: return OSK_CANCEL;
    default: return OSK_OPEN;
    }
    osk_show(k);
    return OSK_OPEN;
}

int osk_pointer(osk *k, int ev, int x, int y) {
    const char *list = k->kind == OSK_NUMBER ? "padrows" : "keyrows";
    int r = skin_item_at(k->view, list, x, y);
    char key[32];
    snprintf(key, sizeof(key), "%s.%d.keys", list, r);
    int c = r >= 0 ? skin_item_at(k->view, key, x, y) : -1;
    if (c < 0) return OSK_OPEN;
    if (r != k->row || c != k->col) {
        k->row = r;
        k->col = c;
        k->x = -1;
        osk_show(k);
    }
    return ev == PTR_UP ? press(k) : OSK_OPEN;
}
