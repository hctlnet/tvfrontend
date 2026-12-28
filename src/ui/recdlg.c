/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE /* strcasestr */
#include "recdlg.h"
#include "i18n.h"

#include "choice.h"
#include "keys.h"
#include "skin.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* The skin draws it (layout "recdlg"). Values: loading, empty, ch.num, ch.name (with the region chosen), ch.logo;
 * list "rows" (kind "row"): sel, time, reg and rec (marks), title, sep1, sub, recorded, series */
#define NROWS 12

static recdlg_actions act;
static char region[64]; /* the schedule of this regional variant, "" = of the one chosen */
static skin_view *vr;
static cJSON *data;
static int vis, channel, sel, nb;
static double focus_id;

/* options of the open selection */
static const char *opt_action[RECDLG_OPTIONS];
static int n_opt;

static const cJSON *bcast(int i) { return cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(data, "broadcasts"), i); }

static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : 0;
}

static int has(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return i && !cJSON_IsNull(i) && !(cJSON_IsString(i) && !*i->valuestring) && !cJSON_IsFalse(i);
}

void recdlg_init(const recdlg_actions *a) {
    act = *a;
    vr = skin_view_new("recdlg", lv_screen_active(), NULL, NULL);
}

static void fmt_date(long t, char *out, size_t n) {
    time_t tt = (time_t) t, now = time(NULL);
    struct tm tm, tn;
    localtime_r(&tt, &tm);
    localtime_r(&now, &tn);
    if (tm.tm_year != tn.tm_year)
        snprintf(out, n, "%02d.%02d.%04d %02d:%02d", tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900, tm.tm_hour,
                 tm.tm_min);
    else snprintf(out, n, "%02d.%02d. %02d:%02d", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min);
}

static void select_row(int i) {
    skin_item_int(vr, "rows", sel, "sel", 0);
    sel = i;
    skin_item_int(vr, "rows", sel, "sel", 1);
}

static void render(void) {
    skin_int(vr, "loading", !data);
    skin_int(vr, "empty", data && nb == 0);
    skin_str(vr, "ch.logo", data ? jstr(data, "icon") : "");
    if (data) {
        const char *variant = jstr(data, "variant"); /* region chosen for the channel */
        skin_int(vr, "ch.num", (int) jnum(data, "channel"));
        skin_fmt(vr, "ch.name", "%s%s%s", jstr(data, "name"), *variant ? " \xC2\xB7 " : "", variant);
    } else {
        skin_str(vr, "ch.num", "");
        skin_str(vr, "ch.name", "");
    }
    skin_list_begin(vr, "rows");
    for (int i = 0; data && i < nb; i++) {
        const cJSON *b = bcast(i);
        int k = skin_list_add(vr, "rows", "row");
        char d[64], t[256], s[256];
        fmt_date((long) jnum(b, "start"), d, sizeof(d));
        const char *rec = jstr(b, "rec");
        int series = has(b, "series") || has(b, "autorecId");
        ui_oneline(t, sizeof(t), jstr(b, "title"), sizeof(t) - 1);
        ui_oneline(s, sizeof(s), jstr(b, "subtitle"), sizeof(s) - 8);
        if (!strcmp(s, t)) s[0] = 0;
        skin_item_int(vr, "rows", k, "sel", i == sel);
        skin_item_str(vr, "rows", k, "time", d);
        /* the regional variants of the channel differ here */
        skin_item_str(vr, "rows", k, "reg",
                      cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(b, "regional")) ? LV_SYMBOL_GPS " " : "");
        skin_item_str(vr, "rows", k, "rec",
                      *rec ? (series ? LV_SYMBOL_BULLET LV_SYMBOL_BULLET " " : LV_SYMBOL_BULLET " ") : "");
        skin_item_int(vr, "rows", k, "recorded", *rec != 0);
        skin_item_int(vr, "rows", k, "series", *rec && series);
        skin_item_str(vr, "rows", k, "title", t);
        skin_item_str(vr, "rows", k, "sep1", *s ? " \xE2\x80\x94 " : "");
        skin_item_str(vr, "rows", k, "sub", s);
    }
    skin_list_end(vr, "rows");
}

