/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Search in the guide. Two states: typing (the keyboard, beside it the last searches) and the list of what was found.
 * Back goes from the list to the keyboard and from there out; a search for the other showings of a programme has no
 * keyboard to go back to. The last searches and where to look are kept in the prefs ("search.recent", "search.all").
 *
 * The skin draws the page (layout "search", param "rows": rows of a page). Values: typing; text (what is typed, with a
 * mark at its end, or what was looked for), all (in all the texts) and in (where it looks, as a text), count, msg
 * (what stands there instead of the rows), loading, recents (how many of the last searches there are), k.red, k.green,
 * k.yellow, k.blue (what these keys do, "" = nothing), foot; list "keyrows" (osk.h); list "recent" of the kind "word":
 * label, sel; list "rows" of the kind "row": sel, day, time, now (it runs), num, name, logo, and the description in
 * the fields rec, title, sep1, sub, plot; recorded, series.
 */
#include "search.h"

#include "choice.h"
#include "i18n.h"
#include "keys.h"
#include "log.h"
#include "osk.h"
#include "platform.h"
#include "prefs.h"
#include "recdlg.h"
#include "skin.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define MAX_ROWS 32
#define MAX_RECENT 8
#define MIN_CHARS 2 /* of a text to look for */
#define PLOT_MAX 400

static search_actions act;
static skin_view *vw;
static int vis, typing, titled; /* titled: opened for the other showings of a programme */
static osk kb;
static int all;                 /* in all the texts */
static char text[256];          /* what was looked for */
static const char *note = "";   /* why nothing was looked for */
static int in_recent, recent_sel; /* the keys are in the list of the last searches */

static cJSON *data;             /* the reply, NULL = still to come */
static int n_ev, sel, scroll, page = 8;

/* ---------------- helpers ---------------- */

static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : 0;
}

static const cJSON *event(int i) { return cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(data, "events"), i); }

static const cJSON *recent(void) { return prefs_get("search.recent"); }

static int n_recent(void) {
    int n = cJSON_GetArraySize(recent());
    return n < MAX_RECENT ? n : MAX_RECENT;
}

static const char *recent_at(int i) {
    const cJSON *x = cJSON_GetArrayItem(recent(), i);
    return cJSON_IsString(x) ? x->valuestring : "";
}

/* a text becomes the first of the last searches (first NULL: only drop) */
static void recent_put(const char *first, const char *drop) {
    cJSON *l = cJSON_CreateArray();
    if (first) cJSON_AddItemToArray(l, cJSON_CreateString(first));
    for (int i = 0; i < n_recent() && cJSON_GetArraySize(l) < MAX_RECENT; i++)
        if (strcmp(recent_at(i), drop)) cJSON_AddItemToArray(l, cJSON_CreateString(recent_at(i)));
    prefs_set("search.recent", l);
}

static int days_from_now(const struct tm *t) {
    time_t now = time(NULL);
    struct tm a = *t, b;
    localtime_r(&now, &b);
    a.tm_hour = b.tm_hour = 12; /* (away from the change to summer time) */
    a.tm_min = a.tm_sec = b.tm_min = b.tm_sec = 0;
    a.tm_isdst = b.tm_isdst = -1;
    double d = difftime(mktime(&a), mktime(&b));
    return (int) ((d < 0 ? d - 43200 : d + 43200) / 86400);
}

static void when(const cJSON *b, char *day, size_t dn, char *hours, size_t hn, int *running) {
    long s = (long) jnum(b, "start"), e = (long) jnum(b, "stop"), now = (long) time(NULL);
    time_t t = (time_t) s;
    struct tm tm;
    char x[8], y[8];
    localtime_r(&t, &tm);
    int d = days_from_now(&tm);
    *running = now >= s && now < e;
    if (d == 0) snprintf(day, dn, "%s", _("Today"));
    else if (d == 1) snprintf(day, dn, "%s", _("Tomorrow"));
    else snprintf(day, dn, _("%s %02d/%02d"), ui_weekday(tm.tm_wday), tm.tm_mday, tm.tm_mon + 1);
    ui_fmt_hm(s, x, sizeof(x));
    ui_fmt_hm(e, y, sizeof(y));
    snprintf(hours, hn, "%s - %s", x, y);
}

/* ---------------- drawing ---------------- */

