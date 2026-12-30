/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The on-screen keyboard of the settings page and of the search: what is typed, the key chosen and the letters in
 * their order. The skin draws it in the view of the page, from the lists "keyrows" and, for numbers, "padrows": rows
 * of the kinds "keys" and "wide" (the keys with a function) with a list "keys" in each (kind "key": label, sel).
 * The page shows the text itself, after every key. Main thread only.
 */
#pragma once

#include "skin.h"

enum {
    OSK_TEXT,   /* letters, digits and the signs of addresses */
    OSK_NUMBER, /* a port */
    OSK_WORDS,  /* what stands in a guide: accents in place of the signs; upper and lower case are the same */
};

/* what a key did */
enum { OSK_OPEN, OSK_DONE, OSK_CANCEL };

typedef struct {
    skin_view *view;
    int kind, letters, row, col, shift;
    int x;            /* where up and down go along, -1: the middle of the chosen key */
    int away;         /* the keys are elsewhere on the page: none of the keyboard is marked */
    int made;         /* the lists the view has already (a bit each) */
    const char *done; /* the label of the last key */
    char text[256];
} osk;

/* the settings of the letters: "auto" and the layouts, with their names */
#define OSK_LAYOUTS 4
extern const char *const osk_layout_id[OSK_LAYOUTS], *const osk_layout_name[OSK_LAYOUTS];
/* the letters for a setting (an index of the layouts without "auto"). "auto", "" or NULL: the usual ones of the
 * language of the TV's own keyboard, "" = not known: of TVF's language */
int osk_letters(const char *setting, const char *tv_language);

/* begin with a text; done: the label of the key that ends it (translated) */
void osk_start(osk *k, skin_view *view, int kind, int letters, const char *text, const char *done);
/* the keys as they are (a new language, another key chosen) */
void osk_show(osk *k);

/* app_key: arrows, OK, digits; Back is OSK_CANCEL, the last key OSK_DONE */
int osk_key(osk *k, int key);
/* pointer (ptr_event) */
int osk_pointer(osk *k, int ev, int x, int y);
/* type a text, take the last character back (for keys of the remote) */
void osk_type(osk *k, const char *s);
void osk_delete(osk *k);
/* from a real keyboard: a text, "\b" = the last character back, "\n" = done; what it did, as osk_key */
int osk_typed(osk *k, const char *s);
/* the last key of its row is chosen (what is beside the keyboard comes next) */
int osk_at_end(const osk *k);