void recdlg_open(int ch, const char *rg, double focus_event_id) {
    if (ch <= 0) return;
    snprintf(region, sizeof(region), "%s", rg ? rg : "");
    vis = 1;
    channel = ch;
    focus_id = focus_event_id;
    cJSON_Delete(data);
    data = NULL;
    nb = 0;
    sel = 0;
    render();
    skin_show(vr, 1);
    skin_front(vr);
    if (act.request) act.request(ch, region[0] ? region : NULL);
}

void recdlg_close(void) {
    vis = 0;
    skin_show(vr, 0);
}

int recdlg_visible(void) { return vis; }

void recdlg_on_schedule(cJSON *msg) {
    if (!vis || (int) jnum(msg, "channel") != channel) {
        cJSON_Delete(msg);
        return;
    }
    /* keep the selection (after a timer action the list comes again) */
    double prev = data && sel < nb ? jnum(bcast(sel), "id") : 0;
    cJSON_Delete(data);
    data = msg;
    nb = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(data, "broadcasts"));
    if (nb > NROWS) nb = NROWS;
    double want = focus_id ? focus_id : prev;
    focus_id = 0;
    sel = 0;
    for (int i = 0; i < nb && want; i++)
        if (jnum(bcast(i), "id") == want) sel = i;
    render();
}

/* the broadcast the menu is open for: the list under it may come again
 * without it */
static cJSON *opt_for;

static void on_option(void *user, int i) {
    (void) user;
    if (!opt_for || i < 0 || i >= n_opt) return;
    if (!strcmp(opt_action[i], "search")) {
        if (act.search) act.search(jstr(opt_for, "title"));
    } else if (act.action) {
        act.action(opt_action[i], opt_for, channel, region[0] ? region : NULL);
    }
}

int recdlg_options(const cJSON *b, const char **labels, const char **action) {
    int n = 0;
    const char *rec = jstr(b, "rec");
    if (*rec) {
        labels[n] = !strcmp(rec, "recording") ? _("Stop recording") : _("Cancel recording");
        action[n++] = "cancel";
    } else {
        labels[n] = _("Record");
        action[n++] = "record";
    }
    if (has(b, "autorecId")) {
        labels[n] = _("Delete series recording");
        action[n++] = "cancelSeries";
    } else if (jnum(b, "id")) {
        labels[n] = _("Record series");
        action[n++] = "recordSeries";
    }
    if (*jstr(b, "title")) {
        labels[n] = _("Other showings");
        action[n++] = "search";
    }
    return n;
}

static void actions(void) {
    const cJSON *b = data && sel < nb ? bcast(sel) : NULL;
    if (!b) return;
    const char *labels[RECDLG_OPTIONS];
    n_opt = recdlg_options(b, labels, opt_action);
    cJSON_Delete(opt_for);
    opt_for = cJSON_Duplicate(b, 1);
    char t[256];
    ui_oneline(t, sizeof(t), jstr(b, "title"), sizeof(t) - 1);
    choice_open(t, labels, n_opt, -1, 0, on_option, NULL);
}

int recdlg_pointer(int ev, int x, int y) {
    if (!vis) return 0;
    int hit = skin_item_at(vr, "rows", x, y);
    if (hit >= 0 && hit != sel) select_row(hit);
    if (ev == PTR_UP && hit >= 0) actions();
    return 1;
}

int recdlg_key(int key) {
    if (!vis) return 0;
    switch (key) {
    case KEY_UP:
        if (sel > 0) select_row(sel - 1);
        break;
    case KEY_DOWN:
        if (sel < nb - 1) select_row(sel + 1);
        break;
    case KEY_OK: actions(); break;
    case KEY_BACK:
    case KEY_INFO: recdlg_close(); break;
    default: break;
    }
    return 1;
}

int recdlg_result_text(const char *action, int ok, const char *err, char *out, size_t n) {
    const char *a = action ? action : "";
    if (ok) {
        const char *t = !strcmp(a, "record")         ? _("Recording scheduled")
                        : !strcmp(a, "cancel")       ? _("Recording cancelled")
                        : !strcmp(a, "recordSeries") ? _("Series recording scheduled")
                        : !strcmp(a, "cancelSeries") ? _("Series recording deleted")
                                                     : _("Done");
        snprintf(out, n, "%s", t);
        return 0;
    }
    const char *e = err ? err : "";
    if (strcasestr(e, "access"))
        snprintf(out, n, "%s", _("Not allowed \xE2\x80\x93 created by another user"));
    else snprintf(out, n, _("Failed: %s"), e);
    return 1;
}
