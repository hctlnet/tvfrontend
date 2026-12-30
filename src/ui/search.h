/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Search in the guide (full screen, over the channel list): a text is typed on the on-screen keyboard or chosen from
 * the last ones, tvh looks for it in its whole guide, and the list shows what it found with the earliest first. OK
 * on a programme offers what can be done with it. Main thread only.
 */
#pragma once

#include "cJSON.h"

#include <stddef.h>

typedef struct {
    /* look for a text in the titles or (all) in all the texts, the reply comes with search_on_found; NULL = no more */
    void (*search)(const char *text, int all);
    void (*tune)(int channel);
    /* a timer action, as in the recording dialog (recdlg_actions) */
    void (*action)(const char *action, const cJSON *b, int channel, const char *region);
    /* language of the TV's own keyboard, "" = not known; NULL = not there */
    void (*keyboard)(char *out, size_t n);
} search_actions;

void search_init(const search_actions *a);

/* NULL: with the keyboard; else straight to what is found for this title */
void search_open(const char *title);
void search_close(void);
int search_visible(void);

/* tvsrc_actions.found; takes ownership of msg */
void search_on_found(cJSON *msg);

/* app_key (keys.h); 1 = consumed (open: all keys) */
int search_key(int key);
/* what is typed on a real keyboard (osk_typed), NULL = nothing; 1 = a text is being entered here */
int search_type(const char *s);
int search_pointer(int ev, int x, int y);
void search_wheel(int dir);
