/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "setup.h"

#include "choice.h"
#include "dish.h"
#include "i18n.h"
#include "keys.h"
#include "log.h"
#include "osk.h"
#include "prefs.h"
#include "server.h"
#include "spectrum.h"
#include "tvhapi.h"
#include "tvhconf.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define NO_POS 100000 /* tenths of a degree, more than there are */
#define SAME 2        /* tenths of a degree: the same satellite (there are neighbours 0.3 degrees apart) */
#define HERE 5        /* counts: the dish stands on a stored place */
#define FAR 25        /* counts, about a degree: more than an adjustment, so storing it may be a mistake */

typedef enum { P_NONE, P_NET, P_LISTS, P_TUNERS, P_PLACES, P_ADJUST, P_SAT, P_LIKE } page;

static skin_view *v;
static void (*tv_keyboard)(char *out, size_t n);
static page cur;
static unsigned gen;     /* counts the openings: an answer to an older one is dropped */
static char wrong[256];  /* in place of the rows: what did not work */
static char work[160];   /* in place of the rows: what is being done; no key does anything meanwhile */

/* the networks of the server, and its lists of transponders for one kind of network */
static cJSON *nets, *lists;
static int lists_for_sat; /* they were asked for by the assistant */
static int conf_failed;   /* what the tuners receive could not be read */

/* the kinds of networks that are offered, if the server has them: its class, the name, and the type of its lists */
static const struct {
    const char *cls, *name, *lists;
} KINDS[] = {
    {"dvb_network_dvbs", N_("Satellite"), "dvbs"},
    {"dvb_network_dvbc", N_("Cable"), "dvbc"},
    {"dvb_network_dvbt", N_("Aerial"), "dvbt"},
    {"iptv_auto_network", N_("IPTV, by a playlist"), NULL},
    {"iptv_network", N_("IPTV, added one by one"), NULL},
    {"dvb_network_atsc_c", N_("Cable (ATSC)"), "atsc-c"},
    {"dvb_network_atsc_t", N_("Aerial (ATSC)"), "atsc-t"},
    {"dvb_network_isdb_t", N_("Aerial (ISDB-T)"), "isdb-t"},
};
#define N_KINDS ((int) (sizeof(KINDS) / sizeof(KINDS[0])))
enum { K_SAT = 0, K_PLAYLIST = 3, K_IPTV = 4 };

/* the form of a network */
static struct {
    char uuid[40]; /* "" = a new one */
    int kind, offered[N_KINDS];
    char name[128], url[400], list[200], list_name[160];
    int pos, streams, enabled;
    int typed; /* something was entered into the form of a new one */
    int made;  /* it was created here: its form is done */
} net;

/* the form of a new satellite */
typedef struct {
    int pos, slot;
    char name[96];
    int own_name, own_slot; /* typed, not proposed */
    int make, own_make;     /* also a network in tvheadend: proposed if there is none at this position */
    char like[40];          /* the position of a tuner it is set up like (tvhconf_place.node), "" = none */
    int own_like;
    char list[200], list_name[160];
    char net[40]; /* the network, when a step after it did not work: it is not made twice */
} sat_form;
static sat_form sat;

/* the page on which the dish is adjusted */
static struct {
    int slot;    /* the stored place */
    int for_sat; /* it belongs to the new satellite */
} adj;
/* the dish was turned here to another satellite, and tvheadend does not know: it sends the dish nowhere if it tunes the
 * one again that it believes the dish to be at. After a live view it asks the rotor in any case */
static int astray;

static dish_place gone; /* the place deleted last: it can be put back */
static int have_gone;

static void open_page(page p, const char *row);
static void changed(const char *row) { if (cur != P_NONE) server_setup_changed(row); }

/* ---------------- small things ---------------- */

