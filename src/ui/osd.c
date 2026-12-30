/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osd.h"
#include "i18n.h"

#include "log.h"
#include "platform.h"
#include "skin.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static skin_view *vb, *vnum, *vts, *vmsg, *vbusy; /* banner, digits, timeshift, message, waiting */
/* reception (tvh) in the banner: provider, SNR and signal, the decryption */
static osd_rx rx_cur;
static int rx_have;
static char streams_sig[1024];

static uint32_t hide_at, msg_hide_at, last_tick;
static int rec_mode;
static epg_entry cur_now, cur_next;

static void fmt_hm(long t, char *out, size_t n) { ui_fmt_hm(t, out, n); }

static void fmt_range(const epg_entry *e, char *out, size_t n) {
    char a[8], b[8];
    if (!e || !e->start) {
        out[0] = 0;
        return;
    }
    fmt_hm(e->start, a, sizeof(a));
    fmt_hm(e->stop, b, sizeof(b));
    snprintf(out, n, "%s - %s", a, b);
}

/* The screens of this file, and the values their layouts can show:
 *
 * "banner"   ch.num, ch.name, ch.logo (URL), clock, date,
 *            now.time, now.title, now.sub, now.plot, now.left, now.progress (0..1000),
 *            next.time, next.title, video, the list "audio" (kinds "item", "current"; field text),
 *            rec ("1" during a recording), seek.on, seek.text,
 *            rx.on, rx.provider, rx.snr, rx.signal, rx.snr_v, rx.signal_v (0..1000), rx.level (0..3),
 *            rx.ca, rx.ca_failed, rx.via
 *            ids: "bar" (the pointer seeks on it), "seek" (placed above the bar by the code)
 * "number"   digits
 * "tshift"   l1, l2
 * "message"  text, error
 * "busy"     - */
void osd_init(void) {
    vb = skin_view_new("banner", NULL, NULL, NULL);
    vnum = skin_view_new("number", NULL, NULL, NULL);
    vts = skin_view_new("tshift", NULL, NULL, NULL);
    vmsg = skin_view_new("message", NULL, NULL, NULL);
}

void osd_set_streams(const char *video, const char *const *audio, int n, int current) {
    char sig[sizeof(streams_sig)];
    int o = snprintf(sig, sizeof(sig), "%s|%d", video ? video : "", current);
    for (int i = 0; i < n && o > 0 && (size_t) o < sizeof(sig); i++)
        o += snprintf(sig + o, sizeof(sig) - (size_t) o, "|%s", audio[i]);
    if (!strcmp(sig, streams_sig)) return;
    snprintf(streams_sig, sizeof(streams_sig), "%s", sig);
    skin_str(vb, "video", video ? video : "");
    skin_list_begin(vb, "audio");
    for (int i = 0; i < n; i++) skin_item_str(vb, "audio", skin_list_add(vb, "audio", i == current ? "current" : "item"), "text", audio[i]);
    skin_list_end(vb, "audio");
}

static void rx_render(void) {
    const osd_rx *r = rx_have ? &rx_cur : NULL;
    skin_str(vb, "rx.on", rec_mode ? "" : "1"); /* reception only applies live */
    rxview_set(vb, r, NULL, 0);
}

void osd_set_rx(const osd_rx *rx) {
    if (rx) rx_cur = *rx;
    rx_have = rx != NULL;
    rx_render();
}

void osd_set_channel(int number, const char *nm, const char *icon_url) {
    rec_mode = 0;
    skin_str(vb, "rec", "");
    osd_set_rx(NULL);
    /* (a service without a channel, a channel without a number: none) */
    if (number > 0) skin_int(vb, "ch.num", number);
    else skin_str(vb, "ch.num", "");
    skin_str(vb, "ch.name", nm ? nm : "");
    skin_str(vb, "ch.logo", icon_url ? icon_url : "");
    /* clear Now/Next until the new info arrives */
    epg_entry none;
    memset(&none, 0, sizeof(none));
    osd_set_nownext(&none, &none);
}