static void fill_row(int i) {
    const cJSON *b = event(scroll + i);
    if (!b) return;
    static char title[256], sub[256], plot[PLOT_MAX + 8];
    char day[32], hours[32];
    int running;
    when(b, day, sizeof(day), hours, sizeof(hours), &running);
    ui_oneline(title, sizeof(title), jstr(b, "title"), sizeof(title) - 1);
    ui_oneline(sub, sizeof(sub), jstr(b, "subtitle"), sizeof(sub) - 1);
    ui_oneline(plot, sizeof(plot), jstr(b, "plot"), PLOT_MAX);
    if (!strcmp(sub, title)) sub[0] = 0;
    if (!strcmp(plot, title) || (*sub && !strcmp(plot, sub))) plot[0] = 0;
    const char *rec = jstr(b, "rec");
    int series = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(b, "series"));
    skin_item_int(vw, "rows", i, "sel", scroll + i == sel);
    skin_item_str(vw, "rows", i, "day", running ? _("now") : day);
    skin_item_str(vw, "rows", i, "time", hours);
    skin_item_int(vw, "rows", i, "now", running);
    skin_item_int(vw, "rows", i, "num", (int) jnum(b, "channel"));
    skin_item_str(vw, "rows", i, "name", jstr(b, "name"));
    skin_item_str(vw, "rows", i, "logo", jstr(b, "icon"));
    skin_item_str(vw, "rows", i, "rec",
                  *rec ? (series ? LV_SYMBOL_BULLET LV_SYMBOL_BULLET " " : LV_SYMBOL_BULLET " ") : "");
    skin_item_int(vw, "rows", i, "recorded", *rec != 0);
    skin_item_int(vw, "rows", i, "series", *rec && series);
    skin_item_str(vw, "rows", i, "title", title);
    skin_item_str(vw, "rows", i, "sep1", *sub ? " \xE2\x80\x94 " : "");
    skin_item_str(vw, "rows", i, "sub", sub);
    skin_item_str(vw, "rows", i, "plot", plot);
}

static void render_recent(void) {
    int n = n_recent();
    if (typing && kb.away != in_recent) {
        kb.away = in_recent;
        osk_show(&kb);
    }
    skin_int(vw, "recents", n);
    skin_list_begin(vw, "recent");
    for (int i = 0; i < n; i++) {
        skin_list_add(vw, "recent", "word");
        skin_item_str(vw, "recent", i, "label", recent_at(i));
        skin_item_int(vw, "recent", i, "sel", in_recent && i == recent_sel);
    }
    skin_list_end(vw, "recent");
}

static void render_rows(void) {
    int n = typing || !data ? 0 : n_ev - scroll < page ? n_ev - scroll : page;
    skin_list_begin(vw, "rows");
    for (int i = 0; i < n; i++) {
        skin_list_add(vw, "rows", "row");
        fill_row(i);
    }
    skin_list_end(vw, "rows");
}

static void render(void) {
    /* (the last one may have gone from the list) */
    if (!n_recent()) in_recent = 0;
    if (recent_sel >= n_recent()) recent_sel = in_recent ? n_recent() - 1 : 0;
    const char *err = jstr(data, "error");
    int total = (int) jnum(data, "total");
    char msg[200] = "";
    if (typing) snprintf(msg, sizeof(msg), "%s", note);
    else if (!data) snprintf(msg, sizeof(msg), "%s", _("Searching\xE2\x80\xA6"));
    else if (*err) snprintf(msg, sizeof(msg), _("Failed: %s"), err);
    else if (!n_ev) snprintf(msg, sizeof(msg), "%s", _("Nothing found"));
    skin_int(vw, "typing", typing);
    skin_int(vw, "loading", !typing && !data);
    skin_str(vw, "msg", msg);
    skin_fmt(vw, "text", typing ? "%s|" : "%s", typing ? kb.text : text);
    skin_int(vw, "all", all);
    skin_str(vw, "in", all ? _("in titles and descriptions") : _("in titles"));
    if (typing || !n_ev) skin_str(vw, "count", "");
    else if (total > n_ev) skin_fmt(vw, "count", _("%d of %d"), n_ev, total);
    else skin_int(vw, "count", n_ev);
    skin_str(vw, "k.green", all ? _("Only titles") : _("Also descriptions"));
    skin_str(vw, "k.red", !typing ? "" : in_recent ? _("Remove from the list") : _("Delete"));
    skin_str(vw, "k.yellow", typing && !in_recent ? _("Space") : "");
    skin_str(vw, "k.blue", typing && !in_recent ? _("Search") : "");
    skin_str(vw, "foot",
             !typing     ? _("Up/down select  \xC2\xB7  Left/right page  \xC2\xB7  OK options  \xC2\xB7  Back")
             : in_recent ? _("Up/down select  \xC2\xB7  OK search  \xC2\xB7  Left keyboard  \xC2\xB7  Back close")
             : TVF_FULL_REMOTE ? _("Arrows choose a key  \xC2\xB7  OK type  \xC2\xB7  Digits direct  \xC2\xB7  Back close")
                               : _("Arrows choose a key  \xC2\xB7  OK type  \xC2\xB7  Back close"));
    render_recent();
    render_rows();
}