static const cJSON *jget(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static double jnum(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsNumber(i) ? i->valuedouble : cJSON_IsTrue(i) ? 1 : 0;
}
static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static void pos_text(int pos, char *out, size_t n) {
    if (pos == NO_POS) snprintf(out, n, "\xE2\x80\x94");
    else dish_lon_text(pos / 10.0, out, n);
}

/* as tvheadend writes it: "47.5W" */
static void pos_plain(int pos, char *out, size_t n) {
    snprintf(out, n, "%d.%d%c", abs(pos) / 10, abs(pos) % 10, pos < 0 ? 'W' : 'E');
}

/* a name for it: "47.5W", "50W" */
static void pos_name(int pos, char *out, size_t n) { snprintf(out, n, "%g%c", abs(pos) / 10.0, pos < 0 ? 'W' : 'E'); }

static int pos_of(const char *s) {
    char *end;
    double x = strtod(s, &end);
    if (end == s || (*end != 'E' && *end != 'W')) return NO_POS;
    return (int) lround(*end == 'W' ? -x * 10 : x * 10);
}

static int pos_of_lon(double lon) { return isnan(lon) ? NO_POS : (int) lround(lon * 10); }
static int same_pos(int a, int b) { return a != NO_POS && b != NO_POS && abs(a - b) <= SAME; }

static void part(char *line, size_t n, const char *s) {
    size_t l = strlen(line);
    if (s[0] && l + 6 < n) snprintf(line + l, n - l, "%s%s", l ? "  \xC2\xB7  " : "", s);
}

/* a name as long as the positioner keeps it, and no half character at its end */
static void short_name(const char *s, char out[DISH_NAME_MAX + 1]) {
    size_t l = strlen(s);
    if (l > DISH_NAME_MAX) l = DISH_NAME_MAX;
    while (l && ((unsigned char) s[l] & 0xC0) == 0x80) l--;
    memcpy(out, s, l);
    out[l] = 0;
}

static const cJSON *net_by_uuid(const char *uuid) {
    const cJSON *e;
    cJSON_ArrayForEach(e, jget(nets, "entries"))
        if (!strcmp(jstr(e, "uuid"), uuid)) return e;
    return NULL;
}

static const char *net_name_of(const char *uuid) {
    const cJSON *e = net_by_uuid(uuid);
    return e ? jstr(e, "networkname") : "";
}

static int kind_of(const char *cls) {
    for (int i = 0; i < N_KINDS; i++)
        if (!strcmp(KINDS[i].cls, cls)) return i;
    return -1;
}

static int is_ip(int kind) { return kind == K_PLAYLIST || kind == K_IPTV; }

static int place_by_node(const char *node) {
    for (int i = 0; node[0] && i < tvhconf_count(); i++)
        if (!strcmp(tvhconf_get(i)->node, node)) return i;
    return -1;
}

static const char *first_net(const tvhconf_place *p) {
    const cJSON *e = p && p->nets ? p->nets->child : NULL;
    return cJSON_IsString(e) ? e->valuestring : "";
}

/* what a new position is called: as the one it is like, with the name of the network in it exchanged ("Big dish 13E") */
static void position_name(const tvhconf_place *like, const char *name, char *out, size_t n) {
    const char *was = net_name_of(first_net(like)), *at = was[0] ? strstr(like->name, was) : NULL;
    if (at) snprintf(out, n, "%.*s%s%s", (int) (at - like->name), like->name, name, at + strlen(was));
    else snprintf(out, n, "%s", name);
}

static const char *tuner_text(const tvhconf_place *p) {
    const char *all[64] = {p->tuner};
    int n = 1;
    for (int i = 0; i < tvhconf_count() && n < 64; i++) {
        const char *t = tvhconf_get(i)->tuner;
        int k = 0;
        while (k < n && strcmp(all[k], t)) k++;
        if (k == n) all[n++] = t;
    }
    return server_short_name(all, n, 0);
}

static void place_text(const tvhconf_place *p, char *out, size_t n) {
    out[0] = 0;
    part(out, n, p->name);
    part(out, n, tuner_text(p));
}

static int stands_on(const dish_place *p) {
    const dish_state *d = dish_get();
    return d->known && !d->turning && abs(d->x - p->x) <= HERE && abs(d->y - p->y) <= HERE;
}

static char at_row[40]; /* the row of the last key: it is selected again when the rows are back */

/* what is being done, "" = nothing any more */
static void working(const char *what) {
    snprintf(work, sizeof(work), "%s", what);
    changed(what[0] ? at_row : NULL);
}

/* ---------------- typing ---------------- */

enum { E_TEXT, E_NUMBER, E_TENTHS }; /* E_TENTHS: 475 is 47.5 degrees */
static struct {
    int on, kind;
    osk kb;
    void (*done)(const char *text);
} ed;

static void edit_show(void) {
    if (ed.kind == E_TENTHS && ed.kb.text[0]) {
        int x = atoi(ed.kb.text);
        skin_fmt(v, "edit.text", "%d%c%d\xC2\xB0|", x / 10, i18n_decimal(), x % 10);
    } else {
        skin_fmt(v, "edit.text", "%s|", ed.kb.text);
    }
}

static void edit(int kind, const char *title, const char *text, void (*done)(const char *text)) {
    char l[16] = "";
    const cJSON *layout = prefs_get("ui.keyboard");
    if (tv_keyboard) tv_keyboard(l, sizeof(l));
    ed.on = 1;
    ed.kind = kind;
    ed.done = done;
    osk_start(&ed.kb, v, kind == E_TEXT ? OSK_TEXT : OSK_NUMBER,
              osk_letters(cJSON_IsString(layout) ? layout->valuestring : NULL, l), text, _("Apply"));
    skin_str(v, "edit.title", title);
    skin_int(v, "edit.num", kind != E_TEXT);
    skin_int(v, "edit", 1);
    edit_show();
}

static void edit_end(void) {
    if (!ed.on) return;
    ed.on = 0;
    skin_int(v, "edit", 0);
}

static void edited(int what) {
    if (what == OSK_OPEN) {
        edit_show();
        return;
    }
    char t[sizeof(ed.kb.text)];
    snprintf(t, sizeof(t), "%s", ed.kb.text);
    edit_end();
    if (what == OSK_DONE) ed.done(t);
    changed(NULL);
}

/* ---- a longitude: the number, then which side ---- */

static int typed_pos;
static void (*pos_done)(int pos);

static void on_side(void *user, int i) {
    (void) user;
    if (cur == P_NONE) return;
    pos_done(i ? -typed_pos : typed_pos);
    changed(NULL);
}

static void on_pos_typed(const char *t) {
    char a[24], b[24];
    typed_pos = atoi(t);
    if (!t[0]) return;
    if (typed_pos > 1800) {
        server_note(_("A satellite stands between 180\xC2\xB0 east and 180\xC2\xB0 west"));
        return;
    }
    if (!typed_pos) {
        pos_done(0);
        return;
    }
    pos_text(typed_pos, a, sizeof(a));
    pos_text(-typed_pos, b, sizeof(b));
    const char *l[] = {a, b};
    choice_open(_("East or west?"), l, 2, -1, 0, on_side, NULL);
}

static void edit_pos(int pos, void (*done)(int pos)) {
    char t[16] = "";
    if (pos != NO_POS) snprintf(t, sizeof(t), "%d", abs(pos));
    pos_done = done;
    edit(E_TENTHS, _("Orbital position, to a tenth of a degree"), t, on_pos_typed);
}

/* ---------------- asking tvheadend ---------------- */

/* an answer nobody waits for any more */
static int stale(void *user) { return (unsigned) (uintptr_t) user != gen || cur == P_NONE; }
static void *now(void) { return (void *) (uintptr_t) gen; }

static void on_nets(void *user, const cJSON *j, const char *err);
static void sat_propose(void);
static void load_nets(void) { tvhapi_call("mpegts/network/grid", on_nets, now(), "limit", "9999", NULL); }

static char new_place[200]; /* the position that was just set up: it is selected once the server tells about it */

static void on_conf(void *user, const char *err) {
    char at[16] = "";
    (void) user;
    for (int i = 0; i < tvhconf_count() && new_place[0]; i++)
        if (tvhconf_has(tvhconf_get(i), net.uuid) && !strcmp(tvhconf_get(i)->name, new_place)) snprintf(at, sizeof(at), "t%d", i);
    new_place[0] = 0;
    if (cur == P_NONE) return;
    conf_failed = err != NULL;
    if (err && (cur == P_TUNERS || cur == P_LIKE)) snprintf(wrong, sizeof(wrong), "%s", server_failure(err));
    if (cur == P_SAT) setup_dish_changed(); /* (proposes what it is set up like) */
    else changed(cur == P_TUNERS && at[0] ? at : NULL);
}
static void load_conf(void) {
    conf_failed = 0;
    tvhconf_load(on_conf, NULL);
}
/* what stands for the tuners as long as they are not known */
static const char *conf_wait(void) { return conf_failed ? _("tvheadend did not tell") : _("Loading\xE2\x80\xA6"); }

/* for the messages about one step that did not work */
static void refused(const char *what, const char *err) {
    char t[400];
    snprintf(t, sizeof(t), "%s: %s", what, !strcmp(err, "refused") || !strcmp(err, "unknown") ? _("tvheadend refuses it") : server_failure(err));
    server_note(t);
}

/* ---- lists of transponders ---- */

static void on_lists(void *user, const cJSON *j, const char *err) {
    if (stale(user)) return;
    cJSON_Delete(lists);
    lists = err ? NULL : cJSON_Duplicate(j, 1); /* (a server without the files refuses: then there is no such row) */
    changed(NULL);
}

static void load_lists(int kind, int pos) {
    char p[16];
    cJSON_Delete(lists);
    lists = NULL;
    if (!KINDS[kind].lists || (kind == K_SAT && pos == NO_POS)) return;
    snprintf(p, sizeof(p), "%d", pos);
    tvhapi_call("dvb/scanfile/list", on_lists, now(), "type", KINDS[kind].lists, "satpos", kind == K_SAT ? p : NULL, NULL);
}

static int have_lists(void) { return cJSON_GetArraySize(jget(lists, "entries")) > 0; }

/* ---------------- the form of a network ---------------- */

static void net_pos_set(int pos) {
    char t[24];
    if (!net.uuid[0] && (!net.name[0] || pos_of(net.name) == net.pos)) { /* (a name of its own stays) */
        pos_name(pos, t, sizeof(t));
        snprintf(net.name, sizeof(net.name), "%s", t);
    }
    net.pos = pos;
    net.typed = 1;
    net.list[0] = net.list_name[0] = 0;
    if (!net.uuid[0]) load_lists(net.kind, pos);
}

static void net_name_set(const char *t) {
    snprintf(net.name, sizeof(net.name), "%s", t);
    net.typed = 1;
}
static void net_url_set(const char *t) {
    snprintf(net.url, sizeof(net.url), "%s", t);
    net.typed = 1;
}
static void net_streams_set(const char *t) { net.streams = atoi(t); }

static void net_kind_set(int d) {
    int k = net.kind;
    do k = (k + d + N_KINDS) % N_KINDS;
    while (!net.offered[k] && k != net.kind);
    net.kind = k;
    net.list[0] = net.list_name[0] = 0;
    load_lists(k, net.pos);
    changed(NULL);
}

static void on_builders(void *user, const cJSON *j, const char *err) {
    const cJSON *e;
    int n = 0, first = -1;
    if (stale(user) || cur != P_NET) return;
    if (err) {
        snprintf(wrong, sizeof(wrong), "%s", server_failure(err));
        changed(NULL);
        return;
    }
    memset(net.offered, 0, sizeof(net.offered));
    cJSON_ArrayForEach(e, jget(j, "entries")) {
        int k = kind_of(jstr(e, "class"));
        if (k < 0) continue;
        net.offered[k] = 1;
        n++;
        if (first < 0 || k < first) first = k;
    }
    if (!n) snprintf(wrong, sizeof(wrong), "%s", _("This tvheadend offers no kind of network that TVF knows"));
    else if (!net.offered[net.kind]) net.kind = first;
    load_lists(net.kind, net.pos);
    changed("kind");
}

static int is_offered(void) {
    for (int i = 0; i < N_KINDS; i++)
        if (net.offered[i]) return 1;
    return 0;
}

/* what differs from what the server has, NULL = nothing */
static cJSON *net_changes(void) {
    const cJSON *e = net_by_uuid(net.uuid);
    cJSON *o = cJSON_CreateObject();
    char p[24];
    if (strcmp(net.name, jstr(e, "networkname"))) cJSON_AddStringToObject(o, "networkname", net.name);
    if (net.enabled != (jnum(e, "enabled") > 0)) cJSON_AddBoolToObject(o, "enabled", net.enabled);
    if (net.kind == K_SAT && net.pos != pos_of(jstr(e, "orbital_pos")) && net.pos != NO_POS) {
        pos_plain(net.pos, p, sizeof(p));
        cJSON_AddStringToObject(o, "orbital_pos", p);
    }
    if (net.kind == K_PLAYLIST && strcmp(net.url, jstr(e, "url"))) cJSON_AddStringToObject(o, "url", net.url);
    if (is_ip(net.kind) && net.streams != (int) jnum(e, "max_streams")) cJSON_AddNumberToObject(o, "max_streams", net.streams);
    if (o->child) return o;
    cJSON_Delete(o);
    return NULL;
}

static void net_from_server(void) {
    const cJSON *e = net_by_uuid(net.uuid);
    if (!e) {
        snprintf(wrong, sizeof(wrong), "%s", _("This network is not there any more"));
        return;
    }
    net.kind = kind_of(jstr(e, "class"));
    snprintf(net.name, sizeof(net.name), "%s", jstr(e, "networkname"));
    snprintf(net.url, sizeof(net.url), "%s", jstr(e, "url"));
    net.pos = net.kind == K_SAT ? pos_of(jstr(e, "orbital_pos")) : NO_POS;
    net.streams = (int) jnum(e, "max_streams");
    net.enabled = jnum(e, "enabled") > 0;
}

static void on_nets(void *user, const cJSON *j, const char *err) {
    if (stale(user)) return;
    if (err) {
        if (cur == P_NET && net.uuid[0]) snprintf(wrong, sizeof(wrong), "%s", server_failure(err));
        changed(NULL);
        return;
    }
    int first = !nets;
    cJSON_Delete(nets);
    nets = cJSON_Duplicate(j, 1);
    if (cur == P_NET && net.uuid[0] && first) net_from_server();
    if (cur == P_SAT) sat_propose();
    changed(NULL);
}

static void on_net_made(void *user, const cJSON *j, const char *err) {
    if (stale(user)) return;
    work[0] = 0;
    if (err) {
        refused(_("The network was not created"), err);
        changed(NULL);
        return;
    }
    snprintf(net.uuid, sizeof(net.uuid), "%s", jstr(j, "uuid"));
    mt_log("[setup] network %s made: %s", net.uuid, net.name);
    if (is_ip(net.kind) || !net.uuid[0]) {
        server_networks(net.uuid);
        server_note(_("The network is created"));
        return;
    }
    net.made = 1;
    load_nets();
    open_page(P_TUNERS, NULL);
    server_note(_("The network is created. Choose what receives it"));
}

static void on_net_saved(void *user, const cJSON *j, const char *err) {
    (void) j;
    if (stale(user)) return;
    work[0] = 0;
    if (err) {
        refused(_("The network was not changed"), err);
        changed(NULL);
        return;
    }
    server_networks(net.uuid);
    server_note(_("The network is changed"));
}

static void net_save(void) {
    char p[24], *s;
    cJSON *o;
    if (!net.name[0]) {
        server_note(_("The network needs a name"));
        return;
    }
    if (net.kind == K_SAT && net.pos == NO_POS && !net.uuid[0]) {
        server_note(_("Enter the orbital position first"));
        return;
    }
    if (net.kind == K_PLAYLIST && !net.url[0]) {
        server_note(_("Enter the address of the playlist first"));
        return;
    }
    if (net.uuid[0]) {
        if (!(o = net_changes())) {
            server_networks(net.uuid);
            return;
        }
        cJSON_AddStringToObject(o, "uuid", net.uuid);
        s = cJSON_PrintUnformatted(o);
        working(_("The network is being changed\xE2\x80\xA6"));
        tvhapi_post("idnode/save", on_net_saved, now(), "node", s, NULL);
    } else {
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "enabled", 1);
        cJSON_AddStringToObject(o, "networkname", net.name);
        if (net.kind == K_SAT) {
            pos_plain(net.pos, p, sizeof(p));
            cJSON_AddStringToObject(o, "orbital_pos", p);
        }
        if (net.list[0]) cJSON_AddStringToObject(o, "scanfile", net.list);
        if (net.kind == K_PLAYLIST) cJSON_AddStringToObject(o, "url", net.url);
        if (is_ip(net.kind) && net.streams) cJSON_AddNumberToObject(o, "max_streams", net.streams);
        s = cJSON_PrintUnformatted(o);
        working(_("The network is being created\xE2\x80\xA6"));
        tvhapi_post("mpegts/network/create", on_net_made, now(), "class", KINDS[net.kind].cls, "conf", s, NULL);
    }
    free(s);
    cJSON_Delete(o);
}

