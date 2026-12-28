/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Skins: the look and the layout of the screens come from files, not from the
 * code. A skin is a directory res/skins/<id>/ with
 *
 *   skin.json      name, the skin it inherits from, fonts, colours, styles
 *   <screen>.json  the layout of a screen: a tree of boxes, labels, images,
 *                  bars and lists, placed and styled by the skin
 *
 * The code of a screen owns a view of it and gives the view its values by
 * name ("now.title", "clock", ...); what is shown where, and how, is up to
 * the layout. The values stay with the view: when another skin is chosen the
 * view is built anew and shows the same. docs/SKINS.md has the format.
 *
 * Main thread only.
 */
#pragma once

#include "lvgl.h"

typedef struct skin_view skin_view;

/* called after the widgets of a view were built (at first, and again after a
 * change of the skin): the place to fetch objects by id and to fill slots */
typedef void (*skin_built_cb)(skin_view *v, void *user);

/* res_dir: the directory with skins/. Reads the skins there are. */
void skin_init(const char *res_dir);

/* the skin of all screens as long as no other one is chosen */
#define SKIN_DEFAULT "cinema"

/* the skins there are, "classic" first */
int skin_count(void);
const char *skin_id(int i);
const char *skin_name(int i);

/* choose the skin of a group of screens (skin_group()), or of all screens
 * without a choice of their own (group NULL). id NULL/"" = no choice of its
 * own (group) or SKIN_DEFAULT (all; "classic" if it is missing). The views
 * concerned are built anew. */
void skin_select(const char *group, const char *id);
/* the groups a skin can be chosen for, NULL after the last */
const char *skin_group(int i);
/* how large, in percent of what the skins are designed for: the layouts that go along with it ("zoom") are built anew */
void skin_size(int percent);
/* read all files again (development: a skin edited on the TV) */
void skin_reload(void);

/* the view of a screen ("banner", "number", ...), hidden at first; NULL when
 * no skin has a layout for it. parent NULL = the active screen. */
skin_view *skin_view_new(const char *screen, lv_obj_t *parent, skin_built_cb built, void *user);

/* values; a value that does not change redraws nothing */
void skin_str(skin_view *v, const char *key, const char *val);
void skin_int(skin_view *v, const char *key, int val);
void skin_fmt(skin_view *v, const char *key, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
const char *skin_get(const skin_view *v, const char *key); /* "" = none */

/* a picture the code has in memory, for images with this "picture"; NULL = none any more. It stays the code's: it is
 * taken away here before its pixels go. */
void skin_picture(skin_view *v, const char *key, const lv_image_dsc_t *dsc);

/* a list of items, each of a kind (the template the layout draws it with)
 * and with fields of its own: begin, add items and their fields, end */
void skin_list_begin(skin_view *v, const char *key);
int skin_list_add(skin_view *v, const char *key, const char *kind); /* -> index */
void skin_item_str(skin_view *v, const char *key, int index, const char *field, const char *val);
void skin_list_end(skin_view *v, const char *key);
void skin_item_int(skin_view *v, const char *key, int index, const char *field, int val);
void skin_item_fmt(skin_view *v, const char *key, int index, const char *field, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
/* the widget of an item (id NULL), or the one with that id in it; NULL = none */
lv_obj_t *skin_item_obj(skin_view *v, const char *key, int index, const char *id);
/* the item of the list at a point of the screen (the pointer), -1 = none */
int skin_item_at(skin_view *v, const char *key, int x, int y);
/* scroll what holds the list so that the item is seen */
void skin_item_show(skin_view *v, const char *key, int index);
/* a number of the layout's "params" (rows of a page, widths the code lays cells out by; may come of its lists) */
int skin_param(const skin_view *v, const char *name, int def);

/* a colour of the skin by its name ("accent", "good", ...), for what the code draws itself in a box of the layout */
lv_color_t skin_color(const skin_view *v, const char *name);

/* show or hide the view, with the transition of the skin */
void skin_show(skin_view *v, int on);
int skin_shown(const skin_view *v);
/* before the other views on its parent */
void skin_front(skin_view *v);

/* the object with this id in the layout, NULL = none (a skin may leave it
 * out); valid until the view is built anew */
lv_obj_t *skin_obj(skin_view *v, const char *id);
lv_obj_t *skin_root(skin_view *v);