static void clamp_scroll(void) {
    if (sel >= n_ev) sel = n_ev ? n_ev - 1 : 0;
    if (scroll > sel) scroll = sel;
    if (scroll < sel - page + 1) scroll = sel - page + 1;
    if (scroll > n_ev - page) scroll = n_ev - page;
    if (scroll < 0) scroll = 0;
}

/* built, or built anew with another skin: as many rows as it shows */
static void built(skin_view *v, void *user) {
    (void) user;
    page = skin_param(v, "rows", 8);
    if (page < 1 || page > MAX_ROWS) page = 8;
    if (!vw) return;
    clamp_scroll();
    if (vis) render();
}

void search_init(const search_actions *a) {
    act = *a;
    vw = skin_view_new("search", lv_screen_active(), built, NULL);
}

/* ---------------- searching ---------------- */

static void forget(void) {
    cJSON_Delete(data);
    data = NULL;
    n_ev = sel = scroll = 0;
}

static void type(const char *with) {
    char l[16] = "";
    const cJSON *layout = prefs_get("ui.keyboard");
    if (act.keyboard) act.keyboard(l, sizeof(l));
    typing = 1;
    note = "";
    in_recent = recent_sel = 0;
    osk_start(&kb, vw, OSK_WORDS, osk_letters(cJSON_IsString(layout) ? layout->valuestring : NULL, l), with, _("Search"));
}

static void run(void) {
    typing = 0;
    note = "";
    forget();
    if (act.search) act.search(text, all);
    render();
}

/* look for what is typed or was chosen */
static void look_for(const char *what) {
    char t[256];
    int chars = 0;
    ui_oneline(t, sizeof(t), what, sizeof(t) - 1);
    for (const char *p = t; *p; p++) chars += ((unsigned char) *p & 0xC0) != 0x80;
    if (chars < MIN_CHARS) {
        note = _("At least two characters");
        render();
        return;
    }
    snprintf(text, sizeof(text), "%s", t);
    recent_put(text, text);
    run();
}

static void toggle_all(void) {
    all = !all;
    prefs_set("search.all", cJSON_CreateBool(all));
    if (typing) render();
    else run();
}

void search_on_found(cJSON *msg) {
    if (!vis || typing || strcmp(jstr(msg, "text"), text) != 0) {
        cJSON_Delete(msg);
        return;
    }
    /* (after a timer action it comes again: the same programme stays selected) */
    double keep = data && sel < n_ev ? jnum(event(sel), "id") : 0;
    cJSON_Delete(data);
    data = msg;
    n_ev = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(data, "events"));
    for (int i = 0; keep && i < n_ev; i++)
        if (jnum(event(i), "id") == keep) sel = i;
    clamp_scroll();
    render();
}

/* ---------------- a programme found ---------------- */

static const char *opt_action[RECDLG_OPTIONS + 1];
static int n_opt;
static cJSON *opt_for; /* (the list under the menu may come again without it) */

static void on_option(void *user, int i) {
    (void) user;
    if (!opt_for || i < 0 || i >= n_opt) return;
    int channel = (int) jnum(opt_for, "channel");
    if (!strcmp(opt_action[i], "tune")) {
        if (act.tune) act.tune(channel);
    } else if (!strcmp(opt_action[i], "search")) {
        all = 0;
        ui_oneline(text, sizeof(text), jstr(opt_for, "title"), sizeof(text) - 1);
        run();
    } else if (act.action) {
        act.action(opt_action[i], opt_for, channel, NULL);
    }
}

static void options(void) {
    const cJSON *b = data && sel < n_ev ? event(sel) : NULL;
    if (!b) return;
    const char *labels[RECDLG_OPTIONS + 1];
    char tune[160], title[256], day[32], hours[32], plot[PLOT_MAX + 8], about[PLOT_MAX + 256];
    int running;
    when(b, day, sizeof(day), hours, sizeof(hours), &running);
    n_opt = 0;
    if (running) {
        snprintf(tune, sizeof(tune), _("Switch to %s"), jstr(b, "name"));
        labels[n_opt] = tune;
        opt_action[n_opt++] = "tune";
    }
    n_opt += recdlg_options(b, labels + n_opt, opt_action + n_opt);
    /* (this list is that of the title already) */
    if (titled && n_opt && !strcmp(opt_action[n_opt - 1], "search")) n_opt--;
    cJSON_Delete(opt_for);
    opt_for = cJSON_Duplicate(b, 1);
    ui_oneline(title, sizeof(title), jstr(b, "title"), sizeof(title) - 1);
    ui_oneline(plot, sizeof(plot), jstr(b, "plot"), PLOT_MAX);
    snprintf(about, sizeof(about), "%s  %s  \xC2\xB7  %s%s%s", day, hours, jstr(b, "name"), *plot ? "\n" : "", plot);
    choice_open_text(title, about, labels, n_opt, 0, on_option, NULL);
}