/* ---- deleting it: two questions ---- */

static struct {
    char id[40], name[128], cls[40];
    char left[8][40]; /* positions of a tuner with a rotor that had only this network */
    int nleft;
} del;

static void on_left_freed(void *user, const char *err) {
    (void) user;
    if (err) {
        refused(_("The position was not given up"), err);
        return;
    }
    if (del.nleft && place_by_node(del.left[--del.nleft]) >= 0) tvhconf_free(place_by_node(del.left[del.nleft]), on_left_freed, NULL);
    else {
        tvhconf_forget();
        server_note(_("The network is deleted, and its position is given up"));
    }
}

static void on_left(void *user, int i) {
    (void) user;
    if (i == 1) on_left_freed(NULL, NULL);
}

static void on_net_deleted(void *user, const cJSON *j, const char *err) {
    (void) j;
    if (stale(user)) return;
    work[0] = 0;
    if (err) {
        refused(_("The network was not deleted"), err);
        changed(NULL);
        return;
    }
    mt_log("[setup] network %s deleted: %s", del.id, del.name);
    server_networks(NULL);
    server_note(_("The network is deleted"));
    if (!del.nleft) return;
    char t[400], b[200];
    const char *l[] = {_("Keep it"), _("Give it up as well")};
    place_text(tvhconf_get(place_by_node(del.left[0])), b, sizeof(b));
    snprintf(t, sizeof(t), _("Only this network was received through \"%s\". The stored place of the dish stays in any case."), b);
    choice_open_text(_("Its position is free now"), t, l, 2, 0, on_left, NULL);
}

static void on_delete_sure(void *user, int i) {
    (void) user;
    if (i != 1 || cur != P_NET || strcmp(del.id, net.uuid)) return;
    del.nleft = 0;
    for (int k = 0; k < tvhconf_count() && del.nleft < 8; k++) {
        const tvhconf_place *p = tvhconf_get(k);
        if (p->satconf[0] && p->rotor && cJSON_GetArraySize(p->nets) == 1 && tvhconf_has(p, del.id))
            snprintf(del.left[del.nleft++], sizeof(del.left[0]), "%s", p->node);
    }
    working(_("The network is being deleted\xE2\x80\xA6"));
    tvhapi_post("idnode/delete", on_net_deleted, now(), "uuid", del.id, "class", del.cls, NULL);
}

static void on_delete(void *user, int i) {
    char t[200], b[200];
    (void) user;
    (void) i;
    if (cur != P_NET || strcmp(del.id, net.uuid)) return;
    snprintf(t, sizeof(t), _("Really delete %s?"), del.name);
    snprintf(b, sizeof(b), _("Delete %s for good"), del.name);
    const char *l[] = {_("Cancel"), b};
    choice_open_text(t, _("This cannot be undone."), l, 2, 0, on_delete_sure, NULL);
}

static void net_delete(void) {
    const cJSON *e = net_by_uuid(net.uuid);
    char t[200], x[400];
    const char *a[] = {_("Delete the network\xE2\x80\xA6")};
    if (!e) return;
    snprintf(del.id, sizeof(del.id), "%s", net.uuid);
    snprintf(del.name, sizeof(del.name), "%s", jstr(e, "networkname"));
    snprintf(del.cls, sizeof(del.cls), "%s", jstr(e, "class"));
    snprintf(t, sizeof(t), _("Delete the network %s?"), del.name);
    snprintf(x, sizeof(x), _("Everything in it goes as well. Transponders: %d, services: %d, channels that use them: %d."),
             (int) jnum(e, "num_mux"), (int) jnum(e, "num_svc"), (int) jnum(e, "num_chn"));
    server_ask(t, x, a, 1, -1, on_delete, NULL);
}

static void on_leave(void *user, int i) {
    (void) user;
    if (!i && cur == P_NET) server_networks(net.uuid);
}

static void net_leave(void) {
    cJSON *o = net.uuid[0] && nets && !wrong[0] ? net_changes() : NULL;
    int lose = o || (!net.uuid[0] && net.typed);
    cJSON_Delete(o);
    if (!lose) {
        server_networks(net.uuid);
        return;
    }
    const char *l[] = {_("Leave without saving"), _("Go on")};
    choice_open(net.uuid[0] ? _("The network was changed") : _("The network is not created yet"), l, 2, -1, 1, on_leave, NULL);
}

static int net_places(void) {
    int n = 0;
    for (int i = 0; i < tvhconf_count(); i++) n += tvhconf_has(tvhconf_get(i), net.uuid);
    return n;
}

static void fill_net(void) {
    char t[200];
    int is_new = !net.uuid[0];
    if (wrong[0] || (is_new ? !is_offered() : !nets)) return;
    if (is_new) server_row("kind", _("Kind"), _(KINDS[net.kind].name), NULL, NULL, NULL, ST_NONE, 0);
    if (net.kind == K_SAT) {
        pos_text(net.pos, t, sizeof(t));
        server_row("pos", _("Orbital position"), t, NULL, NULL, NULL, ST_NONE, 0);
    }
    server_row("name", _("Name"), net.name[0] ? net.name : "\xE2\x80\x94", NULL, NULL, NULL, ST_NONE, 0);
    if (net.kind == K_PLAYLIST) server_row("url", _("Address of the playlist"), net.url[0] ? net.url : "\xE2\x80\x94", NULL, NULL, NULL, ST_NONE, 0);
    if (is_ip(net.kind)) {
        snprintf(t, sizeof(t), "%d", net.streams);
        server_row("streams", _("Streams at the same time"), net.streams ? t : _("any number"), NULL, NULL, NULL, ST_NONE, 0);
    }
    if (is_new && have_lists())
        server_row("list", _("List of transponders"), net.list[0] ? net.list_name : _("none"), NULL, NULL, NULL, ST_NONE, 0);
    if (!is_new) {
        server_row("enabled", _("Enabled"), net.enabled ? _("yes") : _("no"), NULL, NULL, NULL, ST_NONE, 0);
        if (!is_ip(net.kind) && net.kind >= 0) {
            int n = net_places();
            if (!tvhconf_loaded()) snprintf(t, sizeof(t), "%s", conf_wait());
            else if (!n) snprintf(t, sizeof(t), "%s", _("nothing yet"));
            else if (n > 1) snprintf(t, sizeof(t), _("%d positions"), n);
            else
                for (int i = 0; i < tvhconf_count(); i++)
                    if (tvhconf_has(tvhconf_get(i), net.uuid)) place_text(tvhconf_get(i), t, sizeof(t));
            server_row("tuners", _("Received through"), t, NULL, NULL, NULL, tvhconf_loaded() && !n ? ST_WARN : ST_NONE, 0);
        }
    }
    server_row("save", is_new ? _("Create the network") : _("Save"), NULL, NULL, NULL, NULL, ST_NONE, 1);
    if (!is_new) server_row("delete", _("Delete the network\xE2\x80\xA6"), NULL, NULL, NULL, NULL, ST_NONE, 1);
}

static int net_key(int key, const char *row) {
    int ok = key == KEY_OK, d = key == KEY_LEFT ? -1 : key == KEY_RIGHT ? 1 : 0;
    char t[16];
    if (key == KEY_BACK) {
        net_leave();
        return 1;
    }
    if (!strcmp(row, "pos") && KEY_IS_DIGIT(key)) {
        edit_pos(NO_POS, net_pos_set);
        edited(osk_key(&ed.kb, key));
        return 1;
    }
    if (!ok && !d) return 0;
    if (!strcmp(row, "kind")) net_kind_set(d ? d : 1);
    else if (!strcmp(row, "enabled")) {
        net.enabled = !net.enabled;
        changed(NULL);
    } else if (!ok) return 1;
    else if (!strcmp(row, "pos")) edit_pos(net.pos, net_pos_set);
    else if (!strcmp(row, "name")) edit(E_TEXT, _("Name of the network"), net.name, net_name_set);
    else if (!strcmp(row, "url")) edit(E_TEXT, _("Address of the playlist"), net.url[0] ? net.url : "http://", net_url_set);
    else if (!strcmp(row, "streams")) {
        snprintf(t, sizeof(t), "%d", net.streams);
        edit(E_NUMBER, _("Streams at the same time, 0: any number"), net.streams ? t : "", net_streams_set);
    } else if (!strcmp(row, "list")) {
        lists_for_sat = 0;
        open_page(P_LISTS, NULL);
    } else if (!strcmp(row, "tuners")) {
        if (tvhconf_loaded()) open_page(P_TUNERS, NULL);
    } else if (!strcmp(row, "save")) net_save();
    else if (!strcmp(row, "delete")) net_delete();
    return 1;
}

/* ---------------- the lists of transponders ---------------- */

static int by_val(const void *a, const void *b) {
    return strcasecmp(jstr(*(const cJSON *const *) a, "val"), jstr(*(const cJSON *const *) b, "val"));
}

static void fill_lists(void) {
    const cJSON *l = jget(lists, "entries"), *e;
    int n = cJSON_GetArraySize(l), i = 0;
    const cJSON **s = calloc((size_t) n + 1, sizeof(*s));
    const char *has = lists_for_sat ? sat.list : net.list;
    char id[16];
    server_row("none", _("None"), NULL, NULL, NULL, has[0] ? "" : _("chosen"), ST_NONE, 0);
    if (!s) return;
    cJSON_ArrayForEach(e, l) s[i++] = e;
    qsort(s, (size_t) n, sizeof(*s), by_val);
    for (i = 0; i < n; i++) {
        int at = 0;
        cJSON_ArrayForEach(e, l) {
            if (e == s[i]) break;
            at++;
        }
        snprintf(id, sizeof(id), "l%d", at);
        server_row(id, jstr(s[i], "val"), NULL, NULL, NULL, !strcmp(jstr(s[i], "key"), has) ? _("chosen") : "", ST_NONE, 0);
    }
    free(s);
}

