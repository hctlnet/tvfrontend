/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "settings.h"

#include "epg.h"
#include "i18n.h"
#include "keys.h"
#include "log.h"
#include "osd.h"
#include "osk.h"
#include "platform.h"
#include "prefs.h"
#include "skin.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The skin draws the page (layout "settings"). Values: note, foot, edit (the keyboard is open), edit.num (the one for
 * numbers), edit.title, edit.text; list "rows" of the kinds "header" (label), "item" (label, value, sel, changed, dim,
 * choice: left/right change it) and "action" (label, sel); list "sections": label, cur (the one in view), sel (the
 * keys are in this list); lists "keyrows" and, for numbers, "padrows" (kinds "keys", "wide") with a list "keys" in
 * each (kind "key"): label, sel. The boxes with the ids "osk" and "pad" are the keyboards: a row being edited is kept
 * above them. */
#define MAX_ITEMS 48

typedef enum { T_HEADER, T_CHOICE, T_TEXT, T_NUMBER, T_PASSWORD, T_FIND, T_OPEN, T_SAVE, T_CANCEL } item_type;

typedef struct {
    item_type type;
    const char *key;   /* prefs key */
    const char *label; /* msgid */
    const char *const *vals, *const *labels; /* T_CHOICE; labels are msgids or own names */
    int nopts;
    int off_empty;     /* empty value means "off" (optional components) */
    int need_value;    /* empty value: back to the default */
    int native;        /* T_CHOICE labels are not translated (language names) */
    int live;          /* takes effect while TVF runs: seen at once, before it is saved */
    int look;          /* OK: choose it with the guide in view (LOOK_...) */
    char value[256], orig[256];
} item;

enum { LOOK_LIST = 1, LOOK_GRID };

static settings_actions act;
static item items[MAX_ITEMS];
static int nitems, sel;
static skin_view *vs;
static int vis, looking; /* looking: the guide is in view in place of the page, for the row selected */

/* the sections: their headers among the items. in_secs: the keys move in this list, sec is the one chosen there */
#define MAX_SECTIONS 12
static int sec_head[MAX_SECTIONS], nsecs, sec, in_secs;

/* server search: servers found (-1 = not searched yet), the one in the
 * fields; apply_pending: found before the page opened */
#define FIND_KEY "tvh.find" /* pseudo key of the search row, not saved */
#define MAX_SERVERS 8
static settings_server servers[MAX_SERVERS];
static int nservers = -1, srv_sel, searching, apply_pending;
static char egress_orig[256]; /* hbbtv.egress as stored: rules, direct or proxy URL */

/* on-screen keyboard for the row being edited */
static osk kb;
static int editing = -1;
#define KEYBOARD_KEY "ui.keyboard"

/* languages: automatic + what res/lang has (i18n_languages) */
#define MAX_LANGS 16
static const char *lang_v[MAX_LANGS + 1], *lang_l[MAX_LANGS + 1];
/* skins: what res/skins has; for a group of screens also "as the others" */
#define MAX_SKIN_OPTS 17
static const char *skin_v[MAX_SKIN_OPTS], *skin_l[MAX_SKIN_OPTS], *gskin_v[MAX_SKIN_OPTS], *gskin_l[MAX_SKIN_OPTS];
#define SKIN_KEY "ui.skin"
/* how large the lists are (percent of what the skins are designed for), hours of the time grid */
#define SIZE_KEY "ui.size"
#define SPAN_KEY "ui.guide_span"
static const char *const SZ_V[] = {"small", "normal", "large", "xlarge"};
static const char *const SZ_L[] = {N_("Small"), N_("Normal"), N_("Large"), N_("Very large")};
static const int SZ_PERCENT[] = {85, 100, 115, 130};
static const char *const SP_V[] = {"2", "3", "4"};
static const char *const SP_L[] = {N_("2 hours"), N_("3 hours"), N_("4 hours")};
/* a choice for each group of screens (skin_group) */
static const struct {
    const char *key, *label;
} SKIN_GROUPS[] = {{"ui.skin.banner", N_("Banner")},           {"ui.skin.guide", N_("Channel list and guide")},
                   {"ui.skin.list", N_("Service list")},       {"ui.skin.info", N_("Programme information")},
                   {"ui.skin.radio", N_("Radio")},             {"ui.skin.recordings", N_("Recordings")},
                   {"ui.skin.menu", N_("Settings and menus")}};