/* ---------------- interface ---------------- */

void search_open(const char *title) {
    const cJSON *a = prefs_get("search.all");
    all = cJSON_IsTrue(a);
    titled = title && *title;
    vis = 1;
    forget();
    if (titled) {
        all = 0;
        ui_oneline(text, sizeof(text), title, sizeof(text) - 1);
        run();
    } else {
        type("");
        render();
    }
    skin_show(vw, 1);
    skin_front(vw);
    mt_log("[search] open%s", titled ? " for a title" : "");
}

void search_close(void) {
    if (!vis) return;
    vis = 0;
    forget();
    if (act.search) act.search(NULL, 0);
    skin_show(vw, 0);
}

int search_visible(void) { return vis; }

static void select_row(int i) {
    int old = sel, top = scroll;
    if (!n_ev) return;
    sel = i < 0 ? 0 : i >= n_ev ? n_ev - 1 : i;
    clamp_scroll();
    if (scroll != top) {
        render_rows();
    } else {
        fill_row(old - scroll);
        fill_row(sel - scroll);
    }
}

/* what a key of the keyboard did */
static void typed(int what) {
    note = "";
    if (what == OSK_DONE) look_for(kb.text);
    else if (what == OSK_CANCEL) search_close();
    else render();
}

/* the keyboard, and the coloured keys as short cuts */
static void typing_key(int key) {
    if (key == KEY_RIGHT && n_recent() && osk_at_end(&kb)) in_recent = 1;
    else if (key == KEY_RED) osk_delete(&kb);
    else if (key == KEY_YELLOW) osk_type(&kb, " ");
    if (key == KEY_BLUE) typed(OSK_DONE);
    else typed(in_recent || key == KEY_RED || key == KEY_YELLOW ? OSK_OPEN : osk_key(&kb, key));
}

static void recent_key(int key) {
    switch (key) {
    case KEY_UP:
        if (recent_sel > 0) recent_sel--;
        break;
    case KEY_DOWN:
        if (recent_sel < n_recent() - 1) recent_sel++;
        break;
    case KEY_LEFT: in_recent = 0; break;
    case KEY_RED: recent_put(NULL, recent_at(recent_sel)); break;
    case KEY_OK: look_for(recent_at(recent_sel)); return;
    case KEY_BACK:
    case KEY_EXIT: search_close(); return;
    default: return;
    }
    render();
}

int search_type(const char *s) {
    if (!vis || !typing || in_recent) return 0;
    if (s) typed(osk_typed(&kb, s));
    return 1;
}

int search_key(int key) {
    if (!vis) return 0;
    if (key == KEY_GREEN) {
        toggle_all();
        return 1;
    }
    if (typing) {
        if (in_recent) recent_key(key);
        else typing_key(key);
        return 1;
    }
    switch (key) {
    case KEY_UP: select_row(sel - 1); break;
    case KEY_DOWN: select_row(sel + 1); break;
    case KEY_LEFT: select_row(sel - page); break;
    case KEY_RIGHT: select_row(sel + page); break;
    case KEY_OK:
    case KEY_INFO:
    case KEY_RECORD: options(); break;
    case KEY_BACK:
        if (titled) {
            search_close();
        } else {
            if (act.search) act.search(NULL, 0);
            forget();
            type(text);
            render();
        }
        break;
    case KEY_EXIT: search_close(); break;
    default: break;
    }
    return 1;
}

int search_pointer(int ev, int x, int y) {
    if (!vis) return 0;
    if (typing) {
        int i = skin_item_at(vw, "recent", x, y);
        if (i >= 0 && i < n_recent()) {
            if (ev == PTR_UP) look_for(recent_at(i));
            else if (!in_recent || recent_sel != i) {
                in_recent = 1;
                recent_sel = i;
                render();
            }
        } else if (skin_item_at(vw, "keyrows", x, y) >= 0) {
            in_recent = 0;
            typed(osk_pointer(&kb, ev, x, y));
        }
        return 1;
    }
    int i = skin_item_at(vw, "rows", x, y);
    if (i < 0 || scroll + i >= n_ev) return 1;
    if (scroll + i != sel) select_row(scroll + i);
    if (ev == PTR_UP) options();
    return 1;
}

void search_wheel(int dir) {
    if (!vis) return;
    if (!typing) select_row(sel + (dir > 0 ? -1 : 1));
    else if (in_recent) recent_key(dir > 0 ? KEY_UP : KEY_DOWN);
}