static int lists_key(int key, const char *row) {
    if (key != KEY_OK && key != KEY_BACK && key != KEY_LEFT) return 0;
    if (key == KEY_OK) {
        const cJSON *e = row[0] == 'l' ? cJSON_GetArrayItem(jget(lists, "entries"), atoi(row + 1)) : NULL;
        char *k = lists_for_sat ? sat.list : net.list, *nm = lists_for_sat ? sat.list_name : net.list_name;
        snprintf(k, sizeof(net.list), "%s", jstr(e, "key"));
        snprintf(nm, sizeof(net.list_name), "%s", jstr(e, "val"));
        net.typed = 1;
    }
    open_page(lists_for_sat ? P_SAT : P_NET, "list");
    return 1;
}

/* ---------------- what receives a network ---------------- */

static int chosen_first(const void *a, const void *b) {
    int x = *(const int *) a, y = *(const int *) b;
    const tvhconf_place *p = tvhconf_get(x), *r = tvhconf_get(y);
    int hp = tvhconf_has(p, net.uuid), hr = tvhconf_has(r, net.uuid);
    if (hp != hr) return hr - hp;
    if (!p->satconf[0] != !r->satconf[0]) return p->satconf[0] ? 1 : -1; /* positions of large lists come last */
    int ep = !cJSON_GetArraySize(p->nets), er = !cJSON_GetArraySize(r->nets);
    return ep != er ? er - ep : x - y;
}

static void place_nets(const tvhconf_place *p, char *out, size_t n) {
    const cJSON *e;
    out[0] = 0;
    cJSON_ArrayForEach(e, p->nets) {
        size_t l = strlen(out);
        const char *nm = cJSON_IsString(e) ? net_name_of(e->valuestring) : "";
        if (nm[0] && l + 3 < n) snprintf(out + l, n - l, "%s%s", l ? ", " : "", nm);
    }
}

static void fill_tuners(void) {
    int n = 0, *s = calloc((size_t) tvhconf_count() + 1, sizeof(int));
    char id[16], b[48];
    if (!s || !tvhconf_loaded()) {
        free(s);
        return;
    }
    for (int i = 0; i < tvhconf_count(); i++)
        if (tvhconf_fits(tvhconf_get(i), KINDS[net.kind].cls)) s[n++] = i;
    qsort(s, (size_t) n, sizeof(int), chosen_first);
    for (int i = 0; i < n; i++) {
        const tvhconf_place *p = tvhconf_get(s[i]);
        int has = tvhconf_has(p, net.uuid);
        snprintf(id, sizeof(id), "t%d", s[i]);
        place_nets(p, b, sizeof(b));
        server_row(id, tuner_text(p), p->name, NULL, b, has ? _("yes") : "", has ? ST_OK : p->enabled ? ST_NONE : ST_OFF, 0);
    }
    if (!n) snprintf(wrong, sizeof(wrong), "%s", _("tvheadend has no enabled tuner for this kind of network"));
    free(s);
}

static void on_assigned(void *user, const char *err) {
    (void) user;
    if (cur == P_NONE) return;
    if (err) {
        work[0] = 0;
        refused(_("This was not changed"), err);
        load_conf(); /* (as the server has it) */
    } else {
        working("");
    }
}

static int asked_place;

static void assign(int i, int on) {
    working(on ? _("The network is being added\xE2\x80\xA6") : _("The network is being taken away\xE2\x80\xA6"));
    tvhconf_assign(i, net.uuid, on, on_assigned, NULL);
}

static void on_other_place(void *user, int i) {
    (void) user;
    if (i == 1 && cur == P_TUNERS) assign(asked_place, 1);
}

/* the stored place of the dish for a longitude, NULL = none */
static const dish_place *dish_place_at(int pos) {
    const dish_place *l, *best = NULL;
    int n = dish_places(&l);
    for (int i = 0; i < n; i++)
        if (same_pos(pos_of_lon(l[i].lon), pos) && (!best || abs(pos_of_lon(l[i].lon) - pos) < abs(pos_of_lon(best->lon) - pos)))
            best = &l[i];
    return best;
}

static void on_copied(void *user, const char *err) {
    (void) user;
    if (cur == P_NONE) return;
    work[0] = 0;
    if (err) {
        new_place[0] = 0;
        refused(_("The position was not set up"), err);
    } else {
        server_note(_("The position is set up"));
    }
    load_conf();
}

static void on_copy(void *user, int i) {
    (void) user;
    const dish_place *d = dish_place_at(net.pos);
    if (i || cur != P_TUNERS || !d) return;
    char nm[200];
    position_name(tvhconf_get(asked_place), net.name, nm, sizeof(nm));
    working(_("The position is being set up\xE2\x80\xA6"));
    snprintf(new_place, sizeof(new_place), "%s", nm);
    tvhconf_copy(asked_place, nm, net.uuid, d->slot, d->lon, on_copied, NULL);
}

static void copy_ask(int i) {
    const tvhconf_place *p = tvhconf_get(i);
    const dish_place *d = dish_place_at(net.pos);
    char t[200], x[500], b[24];
    const char *a[] = {_("Set it up"), _("Cancel")};
    if (!d) {
        server_note(_("The positioner has no stored place for this satellite yet. \"New satellite\" on the page of the dish makes one"));
        return;
    }
    asked_place = i;
    pos_text(net.pos, b, sizeof(b));
    snprintf(t, sizeof(t), _("A new position for %s"), net.name);
    snprintf(x, sizeof(x), _("Switch, LNB and rotor as for \"%s\" of %s. The rotor turns the dish to the stored place %d (%s) for it."), p->name,
             p->tuner, d->slot, b);
    choice_open_text(t, x, a, 2, 0, on_copy, NULL);
}

static int can_copy(int i) {
    const tvhconf_place *p = tvhconf_get(i);
    return p && p->satconf[0] && p->rotor && net.kind == K_SAT && dish_configured();
}

static int tuners_key(int key, const char *row) {
    int i = row[0] == 't' ? atoi(row + 1) : -1;
    const tvhconf_place *p = tvhconf_get(i);
    if (key == KEY_BACK || key == KEY_LEFT) {
        if (net.made) server_networks(net.uuid);
        else open_page(P_NET, "tuners");
        return 1;
    }
    if (!p) return 0;
    if (key == KEY_GREEN && can_copy(i)) {
        copy_ask(i);
        return 1;
    }
    if (key != KEY_OK) return 0;
    int on = !tvhconf_has(p, net.uuid);
    if (on && p->rotor && p->slot >= 0 && !isnan(p->lon) && net.pos != NO_POS && !same_pos(pos_of_lon(p->lon), net.pos)) {
        char x[300], a[24], b[24];
        const char *l[] = {_("Cancel"), _("Add it all the same")};
        asked_place = i;
        dish_lon_text(p->lon, a, sizeof(a));
        pos_text(net.pos, b, sizeof(b));
        snprintf(x, sizeof(x), _("The rotor turns the dish to %s for this position, but the network is at %s."), a, b);
        choice_open_text(_("Another satellite"), x, l, 2, 0, on_other_place, NULL);
        return 1;
    }
    assign(i, on);
    return 1;
}

/* ---------------- the stored places ---------------- */

static void row_of_slot(int slot, char *out, size_t n) { snprintf(out, n, "s%d", slot); }

static void counts_text(int x, int y, char *out, size_t n) { snprintf(out, n, "%d / %d", x, y); }

static void fill_places(void) {
    const dish_place *l;
    int n = dish_places(&l);
    char id[16], lon[24], no[16], xy[32], t[160];
    server_row("new", _("New satellite\xE2\x80\xA6"), NULL, NULL, NULL, NULL, ST_NONE, 1);
    if (have_gone) {
        snprintf(t, sizeof(t), _("Put back the deleted place %d, %s"), gone.slot, gone.name);
        server_row("undo", t, NULL, NULL, NULL, NULL, ST_NONE, 1);
    }
    for (int i = 0; i < n; i++) {
        row_of_slot(l[i].slot, id, sizeof(id));
        pos_text(pos_of_lon(l[i].lon), lon, sizeof(lon));
        snprintf(no, sizeof(no), "%d", l[i].slot);
        counts_text(l[i].x, l[i].y, xy, sizeof(xy));
        int here = stands_on(&l[i]);
        server_row(id, l[i].name, lon, no, xy, here ? _("here") : "", here ? ST_OK : ST_NONE, 0);
    }
}

static void on_dish_done(void *user, const char *err) {
    if (cur == P_NONE) return;
    work[0] = 0;
    server_note(err ? err : (const char *) user);
    changed(NULL);
}

static int may_store(void) {
    const dish_state *d = dish_get();
    if (!d->known || d->failed) server_note(_("The positioner does not answer"));
    else if (!dish_places_read()) server_note(_("The stored places are being read"));
    else if (d->turning) server_note(_("Wait until the dish stands still"));
    else if (d->uncertain) server_note(_("The positioner is not sure any more where the dish stands: realign it on its own page first"));
    else return 1;
    return 0;
}

/* a place gets the counts of the dish; one that is in use keeps the angles of its polariser */
static void store_here(int slot, const char *name, double lon, dish_cb cb, void *user) {
    const dish_place *p = dish_place_of(slot);
    char nm[DISH_NAME_MAX + 1];
    short_name(name, nm);
    if (p) {
        dish_place at = *p;
        at.x = dish_get()->x;
        at.y = dish_get()->y;
        dish_store(slot, nm, lon, &at, cb, user);
    } else {
        dish_store(slot, nm, lon, NULL, cb, user);
    }
}

/* the dish stands so far from the place that it can hardly be meant */
static int is_far(const dish_place *p) {
    const dish_state *d = dish_get();
    return abs(d->x - p->x) > FAR || abs(d->y - p->y) > FAR;
}