static void update_progress(void) {
    long now = (long) time(NULL);
    char hm[8];
    fmt_hm(now, hm, sizeof(hm));
    skin_str(vb, "clock", hm);
    time_t tt = (time_t) now;
    struct tm tm;
    localtime_r(&tt, &tm);
    skin_fmt(vb, "date", _("%s %02d/%02d"), ui_weekday(tm.tm_wday), tm.tm_mday, tm.tm_mon + 1);
    if (rec_mode) return; /* progress comes from osd_rec_progress */
    if (cur_now.start && cur_now.stop > cur_now.start) {
        long total = cur_now.stop - cur_now.start, done = now - cur_now.start;
        if (done < 0) done = 0;
        if (done > total) done = total;
        skin_int(vb, "now.progress", (int) (done * 1000 / total));
        skin_fmt(vb, "now.left", _("%ld min left"), (total - done + 59) / 60);
    } else {
        skin_int(vb, "now.progress", 0);
        skin_str(vb, "now.left", "");
    }
}

void osd_get_nownext(epg_entry *now, epg_entry *next) {
    *now = cur_now;
    *next = cur_next;
}

void osd_set_nownext(const epg_entry *now, const epg_entry *next) {
    char r[32];
    cur_now = *now;
    cur_next = *next;
    fmt_range(now, r, sizeof(r));
    skin_str(vb, "now.time", r);
    char t[256];
    ui_oneline(t, sizeof(t), now->title, sizeof(t) - 1);
    skin_str(vb, "now.title", t);
    ui_oneline(t, sizeof(t), now->subtitle, sizeof(t) - 1);
    skin_str(vb, "now.sub", t);
    {
        char pl[1024];
        ui_oneline(pl, sizeof(pl), now->plot, sizeof(pl) - 1);
        /* if the subtitle is at the start of the synopsis, do not show it twice */
        const char *pp = pl;
        size_t sl = strlen(t);
        if (sl && !strncmp(pl, t, sl)) pp = pl + sl;
        while (*pp == ' ' || *pp == '-' || *pp == ':' || *pp == '.') pp++;
        skin_str(vb, "now.plot", pp);
    }
    fmt_range(next, r, sizeof(r));
    skin_str(vb, "next.time", r);
    ui_oneline(t, sizeof(t), next->title, sizeof(t) - 1);
    skin_str(vb, "next.title", t);
    update_progress();
}

void osd_rec_mode(const char *title, const char *subtitle, const char *plot, const char *channel, long start,
                  const char *icon_url) {
    rec_mode = 1;
    skin_str(vb, "rec", "1");
    rx_render(); /* reception only applies live */
    skin_str(vb, "ch.num", "");
    skin_str(vb, "ch.name", channel ? channel : "");
    skin_str(vb, "ch.logo", icon_url ? icon_url : "");
    char t[256];
    if (start) {
        time_t tt = (time_t) start;
        struct tm tm;
        localtime_r(&tt, &tm);
        snprintf(t, sizeof(t), _("%s %02d/%02d"), ui_weekday(tm.tm_wday), tm.tm_mday, tm.tm_mon + 1);
    } else {
        t[0] = 0;
    }
    skin_str(vb, "now.time", t);
    ui_oneline(t, sizeof(t), title, sizeof(t) - 1);
    skin_str(vb, "now.title", t);
    ui_oneline(t, sizeof(t), subtitle, sizeof(t) - 1);
    skin_str(vb, "now.sub", t);
    {
        char pl[1024];
        ui_oneline(pl, sizeof(pl), plot, sizeof(pl) - 1);
        skin_str(vb, "now.plot", pl);
    }
    /* only characters that Lato has (no arrow symbols) */
    skin_str(vb, "next.title", TVF_FULL_REMOTE ? _("OK pause   Left \xE2\x88\x92" "10 s   Right +30 s   Down \xE2\x88\x92" "5 min   "
                                                      "Up +5 min   Back list")
                                               : _("Hold OK: menu"));
    osd_rec_progress(0, 0, "");
}

void osd_rec_progress(double pos, double dur, const char *state) {
    char a[32], b[32];
    long p = pos > 0 ? (long) pos : 0, d = dur > 0 ? (long) dur : 0;
    if (p / 3600) snprintf(a, sizeof(a), "%ld:%02ld:%02ld", p / 3600, p % 3600 / 60, p % 60);
    else snprintf(a, sizeof(a), "%ld:%02ld", p / 60, p % 60);
    long r = d > p ? d - p : 0;
    if (r / 3600) snprintf(b, sizeof(b), "\xE2\x88\x92%ld:%02ld:%02ld", r / 3600, r % 3600 / 60, r % 60);
    else snprintf(b, sizeof(b), "\xE2\x88\x92%ld:%02ld", r / 60, r % 60);
    skin_str(vb, "next.time", a);
    skin_str(vb, "now.left", d ? b : "");
    skin_int(vb, "now.progress", d ? (int) (p * 1000 / d > 1000 ? 1000 : p * 1000 / d) : 0);
    skin_str(vb, "ch.num", state && *state ? state : "");
}

