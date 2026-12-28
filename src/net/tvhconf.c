/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tvhconf.h"

#include "log.h"
#include "tvhapi.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPARE_NAME "Position #" /* what tvheadend calls a new position */
#define MAX_DEPTH 6

static tvhconf_place *places;
static int nplaces, cap;

/* the load that runs: its number (answers to an older one are dropped), the requests on their way, the first error */
static unsigned serial;
static int waiting, loaded;
static char failed[24];
static tvhconf_cb load_cb;
static void *load_user;

static const cJSON *jget(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = jget(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

/* the parameter of an object of tvheadend: {"id":..., "value":..., "rdonly":...} */
static const cJSON *param(const cJSON *node, const char *id) {
    const cJSON *p;
    cJSON_ArrayForEach(p, jget(node, "params"))
        if (!strcmp(jstr(p, "id"), id)) return p;
    return NULL;
}
static const cJSON *value(const cJSON *node, const char *id) { return jget(param(node, id), "value"); }
static const char *text(const cJSON *node, const char *id) { return jstr(param(node, id), "value"); }

int tvhconf_loaded(void) { return loaded; }
int tvhconf_count(void) { return nplaces; }
const tvhconf_place *tvhconf_get(int i) { return i >= 0 && i < nplaces ? &places[i] : NULL; }

int tvhconf_has(const tvhconf_place *p, const char *net) {
    const cJSON *e;
    cJSON_ArrayForEach(e, p->nets)
        if (cJSON_IsString(e) && !strcmp(e->valuestring, net)) return 1;
    return 0;
}

/* (tvheadend writes "isdb_t" and "isdbt") */
int tvhconf_fits(const tvhconf_place *p, const char *net_class) {
    static const char head[] = "dvb_network_";
    if (strncmp(net_class, head, sizeof(head) - 1)) return 0;
    const char *a = net_class + sizeof(head) - 1, *b = p->kind;
    while (*a || *b) {
        if (*a == '_') a++;
        else if (*b == '_') b++;
        else if (*a++ != *b++) return 0;
    }
    return 1;
}

static void clear(void) {
    for (int i = 0; i < nplaces; i++) {
        cJSON_Delete(places[i].nets);
        cJSON_Delete(places[i].params);
    }
    nplaces = 0;
    loaded = 0;
}

void tvhconf_forget(void) {
    serial++;
    waiting = 0;
    clear();
}

/* ---------------- reading the tree ---------------- */

/* what was asked for: the children of an object, and what is known on the way to them */
typedef struct {
    unsigned serial;
    int depth;
    int rotor_of;      /* the children are those of this position */
    char satconf[40];  /* "" = not inside of an advanced satellite configuration */
    char kind[16], tuner[96];
} branch;

static void on_branch(void *user, const cJSON *j, const char *err);

static void ask(const char *uuid, const branch *like) {
    branch *b = malloc(sizeof(*b));
    if (!b) return;
    *b = *like;
    waiting++;
    tvhapi_call("hardware/tree", on_branch, b, "uuid", uuid, NULL);
}

static void add_place(const cJSON *node, const cJSON *list, const branch *b) {
    if (nplaces == cap) {
        tvhconf_place *n = realloc(places, sizeof(*n) * (size_t) (cap + 64));
        if (!n) return;
        places = n;
        cap += 64;
    }
    tvhconf_place *p = &places[nplaces++];
    memset(p, 0, sizeof(*p));
    p->slot = -1;
    p->lon = NAN;
    snprintf(p->node, sizeof(p->node), "%s", jstr(node, "uuid"));
    snprintf(p->param, sizeof(p->param), "%s", jstr(list, "id"));
    snprintf(p->kind, sizeof(p->kind), "%s", b->kind);
    snprintf(p->tuner, sizeof(p->tuner), "%s", b->tuner);
    p->nets = cJSON_IsArray(jget(list, "value")) ? cJSON_Duplicate(jget(list, "value"), 1) : cJSON_CreateArray();
    p->enabled = !param(node, "enabled") || cJSON_IsTrue(value(node, "enabled"));
    if (b->satconf[0]) { /* a position */
        snprintf(p->satconf, sizeof(p->satconf), "%s", b->satconf);
        snprintf(p->name, sizeof(p->name), "%s", text(node, "displayname"));
        p->rotor = text(node, "rotor_type")[0] != 0 && strcmp(text(node, "rotor_type"), "None");
        p->params = cJSON_Duplicate(jget(node, "params"), 1);
    } else if (strcmp(p->param, "networks")) { /* one of several ports */
        snprintf(p->name, sizeof(p->name), "%s", jstr(list, "caption"));
    }
}

static void load_end(void) {
    if (waiting) return;
    loaded = !failed[0];
    mt_log("[tvhconf] %d places for networks%s%s", nplaces, failed[0] ? ", " : "", failed);
    tvhconf_cb cb = load_cb;
    load_cb = NULL;
    if (cb) cb(load_user, failed[0] ? failed : NULL);
}

static void on_branch(void *user, const cJSON *j, const char *err) {
    branch b = *(branch *) user;
    const cJSON *e, *p;
    free(user);
    if (b.serial != serial) return;
    waiting--;
    if (err && !failed[0]) snprintf(failed, sizeof(failed), "%s", err);
    b.depth++;
    cJSON_ArrayForEach(e, j) {
        branch in = b;
        const char *cls = jstr(e, "class"), *front = strstr(cls, "frontend");
        if (b.rotor_of >= 0) {
            const cJSON *lon = value(e, "sat_lon"), *pos = value(e, "position");
            if (!strstr(cls, "_rotor") || b.rotor_of >= nplaces) continue;
            if (cJSON_IsNumber(pos)) places[b.rotor_of].slot = pos->valueint;
            if (cJSON_IsNumber(lon)) places[b.rotor_of].lon = lon->valuedouble;
            continue;
        }
        if (front) {
            if (cJSON_IsFalse(value(e, "enabled"))) continue;
            const char *k = front + strlen("frontend");
            snprintf(in.kind, sizeof(in.kind), "%s", *k == '_' ? k + 1 : "");
            snprintf(in.tuner, sizeof(in.tuner), "%s", text(e, "displayname"));
            if (!in.tuner[0]) snprintf(in.tuner, sizeof(in.tuner), "%s", jstr(e, "text"));
        }
        int leaf = cJSON_IsTrue(jget(e, "leaf")) || (cJSON_IsNumber(jget(e, "leaf")) && jget(e, "leaf")->valueint);
        int at = -1;
        cJSON_ArrayForEach(p, jget(e, "params")) {
            if (strncmp(jstr(p, "id"), "network", 7) || !jget(p, "list") || !jget(p, "enum")) continue;
            add_place(e, p, &in);
            at = nplaces - 1;
        }
        if (at >= 0 && places[at].rotor) in.rotor_of = at;
        else if (at >= 0) continue; /* (below it is only its switch and its LNB) */
        if (strstr(cls, "_satconf")) snprintf(in.satconf, sizeof(in.satconf), "%s", jstr(e, "uuid"));
        if (!leaf && b.depth < MAX_DEPTH) ask(jstr(e, "uuid"), &in);
    }
    load_end();
}

void tvhconf_load(tvhconf_cb cb, void *user) {
    branch b = {.rotor_of = -1};
    tvhconf_forget();
    failed[0] = 0;
    load_cb = cb;
    load_user = user;
    b.serial = serial;
    ask("root", &b);
}

/* ---------------- changing it ---------------- */

typedef struct {
    tvhconf_cb cb;
    void *user;
} done;

static void on_done(void *user, const cJSON *j, const char *err) {
    done *d = user;
    (void) j;
    if (d->cb) d->cb(d->user, err);
    free(d);
}

/* {"uuid": ..., what is in o}; o is used up */
static void save(const char *uuid, cJSON *o, tvhapi_cb cb, void *user) {
    cJSON_AddStringToObject(o, "uuid", uuid);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    tvhapi_post("idnode/save", cb, user, "node", s ? s : "{}", NULL);
    free(s);
}

static void save_last(const char *uuid, cJSON *o, tvhconf_cb cb, void *user) {
    done *d = malloc(sizeof(*d));
    if (d) *d = (done) {cb, user};
    if (d) save(uuid, o, on_done, d);
    else cJSON_Delete(o);
}

void tvhconf_assign(int i, const char *net, int on, tvhconf_cb cb, void *user) {
    if (i < 0 || i >= nplaces) return;
    tvhconf_place *p = &places[i];
    if (tvhconf_has(p, net) != !!on) {
        if (on) cJSON_AddItemToArray(p->nets, cJSON_CreateString(net));
        for (int k = on ? 0 : cJSON_GetArraySize(p->nets); --k >= 0;) {
            const cJSON *e = cJSON_GetArrayItem(p->nets, k);
            if (cJSON_IsString(e) && !strcmp(e->valuestring, net)) cJSON_DeleteItemFromArray(p->nets, k);
        }
    }
    mt_log("[tvhconf] network %s %s \"%s\" of %s", net, on ? "to" : "away from", p->name, p->tuner);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, p->param, cJSON_Duplicate(p->nets, 1));
    save_last(p->node, o, cb, user);
}

/* A new position is made in steps, each when the one before is through:
 * the list of positions - one more, unless one is spare - the list again - what kinds of LNB, switch and rotor it has -
 * the parts of both - the settings of each part - at the end the network, so that nothing is received through a position
 * that is not complete. */
typedef struct {
    tvhconf_cb cb;
    void *user;
    char satconf[40], like[40], made[40], net[40], name[96];
    int slot;
    double lon;
    int had;         /* the positions before one was added, -1 = none was */
    cJSON *before;   /* and their ids */
    cJSON *params;   /* of the one to copy */
    cJSON *from;     /* the parts of the one to copy, */
    cJSON *to;       /* and of the new one */
    int part;
} copying;

static void copy_end(copying *c, const char *err) {
    mt_log("[tvhconf] position \"%s\": %s", c->name, err ? err : "made");
    if (c->cb) c->cb(c->user, err);
    cJSON_Delete(c->before);
    cJSON_Delete(c->params);
    cJSON_Delete(c->from);
    cJSON_Delete(c->to);
    free(c);
}

static void copy_list(copying *c);

static void on_copy_net(void *user, const cJSON *j, const char *err) {
    (void) j;
    copy_end(user, err);
}

static void copy_net(copying *c) {
    cJSON *o = cJSON_CreateObject(), *l = cJSON_AddArrayToObject(o, "networks");
    cJSON_AddItemToArray(l, cJSON_CreateString(c->net));
    cJSON_AddBoolToObject(o, "enabled", 1);
    save(c->made, o, on_copy_net, c);
}

/* what can be set of an object, with the values it has */
static cJSON *settings_of(const cJSON *params) {
    const cJSON *p;
    cJSON *o = cJSON_CreateObject();
    cJSON_ArrayForEach(p, params) {
        if (cJSON_IsTrue(jget(p, "rdonly")) || cJSON_IsTrue(jget(p, "nosave")) || !jget(p, "value")) continue;
        cJSON_AddItemToObject(o, jstr(p, "id"), cJSON_Duplicate(jget(p, "value"), 1));
    }
    return o;
}

static void on_copy_part(void *user, const cJSON *j, const char *err);

static void copy_part(copying *c) {
    const cJSON *from = cJSON_GetArrayItem(c->from, c->part), *to = NULL, *e;
    if (!from) {
        copy_net(c);
        return;
    }
    cJSON_ArrayForEach(e, c->to)
        if (!strcmp(jstr(e, "class"), jstr(from, "class"))) to = e;
    if (!to) {
        copy_end(c, "refused"); /* (the server did not make this part) */
        return;
    }
    cJSON *o = settings_of(jget(from, "params"));
    if (strstr(jstr(from, "class"), "_rotor")) {
        if (cJSON_HasObjectItem(o, "position")) cJSON_ReplaceItemInObjectCaseSensitive(o, "position", cJSON_CreateNumber(c->slot));
        if (cJSON_HasObjectItem(o, "sat_lon")) cJSON_ReplaceItemInObjectCaseSensitive(o, "sat_lon", cJSON_CreateNumber(c->lon));
    }
    c->part++;
    save(jstr(to, "uuid"), o, on_copy_part, c);
}

static void on_copy_part(void *user, const cJSON *j, const char *err) {
    (void) j;
    if (err) copy_end(user, err);
    else copy_part(user);
}

static void on_copy_to(void *user, const cJSON *j, const char *err) {
    copying *c = user;
    if (err) {
        copy_end(c, err);
        return;
    }
    c->to = cJSON_Duplicate(j, 1);
    copy_part(c);
}

static void on_copy_from(void *user, const cJSON *j, const char *err) {
    copying *c = user;
    if (err) {
        copy_end(c, err);
        return;
    }
    c->from = cJSON_Duplicate(j, 1);
    tvhapi_call("hardware/tree", on_copy_to, c, "uuid", c->made, NULL);
}

static void on_copy_kinds(void *user, const cJSON *j, const char *err) {
    copying *c = user;
    (void) j;
    if (err) copy_end(c, err);
    else tvhapi_call("hardware/tree", on_copy_from, c, "uuid", c->like, NULL);
}

static void copy_kinds(copying *c) {
    static const char *const TYPES[] = {"lnb_type", "switch_type", "rotor_type", "en50494_type"};
    const cJSON *p;
    cJSON *o = settings_of(c->params);
    cJSON_DeleteItemFromObject(o, "networks");
    /* (a spare position may have a part this one has not) */
    cJSON_ArrayForEach(p, c->params)
        for (int i = 0; i < 4; i++)
            if (!strcmp(jstr(p, "id"), TYPES[i]) && !cJSON_HasObjectItem(o, TYPES[i])) cJSON_AddStringToObject(o, TYPES[i], "");
    cJSON_DeleteItemFromObject(o, "displayname");
    cJSON_AddStringToObject(o, "displayname", c->name);
    cJSON_DeleteItemFromObject(o, "enabled");
    cJSON_AddBoolToObject(o, "enabled", 0); /* (until it is complete) */
    save(c->made, o, on_copy_kinds, c);
}

static void on_copy_more(void *user, const cJSON *j, const char *err) {
    (void) j;
    if (err) copy_end(user, err);
    else copy_list(user);
}

static void on_copy_list(void *user, const cJSON *j, const char *err) {
    copying *c = user;
    const cJSON *e, *b;
    if (err) {
        copy_end(c, err);
        return;
    }
    if (!c->params) {
        cJSON_ArrayForEach(e, j)
            if (!strcmp(jstr(e, "uuid"), c->like)) c->params = cJSON_Duplicate(jget(e, "params"), 1);
        if (!c->params) {
            copy_end(c, "refused"); /* it is not there any more */
            return;
        }
    }
    cJSON_ArrayForEach(e, j) {
        const cJSON *nets = value(e, "networks");
        int use;
        if (c->had < 0) { /* one that is spare, or half made before */
            use = !cJSON_GetArraySize(nets) && (!strncmp(text(e, "displayname"), SPARE_NAME, sizeof(SPARE_NAME) - 1) ||
                                               !strcmp(text(e, "displayname"), c->name));
        } else { /* the one that was not there before */
            use = 1;
            cJSON_ArrayForEach(b, c->before)
                if (!strcmp(b->valuestring, jstr(e, "uuid"))) use = 0;
        }
        if (use) snprintf(c->made, sizeof(c->made), "%s", jstr(e, "uuid"));
        if (use) break;
    }
    if (c->made[0]) {
        copy_kinds(c);
        return;
    }
    if (c->had >= 0) { /* the server did not add one: its list is full */
        copy_end(c, "refused");
        return;
    }
    c->had = cJSON_GetArraySize(j);
    c->before = cJSON_CreateArray();
    cJSON_ArrayForEach(e, j) cJSON_AddItemToArray(c->before, cJSON_CreateString(jstr(e, "uuid")));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "orbital_pos", c->had + 1);
    save(c->satconf, o, on_copy_more, c);
}