static void old_and_new(const dish_place *p, char *out, size_t n) {
    const dish_state *d = dish_get();
    char lon[24], a[32], b[32];
    pos_text(pos_of_lon(p->lon), lon, sizeof(lon));
    counts_text(p->x, p->y, a, sizeof(a));
    counts_text(d->x, d->y, b, sizeof(b));
    snprintf(out, n, _("Place %d, %s (%s)\nSo far: %s\nNow: %s"), p->slot, p->name, lon, a, b);
    if (is_far(p)) {
        size_t l = strlen(out);
        snprintf(out + l, n - l, "\n%s", _("The dish stands far away from it."));
    }
}

static int asked_slot;

static void on_overwrite(void *user, int i) {
    (void) user;
    const dish_place *p = dish_place_of(asked_slot);
    if (i != 1 || cur == P_NONE || !p || !may_store()) return;
    working(_("The place is being stored\xE2\x80\xA6"));
    store_here(asked_slot, p->name, NAN, on_dish_done, (void *) _("The place is stored"));
}

static void overwrite_ask(int slot) {
    const dish_place *p = dish_place_of(slot);
    char x[300];
    const char *l[] = {_("Cancel"), _("Store it")};
    if (!p || !may_store()) return;
    asked_slot = slot;
    old_and_new(p, x, sizeof(x));
    choice_open_text(_("Store where the dish stands now?"), x, l, 2, !is_far(p), on_overwrite, NULL);
}

static void on_going(void *user, const char *err) {
    (void) user;
    if (err && cur != P_NONE) server_note(err);
}

/* the dish is about to leave the place it stands on */
static void leaves_for(int slot) {
    const dish_place *l;
    int n = dish_places(&l), from = -1;
    for (int i = 0; i < n; i++)
        if (stands_on(&l[i])) from = l[i].slot;
    if (from != slot) astray = 1;
}

/* once the dish stays where it was turned to */
static void astray_note(const char *first) {
    char t[400];
    if (astray)
        snprintf(t, sizeof(t), "%s%s%s", first, first[0] ? ". " : "",
                 _("tvheadend does not know of this turn. Without a signal, tune another satellite once"));
    else snprintf(t, sizeof(t), "%s", first);
    if (t[0]) server_note(t);
    astray = 0;
}

static void on_turn(void *user, int i) {
    (void) user;
    (void) i;
    if (cur != P_PLACES) return;
    leaves_for(asked_slot);
    dish_goto_slot(asked_slot, on_going, NULL);
    adj.slot = asked_slot;
    adj.for_sat = 0;
    open_page(P_ADJUST, NULL);
}

static void place_renamed(const char *t) {
    const dish_place *p = dish_place_of(asked_slot);
    char nm[DISH_NAME_MAX + 1];
    if (!p || !t[0]) return;
    dish_place at = *p;
    short_name(t, nm);
    working(_("The place is being stored\xE2\x80\xA6"));
    dish_store(asked_slot, nm, NAN, &at, on_dish_done, (void *) _("The place is renamed"));
}

static void on_place_deleted(void *user, const char *err) {
    if (!err) have_gone = 1;
    on_dish_done(user, err);
}

static void on_place_delete_sure(void *user, int i) {
    (void) user;
    const dish_place *p = dish_place_of(asked_slot);
    if (i != 1 || cur != P_PLACES || !p) return;
    const dish_place *l;
    int n = dish_places(&l);
    gone = *p;
    have_gone = 0;
    for (int k = 0; k < n; k++) /* the selection goes to its neighbour */
        if (l[k].slot == asked_slot && n > 1) row_of_slot(l[k + 1 < n ? k + 1 : k - 1].slot, at_row, sizeof(at_row));
    working(_("The place is being deleted\xE2\x80\xA6"));
    dish_delete(asked_slot, on_place_deleted, (void *) _("The place is deleted. The row at the top puts it back until this page is closed"));
}

static void on_place_delete(void *user, int i) {
    (void) user;
    const dish_place *p = dish_place_of(asked_slot);
    char t[160], b[160], x[200], xy[32];
    if (i != 0 || cur != P_PLACES || !p) return;
    counts_text(p->x, p->y, xy, sizeof(xy));
    snprintf(t, sizeof(t), _("Really delete place %d?"), p->slot);
    snprintf(x, sizeof(x), _("%s, counts %s"), p->name, xy);
    snprintf(b, sizeof(b), _("Delete %s for good"), p->name);
    const char *l[] = {_("Cancel"), b};
    choice_open_text(t, x, l, 2, 0, on_place_delete_sure, NULL);
}

static void place_delete_ask(void) {
    const dish_place *p = dish_place_of(asked_slot);
    char t[160], x[500] = "", names[300] = "", lon[24];
    const char *l[] = {_("Delete the place\xE2\x80\xA6"), _("Cancel")};
    if (!p) return;
    for (int i = 0; i < tvhconf_count(); i++) {
        const tvhconf_place *q = tvhconf_get(i);
        size_t k = strlen(names);
        if (q->rotor && q->slot == p->slot && cJSON_GetArraySize(q->nets) && k + 4 < sizeof(names))
            snprintf(names + k, sizeof(names) - k, "%s%s", k ? ", " : "", q->name);
    }
    if (names[0]) snprintf(x, sizeof(x), _("tvheadend turns the dish to it for: %s. Without the place there is no reception there."), names);
    else if (tvhconf_loaded()) snprintf(x, sizeof(x), "%s", _("No position of tvheadend uses it."));
    else snprintf(x, sizeof(x), "%s", _("Whether tvheadend uses it is not known."));
    pos_text(pos_of_lon(p->lon), lon, sizeof(lon));
    snprintf(t, sizeof(t), _("Delete place %d, %s (%s)?"), p->slot, p->name, lon);
    choice_open_text(t, x, l, 2, 1, on_place_delete, NULL);
}

static void on_place_menu(void *user, int i) {
    (void) user;
    const dish_place *p = dish_place_of(asked_slot);
    char t[160];
    const char *a[] = {_("Turn the dish")};
    if (cur != P_PLACES || !p) return;
    switch (i) {
    case 0:
        snprintf(t, sizeof(t), _("Turn the dish to %s?"), p->name);
        server_ask(t, _("What is received through the dish ends, everything else goes on."), a, 1, 0, on_turn, NULL);
        break;
    case 1: overwrite_ask(asked_slot); break;
    case 2: edit(E_TEXT, _("Name of the place, up to 15 characters"), p->name, place_renamed); break;
    case 3: place_delete_ask(); break;
    default: break;
    }
}

static void sat_begin(void);

static int places_key(int key, const char *row) {
    if (key == KEY_BACK || key == KEY_LEFT) {
        server_dish();
        return 1;
    }
    if (key != KEY_OK) return 0;
    if (!strcmp(row, "new")) sat_begin();
    else if (!strcmp(row, "undo")) {
        dish_place at = gone;
        if (dish_place_of(gone.slot)) server_note(_("There is another place with this number now"));
        else {
            have_gone = 0;
            row_of_slot(gone.slot, at_row, sizeof(at_row));
            working(_("The place is being stored\xE2\x80\xA6"));
            dish_store(at.slot, at.name, at.lon, &at, on_dish_done, (void *) _("The place is there again"));
        }
    } else if (row[0] == 's') {
        const dish_place *p = dish_place_of(atoi(row + 1));
        const char *l[] = {_("Turn the dish there, and adjust it"), _("Store where the dish stands now"), _("Rename"), _("Delete\xE2\x80\xA6")};
        if (!p) return 1;
        asked_slot = p->slot;
        choice_open(p->name, l, 4, -1, 0, on_place_menu, NULL);
    }
    return 1;
}

/* ---------------- adjusting the dish ---------------- */

/* the network for the live spectrum: the one received through this place, else (own = 0) any with the rotor - only its
 * LNB and its switch matter, for the live view leaves the dish where it stands */
static const char *net_for_live(int *own) {
    int at = -1, near = -1;
    if (adj.for_sat) near = place_by_node(sat.like);
    for (int i = 0; i < tvhconf_count(); i++) {
        const tvhconf_place *p = tvhconf_get(i);
        if (!p->rotor || !p->enabled || !cJSON_GetArraySize(p->nets) || strcmp(p->kind, "dvbs")) continue;
        if (!adj.for_sat && p->slot == adj.slot) at = i;
        if (near < 0) near = i;
    }
    *own = at >= 0;
    return first_net(tvhconf_get(at >= 0 ? at : near));
}

static void on_live(void *user, int i) {
    (void) user;
    (void) i;
    int own;
    const char *id = net_for_live(&own);
    if (cur != P_ADJUST || !id[0]) return;
    astray = 0;
    spectrum_turn(id, net_name_of(id), own);
}

static void live_ask(void) {
    const char *a[] = {_("Start the live view")};
    int own;
    if (!net_for_live(&own)[0]) {
        server_note(tvhconf_loaded() ? _("tvheadend has no network with a rotor: the spectrum needs one") : conf_wait());
        return;
    }
    server_ask(_("Live spectrum"),
               own ? _("It takes a tuner, and a second one for the C/N. The arrows go on turning the dish.")
                   : _("It takes a tuner. The arrows go on turning the dish."), a, 1, 1, on_live, NULL);
}

static void sat_finish_ask(void);

static int adjust_key(int key) {
    int east = key == KEY_LEFT ? 1 : key == KEY_RIGHT ? -1 : 0, north = key == KEY_UP ? 1 : key == KEY_DOWN ? -1 : 0;
    if (east || north) {
        dish_step(east, north, on_going, NULL);
        return 1;
    }
    switch (key) {
    case KEY_OK:
        if (adj.for_sat) sat_finish_ask();
        else overwrite_ask(adj.slot);
        break;
    case KEY_RED: dish_stop(on_going, NULL); break;
    case KEY_YELLOW:
        dish_step_next();
        changed(NULL);
        break;
    case KEY_BLUE:
        if (server_can_scan_blind()) live_ask();
        break;
    case KEY_BACK: {
        char id[16];
        row_of_slot(adj.slot, id, sizeof(id));
        open_page(adj.for_sat ? P_SAT : P_PLACES, adj.for_sat ? "turn" : id);
        astray_note("");
        break;
    }
    default: break;
    }
    return 1;
}

/* ---------------- a new satellite ---------------- */