void osd_live_mode(void) {
    rec_mode = 0;
    skin_str(vb, "rec", "");
    rx_render();
    skin_str(vb, "seek.on", "");
}

void osd_tshift(const char *l1, const char *l2) {
    if (!l1) {
        skin_show(vts, 0);
        return;
    }
    skin_str(vts, "l1", l1);
    skin_str(vts, "l2", l2 ? l2 : "");
    skin_show(vts, 1);
}

int osd_bar_frac(int x, int y, int any_y, double *frac) {
    lv_obj_t *bar = skin_obj(vb, "bar");
    if (!skin_shown(vb) || !bar) return 0;
    lv_area_t a;
    lv_obj_get_coords(bar, &a);
    int w = a.x2 - a.x1 + 1;
    if (w <= 0) return 0;
    if (!any_y && (y < a.y1 - 24 || y > a.y2 + 24 || x < a.x1 - 12 || x > a.x2 + 12)) return 0;
    double f = (double) (x - a.x1) / w;
    *frac = f < 0 ? 0 : f > 1 ? 1 : f;
    return 1;
}

void osd_seek_hover(double frac, const char *text) {
    lv_obj_t *box = skin_obj(vb, "seek"), *bar = skin_obj(vb, "bar");
    if (frac < 0 || !rec_mode || !box || !bar) {
        skin_str(vb, "seek.on", "");
        return;
    }
    skin_str(vb, "seek.text", text ? text : "");
    skin_str(vb, "seek.on", "1");
    /* above the bar, wherever the layout has put the two */
    lv_obj_update_layout(box);
    lv_area_t b, p;
    lv_obj_get_coords(bar, &b);
    lv_obj_get_content_coords(lv_obj_get_parent(box), &p);
    int bx = b.x1 - p.x1 + (int) (frac * (b.x2 - b.x1 + 1)) - lv_obj_get_width(box) / 2;
    lv_obj_set_pos(box, bx, b.y1 - p.y1 - lv_obj_get_height(box) - 6);
}

void osd_show(int ms) {
    update_progress();
    skin_show(vb, 1);
    hide_at = ms > 0 ? lv_tick_get() + (uint32_t) ms : 0;
}

void osd_hide(void) {
    skin_show(vb, 0);
    hide_at = 0;
}

int osd_visible(void) { return skin_shown(vb); }

void osd_number(const char *digits) {
    if (!digits || !*digits) {
        skin_show(vnum, 0);
        return;
    }
    skin_str(vnum, "digits", digits);
    skin_show(vnum, 1);
}

/* made when it is first needed; on a dark disc so that it shows on any picture */
void osd_buffering(int on) {
    if (!vbusy) {
        if (!on) return;
        vbusy = skin_view_new("busy", NULL, NULL, NULL);
    }
    skin_show(vbusy, on);
}

void osd_message(const char *text, int ms, int error) {
    if (!text || !*text) {
        skin_show(vmsg, 0);
        msg_hide_at = 0;
        return;
    }
    skin_str(vmsg, "text", text);
    skin_str(vmsg, "error", error ? "1" : "");
    skin_show(vmsg, 1);
    if (skin_root(vmsg)) lv_obj_move_foreground(skin_root(vmsg));
    msg_hide_at = ms > 0 ? lv_tick_get() + (uint32_t) ms : 0;
}

int osd_message_is(const char *text) { return text && *text && skin_shown(vmsg) && !strcmp(skin_get(vmsg, "text"), text); }

void osd_tick(void) {
    uint32_t t = lv_tick_get();
    if (hide_at && (int32_t) (t - hide_at) >= 0) osd_hide();
    if (msg_hide_at && (int32_t) (t - msg_hide_at) >= 0) osd_message(NULL, 0, 0);
    if (t - last_tick >= 1000) {
        last_tick = t;
        if (osd_visible()) update_progress();
    }
}
