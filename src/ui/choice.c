/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "choice.h"

#include "keys.h"
#include "skin.h"
#include "ui.h"

/* The skin draws it (layout "choice"): values title, text (empty: none), list "options" (kind "option"): label, sel, checked. */
static skin_view *vc;
static int n_opt, idx, vis;
static choice_cb on_pick;
static void *pick_user;

static void built(skin_view *v, void *user) {
    (void) user;
    if (vis) skin_item_show(v, "options", idx);
}

void choice_init(void) { vc = skin_view_new("choice", lv_screen_active(), built, NULL); }

void choice_open(const char *title, const char *const *labels, int n, int checked, int sel, choice_cb cb, void *user) {
    int marks[CHOICE_MAX] = {0};
    if (checked >= 0 && checked < CHOICE_MAX) marks[checked] = 1;
    choice_open_multi(title, labels, n, marks, sel, cb, user);
}

void choice_open_multi(const char *title, const char *const *labels, int n, const int *checked, int sel, choice_cb cb,
                       void *user) {
    if (n > CHOICE_MAX) n = CHOICE_MAX;
    n_opt = n;
    idx = sel >= 0 && sel < n ? sel : 0;
    skin_str(vc, "title", title);
    skin_str(vc, "text", "");
    skin_list_begin(vc, "options");
    for (int i = 0; i < n; i++) {
        int k = skin_list_add(vc, "options", "option");
        skin_item_str(vc, "options", k, "label", labels[i]);
        skin_item_int(vc, "options", k, "checked", checked && checked[i]);
        skin_item_int(vc, "options", k, "sel", i == idx);
    }
    skin_list_end(vc, "options");
    on_pick = cb;
    pick_user = user;
    vis = 1;
    skin_show(vc, 1);
    skin_front(vc);
    skin_item_show(vc, "options", idx);
}

void choice_open_text(const char *title, const char *text, const char *const *labels, int n, int sel, choice_cb cb,
                      void *user) {
    choice_open(title, labels, n, -1, sel, cb, user);
    skin_str(vc, "text", text);
}

void choice_close(void) {
    vis = 0;
    skin_show(vc, 0);
}

int choice_visible(void) { return vis; }

static void select_row(int i) {
    skin_item_int(vc, "options", idx, "sel", 0);
    idx = i;
    skin_item_int(vc, "options", idx, "sel", 1);
}

static void move(int d) {
    if (!n_opt) return;
    select_row((idx + d + n_opt) % n_opt);
    skin_item_show(vc, "options", idx);
}

int choice_pointer(int ev, int x, int y) {
    if (!vis) return 0;
    int hit = skin_item_at(vc, "options", x, y);
    if (hit >= 0 && hit != idx) select_row(hit);
    if (ev == PTR_UP && hit >= 0) {
        choice_close();
        if (on_pick) on_pick(pick_user, hit);
    }
    return 1;
}

int choice_key(int key) {
    if (!vis) return 0;
    switch (key) {
    case KEY_UP: move(-1); break;
    case KEY_DOWN: move(1); break;
    case KEY_OK: {
        choice_close();
        if (on_pick && n_opt) on_pick(pick_user, idx);
        break;
    }
    case KEY_BACK: choice_close(); break;
    default: break;
    }
    return 1;
}