/* the number for a new place: the one of this satellite, else a free one between those of its neighbours in the sky.
 * An even one is preferred: for these the positioner turns the polariser to H/V, for odd ones to L/R */
static int slot_for(int pos) {
    const dish_place *l, *e = NULL, *w = NULL, *same = dish_place_at(pos);
    int n = dish_places(&l);
    if (!dish_places_read()) return -1; /* (which are free is not known) */
    if (same) return same->slot;
    for (int i = 0; i < n; i++) {
        int p = pos_of_lon(l[i].lon);
        if (p == NO_POS) continue;
        if (p > pos && (!e || p < pos_of_lon(e->lon))) e = &l[i];
        if (p < pos && (!w || p > pos_of_lon(w->lon))) w = &l[i];
    }
    int a = e ? e->slot : w ? w->slot : 0, b = e && w ? w->slot : DISH_SLOTS;
    if (a > b) {
        int t = a;
        a = b;
        b = t;
    }
    for (int odd = 0; odd < 2; odd++)
        for (int s = a + 1; s < b; s++)
            if (s % 2 == odd && !dish_place_of(s)) return s;
    for (int odd = 0; odd < 2; odd++)
        for (int s = odd ? 1 : 2; s < DISH_SLOTS; s += 2)
            if (!dish_place_of(s)) return s;
    return -1;
}

static int can_be_like(const tvhconf_place *p) {
    return p->satconf[0] && p->rotor && p->enabled && !strcmp(p->kind, "dvbs") && cJSON_GetArraySize(p->nets);
}

static const cJSON *net_at(int pos) {
    const cJSON *e, *best = NULL;
    int d = SAME + 1;
    cJSON_ArrayForEach(e, jget(nets, "entries")) {
        int p = pos_of(jstr(e, "orbital_pos"));
        if (strcmp(jstr(e, "class"), KINDS[K_SAT].cls) || p == NO_POS || abs(p - pos) >= d) continue;
        d = abs(p - pos);
        best = e;
    }
    return best;
}

/* what was not typed is proposed anew */
static void sat_propose(void) {
    char t[24];
    if (sat.pos == NO_POS) return;
    if (!sat.own_name) {
        pos_name(sat.pos, t, sizeof(t));
        snprintf(sat.name, sizeof(sat.name), "%s", t);
    }
    if (!sat.own_slot) sat.slot = slot_for(sat.pos);
    if (!sat.own_make) sat.make = !net_at(sat.pos);
    if (sat.own_like || !tvhconf_loaded()) return;
    int best = -1;
    for (int i = 0; i < tvhconf_count(); i++) {
        const tvhconf_place *p = tvhconf_get(i), *q = tvhconf_get(best);
        if (!can_be_like(p) || isnan(p->lon)) continue;
        if (!q || abs(pos_of_lon(p->lon) - sat.pos) < abs(pos_of_lon(q->lon) - sat.pos)) best = i;
    }
    snprintf(sat.like, sizeof(sat.like), "%s", best >= 0 ? tvhconf_get(best)->node : "");
}

static void sat_begin(void) {
    memset(&sat, 0, sizeof(sat));
    sat.pos = NO_POS;
    sat.slot = -1;
    sat.make = 1;
    cJSON_Delete(lists);
    lists = NULL;
    open_page(P_SAT, "pos");
}

static void sat_pos_set(int pos) {
    sat.pos = pos;
    sat.list[0] = sat.list_name[0] = sat.net[0] = 0;
    sat_propose();
    load_lists(K_SAT, pos);
}
static void sat_name_set(const char *t) {
    snprintf(sat.name, sizeof(sat.name), "%s", t);
    sat.own_name = t[0] != 0;
    sat_propose();
}
static void sat_slot_set(const char *t) {
    int s = atoi(t);
    if (!t[0]) return;
    if (s >= DISH_SLOTS) {
        server_note(_("The positioner has the places 0 to 255"));
        return;
    }
    sat.slot = s;
    sat.own_slot = 1;
}

static void fill_sat(void) {
    char t[200], b[24];
    const dish_place *p = dish_place_of(sat.slot);
    const tvhconf_place *like = tvhconf_get(place_by_node(sat.like));
    pos_text(sat.pos, b, sizeof(b));
    server_row("pos", _("Orbital position"), b, NULL, NULL, NULL, ST_NONE, 0);
    server_row("name", _("Name"), sat.name[0] ? sat.name : "\xE2\x80\x94", NULL, NULL, NULL, ST_NONE, 0);
    if (sat.slot < 0 || !dish_places_read()) snprintf(t, sizeof(t), "\xE2\x80\x94");
    else if (p) snprintf(t, sizeof(t), _("%d, in use: %s"), sat.slot, p->name);
    else snprintf(t, sizeof(t), _("%d, free"), sat.slot);
    server_row("slot", _("Place of the positioner"), t, NULL, NULL, NULL, p ? ST_WARN : ST_NONE, 0);
    server_row("make", _("Network in tvheadend"), sat.make ? _("create it") : _("none, only the place"), NULL, NULL, NULL,
               sat.make && sat.pos != NO_POS && net_at(sat.pos) ? ST_WARN : ST_NONE, 0);
    if (sat.make) {
        if (like) place_text(like, t, sizeof(t));
        else snprintf(t, sizeof(t), "%s", tvhconf_loaded() ? _("nothing: choose the tuner afterwards") : conf_wait());
        server_row("like", _("Tuner set up like"), t, NULL, NULL, NULL, ST_NONE, 0);
        if (have_lists()) server_row("list", _("List of transponders"), sat.list[0] ? sat.list_name : _("none"), NULL, NULL, NULL, ST_NONE, 0);
    }
    server_row("turn", _("Turn the dish there"), NULL, NULL, NULL, NULL, ST_NONE, 1);
    server_row("here", _("The dish stands there already"), NULL, NULL, NULL, NULL, ST_NONE, 1);
}

static int sat_complete(void) {
    if (sat.pos == NO_POS) server_note(_("Enter the orbital position first"));
    else if (!dish_places_read()) server_note(dish_get()->failed || !dish_get()->known ? _("The positioner does not answer") : _("The stored places are being read"));
    else if (sat.slot < 0) server_note(_("All places of the positioner are in use: choose one of them"));
    else if (!sat.name[0]) server_note(_("Enter a name first"));
    else return 1;
    return 0;
}

static void sat_adjust(void) {
    adj.slot = sat.slot;
    adj.for_sat = 1;
    open_page(P_ADJUST, NULL);
}

static void on_sat_turn(void *user, int i) {
    (void) user;
    (void) i;
    if (cur != P_SAT || sat.pos == NO_POS) return;
    leaves_for(-1);
    dish_goto_lon(sat.pos / 10.0, on_going, NULL);
    sat_adjust();
}

static int sat_key(int key, const char *row) {
    int ok = key == KEY_OK, d = key == KEY_LEFT ? -1 : key == KEY_RIGHT ? 1 : 0;
    char t[200], b[24];
    const char *a[] = {_("Turn the dish")};
    if (key == KEY_BACK) {
        open_page(P_PLACES, "new");
        return 1;
    }
    if (!strcmp(row, "pos") && KEY_IS_DIGIT(key)) {
        edit_pos(NO_POS, sat_pos_set);
        edited(osk_key(&ed.kb, key));
        return 1;
    }
    if (!ok && !d) return 0;
    if (!strcmp(row, "make")) {
        sat.make = !sat.make;
        sat.own_make = 1;
        changed(NULL);
    } else if (!strcmp(row, "slot") && d) {
        if (sat.slot + d >= 0 && sat.slot + d < DISH_SLOTS) sat.slot += d;
        sat.own_slot = 1;
        changed(NULL);
    } else if (!ok) return 1;
    else if (!strcmp(row, "pos")) edit_pos(sat.pos, sat_pos_set);
    else if (!strcmp(row, "name")) edit(E_TEXT, _("Name of the network and of the place"), sat.name, sat_name_set);
    else if (!strcmp(row, "slot")) edit(E_NUMBER, _("Number of the place, 0 to 255"), "", sat_slot_set);
    else if (!strcmp(row, "like")) {
        if (tvhconf_loaded()) open_page(P_LIKE, sat.like);
    } else if (!strcmp(row, "list")) {
        lists_for_sat = 1;
        open_page(P_LISTS, NULL);
    } else if (!sat_complete()) return 1;
    else if (!strcmp(row, "here")) sat_adjust();
    else if (!strcmp(row, "turn")) {
        pos_text(sat.pos, b, sizeof(b));
        snprintf(t, sizeof(t), _("Turn the dish to %s?"), b);
        server_ask(t, _("The positioner works the counts out from the stored places next to it. What is received through the dish ends, everything else goes on."), a, 1, 0,
                   on_sat_turn, NULL);
    }
    return 1;
}

/* ---- the position to copy ---- */

static int from_east(const void *a, const void *b) {
    double x = tvhconf_get(*(const int *) a)->lon, y = tvhconf_get(*(const int *) b)->lon;
    return x > y ? -1 : x < y;
}

static void fill_like(void) {
    int n = 0, *s = calloc((size_t) tvhconf_count() + 1, sizeof(int));
    char lon[24], no[16];
    if (!s) return;
    server_row("none", _("Nothing: choose the tuner afterwards"), NULL, NULL, NULL, sat.like[0] ? "" : _("chosen"), ST_NONE, 0);
    for (int i = 0; i < tvhconf_count(); i++)
        if (can_be_like(tvhconf_get(i)) && !isnan(tvhconf_get(i)->lon)) s[n++] = i;
    qsort(s, (size_t) n, sizeof(int), from_east);
    for (int i = 0; i < n; i++) {
        const tvhconf_place *p = tvhconf_get(s[i]);
        dish_lon_text(p->lon, lon, sizeof(lon));
        snprintf(no, sizeof(no), "%d", p->slot);
        server_row(p->node, p->name, tuner_text(p), p->slot >= 0 ? no : "", lon, !strcmp(p->node, sat.like) ? _("chosen") : "", ST_NONE, 0);
    }
    free(s);
}

static int like_key(int key, const char *row) {
    if (key != KEY_OK && key != KEY_BACK && key != KEY_LEFT) return 0;
    if (key == KEY_OK) {
        snprintf(sat.like, sizeof(sat.like), "%s", strcmp(row, "none") ? row : "");
        sat.own_like = 1;
    }
    open_page(P_SAT, "like");
    return 1;
}