static void copy_list(copying *c) { tvhapi_call("hardware/tree", on_copy_list, c, "uuid", c->satconf, NULL); }

void tvhconf_copy(int like, const char *name, const char *net, int slot, double lon, tvhconf_cb cb, void *user) {
    const tvhconf_place *p = tvhconf_get(like);
    copying *c = calloc(1, sizeof(*c));
    if (!p || !c) {
        free(c);
        return;
    }
    c->cb = cb;
    c->user = user;
    snprintf(c->satconf, sizeof(c->satconf), "%s", p->satconf);
    snprintf(c->like, sizeof(c->like), "%s", p->node);
    snprintf(c->net, sizeof(c->net), "%s", net);
    snprintf(c->name, sizeof(c->name), "%s", name);
    c->slot = slot;
    c->lon = lon;
    c->had = -1;
    mt_log("[tvhconf] position \"%s\" like \"%s\" of %s, place %d", name, p->name, p->tuner, slot);
    copy_list(c);
}

/* ---- giving one up ---- */

void tvhconf_free(int i, tvhconf_cb cb, void *user) {
    const tvhconf_place *p = tvhconf_get(i);
    char nm[32];
    int n = 0;
    if (!p || !p->satconf[0]) return;
    /* It stays in the list, switched off and with the name of a new one. Shortening the list takes away the position that
     * was added last, and the tree does not tell which one that is: it comes sorted by name. */
    for (int k = 0; k < nplaces; k++) n += !strcmp(places[k].satconf, p->satconf);
    snprintf(nm, sizeof(nm), SPARE_NAME "%d", n);
    mt_log("[tvhconf] gives up position \"%s\" of %s", p->name, p->tuner);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "displayname", nm);
    cJSON_AddBoolToObject(o, "enabled", 0);
    cJSON_AddItemToObject(o, "networks", cJSON_CreateArray());
    save_last(p->node, o, cb, user);
}