static const char *const EG_V[] = {"rules", "direct", "proxy"};
static const char *const KL_V[] = {"classic", "hbbtv"};
/* screen protection: minutes, "off" first (only that label is translated) */
static const char *const SD_V[] = {"off", "1", "2", "3", "4", "5"};
static const char *const SD_L[] = {N_("off"), "1 min", "2 min", "3 min", "4 min", "5 min"};
static const char *const SK_V[] = {"off", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15"};
static const char *const SK_L[] = {N_("off"), "1 min",  "2 min",  "3 min",  "4 min",  "5 min",  "6 min",  "7 min",
                                   "8 min",   "9 min",  "10 min", "11 min", "12 min", "13 min", "14 min", "15 min"};
static const char *const KL_L[] = {N_("Standard"), N_("HbbTV first")};
static const char *const EG_L[] = {N_("Rules per channel"), N_("Direct"), N_("Fixed proxy")};
/* HbbTV device identification (User-Agent, main.c hbbtv_ua_device) */
static const char *const TA_V[] = {"switch", "off"};
static const char *const TA_L[] = {N_("Switch over"), N_("Off")};
static const char *const TV_V[] = {"0", "2", "4", "6", "8", "10"};
static const char *const TV_L[] = {N_("Unchanged"), N_("+2 steps"), N_("+4 steps"), N_("+6 steps"), N_("+8 steps"),
                                   N_("+10 steps")};
static const char *const RH_V[] = {"app", "screen"};
static const char *const RH_L[] = {N_("Show the app"), N_("Radio screen (RDS)")};
static const char *const UA_V[] = {"auto", "webos6", "lg2024"};
static const char *const UA_L[] = {TVF_UA_DEVICE ? N_("This device") : N_("This TV"), N_("LG 2021 (webOS 6)"), N_("LG 2023 (webOS 23)")};
/* player for the videos of the pages (hbbweb.h, hbbweb_player) */
static const char *const VP_V[] = {"auto", "browser", "tv"};
static const char *const VP_L[] = {N_("Automatic"), N_("Browser"), N_("Player of the TV")};

#define EGRESS_PROXY "hbbtv.egress_proxy" /* pseudo key: fixed proxy of the egress choice */

/* ---------------- values ---------------- */

static void pref_str(const char *key, char *out, size_t n) {
    if (act.current) {
        act.current(key, out, n);
        return;
    }
    const cJSON *v = prefs_get(key);
    if (cJSON_IsString(v)) snprintf(out, n, "%s", v->valuestring);
    else if (cJSON_IsNumber(v)) snprintf(out, n, "%d", (int) v->valuedouble);
    else out[0] = 0;
}

static item *add(item_type t, const char *key, const char *label) {
    if (nitems >= MAX_ITEMS) return NULL;
    item *it = &items[nitems++];
    memset(it, 0, sizeof(*it));
    it->type = t;
    it->key = key;
    it->label = label;
    return it;
}

static item *add_choice(const char *key, const char *label, const char *const *v, const char *const *l, int n) {
    item *it = add(T_CHOICE, key, label);
    if (it) {
        it->vals = v;
        it->labels = l;
        it->nopts = n;
    }
    return it;
}

static void build_items(void) {
    item *it;
    nitems = 0;
    add(T_HEADER, NULL, N_("General"));
    lang_v[0] = "auto";
    lang_l[0] = N_("Automatic (TV)");
    int nl = 1 + i18n_languages(lang_v + 1, MAX_LANGS);
    for (int i = 1; i < nl; i++) lang_l[i] = i18n_language_name(lang_v[i]);
    it = add_choice("ui.lang", N_("Language"), lang_v, lang_l, nl);
    if (it) it->native = 1;
    add_choice("keys.layout", N_("Key layout"), KL_V, KL_L, 2);
    it = add_choice(KEYBOARD_KEY, N_("On-screen keyboard"), osk_layout_id, osk_layout_name, OSK_LAYOUTS);
    if (it) it->native = it->live = 1;
    int ns = skin_count() < MAX_SKIN_OPTS - 1 ? skin_count() : MAX_SKIN_OPTS - 1;
    gskin_v[0] = "auto";
    gskin_l[0] = N_("As the others");
    for (int i = 0; i < ns; i++) {
        skin_v[i] = gskin_v[i + 1] = skin_id(i);
        skin_l[i] = gskin_l[i + 1] = skin_name(i);
    }
    it = add_choice("ui.saver_dim", N_("Screen protection: dim after"), SD_V, SD_L, 6);
    if (it) it->native = 1;
    it = add_choice("ui.saver_dark", TVF_PANEL_OFF ? N_("Screen protection: panel off after") : N_("Screen protection: black after"),
                    SK_V, SK_L, 16);
    if (it) it->native = 1;
    add(T_HEADER, NULL, N_("Appearance"));
    it = add_choice(SIZE_KEY, N_("Size of the lists"), SZ_V, SZ_L, 4);
    if (it) it->live = 1, it->look = LOOK_LIST;
    it = add_choice(SPAN_KEY, N_("Time span of the guide"), SP_V, SP_L, 3);
    if (it) it->live = 1, it->look = LOOK_GRID;
    if (ns > 1) {
        add(T_HEADER, NULL, N_("Skin"));
        it = add_choice(SKIN_KEY, N_("All screens"), skin_v, skin_l, ns);
        if (it) it->native = it->live = 1;
        for (size_t i = 0; i < sizeof(SKIN_GROUPS) / sizeof(SKIN_GROUPS[0]); i++) {
            it = add_choice(SKIN_GROUPS[i].key, SKIN_GROUPS[i].label, gskin_v, gskin_l, ns + 1);
            if (it) it->native = it->live = 1;
        }
    }
    add(T_HEADER, NULL, N_("TVheadend"));
    if (act.find) add(T_FIND, FIND_KEY, N_("Search for servers"));
    it = add(T_TEXT, "tvh.host", N_("Server address"));
    if (it) it->need_value = 1;
    add(T_NUMBER, "tvh.http_port", N_("HTTP port"));
    add(T_NUMBER, "tvh.htsp_port", N_("HTSP port"));
    add(T_TEXT, "tvh.user", N_("User"));
    add(T_PASSWORD, "tvh.pass", N_("Password"));
    if (TVF_RADIO_PROFILE) add(T_TEXT, "tvh.radio_profile", N_("Profile for radio"));
    add_choice("radio.ta", N_("Traffic announcements of other stations"), TA_V, TA_L, 2);
    if (TVF_VOLUME) add_choice("radio.ta_volume", N_("Volume of traffic announcements"), TV_V, TV_L, 6);
    add_choice("radio.hbbtv", N_("Radio stations with an HbbTV app"), RH_V, RH_L, 2);
    if (act.reception) {
        add(T_HEADER, NULL, N_("Reception"));
        add(T_OPEN, NULL, N_("Tuners, networks and scan"));
        add(T_TEXT, "dish.addr", N_("Address of the dish positioner"));
    }
    add(T_HEADER, NULL, N_("HbbTV"));
    add_choice("hbbtv.egress", N_("Internet access"), EG_V, EG_L, 3);
    add(T_TEXT, EGRESS_PROXY, N_("Fixed proxy"));
    if (TVF_OWN_BROWSER) {
        add_choice("hbbtv.ua", N_("Device identification"), UA_V, UA_L, 3);
        if (TVF_TV_PLAYER) add_choice("web.media", N_("Videos"), VP_V, VP_L, 3);
    }
    if (TVF_KORE) {
        add(T_HEADER, NULL, N_("Kodi remote (Kore)"));
        it = add(T_TEXT, "kore.name", N_("Name"));
        if (it) it->need_value = 1;
        it = add(T_NUMBER, "kore.http_port", N_("HTTP port"));
        if (it) it->off_empty = 1;
        it = add(T_NUMBER, "kore.tcp_port", N_("TCP port"));
        if (it) it->off_empty = 1;
        it = add(T_TEXT, "kore.user", N_("User"));
        if (it) it->need_value = 1; /* empty = without login (entry removed) */
        it = add(T_PASSWORD, "kore.pass", N_("Password"));
        if (it) it->need_value = 1;
    }
    add(T_HEADER, NULL, N_("Save"));
    add(T_SAVE, NULL, N_("Save and restart"));
    add(T_CANCEL, NULL, N_("Cancel"));

    /* current values */
    for (int i = 0; i < nitems; i++) {
        item *t = &items[i];
        switch (t->type) {
        case T_CHOICE:
        case T_TEXT:
        case T_NUMBER:
        case T_PASSWORD:
            if (strcmp(t->key, EGRESS_PROXY)) pref_str(t->key, t->value, sizeof(t->value));
            break;
        default: break;
        }
    }
    /* egress: "rules", "direct" or the proxy address itself */
    for (int i = 0; i < nitems; i++) {
        if (items[i].type != T_CHOICE || strcmp(items[i].key, "hbbtv.egress")) continue;
        char *v = items[i].value;
        snprintf(egress_orig, sizeof(egress_orig), "%s", v);
        if (!v[0]) snprintf(items[i].value, sizeof(items[i].value), "rules");
        else if (strcmp(v, "rules") && strcmp(v, "direct")) {
            for (int k = 0; k < nitems; k++)
                if (items[k].key && !strcmp(items[k].key, EGRESS_PROXY))
                    snprintf(items[k].value, sizeof(items[k].value), "%s", egress_orig);
            snprintf(items[i].value, sizeof(items[i].value), "proxy");
        }
    }
    for (int i = 0; i < nitems; i++) {
        item *t = &items[i];
        if (t->type == T_CHOICE && !t->value[0]) snprintf(t->value, sizeof(t->value), "%s", t->vals[0]);
        memcpy(t->orig, t->value, sizeof(t->orig));
    }
}

static int is_action(const item *t) { return t->type == T_OPEN || t->type == T_SAVE || t->type == T_CANCEL; }

static int selectable(int i) { return i >= 0 && i < nitems && items[i].type != T_HEADER; }

static const char *choice_label(const item *t) {
    for (int k = 0; k < t->nopts; k++)
        if (!strcmp(t->value, t->vals[k])) return t->native && k ? t->labels[k] : _(t->labels[k]);
    return t->value;
}

/* the letters chosen on the page (they need not be saved yet) */
static int letters_chosen(void) {
    const char *v = "auto";
    char l[16] = "";
    for (int i = 0; i < nitems; i++)
        if (items[i].key && !strcmp(items[i].key, KEYBOARD_KEY)) v = items[i].value;
    if (act.keyboard) act.keyboard(l, sizeof(l));
    return osk_letters(v, l);
}

static void value_text(const item *t, char *out, size_t n) {
    out[0] = 0;
    switch (t->type) {
    case T_CHOICE:
        if (!strcmp(t->key, KEYBOARD_KEY) && !strcmp(t->value, "auto"))
            snprintf(out, n, "%s: %s", choice_label(t), osk_layout_name[letters_chosen() + 1]);
        else snprintf(out, n, "%s", choice_label(t));
        break;
    case T_PASSWORD:
        if (t->value[0]) {
            size_t o = 0;
            for (size_t i = 0; t->value[i] && o + 4 < n && i < 16; i++) o += (size_t) snprintf(out + o, n - o, "\xE2\x80\xA2");
        } else {
            snprintf(out, n, "\xE2\x80\x94");
        }
        break;
    case T_TEXT:
    case T_NUMBER:
        if (t->value[0] && !(t->type == T_NUMBER && t->off_empty && !strcmp(t->value, "0")))
            snprintf(out, n, "%s", t->value);
        else snprintf(out, n, "%s", t->off_empty ? _("off") : "\xE2\x80\x94");
        break;
    case T_FIND:
        if (searching) snprintf(out, n, "%s", _("Searching\xE2\x80\xA6"));
        else if (nservers < 0) snprintf(out, n, "%s", _("OK starts the search"));
        else if (!nservers) snprintf(out, n, "%s", _("No server found"));
        else if (nservers == 1) snprintf(out, n, "%s", servers[srv_sel].label);
        else snprintf(out, n, "%s  (%d/%d)", servers[srv_sel].label, srv_sel + 1, nservers);
        break;
    default: break;
    }
}

/* a server found: its address and ports into the fields (not saved yet) */
static void apply_server(int k) {
    const settings_server *s = &servers[k];
    for (int i = 0; i < nitems; i++) {
        item *t = &items[i];
        if (!t->key) continue;
        if (!strcmp(t->key, "tvh.host")) snprintf(t->value, sizeof(t->value), "%s", s->host);
        else if (!strcmp(t->key, "tvh.http_port") && s->http_port > 0)
            snprintf(t->value, sizeof(t->value), "%d", s->http_port);
        else if (!strcmp(t->key, "tvh.htsp_port") && s->htsp_port > 0)
            snprintf(t->value, sizeof(t->value), "%d", s->htsp_port);
    }
}

/* fixed proxy row only matters with egress "proxy" */
static int egress_is_proxy(void) {
    for (int i = 0; i < nitems; i++)
        if (items[i].type == T_CHOICE && !strcmp(items[i].key, "hbbtv.egress")) return !strcmp(items[i].value, "proxy");
    return 0;
}

/* ---------------- list ---------------- */

/* the section an item is in */
static int section_of(int i) {
    int s = 0;
    while (s + 1 < nsecs && sec_head[s + 1] < i) s++;
    return s;
}

/* the fields of a row that change; the first item is shown with the header above it */
static void render(void) {
    int first = 1;
    for (int i = 0; i < nitems; i++) {
        item *t = &items[i];
        if (t->type == T_HEADER) continue;
        if (i < sel) first = 0;
        skin_item_int(vs, "rows", i, "sel", i == sel && !in_secs);
        if (is_action(t)) continue;
        char v[300];
        value_text(t, v, sizeof(v));
        skin_item_str(vs, "rows", i, "value", v);
        skin_item_int(vs, "rows", i, "changed", strcmp(t->value, t->orig) != 0); /* not saved yet */
        skin_item_int(vs, "rows", i, "dim", t->key && !strcmp(t->key, EGRESS_PROXY) && !egress_is_proxy());
    }
    for (int i = 0; i < nsecs; i++) {
        skin_item_int(vs, "sections", i, "cur", i == section_of(sel));
        skin_item_int(vs, "sections", i, "sel", in_secs && i == sec);
    }
    if (selectable(sel) && editing < 0 && !in_secs) skin_item_show(vs, "rows", first ? 0 : sel);
    skin_str(vs, "foot",
             editing >= 0
                 ? TVF_FULL_REMOTE ? _("Arrows choose a key  \xC2\xB7  OK type  \xC2\xB7  Digits direct  \xC2\xB7  Back cancel")
                                   : _("Arrows choose a key  \xC2\xB7  OK type  \xC2\xB7  Back cancel")
             : in_secs    ? _("Up/down section  \xC2\xB7  OK or right into it  \xC2\xB7  Back close")
             : selectable(sel) && items[sel].look
                 ? _("Up/down select  \xC2\xB7  Left/right change  \xC2\xB7  OK choose in the guide  \xC2\xB7  Back sections")
                 : _("Up/down select  \xC2\xB7  OK or left/right change  \xC2\xB7  Back sections"));
}

static void build_rows(void) {
    skin_list_begin(vs, "rows");
    for (int i = 0; i < nitems; i++) {
        item *t = &items[i];
        int action = is_action(t);
        int k = skin_list_add(vs, "rows", t->type == T_HEADER ? "header" : action ? "action" : "item");
        skin_item_str(vs, "rows", k, "label", _(t->label));
        skin_item_int(vs, "rows", k, "choice", t->type == T_CHOICE);
    }
    skin_list_end(vs, "rows");
    nsecs = 0;
    skin_list_begin(vs, "sections");
    for (int i = 0; i < nitems && nsecs < MAX_SECTIONS; i++) {
        if (items[i].type != T_HEADER) continue;
        skin_item_str(vs, "sections", skin_list_add(vs, "sections", "section"), "label", _(items[i].label));
        sec_head[nsecs++] = i;
    }
    skin_list_end(vs, "sections");
}

/* a section into view, its header at the top; its first row is selected */
static void section_show(int k) {
    sec = k;
    sel = sec_head[k] + 1;
    lv_obj_t *h = skin_item_obj(vs, "rows", sec_head[k], NULL);
    if (!h) return;
    lv_obj_update_layout(skin_root(vs));
    lv_obj_t *list = lv_obj_get_parent(h);
    lv_area_t ha, la;
    lv_obj_get_coords(h, &ha);
    lv_obj_get_coords(list, &la);
    lv_obj_scroll_to_y(list, lv_obj_get_scroll_y(list) + (ha.y1 - la.y1), LV_ANIM_OFF);
}

/* the keys into the list of the sections (not with a skin that has none): 0 = there is none */
static int to_sections(void) {
    if (!skin_item_obj(vs, "sections", 0, NULL)) return 0;
    in_secs = 1;
    sec = section_of(sel);
    render();
    return 1;
}

static void section_key(int key) {
    switch (key) {
    case KEY_UP:
    case KEY_DOWN: {
        int k = sec + (key == KEY_DOWN ? 1 : -1);
        if (k < 0 || k >= nsecs) return;
        section_show(k);
        break;
    }
    case KEY_OK:
    case KEY_RIGHT:
        if (sec != section_of(sel)) section_show(sec); /* (the pointer was on another one) */
        in_secs = 0;
        break;
    case KEY_BACK:
    case KEY_EXIT: settings_close(); return;
    default: return;
    }
    render();
}

/* ---------------- keyboard ---------------- */

static int pad(void) { return editing >= 0 && items[editing].type == T_NUMBER; }

static void show_text(void) {
    const item *t = &items[editing];
    if (t->type == T_PASSWORD) {
        /* hidden, only the last character to check the input */
        char m[300];
        size_t o = 0, l = strlen(kb.text);
        for (size_t i = 0; i + 1 < l && o + 4 < sizeof(m); i++) o += (size_t) snprintf(m + o, sizeof(m) - o, "\xE2\x80\xA2");
        snprintf(m + o, sizeof(m) - o, "%s|", l ? kb.text + l - 1 : "");
        skin_str(vs, "edit.text", m);
    } else {
        skin_fmt(vs, "edit.text", "%s|", kb.text);
    }
}

/* move the row above the keyboard */
static void edit_place(void) {
    lv_obj_t *row = skin_item_obj(vs, "rows", editing, NULL), *osk = skin_obj(vs, pad() ? "pad" : "osk");
    if (!row || !osk) return;
    lv_obj_update_layout(skin_root(vs));
    lv_area_t ra, oa;
    lv_obj_get_coords(row, &ra);
    lv_obj_get_coords(osk, &oa);
    lv_obj_t *list = lv_obj_get_parent(row);
    /* (a keyboard beside the list hides nothing) */
    if (ra.y2 > oa.y1 - 12 && ra.x2 > oa.x1 && ra.x1 < oa.x2)
        lv_obj_scroll_to_y(list, lv_obj_get_scroll_y(list) + (ra.y2 - (oa.y1 - 12)), LV_ANIM_OFF);
}

static void edit_start(int i) {
    editing = i;
    osk_start(&kb, vs, pad() ? OSK_NUMBER : OSK_TEXT, letters_chosen(),
              pad() && !strcmp(items[i].value, "0") ? "" : items[i].value, _("Apply"));
    skin_str(vs, "edit.title", _(items[i].label));
    show_text();
    skin_int(vs, "edit.num", pad());
    skin_int(vs, "edit", 1);
    edit_place();
    render();
}

static void edit_end(int keep) {
    if (editing < 0) return;
    if (keep) {
        item *t = &items[editing];
        /* port empty = off (0) */
        snprintf(t->value, sizeof(t->value), "%s", t->type == T_NUMBER && t->off_empty && !kb.text[0] ? "0" : kb.text);
        /* a fixed proxy entered: that is the choice */
        if (!strcmp(t->key, EGRESS_PROXY) && kb.text[0])
            for (int i = 0; i < nitems; i++)
                if (items[i].type == T_CHOICE && !strcmp(items[i].key, "hbbtv.egress"))
                    snprintf(items[i].value, sizeof(items[i].value), "proxy");
    }
    lv_obj_t *row = skin_item_obj(vs, "rows", editing, NULL);
    editing = -1;
    skin_int(vs, "edit", 0);
    if (row) lv_obj_readjust_scroll(lv_obj_get_parent(row), LV_ANIM_OFF);
    render();
}

/* what a key of the keyboard did */
static void edited(int what) {
    if (what == OSK_OPEN) show_text();
    else edit_end(what == OSK_DONE);
}

/* ---------------- actions ---------------- */

static void cycle(item *t, int dir) {
    int k = 0;
    for (int i = 0; i < t->nopts; i++)
        if (!strcmp(t->value, t->vals[i])) k = i;
    k = (k + dir + t->nopts) % t->nopts;
    snprintf(t->value, sizeof(t->value), "%s", t->vals[k]);
}

static void size_apply(const char *value) {
    int k = 1;
    for (int i = 0; i < 4; i++)
        if (!strcmp(value, SZ_V[i])) k = i;
    skin_size(SZ_PERCENT[k]);
}

static void span_apply(const char *value) {
    int h = atoi(value);
    epg_span(h >= 2 && h <= 4 ? h : 3);
}

/* what is stored of the looks takes effect: size, span of the guide, skins (else SKIN_DEFAULT and no choice of a group) */
void settings_looks_apply(void) {
    const cJSON *l = prefs_get(SIZE_KEY);
    size_apply(cJSON_IsString(l) ? l->valuestring : "");
    l = prefs_get(SPAN_KEY);
    span_apply(cJSON_IsString(l) ? l->valuestring : "");
    const cJSON *v = prefs_get(SKIN_KEY);
    skin_select(NULL, cJSON_IsString(v) ? v->valuestring : NULL);
    for (int g = 0; skin_group(g); g++) {
        char key[64];
        snprintf(key, sizeof(key), SKIN_KEY ".%s", skin_group(g));
        v = prefs_get(key);
        skin_select(skin_group(g), cJSON_IsString(v) && strcmp(v->valuestring, "auto") ? v->valuestring : "");
    }
}

/* the looks as they are chosen on the page: to be seen before they are saved */
static void looks_preview(const item *t) {
    if (!strcmp(t->key, SIZE_KEY)) size_apply(t->value);
    if (!strcmp(t->key, SPAN_KEY)) span_apply(t->value);
    if (strncmp(t->key, SKIN_KEY, sizeof(SKIN_KEY) - 1)) return;
    for (int i = 0; i < nitems; i++)
        if (items[i].key && !strcmp(items[i].key, SKIN_KEY)) skin_select(NULL, items[i].value);
    for (int i = 0; i < nitems; i++)
        if (items[i].key && !strncmp(items[i].key, SKIN_KEY ".", sizeof(SKIN_KEY)))
            skin_select(items[i].key + sizeof(SKIN_KEY), strcmp(items[i].value, "auto") ? items[i].value : "");
}

/* stores the values that were changed; returns how many of them do not take effect while TVF runs */
static int store(void) {
    int n = 0, other = 0;
    const char *fixed = "";
    for (int i = 0; i < nitems; i++)
        if (items[i].key && !strcmp(items[i].key, EGRESS_PROXY)) fixed = items[i].value;
    for (int i = 0; i < nitems; i++) {
        item *t = &items[i];
        if (!t->key || !strcmp(t->key, EGRESS_PROXY) || t->type == T_FIND) continue;
        if (t->type == T_CHOICE && !strcmp(t->key, "hbbtv.egress")) {
            /* the fixed proxy is part of this choice; without an address it stays as it was */
            const char *v = strcmp(t->value, "proxy") ? t->value : fixed;
            if (v[0] && strcmp(v, egress_orig[0] ? egress_orig : "rules")) {
                prefs_set("hbbtv.egress", cJSON_CreateString(v));
                n++;
                other++;
            }
            continue;
        }
        if (!strcmp(t->value, t->orig)) continue;
        n++;
        if (!t->live) other++;
        switch (t->type) {
        case T_NUMBER: {
            int v = atoi(t->value);
            if (t->off_empty && v == 0) prefs_set(t->key, cJSON_CreateNumber(0)); /* off */
            else prefs_set(t->key, v > 0 && v < 65536 ? cJSON_CreateNumber(v) : NULL); /* invalid: default */
            break;
        }
        default:
            prefs_set(t->key, t->need_value && !t->value[0] ? NULL : cJSON_CreateString(t->value));
            break;
        }
    }
    mt_log("[settings] saved, %d changed", n);
    return other;
}

static void save(void) {
    int other = store();
    settings_close(); /* (a skin or a size takes effect as TVF runs) */
    if (other && act.restart) act.restart();
}

/* ---- the choices for a remote ---- */

static int restart_due;

/* the fixed proxy is only a choice where its address is already there: it has to be typed */
static int offered(const item *t, int k) {
    if (strcmp(t->key, "hbbtv.egress") || strcmp(t->vals[k], "proxy")) return 1;
    return !strcmp(t->orig, "proxy");
}

cJSON *settings_get(const char *lang) {
    const char *used, *section = NULL;
    cJSON *r = cJSON_CreateObject(), *list = NULL;
    if (!vis) build_items(); /* else the page is being used: what it showed when it opened */
    i18n_tr_in(lang, "", &used);
    cJSON_AddStringToObject(r, "language", used);
    cJSON_AddBoolToObject(r, "restart", restart_due);
    cJSON *secs = cJSON_AddArrayToObject(r, "sections");
    for (int i = 0; i < nitems; i++) {
        const item *t = &items[i];
        if (t->type == T_HEADER) section = t->label, list = NULL;
        if (t->type != T_CHOICE) continue;
        if (!list) {
            cJSON *s = cJSON_CreateObject();
            cJSON_AddItemToArray(secs, s);
            cJSON_AddStringToObject(s, "name", i18n_tr_in(lang, section, NULL));
            list = cJSON_AddArrayToObject(s, "settings");
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToArray(list, o);
        cJSON_AddStringToObject(o, "key", t->key);
        cJSON_AddStringToObject(o, "name", i18n_tr_in(lang, t->label, NULL));
        cJSON_AddStringToObject(o, "value", t->orig);
        cJSON_AddBoolToObject(o, "live", t->live);
        cJSON *opts = cJSON_AddArrayToObject(o, "options");
        for (int k = 0; k < t->nopts; k++) {
            if (!offered(t, k)) continue;
            cJSON *p = cJSON_CreateObject();
            cJSON_AddItemToArray(opts, p);
            cJSON_AddStringToObject(p, "value", t->vals[k]);
            cJSON_AddStringToObject(p, "name", t->native && k ? t->labels[k] : i18n_tr_in(lang, t->labels[k], NULL));
        }
    }
    return r;
}

int settings_set(const cJSON *values, char *err, size_t n) {
    int live = 0;
    if (vis) {
        snprintf(err, n, "The settings are open on the TV");
        return -1;
    }
    build_items();
    const cJSON *v;
    cJSON_ArrayForEach(v, values) {
        item *t = NULL;
        int k = -1;
        for (int i = 0; i < nitems; i++)
            if (items[i].type == T_CHOICE && v->string && !strcmp(items[i].key, v->string)) t = &items[i];
        for (int i = 0; t && cJSON_IsString(v) && i < t->nopts; i++)
            if (!strcmp(t->vals[i], v->valuestring) && offered(t, i)) k = i;
        if (k < 0) {
            snprintf(err, n, t ? "%.60s has no such value" : "There is no setting %.60s", v->string ? v->string : "");
            return -1;
        }
        snprintf(t->value, sizeof(t->value), "%s", t->vals[k]);
    }
    for (int i = 0; i < nitems; i++)
        if (items[i].type == T_CHOICE && strcmp(items[i].value, items[i].orig)) {
            mt_log("[settings] %s: %s (remote)", items[i].key, items[i].value);
            live |= items[i].live;
        }
    if (store()) restart_due = 1;
    if (live) settings_looks_apply();
    return 0;
}

int settings_restart_due(void) { return restart_due; }

/* ---- a choice with the guide in view ---- */

static void look_hint(void) {
    const item *t = &items[sel];
    char v[64] = "", h[300];
    for (int i = 0; i < t->nopts; i++)
        if (!strcmp(t->value, t->vals[i])) snprintf(v, sizeof(v), "%s", _(t->labels[i]));
    snprintf(h, sizeof(h), "%s: %s     %s", _(t->label), v, _("Left less  \xC2\xB7  Right more  \xC2\xB7  OK done"));
    osd_message(h, 0, 0);
}

static void look_start(void) {
    looking = 1;
    skin_show(vs, 0);
    act.guide(1, items[sel].look == LOOK_GRID);
    look_hint();
}

static void look_end(void) {
    if (!looking) return;
    looking = 0;
    osd_message(NULL, 0, 0);
    act.guide(0, 0);
}

/* (without going round: from the largest to the smallest is not a step) */
static void look_step(int dir) {
    item *t = &items[sel];
    int k = 0;
    for (int i = 0; i < t->nopts; i++)
        if (!strcmp(t->value, t->vals[i])) k = i;
    if (k + dir < 0 || k + dir >= t->nopts) return;
    cycle(t, dir);
    looks_preview(t);
    look_hint();
}

static void look_key(int key) {
    switch (key) {
    case KEY_LEFT: look_step(-1); break;
    case KEY_RIGHT: look_step(1); break;
    case KEY_UP:
    case KEY_DOWN: epg_key(key); break;
    case KEY_OK:
    case KEY_BACK:
    case KEY_EXIT:
        look_end();
        skin_show(vs, 1);
        skin_front(vs);
        render();
        break;
    default: break;
    }
}

static void activate(int dir) {
    item *t = &items[sel];
    switch (t->type) {
    case T_CHOICE:
        if (!dir && t->look && act.guide) {
            look_start();
            return;
        }
        cycle(t, dir ? dir : 1);
        if (t->live) looks_preview(t);
        break;
    case T_TEXT:
    case T_NUMBER:
    case T_PASSWORD:
        if (!dir) edit_start(sel);
        return;
    case T_FIND:
        if (!dir && act.find && !searching) {
            searching = 1;
            act.find();
        } else if (dir && nservers > 0) {
            srv_sel = (srv_sel + dir + nservers) % nservers;
            apply_server(srv_sel);
        }
        break;
    case T_OPEN:
        if (dir < 0) return;
        skin_show(vs, 0); /* a page of its own; this one waits behind it (settings_return) */
        act.reception();
        return;
    case T_SAVE:
        if (!dir) save();
        return;
    case T_CANCEL:
        if (!dir) settings_close();
        return;
    default: return;
    }
    render();
}

static void move(int d) {
    int i = sel;
    do {
        i += d;
    } while (i >= 0 && i < nitems && !selectable(i));
    if (selectable(i)) sel = i;
    render();
}

/* ---------------- public ---------------- */

/* built anew (another skin): the selection into view again */
static void built(skin_view *v, void *user) {
    (void) user;
    if (!vs || !vis) return;
    if (editing >= 0) edit_place();
    else if (in_secs) section_show(sec);
    else if (selectable(sel)) skin_item_show(v, "rows", sel > 1 ? sel : 0);
}

void settings_init(const settings_actions *a) {
    act = *a;
    vs = skin_view_new("settings", lv_screen_active(), built, NULL);
}

void settings_open(void) { settings_open_at(NULL, NULL); }

void settings_open_at(const char *key, const char *text) {
    build_items();
    build_rows();
    /* a result that came while the page was closed goes into the fields;
     * an older one is forgotten (the fields show the stored values again) */
    if (apply_pending && nservers > 0) apply_server(srv_sel);
    else if (!apply_pending) nservers = -1;
    apply_pending = 0;
    editing = -1;
    in_secs = 0;
    sel = 1; /* below the first header */
    for (int i = 0; key && i < nitems; i++)
        if (items[i].key && !strcmp(items[i].key, key) && selectable(i)) sel = i;
    skin_int(vs, "edit", 0);
    skin_str(vs, "note", text ? text : ""); /* why the page opened by itself (no server, login refused) */
    vis = 1;
    skin_show(vs, 1);
    skin_front(vs);
    int at = sel;
    section_show(section_of(sel));
    sel = at;
    if (key || !to_sections()) render();
    mt_log("[settings] open%s%s", key ? " at " : "", key ? key : "");
}

void settings_servers(const settings_server *s, int n) {
    if (n > MAX_SERVERS) n = MAX_SERVERS;
    if (n < 0) n = 0;
    memcpy(servers, s, (size_t) n * sizeof(*s));
    nservers = n;
    srv_sel = 0;
    searching = 0;
    if (!settings_visible()) {
        apply_pending = 1;
        return;
    }
    if (n > 0) apply_server(0);
    render();
}

void settings_close(void) {
    if (!settings_visible()) return;
    look_end();
    editing = -1;
    vis = 0;
    skin_int(vs, "edit", 0);
    skin_show(vs, 0);
    settings_looks_apply(); /* what was only looked at goes again */
    mt_log("[settings] closed");
}

int settings_visible(void) { return vis; }

void settings_return(void) {
    if (!vis || looking) return;
    skin_show(vs, 1);
    skin_front(vs);
    render();
}

int settings_looking(void) { return looking; }

int settings_type(const char *s) {
    if (!settings_visible() || looking || editing < 0) return 0;
    if (s) edited(osk_typed(&kb, s));
    return 1;
}

int settings_key(int key) {
    if (!settings_visible()) return 0;
    if (looking) {
        look_key(key);
        return 1;
    }
    if (editing >= 0) {
        edited(osk_key(&kb, key));
        return 1;
    }
    if (in_secs) {
        section_key(key);
        return 1;
    }
    switch (key) {
    case KEY_UP: move(-1); break;
    case KEY_DOWN: move(1); break;
    case KEY_LEFT:
        /* to the sections where there is nothing to change */
        if (items[sel].type == T_CHOICE || (items[sel].type == T_FIND && nservers > 0)) activate(-1);
        else to_sections();
        break;
    case KEY_RIGHT: activate(1); break;
    case KEY_OK: activate(0); break;
    case KEY_BACK:
        if (!to_sections()) settings_close();
        break;
    case KEY_EXIT: settings_close(); break;
    default: break;
    }
    return 1;
}

int settings_pointer(int ev, int x, int y) {
    if (!settings_visible()) return 0;
    if (looking) {
        if (ev == PTR_UP) look_key(KEY_OK);
        return 1;
    }
    if (editing >= 0) {
        edited(osk_pointer(&kb, ev, x, y));
        return 1;
    }
    int s = skin_item_at(vs, "sections", x, y);
    if (s >= 0 && s < nsecs) {
        if (ev == PTR_UP) {
            section_show(s);
            in_secs = 0;
            render();
        } else if (!in_secs || sec != s) {
            in_secs = 1;
            sec = s;
            render();
        }
        return 1;
    }
    int i = skin_item_at(vs, "rows", x, y);
    if (!selectable(i)) return 1;
    if (sel != i || in_secs) {
        sel = i;
        in_secs = 0;
        render();
    }
    if (ev == PTR_UP) activate(0);
    return 1;
}

void settings_wheel(int dir) {
    if (!settings_visible() || editing >= 0) return;
    if (looking) look_step(dir > 0 ? 1 : -1);
    else if (in_secs) section_key(dir > 0 ? KEY_UP : KEY_DOWN);
    else move(dir > 0 ? -1 : 1);
}