/* ---- the last step: the place, the network, the position, one after the other ---- */

static struct {
    unsigned gen; /* the opening it belongs to: it goes on when the page is closed, but shows nothing any more */
    sat_form s;
    char net[40], done[400];
} fin;

static int fin_seen(void) { return cur != P_NONE && gen == fin.gen; }

/* one of the steps that are done */
static void fin_line(const char *s) {
    size_t l = strlen(fin.done);
    snprintf(fin.done + l, sizeof(fin.done) - l, "%s%s", l ? "\n" : "", s);
}

static void on_read(void *user, int i) {
    (void) user;
    (void) i;
}

static void fin_failed(const char *what, const char *err) {
    char t[700], e[300];
    const char *l[] = {_("OK")};
    snprintf(e, sizeof(e), "%s: %s", what, !strcmp(err, "refused") || !strcmp(err, "unknown") ? _("tvheadend refuses it")
                                           : !strcmp(err, "noaccess") || !strcmp(err, "offline") ? server_failure(err) : err);
    mt_log("[setup] new satellite: %s", e);
    if (!fin_seen()) return;
    work[0] = 0;
    snprintf(t, sizeof(t), "%s%s%s", fin.done, fin.done[0] ? "\n" : "", e);
    choice_open_text(_("Not everything was set up"), t, l, 1, 0, on_read, NULL);
    changed(NULL);
}

static void on_fin(void *user, int i) {
    (void) user;
    if (!server_visible()) return;
    if (i) {
        astray_note("");
        return;
    }
    astray = 0;
    spectrum_open(fin.net, fin.s.name, "rotor", 0, 0);
    spectrum_scan();
}

static void fin_all(void) {
    char id[16];
    mt_log("[setup] new satellite: %s is set up", fin.s.name);
    if (!fin_seen()) return;
    work[0] = 0;
    if (!fin.net[0]) { /* only the place */
        row_of_slot(fin.s.slot, id, sizeof(id));
        open_page(P_PLACES, id);
        server_note(_("The place is stored"));
        return;
    }
    if (!fin.s.like[0]) { /* the tuner is chosen by hand */
        memset(&net, 0, sizeof(net));
        snprintf(net.uuid, sizeof(net.uuid), "%s", fin.net);
        snprintf(net.name, sizeof(net.name), "%s", fin.s.name);
        net.kind = K_SAT;
        net.pos = fin.s.pos;
        net.enabled = net.made = 1;
        load_nets();
        open_page(P_TUNERS, NULL);
        server_note(_("The place is stored and the network created. Choose what receives it"));
        return;
    }
    server_networks(fin.net);
    if (!server_can_scan_blind()) {
        astray_note(_("The satellite is set up"));
        return;
    }
    const char *l[] = {_("Start a blind scan"), _("Later")};
    choice_open_text(_("The satellite is set up"), _("A blind scan finds its transponders."), l, 2, 0, on_fin, NULL);
}

static void fin_working(const char *what) {
    if (fin_seen()) working(what);
}

static void on_fin_copied(void *user, const char *err) {
    (void) user;
    if (err) fin_failed(_("The position of the tuner was not set up"), err);
    else fin_all();
}

static void fin_position(void);

static void on_fin_net(void *user, const cJSON *j, const char *err) {
    (void) user;
    if (err) {
        fin_failed(_("The network was not created"), err);
        return;
    }
    snprintf(fin.net, sizeof(fin.net), "%s", jstr(j, "uuid"));
    if (fin_seen()) snprintf(sat.net, sizeof(sat.net), "%s", fin.net);
    fin_position();
}

static void fin_position(void) {
    fin_line(_("The network is created."));
    if (!fin.s.like[0]) {
        fin_all();
        return;
    }
    int like = place_by_node(fin.s.like);
    if (like < 0) {
        fin_failed(_("The position of the tuner was not set up"), "refused");
        return;
    }
    fin_working(_("The position of the tuner is being set up\xE2\x80\xA6"));
    char nm[200];
    position_name(tvhconf_get(like), fin.s.name, nm, sizeof(nm));
    tvhconf_copy(like, nm, fin.net, fin.s.slot, fin.s.pos / 10.0, on_fin_copied, NULL);
}

static void on_fin_stored(void *user, const char *err) {
    (void) user;
    if (err) {
        fin_failed(_("The place was not stored"), err);
        return;
    }
    fin_line(_("The place is stored."));
    if (!fin.s.make) {
        fin_all();
        return;
    }
    if (fin.s.net[0]) { /* made by the try before */
        snprintf(fin.net, sizeof(fin.net), "%s", fin.s.net);
        fin_position();
        return;
    }
    /* how it scans and looks for new transponders as the network next to it does */
    static const char *const AS[] = {"autodiscovery", "submux_find", "pmt_find", "scrambled_ts_find", "unlisted_services", "skipinitscan",
                                     "idlescan", "sid_chnum", "ignore_chnum", "epgauto_default", "tsid_zero", "localtime", "charset"};
    const cJSON *e = net_by_uuid(first_net(tvhconf_get(place_by_node(fin.s.like))));
    cJSON *o = cJSON_CreateObject();
    char p[24], *s;
    cJSON_AddBoolToObject(o, "enabled", 1);
    cJSON_AddStringToObject(o, "networkname", fin.s.name);
    pos_plain(fin.s.pos, p, sizeof(p));
    cJSON_AddStringToObject(o, "orbital_pos", p);
    if (fin.s.list[0]) cJSON_AddStringToObject(o, "scanfile", fin.s.list);
    for (size_t i = 0; e && i < sizeof(AS) / sizeof(AS[0]); i++)
        if (jget(e, AS[i])) cJSON_AddItemToObject(o, AS[i], cJSON_Duplicate(jget(e, AS[i]), 1));
    s = cJSON_PrintUnformatted(o);
    fin_working(_("The network is being created\xE2\x80\xA6"));
    tvhapi_post("mpegts/network/create", on_fin_net, NULL, "class", KINDS[K_SAT].cls, "conf", s, NULL);
    free(s);
    cJSON_Delete(o);
}

static void on_finish(void *user, int i) {
    (void) user;
    if (i != 1 || cur != P_ADJUST || !adj.for_sat || !may_store()) return;
    memset(&fin, 0, sizeof(fin));
    fin.gen = gen;
    fin.s = sat;
    if (!sat.make) fin.s.like[0] = 0;
    working(_("The place is being stored\xE2\x80\xA6"));
    const dish_place *p = dish_place_of(sat.slot);
    store_here(sat.slot, p && !sat.own_name ? p->name : sat.name, sat.pos / 10.0, on_fin_stored, NULL);
}

static void sat_finish_ask(void) {
    const dish_state *d = dish_get();
    const dish_place *p = dish_place_of(sat.slot);
    const tvhconf_place *like = tvhconf_get(place_by_node(sat.like));
    char x[900], a[300], c[32], b[24], t[200];
    const char *l[] = {_("Cancel"), sat.make ? _("Store and set up") : _("Store it")};
    if (!may_store()) return;
    pos_text(sat.pos, b, sizeof(b));
    counts_text(d->x, d->y, c, sizeof(c));
    if (p) { /* the place in use is overwritten */
        old_and_new(p, x, sizeof(x));
        if (sat.own_name) {
            size_t n = strlen(x);
            snprintf(x + n, sizeof(x) - n, "\n");
            snprintf(x + n + 1, sizeof(x) - n - 1, _("New name: %s"), sat.name);
        }
    }
    else snprintf(x, sizeof(x), _("Place %d (new): %s, counts %s"), sat.slot, b, c);
    if (sat.make) {
        size_t n = strlen(x);
        if (like) {
            place_text(like, t, sizeof(t));
            snprintf(a, sizeof(a), _("Tuner: a new position like %s"), t);
        } else {
            snprintf(a, sizeof(a), "%s", _("Tuner: chosen afterwards"));
        }
        snprintf(t, sizeof(t), sat.net[0] ? _("Network: %s (created already)") : _("Network: %s"), sat.name);
        snprintf(x + n, sizeof(x) - n, "\n%s\n%s", t, a);
    }
    choice_open_text(p ? _("This overwrites a stored place") : _("Set up the new satellite?"), x, l, 2, p ? 0 : 1, on_finish, NULL);
}

/* ---------------- the pages ---------------- */

static int with_dish(void) { return cur == P_PLACES || cur == P_ADJUST || cur == P_SAT || cur == P_TUNERS; }

static void open_page(page p, const char *row) {
    edit_end();
    wrong[0] = work[0] = 0;
    cur = p;
    if (with_dish()) dish_watch(DISH_ADJUST, 1); /* (before the page of the dish lets go of it) */
    server_setup(row);
    if (!with_dish()) dish_watch(DISH_ADJUST, 0);
}

/* what the pages need of tvheadend */
static void begin(void) {
    gen++;
    cJSON_Delete(nets);
    nets = NULL;
    memset(&net, 0, sizeof(net));
    net.pos = NO_POS;
    net.enabled = 1;
    load_nets();
}

void setup_new_network(void) {
    begin();
    cJSON_Delete(lists);
    lists = NULL;
    open_page(P_NET, "kind");
    tvhapi_call("mpegts/network/builders", on_builders, now(), NULL);
    load_conf();
}

void setup_network(const char *uuid) {
    begin();
    snprintf(net.uuid, sizeof(net.uuid), "%s", uuid);
    open_page(P_NET, "name");
    load_conf();
}

void setup_places(void) {
    begin();
    have_gone = 0;
    dish_reload();
    open_page(P_PLACES, NULL);
    load_conf();
}

void setup_init(skin_view *view, void (*keyboard)(char *out, size_t n)) {
    v = view;
    tv_keyboard = keyboard;
}

void setup_fill(void) {
    if (work[0]) return;
    switch (cur) {
    case P_NET: fill_net(); break;
    case P_LISTS: fill_lists(); break;
    case P_TUNERS: fill_tuners(); break;
    case P_PLACES: fill_places(); break;
    case P_SAT: fill_sat(); break;
    case P_LIKE: fill_like(); break;
    default: break;
    }
}

static void texts_places(const char *row, setup_frame *f) {
    const dish_state *d = dish_get();
    const dish_place *p = row[0] == 's' ? dish_place_of(atoi(row + 1)) : NULL;
    char xy[32], lon[24];
    if (d->failed) snprintf(f->d[2], sizeof(f->d[2]), "%s", _("The positioner does not answer"));
    else if (d->known) {
        counts_text(d->x, d->y, xy, sizeof(xy));
        dish_lon_text(d->lon, lon, sizeof(lon));
        snprintf(f->d[1], sizeof(f->d[1]), d->turning ? _("The dish turns: %s, counts %s") : _("The dish stands at %s, counts %s"), lon, xy);
        if (d->uncertain) snprintf(f->d[2], sizeof(f->d[2]), "%s", _("The positioner is not sure any more where the dish stands"));
    }
    if (!p) {
        if (!strcmp(row, "new"))
            snprintf(f->d[0], sizeof(f->d[0]), "%s", _("Turn the dish to a position in the sky, adjust it, store it, and set tvheadend up for it"));
        return;
    }
    for (int i = 0; i < tvhconf_count(); i++) {
        const tvhconf_place *q = tvhconf_get(i);
        char b[200];
        if (!q->rotor || q->slot != p->slot || !cJSON_GetArraySize(q->nets)) continue;
        place_text(q, b, sizeof(b));
        snprintf(f->d[0], sizeof(f->d[0]), _("tvheadend: %s"), b);
        return;
    }
    if (tvhconf_loaded()) snprintf(f->d[0], sizeof(f->d[0]), "%s", _("No position of tvheadend uses it."));
}

static void texts_adjust(setup_frame *f) {
    static char step[48];
    const dish_state *d = dish_get();
    const dish_place *p = dish_place_of(adj.slot);
    char a[32], b[32], c[24];
    f->dish = 1;
    if (adj.for_sat) pos_text(sat.pos, c, sizeof(c));
    else pos_text(p ? pos_of_lon(p->lon) : NO_POS, c, sizeof(c));
    snprintf(f->path, sizeof(f->path), "%s  \xC2\xB7  %s", _("Adjust the dish"), adj.for_sat || !p ? c : p->name);
    counts_text(d->x, d->y, a, sizeof(a));
    if (p && !adj.for_sat) {
        counts_text(p->x, p->y, b, sizeof(b));
        snprintf(f->d[1], sizeof(f->d[1]), _("Counts now %s, stored %s (difference %+d / %+d)"), a, b, d->x - p->x, d->y - p->y);
    } else {
        snprintf(f->d[1], sizeof(f->d[1]), _("Counts now %s"), a);
    }
    if (d->uncertain) snprintf(f->d[2], sizeof(f->d[2]), "%s", _("The positioner is not sure any more where the dish stands"));
    else if (d->known && dish_arrived() < 0) snprintf(f->d[2], sizeof(f->d[2]), "%s", _("The dish stopped before it was there"));
    else snprintf(f->d[2], sizeof(f->d[2]), "%s", _("Left turns it to the east, right to the west, up to the north, down to the south"));
    snprintf(step, sizeof(step), dish_step_size() == 1 ? _("Step: %d count") : _("Step: %d counts"), dish_step_size());
    f->ok = adj.for_sat && sat.make ? _("OK store and set up") : _("OK store");
    f->red = d->turning ? _("Stop") : "";
    f->yellow = step;
    f->blue = server_can_scan_blind() ? _("Live spectrum") : "";
}

void setup_texts(const char *row, setup_frame *f) {
    static const char *const NO_HEAD[5] = {"", "", "", "", ""};
    memset(f, 0, sizeof(*f));
    memcpy(f->head, NO_HEAD, sizeof(NO_HEAD));
    f->ok = f->red = f->green = f->yellow = f->blue = "";
    int form = cur == P_NET || cur == P_SAT;
    const tvhconf_place *p = cur == P_TUNERS && row[0] == 't' ? tvhconf_get(atoi(row + 1)) : NULL;
    char b[256];
    switch (cur) {
    case P_NET:
        snprintf(f->path, sizeof(f->path), "%s%s%s", net.uuid[0] ? _("Network") : _("New network"), net.uuid[0] ? "  \xC2\xB7  " : "",
                 net.uuid[0] ? net_name_of(net.uuid) : "");
        if (!strcmp(row, "list")) snprintf(f->d[0], sizeof(f->d[0]), "%s", _("The transponders tvheadend begins with; more are found by scans"));
        else if (!strcmp(row, "pos") && net.uuid[0]) snprintf(f->d[0], sizeof(f->d[0]), "%s", _("The transponders of the network move along"));
        break;
    case P_LISTS: snprintf(f->path, sizeof(f->path), "%s", _("List of transponders")); break;
    case P_TUNERS:
        snprintf(f->path, sizeof(f->path), "%s  \xC2\xB7  %s", _("Received through"), net.name);
        f->head[0] = _("Tuner");
        f->head[1] = _("Position");
        f->head[3] = _("Networks");
        f->head[4] = _("This one");
        if (!p) break;
        place_nets(p, b, sizeof(b));
        if (b[0]) snprintf(f->d[1], sizeof(f->d[1]), _("Networks: %s"), b);
        place_text(p, f->d[0], sizeof(f->d[0]));
        if (p->rotor && p->slot >= 0) {
            char lon[24] = "";
            if (!isnan(p->lon)) dish_lon_text(p->lon, lon, sizeof(lon));
            snprintf(f->d[2], sizeof(f->d[2]), _("The rotor turns the dish to the stored place %d (%s)"), p->slot, lon);
        }
        f->ok = tvhconf_has(p, net.uuid) ? _("OK take it away") : _("OK add it");
        if (can_copy(atoi(row + 1))) f->green = _("New position like this one");
        break;
    case P_PLACES: {
        const dish_place *l;
        int n = dish_places(&l);
        snprintf(f->path, sizeof(f->path), "%s", _("Stored places of the dish"));
        if (n) snprintf(f->count, sizeof(f->count), n == 1 ? _("%d place") : _("%d places"), n);
        f->head[0] = _("Name");
        f->head[1] = _("Longitude");
        f->head[2] = _("Number");
        f->head[3] = _("Counts east / north");
        f->head[4] = _("Dish");
        f->ok = _("OK choose");
        texts_places(row, f);
        break;
    }
    case P_ADJUST: texts_adjust(f); break;
    case P_SAT: {
        const cJSON *e = sat.pos == NO_POS ? NULL : net_at(sat.pos);
        snprintf(f->path, sizeof(f->path), "%s", _("New satellite"));
        if (e) snprintf(f->d[0], sizeof(f->d[0]), _("There is a network at this position already: %s"), jstr(e, "networkname"));
        if (!strcmp(row, "slot")) {
            if (dish_place_of(sat.slot)) snprintf(f->d[1], sizeof(f->d[1]), "%s", _("The place in use would be overwritten, after a question"));
            snprintf(f->d[2], sizeof(f->d[2]), "%s", _("Even numbers use the H/V angle of the polariser, odd ones the L/R angle"));
        } else if (!strcmp(row, "like")) {
            snprintf(f->d[1], sizeof(f->d[1]), "%s", _("Switch, LNB with its correction, and rotor are taken from there"));
        } else if (!strcmp(row, "turn") || !strcmp(row, "here")) {
            snprintf(f->d[1], sizeof(f->d[1]), "%s", _("Then the dish is adjusted. Nothing is stored or created before that"));
        }
        break;
    }
    case P_LIKE:
        snprintf(f->path, sizeof(f->path), "%s  \xC2\xB7  %s", _("New satellite"), _("Tuner set up like"));
        f->head[0] = _("Position");
        f->head[1] = _("Tuner");
        f->head[2] = _("Place");
        f->head[3] = _("Longitude");
        f->ok = _("OK choose");
        break;
    default: break;
    }
    if (form) f->ok = !strcmp(row, "kind") || !strcmp(row, "enabled") || !strcmp(row, "make") ? _("OK or left/right change") : _("OK choose");
    if (cur == P_LISTS) f->ok = _("OK choose");
    if (work[0]) {
        snprintf(f->msg, sizeof(f->msg), "%s", work);
        f->dish = 0;
        f->ok = f->red = f->green = f->yellow = f->blue = "";
    } else if (wrong[0]) snprintf(f->msg, sizeof(f->msg), "%s", wrong);
    else snprintf(f->msg, sizeof(f->msg), "%s", _("Loading\xE2\x80\xA6"));
}

int setup_key(int key, const char *row) {
    if (cur == P_NONE) return 0;
    if (ed.on) {
        edited(osk_key(&ed.kb, key));
        return 1;
    }
    if (work[0]) return 1;
    snprintf(at_row, sizeof(at_row), "%s", row);
    if (wrong[0] && key != KEY_BACK && key != KEY_LEFT) return 1;
    if (wrong[0] && cur != P_TUNERS && cur != P_LIKE) {
        server_networks(net.uuid);
        return 1;
    }
    switch (cur) {
    case P_NET: return net_key(key, row);
    case P_LISTS: return lists_key(key, row);
    case P_TUNERS: return tuners_key(key, row);
    case P_PLACES: return places_key(key, row);
    case P_ADJUST: return adjust_key(key);
    case P_SAT: return sat_key(key, row);
    case P_LIKE: return like_key(key, row);
    default: return 0;
    }
}

int setup_pointer(int ev, int x, int y) {
    if (!ed.on) return 0;
    edited(osk_pointer(&ed.kb, ev, x, y));
    return 1;
}

void setup_dish_changed(void) {
    if (cur == P_SAT && !work[0]) sat_propose();
    if (cur == P_PLACES || cur == P_ADJUST || cur == P_SAT) changed(NULL);
}

int setup_turning(void) { return cur == P_ADJUST; }

void setup_pause(int on) {
    if (cur == P_NONE) return;
    dish_watch(DISH_ADJUST, !on && with_dish());
}

void setup_closed(void) {
    if (cur == P_NONE) return;
    edit_end();
    cur = P_NONE;
    gen++;
    work[0] = wrong[0] = 0;
    have_gone = 0;
    dish_watch(DISH_ADJUST, 0);
}
