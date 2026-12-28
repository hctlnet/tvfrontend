/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "skin.h"

#include "cJSON.h"
#include "i18n.h"
#include "log.h"
#include "ui.h"

#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- Files ---------------- */

static void *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t) n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t) n, f) != (size_t) n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) {
        buf[n] = 0;
        if (len) *len = (size_t) n;
    }
    return buf;
}

static cJSON *read_json(const char *path, int must) {
    char *t = read_file(path, NULL);
    if (!t) {
        if (must) mt_log("[skin] %s: missing", path);
        return NULL;
    }
    cJSON *j = cJSON_Parse(t);
    if (!j) {
        const char *e = cJSON_GetErrorPtr();
        int line = 1;
        for (const char *p = t; e && p < e; p++) line += *p == '\n';
        mt_log("[skin] %s: not JSON, near line %d", path, line);
    }
    free(t);
    return j;
}

/* ---------------- Size ---------------- */

/* How large the viewer wants it, in percent. A layout says with "zoom" which share of that its parts go along with
 * (1 = all of it, 0.5 = half, none = always as designed): a node's "z" is what comes of it, in thousandths. */
#define Z1 1000
static int g_size = 100;

static int32_t zoomed(int32_t v, int z) {
    return z == Z1 ? v : (int32_t) (((int64_t) v * z + (v < 0 ? -Z1 / 2 : Z1 / 2)) / Z1);
}

/* ---------------- Skins ---------------- */

#define MAX_SKINS 16
#define N_STATES 5

static const char *const STATE_NAME[N_STATES] = {"", "focused", "checked", "disabled", "pressed"};
static const lv_state_t STATE_FLAG[N_STATES] = {LV_STATE_DEFAULT, LV_STATE_FOCUSED, LV_STATE_CHECKED, LV_STATE_DISABLED,
                                                LV_STATE_PRESSED};

/* a font file, read once and kept: the fonts made of it use it */
typedef struct {
    char path[640];
    void *data;
    size_t len;
} face;

/* a style as a skin sees it (its own colours and fonts, also in a style it inherits) */
typedef struct cstyle {
    struct cstyle *next;
    char name[48];
    int z; /* the size it was made for */
    lv_style_t st[N_STATES];
    uint8_t has; /* bit per state */
} cstyle;

typedef struct layout {
    struct layout *next;
    char screen[32];
    cJSON *doc; /* NULL: this skin has none */
} layout;

typedef struct skin {
    char id[32], name[48], dir[360];
    cJSON *doc;
    struct skin *parent;
    cstyle *styles;
    layout *layouts;
} skin;

static skin g_skins[MAX_SKINS];
static int g_nskins;
static char g_res[256];
static face g_faces[32];
static int g_nfaces;

/* fonts made, by the file they are from and their size; they go when no skin in use has them (sweep) */
typedef struct {
    const void *data;
    int px, z;
    uint32_t skins; /* that asked for it, a bit each */
    lv_font_t *font;
} made_font;
static made_font *g_fonts;
static int g_nfonts, g_capfonts;

static skin *skin_find(const char *id) {
    for (int i = 0; id && i < g_nskins; i++)
        if (!strcmp(g_skins[i].id, id)) return &g_skins[i];
    return NULL;
}

static const cJSON *sec(const skin *sk, const char *section) {
    return cJSON_GetObjectItemCaseSensitive(sk->doc, section);
}

/* "#RRGGBB", "#RRGGBBAA" or a name of "colors" (of the skin or one it inherits from); alpha -1 = none given */
static int color_of(const skin *sk, const char *s, lv_color_t *c, int *alpha) {
    for (int depth = 0; s && depth < 8; depth++) {
        if (s[0] == '#') {
            size_t n = strlen(s + 1);
            if (n != 6 && n != 8) break;
            char *end;
            unsigned long v = strtoul(s + 1, &end, 16);
            if (*end) break;
            *alpha = n == 8 ? (int) (v & 0xFF) : -1;
            if (n == 8) v >>= 8;
            *c = lv_color_hex((uint32_t) v);
            return 1;
        }
        const char *next = NULL;
        for (const skin *k = sk; k && !next; k = k->parent) {
            const cJSON *e = cJSON_GetObjectItemCaseSensitive(sec(k, "colors"), s);
            if (cJSON_IsString(e)) next = e->valuestring;
        }
        if (!next) break;
        s = next;
    }
    mt_log("[skin] %s: no colour \"%s\"", sk->id, s ? s : "");
    return 0;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3]; }

/* are the tables of a font file all in it? (stb_truetype does not look: a file cut short would crash) */
static int font_ok(const uint8_t *d, size_t len) {
    size_t at = 0;
    if (len >= 16 && !memcmp(d, "ttcf", 4)) at = be32(d + 12);
    if (len < 12 || at > len - 12) return 0;
    size_t n = (size_t) (d[at + 4] << 8 | d[at + 5]);
    if (!n || n * 16 > len - 12 - at) return 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *t = d + at + 12 + i * 16;
        size_t off = be32(t + 8), size = be32(t + 12);
        if (off > len || size > len - off) return 0;
    }
    return 1;
}

static face *face_of(skin *sk, const char *name) {
    for (skin *k = sk; k; k = k->parent) {
        const cJSON *e = cJSON_GetObjectItemCaseSensitive(sec(k, "fonts"), name);
        if (!cJSON_IsString(e)) continue;
        char path[640];
        snprintf(path, sizeof(path), "%s/%s", k->dir, e->valuestring);
        for (int i = 0; i < g_nfaces; i++)
            if (!strcmp(g_faces[i].path, path)) return &g_faces[i];
        if (g_nfaces >= (int) (sizeof(g_faces) / sizeof(g_faces[0]))) return NULL;
        face *f = &g_faces[g_nfaces++];
        snprintf(f->path, sizeof(f->path), "%s", path);
        f->data = read_file(path, &f->len);
        if (!f->data) mt_log("[skin] %s: font %s missing", k->id, path);
        else if (!font_ok(f->data, f->len)) {
            mt_log("[skin] %s: font %s is damaged", k->id, path);
            free(f->data);
            f->data = NULL;
        }
        return f;
    }
    mt_log("[skin] %s: no font \"%s\"", sk->id, name);
    return NULL;
}

/* the symbols of LVGL (arrows, dots) come from Montserrat, which there is in a few sizes only */
static const lv_font_t *symbols(int px, int z) {
    int want = zoomed(px >= 20 ? 22 : 14, z);
    return want >= 25   ? &lv_font_montserrat_28
           : want >= 20 ? &lv_font_montserrat_22
           : want >= 16 ? &lv_font_montserrat_18
                        : &lv_font_montserrat_14;
}

#define SMALL_PX 18 /* no text is made smaller than this; what is designed smaller stays as it is */

/* a skin uses a font: with it those it falls back on (another skin may have made it, with other ones), so that
 * sweep() keeps them all */
static void font_use(const lv_font_t *font, uint32_t bit) {
    for (; font; font = font->fallback)
        for (int i = 0; i < g_nfonts; i++)
            if (g_fonts[i].font == font) g_fonts[i].skins |= bit;
}

/* the font of a file in a size (px as drawn); fallback: for the characters it lacks */
static const lv_font_t *font_make(const face *f, int px, int z, uint32_t bit, const lv_font_t *fallback) {
    for (int i = 0; i < g_nfonts; i++) {
        if (g_fonts[i].data != f->data || g_fonts[i].px != px || g_fonts[i].z != z) continue;
        font_use(g_fonts[i].font, bit);
        return g_fonts[i].font;
    }
    if (g_nfonts == g_capfonts) {
        made_font *m = realloc(g_fonts, sizeof(*m) * (size_t) (g_capfonts + 32));
        if (!m) return LV_FONT_DEFAULT;
        g_fonts = m;
        g_capfonts += 32;
    }
    lv_font_t *font = lv_tiny_ttf_create_data(f->data, f->len, px);
    if (!font) {
        mt_log("[skin] font %s in %d px could not be made", f->path, px);
        return LV_FONT_DEFAULT;
    }
    font->fallback = fallback;
    g_fonts[g_nfonts].data = f->data;
    g_fonts[g_nfonts].px = px;
    g_fonts[g_nfonts].z = z;
    g_fonts[g_nfonts].skins = bit;
    g_fonts[g_nfonts++].font = font;
    return font;
}

/* "34 bold": size and face ("regular" when none is named) */
static const lv_font_t *font_of(skin *sk, const char *spec, int z) {
    char fname[24] = "regular";
    int px = 0;
    sscanf(spec, "%d %23s", &px, fname);
    if (px < 6 || px > 400) px = 24;
    const lv_font_t *sym = symbols(px, z);
    /* "14 symbols": the symbols themselves (no detour over the fallback of a text font) */
    if (!strcmp(fname, "symbols")) return sym;
    if (z < Z1) px = px <= SMALL_PX ? px : LV_MAX(zoomed(px, z), SMALL_PX);
    else px = zoomed(px, z);
    face *f = face_of(sk, fname);
    if ((!f || !f->data) && strcmp(fname, "regular")) f = face_of(sk, "regular");
    if (!f || !f->data) return LV_FONT_DEFAULT;
    uint32_t bit = 1u << (sk - g_skins);
    /* what a skin's own font lacks (Cyrillic and Greek in most) comes from the font of the skin at the root:
     * Classic's Lato has them */
    skin *top = sk;
    while (top->parent) top = top->parent;
    int heavy = !strcmp(fname, "bold") || !strcmp(fname, "semi") || !strcmp(fname, "black");
    const face *wide = top == sk ? NULL : face_of(top, heavy ? "bold" : "regular");
    if (wide && wide->data && wide != f) sym = font_make(wide, px, z, bit, sym);
    return font_make(f, px, z, bit, sym);
}

static int num(const cJSON *v) { return cJSON_IsNumber(v) ? v->valueint : cJSON_IsTrue(v) ? 1 : 0; }

static void set_prop(skin *sk, lv_style_t *st, const char *k, const cJSON *v, const cJSON *def, int z) {
    lv_color_t c;
    int a;
    const char *s = cJSON_IsString(v) ? v->valuestring : NULL;
    int32_t px = zoomed(num(v), z); /* a measure */
#define IS(name) (!strcmp(k, name))
#define HAS(name) (cJSON_GetObjectItemCaseSensitive(def, name) != NULL)
    if (IS("bg")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_bg_color(st, c);
        if (HAS("grad")) {
            if (!HAS("bg_opa")) lv_style_set_bg_opa(st, LV_OPA_COVER);
            lv_style_set_bg_main_opa(st, (lv_opa_t) (a >= 0 ? a : 255));
        } else if (!HAS("bg_opa")) {
            lv_style_set_bg_opa(st, (lv_opa_t) (a >= 0 ? a : 255));
        }
    } else if (IS("bg_opa")) lv_style_set_bg_opa(st, (lv_opa_t) num(v));
    else if (IS("grad")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_bg_grad_color(st, c);
        lv_style_set_bg_grad_opa(st, (lv_opa_t) (a >= 0 ? a : 255));
        if (!HAS("grad_dir")) lv_style_set_bg_grad_dir(st, LV_GRAD_DIR_VER);
    } else if (IS("grad_dir")) lv_style_set_bg_grad_dir(st, s && !strcmp(s, "hor") ? LV_GRAD_DIR_HOR : LV_GRAD_DIR_VER);
    else if (IS("grad_stops")) {
        lv_style_set_bg_main_stop(st, num(cJSON_GetArrayItem(v, 0)));
        lv_style_set_bg_grad_stop(st, num(cJSON_GetArrayItem(v, 1)));
    } else if (IS("radius")) lv_style_set_radius(st, px);
    else if (IS("border")) lv_style_set_border_width(st, num(v) > 0 && px < 1 ? 1 : px);
    else if (IS("border_color")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_border_color(st, c);
        if (a >= 0 && !HAS("border_opa")) lv_style_set_border_opa(st, (lv_opa_t) a);
    } else if (IS("border_opa")) lv_style_set_border_opa(st, (lv_opa_t) num(v));
    else if (IS("border_side")) {
        int side = 0;
        if (s && strstr(s, "left")) side |= LV_BORDER_SIDE_LEFT;
        if (s && strstr(s, "right")) side |= LV_BORDER_SIDE_RIGHT;
        if (s && strstr(s, "top")) side |= LV_BORDER_SIDE_TOP;
        if (s && strstr(s, "bottom")) side |= LV_BORDER_SIDE_BOTTOM;
        lv_style_set_border_side(st, side ? (lv_border_side_t) side : LV_BORDER_SIDE_FULL);
    } else if (IS("outline")) lv_style_set_outline_width(st, num(v) > 0 && px < 1 ? 1 : px);
    else if (IS("outline_color")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_outline_color(st, c);
        if (a >= 0) lv_style_set_outline_opa(st, (lv_opa_t) a);
    } else if (IS("outline_pad")) lv_style_set_outline_pad(st, px);
    else if (IS("shadow")) lv_style_set_shadow_width(st, px);
    else if (IS("shadow_color")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_shadow_color(st, c);
        if (a >= 0 && !HAS("shadow_opa")) lv_style_set_shadow_opa(st, (lv_opa_t) a);
    } else if (IS("shadow_opa")) lv_style_set_shadow_opa(st, (lv_opa_t) num(v));
    else if (IS("shadow_x")) lv_style_set_shadow_offset_x(st, px);
    else if (IS("shadow_y")) lv_style_set_shadow_offset_y(st, px);
    else if (IS("shadow_spread")) lv_style_set_shadow_spread(st, px);
    else if (IS("pad")) {
        lv_style_set_pad_left(st, px);
        lv_style_set_pad_right(st, px);
        lv_style_set_pad_top(st, px);
        lv_style_set_pad_bottom(st, px);
    } else if (IS("pad_hor")) {
        lv_style_set_pad_left(st, px);
        lv_style_set_pad_right(st, px);
    } else if (IS("pad_ver")) {
        lv_style_set_pad_top(st, px);
        lv_style_set_pad_bottom(st, px);
    } else if (IS("pad_left")) lv_style_set_pad_left(st, px);
    else if (IS("pad_right")) lv_style_set_pad_right(st, px);
    else if (IS("pad_top")) lv_style_set_pad_top(st, px);
    else if (IS("pad_bottom")) lv_style_set_pad_bottom(st, px);
    else if (IS("gap")) {
        lv_style_set_pad_row(st, px);
        lv_style_set_pad_column(st, px);
    } else if (IS("gap_row")) lv_style_set_pad_row(st, px);
    else if (IS("gap_col")) lv_style_set_pad_column(st, px);
    else if (IS("margin_left")) lv_style_set_margin_left(st, px);
    else if (IS("margin_right")) lv_style_set_margin_right(st, px);
    else if (IS("margin_top")) lv_style_set_margin_top(st, px);
    else if (IS("margin_bottom")) lv_style_set_margin_bottom(st, px);
    else if (IS("color")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_text_color(st, c);
        if (a >= 0 && !HAS("text_opa")) lv_style_set_text_opa(st, (lv_opa_t) a);
    } else if (IS("text_opa")) lv_style_set_text_opa(st, (lv_opa_t) num(v));
    else if (IS("font")) {
        if (s) lv_style_set_text_font(st, font_of(sk, s, z));
    } else if (IS("letter_space")) lv_style_set_text_letter_space(st, px);
    else if (IS("line_space")) lv_style_set_text_line_space(st, px);
    else if (IS("text_align"))
        lv_style_set_text_align(st, s && !strcmp(s, "center")  ? LV_TEXT_ALIGN_CENTER
                                    : s && !strcmp(s, "right") ? LV_TEXT_ALIGN_RIGHT
                                                               : LV_TEXT_ALIGN_LEFT);
    else if (IS("opa")) lv_style_set_opa(st, (lv_opa_t) num(v));
    else if (IS("image_recolor")) {
        if (!s || !color_of(sk, s, &c, &a)) return;
        lv_style_set_image_recolor(st, c);
        lv_style_set_image_recolor_opa(st, (lv_opa_t) (a >= 0 ? a : 255));
    } else if (IS("image_opa")) lv_style_set_image_opa(st, (lv_opa_t) num(v));
    else if (IS("max_width")) lv_style_set_max_width(st, px);
    else if (IS("min_width")) lv_style_set_min_width(st, px);
    else if (IS("max_height")) /* (grown, it still has to fit on the screen) */
        lv_style_set_max_height(st, z > Z1 ? LV_MIN(px, lv_display_get_vertical_resolution(NULL) * 9 / 10) : px);
    else if (IS("min_height")) lv_style_set_min_height(st, px);
    else if (IS("clip_corner")) lv_style_set_clip_corner(st, num(v) != 0);
    else if (IS("arc_width")) lv_style_set_arc_width(st, num(v) > 0 && px < 1 ? 1 : px);
    else if (IS("arc_color")) {
        if (s && color_of(sk, s, &c, &a)) {
            lv_style_set_arc_color(st, c);
            lv_style_set_arc_opa(st, (lv_opa_t) (a >= 0 ? a : 255));
        }
    } else if (IS("arc_rounded")) lv_style_set_arc_rounded(st, num(v) != 0);
    else if (IS("translate_x")) lv_style_set_translate_x(st, px);
    else if (IS("translate_y")) lv_style_set_translate_y(st, px);
    else if (!IS("extends")) mt_log("[skin] %s: style property \"%s\" unknown", sk->id, k);
#undef IS
#undef HAS
}

static const cJSON *style_def(const skin *sk, const char *name) {
    for (const skin *k = sk; k; k = k->parent) {
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(sec(k, "styles"), name);
        if (cJSON_IsObject(d)) return d;
    }
    return NULL;
}

static void style_fill(skin *sk, cstyle *cs, const cJSON *def, int depth) {
    const cJSON *ext = cJSON_GetObjectItemCaseSensitive(def, "extends");
    if (cJSON_IsString(ext) && depth < 8) {
        const cJSON *base = style_def(sk, ext->valuestring);
        if (base) style_fill(sk, cs, base, depth + 1);
        else mt_log("[skin] %s: no style \"%s\" to extend", sk->id, ext->valuestring);
    }
    const cJSON *p;
    cJSON_ArrayForEach(p, def) {
        int state = 0;
        for (int s = 1; s < N_STATES; s++)
            if (cJSON_IsObject(p) && !strcmp(p->string, STATE_NAME[s])) state = s;
        if (state) {
            const cJSON *q;
            cs->has |= (uint8_t) (1 << state);
            cJSON_ArrayForEach(q, p) set_prop(sk, &cs->st[state], q->string, q, p, cs->z);
        } else {
            cs->has |= 1;
            set_prop(sk, &cs->st[0], p->string, p, def, cs->z);
        }
    }
}

/* the style of a span of a "rich" text: the text properties of a style (names or inline) */
static void span_fill(skin *sk, lv_style_t *st, const cJSON *def, int depth, int z) {
    const cJSON *ext = cJSON_GetObjectItemCaseSensitive(def, "extends"), *p;
    if (cJSON_IsString(ext) && depth < 8) {
        const cJSON *base = style_def(sk, ext->valuestring);
        if (base) span_fill(sk, st, base, depth + 1, z);
    }
    cJSON_ArrayForEach(p, def)
        if (!cJSON_IsObject(p)) set_prop(sk, st, p->string, p, def, z);
}

static void span_style(skin *sk, lv_style_t *st, const cJSON *spec, int z) {
    if (cJSON_IsObject(spec)) span_fill(sk, st, spec, 0, z);
    if (!cJSON_IsString(spec)) return;
    for (const char *p = spec->valuestring; *p;) {
        char name[48];
        size_t n = strcspn(p, " ");
        if (n && n < sizeof(name)) {
            memcpy(name, p, n);
            name[n] = 0;
            const cJSON *def = style_def(sk, name);
            if (def) span_fill(sk, st, def, 0, z);
            else mt_log("[skin] %s: no style \"%s\"", sk->id, name);
        }
        p += n;
        while (*p == ' ') p++;
    }
}

/* a style by its name, or the one written in place of a name (inline) */
static cstyle *style_get(skin *sk, const char *name, const cJSON *inline_def, int z) {
    char key[48];
    if (inline_def) snprintf(key, sizeof(key), "@%p", (const void *) inline_def);
    else snprintf(key, sizeof(key), "%s", name);
    for (cstyle *cs = sk->styles; cs; cs = cs->next)
        if (cs->z == z && !strcmp(cs->name, key)) return cs;
    const cJSON *def = inline_def ? inline_def : style_def(sk, name);
    if (!def) {
        mt_log("[skin] %s: no style \"%s\"", sk->id, name);
        return NULL;
    }
    cstyle *cs = calloc(1, sizeof(*cs));
    if (!cs) return NULL;
    snprintf(cs->name, sizeof(cs->name), "%s", key);
    cs->z = z;
    for (int s = 0; s < N_STATES; s++) lv_style_init(&cs->st[s]);
    style_fill(sk, cs, def, 0);
    cs->next = sk->styles;
    sk->styles = cs;
    return cs;
}

static void style_put(lv_obj_t *obj, const cstyle *cs, lv_part_t part, int add) {
    for (int s = 0; cs && s < N_STATES; s++) {
        if (!(cs->has & (1 << s))) continue;
        if (add) lv_obj_add_style(obj, &cs->st[s], (lv_style_selector_t) part | STATE_FLAG[s]);
        else lv_obj_remove_style(obj, &cs->st[s], (lv_style_selector_t) part | STATE_FLAG[s]);
    }
}

/* "panel big" (names) or an object (inline) */
static void styles_put(skin *sk, lv_obj_t *obj, const cJSON *spec, lv_part_t part, int add, int z) {
    if (cJSON_IsObject(spec)) {
        style_put(obj, style_get(sk, NULL, spec, z), part, add);
        return;
    }
    if (!cJSON_IsString(spec)) return;
    const char *p = spec->valuestring;
    while (*p) {
        char name[48];
        size_t n = strcspn(p, " ");
        if (n && n < sizeof(name)) {
            memcpy(name, p, n);
            name[n] = 0;
            style_put(obj, style_get(sk, name, NULL, z), part, add);
        }
        p += n;
        while (*p == ' ') p++;
    }
}

/* the layout of a screen: of the skin, else of one it inherits from */
static const cJSON *layout_of(skin *sk, const char *screen) {
    if (strlen(screen) >= sizeof(((layout *) 0)->screen)) return NULL;
    for (skin *k = sk; k; k = k->parent) {
        layout *l;
        for (l = k->layouts; l; l = l->next)
            if (!strcmp(l->screen, screen)) break;
        if (!l) {
            l = calloc(1, sizeof(*l));
            if (!l) return NULL;
            snprintf(l->screen, sizeof(l->screen), "%s", screen);
            char path[400];
            snprintf(path, sizeof(path), "%s/%s.json", k->dir, screen);
            l->doc = read_json(path, 0);
            if (l->doc && !cJSON_IsObject(l->doc)) {
                mt_log("[skin] %s is not a layout", path);
                cJSON_Delete(l->doc);
                l->doc = NULL;
            }
            l->next = k->layouts;
            k->layouts = l;
        }
        if (l->doc) return l->doc;
    }
    return NULL;
}

/* ---------------- Views ---------------- */

typedef struct {
    char *k, *v;
} kv;

typedef struct {
    char *kind;
    kv *f;
    int nf;
} item;

typedef struct {
    char *key;
    item *it;
    int n;
    item *old; /* between skin_list_begin and skin_list_end: what the widgets were built from */
    int nold;
    int open;
} list;

enum { T_BOX, T_LABEL, T_IMAGE, T_BAR, T_SPINNER, T_LIST, T_RICH };

typedef struct node {
    struct node *next;
    struct node *owner; /* the list whose item this is part of, NULL = none */
    int li, ii;         /* that list and item (owner != NULL) */
    lv_obj_t *obj;
    const cJSON *def;
    uint8_t type;
    uint8_t loaded;         /* image: there to show */
    uint8_t dyn;            /* x, y, w, h (bits 0-3) come from values */
    uint8_t fitted;         /* label with "fit": a step was chosen for its text */
    uint8_t busy;           /* image: its "loaded" is being set (what depends on it does not ask anew meanwhile) */
    char *text;             /* label: as set (LVGL writes the dots into its own) */
    char *lkey;             /* list: the key of its items ("rows", in an item of that list "rows.3.cells") */
    uint32_t if_main, if_ind; /* the "style_if"/"indicator_if" entries applied */
    char *url;              /* image: asked for */
    double zoom;            /* the share of the size it goes along with */
    int z;                  /* ... and what comes of it (thousandths) */
    int32_t w, h;           /* room in it, -1 = not known before it is laid out */
    int rows;               /* list with "row_h": how many rows there is room for, and how high each is */
    int32_t row_h;
} node;

#define N_PICS 2

struct skin_view {
    struct skin_view *next;
    struct {
        char key[32];
        const lv_image_dsc_t *dsc; /* of the code */
    } pics[N_PICS];
    char screen[32];
    lv_obj_t *parent, *root;
    skin *sk;
    const cJSON *def;
    skin_built_cb built;
    void *user;
    kv *vals;
    int nvals;
    list *lists;
    int nlists;
    node *nodes;
    int shown;
    int index; /* among the children of the parent (kept over a new build), -1 = the last */
};

static skin_view *g_views;

/* the choice: for all, and for each group */
static const struct {
    const char *screen, *group;
} GROUP_OF[] = {{"banner", "banner"},    {"number", "banner"},         {"tshift", "banner"}, {"message", "banner"},
                {"busy", "banner"},      {"guide", "guide"},           {"search", "guide"}, {"list", "list"},     {"info", "info"},
                {"radio", "radio"},      {"recdlg", "recordings"}, {"recordings", "recordings"}, {"choice", "menu"},   {"settings", "menu"},
                {"server", "menu"},      {"spectrum", "menu"},         {"dish", "banner"},
                {"dish_page", "menu"}};
static const char *const GROUPS[] = {"banner", "guide", "list", "info", "radio", "recordings", "menu", NULL};
#define N_GROUPS 7
static char g_all[32] = "classic", g_group[N_GROUPS][32];

const char *skin_group(int i) { return i >= 0 && i < N_GROUPS ? GROUPS[i] : NULL; }

static skin *skin_for(const char *screen) {
    const char *group = NULL;
    for (size_t i = 0; i < sizeof(GROUP_OF) / sizeof(GROUP_OF[0]); i++)
        if (!strcmp(GROUP_OF[i].screen, screen)) group = GROUP_OF[i].group;
    skin *sk = NULL;
    for (int i = 0; group && i < N_GROUPS; i++)
        if (!strcmp(GROUPS[i], group) && g_group[i][0]) sk = skin_find(g_group[i]);
    if (!sk || !layout_of(sk, screen)) sk = skin_find(g_all);
    if (!sk || !layout_of(sk, screen)) sk = skin_find("classic");
    return sk && layout_of(sk, screen) ? sk : NULL;
}

/* ---- values ---- */

static char *dup(const char *s) {
    size_t n = strlen(s ? s : "") + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s ? s : "", n);
    return d;
}

static const char *kv_get(const kv *a, int n, const char *k) {
    for (int i = 0; i < n; i++)
        if (!strcmp(a[i].k, k)) return a[i].v;
    return NULL;
}

/* 1 = new or changed */
static int kv_set(kv **a, int *n, const char *k, const char *v) {
    if (!v) v = "";
    for (int i = 0; i < *n; i++) {
        if (strcmp((*a)[i].k, k)) continue;
        if (!strcmp((*a)[i].v, v)) return 0;
        char *d = dup(v);
        if (!d) return 0;
        free((*a)[i].v);
        (*a)[i].v = d;
        return 1;
    }
    kv *na = realloc(*a, (size_t) (*n + 1) * sizeof(kv));
    if (!na) return 0;
    *a = na;
    na[*n].k = dup(k);
    na[*n].v = dup(v);
    if (!na[*n].k || !na[*n].v) {
        free(na[*n].k);
        free(na[*n].v);
        return 0;
    }
    (*n)++;
    return 1;
}

static list *list_find(skin_view *v, const char *key) {
    for (int i = 0; i < v->nlists; i++)
        if (!strcmp(v->lists[i].key, key)) return &v->lists[i];
    return NULL;
}

/* the value a node sees: a field of its item first, then that of the view */
static const char *lookup(const skin_view *v, const node *n, const char *k) {
    for (const node *o = n; o && o->owner; o = o->owner) {
        if (o->li >= v->nlists || o->ii >= v->lists[o->li].n) continue;
        const item *it = &v->lists[o->li].it[o->ii];
        const char *r = kv_get(it->f, it->nf, k);
        if (r) return r;
    }
    const char *r = kv_get(v->vals, v->nvals, k);
    return r ? r : "";
}

const char *skin_get(const skin_view *v, const char *key) { return v ? lookup(v, NULL, key) : ""; }

typedef struct {
    char *s;
    size_t n, cap;
} sbuf;

static void sb_add(sbuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *ns = realloc(b->s, cap);
        if (!ns) return;
        b->s = ns;
        b->cap = cap;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}

/* "{now.title}" a value, "{@Next}" a text of the user interface in its language; the rest as it is */
static char *expand(const skin_view *v, const node *n, const char *t) {
    sbuf b = {0};
    sb_add(&b, "", 0);
    while (t && *t) {
        const char *o = strchr(t, '{'), *c = o ? strchr(o, '}') : NULL;
        if (!c) {
            sb_add(&b, t, strlen(t));
            break;
        }
        sb_add(&b, t, (size_t) (o - t));
        char key[200];
        size_t kl = (size_t) (c - o - 1);
        if (kl < sizeof(key)) {
            memcpy(key, o + 1, kl);
            key[kl] = 0;
            const char *val = key[0] == '@' ? tr(key + 1) : lookup(v, n, key);
            sb_add(&b, val, strlen(val));
        }
        t = c + 1;
    }
    return b.s;
}

/* capitals, in place: ASCII and the letters of Latin-1 (two bytes in UTF-8, as their capitals) */
static void upper(char *t) {
    for (unsigned char *p = (unsigned char *) t; *p; p++) {
        if (*p >= 'a' && *p <= 'z') *p = (unsigned char) (*p - 32);
        else if (*p == 0xC3 && p[1] >= 0xA0 && p[1] <= 0xBE && p[1] != 0xB7) *++p -= 0x20;
        else if (*p >= 0xC0 && p[1]) p++;
    }
}

static int tmpl_refs(const char *t, const char *key) {
    size_t kl = strlen(key);
    for (const char *o = t ? strchr(t, '{') : NULL; o; o = strchr(o + 1, '{'))
        if (!strncmp(o + 1, key, kl) && o[1 + kl] == '}') return 1;
    return 0;
}

/* a condition: "key" (set and not "0"), "!key", "key=text", "key!=text", "key<N", "key>N" (numbers; "key>Npx": a
 * measure of the skin, which goes along with the size); several joined by " & " */
static int cond_one(const skin_view *v, const node *n, const char *s, size_t len, const char *refs) {
    char buf[200];
    if (len >= sizeof(buf)) return 0;
    memcpy(buf, s, len);
    buf[len] = 0;
    char *p = buf;
    while (*p == ' ') p++;
    for (char *e = p + strlen(p); e > p && e[-1] == ' ';) *--e = 0;
    int neg = 0;
    if (*p == '!') {
        neg = 1;
        p++;
    }
    char *cmp = strpbrk(p, "<>");
    if (cmp && !strchr(p, '=')) { /* numbers: "key<N", "key>N" */
        char op = *cmp;
        *cmp = 0;
        if (refs) return !strcmp(p, refs);
        char *unit;
        int val = atoi(lookup(v, n, p)), than = (int) strtol(cmp + 1, &unit, 10);
        if (n && !strcmp(unit, "px")) than = zoomed(than, n->z);
        int r = op == '<' ? val < than : val > than;
        return neg ? !r : r;
    }
    char *eq = strchr(p, '='), *lit = NULL;
    if (eq) {
        lit = eq + 1;
        if (eq > p && eq[-1] == '!') {
            neg = !neg;
            eq[-1] = 0;
        }
        *eq = 0;
    }
    if (refs) return !strcmp(p, refs);
    const char *val = lookup(v, n, p);
    int r = lit ? !strcmp(val, lit) : (val[0] && strcmp(val, "0"));
    return neg ? !r : r;
}

static int cond_eval(const skin_view *v, const node *n, const char *s, const char *refs) {
    int all = 1, any = 0;
    while (s && *s) {
        const char *amp = strchr(s, '&');
        size_t len = amp ? (size_t) (amp - s) : strlen(s);
        int r = cond_one(v, n, s, len, refs);
        all &= r;
        any |= r;
        s = amp ? amp + 1 : s + len;
    }
    return refs ? any : all;
}

static const char *str(const cJSON *def, const char *k) {
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(def, k);
    return cJSON_IsString(e) ? e->valuestring : NULL;
}

static const char *const GEO[] = {"x", "y", "w", "h"};

/* does what the node shows depend on this value? */
static int node_refs(const node *n, const char *key) {
    const cJSON *d = n->def, *e;
    if (tmpl_refs(str(d, "text"), key) || tmpl_refs(str(d, "src"), key)) return 1;
    for (int g = 0; g < 4; g++)
        if ((n->dyn & (1 << g)) && tmpl_refs(str(d, GEO[g]), key)) return 1;
    cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(d, "spans"))
        if (tmpl_refs(str(e, "text"), key)) return 1;
    const char *s = str(d, "value");
    if (s && !strcmp(s, key)) return 1;
    if ((s = str(d, "visible")) && cond_eval(NULL, NULL, s, key)) return 1;
    static const char *const maps[] = {"states", "style_if", "indicator_if"};
    for (int m = 0; m < 3; m++) {
        const cJSON *o = cJSON_GetObjectItemCaseSensitive(d, maps[m]);
        cJSON_ArrayForEach(e, o) {
            const char *c = m == 0 ? (cJSON_IsString(e) ? e->valuestring : NULL) : e->string;
            if (c && cond_eval(NULL, NULL, c, key)) return 1;
        }
    }
    return 0;
}

static void flag(lv_obj_t *o, lv_obj_flag_t f, int on) {
    if (lv_obj_has_flag(o, f) == (on != 0)) return;
    if (on) lv_obj_add_flag(o, f);
    else lv_obj_remove_flag(o, f);
}

static void on_image(void *user, const char *url, const lv_image_dsc_t *dsc) {
    (void) user;
    for (skin_view *v = g_views; v; v = v->next) {
        for (node *n = v->nodes; n; n = n->next) {
            if (n->type != T_IMAGE || !n->url || strcmp(n->url, url ? url : "")) continue;
            n->loaded = dsc != NULL;
            if (dsc) lv_image_set_src(n->obj, dsc);
            const char *c = str(n->def, "visible");
            flag(n->obj, LV_OBJ_FLAG_HIDDEN, !n->loaded || (c && !cond_eval(v, n, c, NULL)));
            n->busy = 1;
            if ((c = str(n->def, "loaded"))) skin_int(v, c, n->loaded); /* for what stands in for the picture */
            n->busy = 0;
        }
    }
}

/* is a picture on one of the screens (also on a hidden one, which shows it again)? */
static int image_in_use(const char *url) {
    for (const skin_view *v = g_views; v; v = v->next)
        for (const node *n = v->nodes; n; n = n->next)
            if (n->url && !strcmp(n->url, url)) return 1;
    return 0;
}

/* is one of the styles named in a also named in b? */
static int styles_meet(const cJSON *a, const cJSON *b) {
    if (!cJSON_IsString(a) || !cJSON_IsString(b)) return 0;
    for (const char *p = a->valuestring; *p;) {
        size_t n = strcspn(p, " ");
        for (const char *q = b->valuestring; n && *q;) {
            size_t m = strcspn(q, " ");
            if (m == n && !strncmp(p, q, n)) return 1;
            q += m;
            while (*q == ' ') q++;
        }
        p += n;
        while (*p == ' ') p++;
    }
    return 0;
}

static void cond_styles(skin_view *v, node *n, const char *map, const char *always, lv_part_t part, uint32_t *applied) {
    const cJSON *o = cJSON_GetObjectItemCaseSensitive(n->def, map), *e, *f;
    const cJSON *base = cJSON_GetObjectItemCaseSensitive(n->def, always);
    uint32_t want = 0;
    int i = 0;
    cJSON_ArrayForEach(e, o) {
        if (i < 32 && cond_eval(v, n, e->string, NULL)) want |= 1u << i;
        i++;
    }
    if (want == *applied) return;
    /* a later one goes before an earlier one, whichever came first: from the first that changes, all anew */
    uint32_t diff = want ^ *applied, from = diff & (~diff + 1);
    /* LVGL takes a style away wherever it is on the object: when one that stays has the same one, all are put on anew */
    int again = 0;
    i = 0;
    cJSON_ArrayForEach(e, o) {
        if (i < 32 && (*applied & (1u << i)) >= from) {
            int k = 0;
            again |= styles_meet(e, base);
            cJSON_ArrayForEach(f, o) {
                if (k < i && (*applied & (1u << k)) && (1u << k) < from) again |= styles_meet(e, f);
                k++;
            }
        }
        i++;
    }
    if (again) from = 1;
    i = 0;
    cJSON_ArrayForEach(e, o) {
        if (i < 32 && (*applied & (1u << i)) >= from) styles_put(v->sk, n->obj, e, part, 0, n->z);
        i++;
    }
    if (again) {
        styles_put(v->sk, n->obj, base, part, 0, n->z);
        styles_put(v->sk, n->obj, base, part, 1, n->z);
    }
    i = 0;
    cJSON_ArrayForEach(e, o) {
        if (i < 32 && (want & (1u << i)) >= from) styles_put(v->sk, n->obj, e, part, 1, n->z);
        i++;
    }
    *applied = want;
}

/* "fit": a label goes through steps (font, lines) until its text has room in its width "w"; what is too long for the
 * last one ends in dots. As wide as "w" with "fixed" or with several lines, else as wide as its text. */
static void fit_apply(skin_view *v, node *n, const cJSON *fit) {
    const cJSON *e, *w = cJSON_GetObjectItemCaseSensitive(n->def, "w");
    int32_t width = cJSON_IsNumber(w) ? zoomed(w->valueint, n->z) : n->w >= 0 ? n->w : lv_obj_get_width(n->obj);
    int32_t ls = lv_obj_get_style_text_line_space(n->obj, 0), sp = lv_obj_get_style_text_letter_space(n->obj, 0);
    cJSON_ArrayForEach(e, fit) {
        const char *fs = str(e, "font");
        const cJSON *ln = cJSON_GetObjectItemCaseSensitive(e, "lines");
        int most = cJSON_IsNumber(ln) && ln->valueint > 0 ? ln->valueint : 1;
        const lv_font_t *f = font_of(v->sk, fs ? fs : "", n->z);
        int32_t lh = lv_font_get_line_height(f);
        lv_point_t sz;
        lv_text_get_size(&sz, lv_label_get_text(n->obj), f, sp, ls, width, LV_TEXT_FLAG_NONE);
        int lines = (int) ((sz.y + ls) / (lh + ls));
        if (lines > most && e->next) continue;
        int show = lines > most ? most : lines < 1 ? 1 : lines;
        lv_obj_set_style_text_font(n->obj, f, 0);
        lv_label_set_long_mode(n->obj, lines > most ? LV_LABEL_LONG_MODE_DOTS : LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_width(n->obj, lines > 1 || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(n->def, "fixed")) ? width : LV_SIZE_CONTENT);
        lv_obj_set_height(n->obj, show * lh + (show - 1) * ls);
        return;
    }
}

/* a picture the code has itself ("picture": its key) */
static const lv_image_dsc_t *pic_get(const skin_view *v, const char *key) {
    for (int i = 0; key && i < N_PICS; i++)
        if (v->pics[i].dsc && !strcmp(v->pics[i].key, key)) return v->pics[i].dsc;
    return NULL;
}

/* show what the values say now */
static void node_apply(skin_view *v, node *n) {
    const cJSON *d = n->def, *e;
    const char *s;
    if (n->type == T_LABEL && (s = str(d, "text"))) {
        char *t = expand(v, n, s);
        const char *cs = str(d, "case");
        if (t && cs && !strcmp(cs, "upper")) upper(t);
        const cJSON *fit = cJSON_GetObjectItemCaseSensitive(d, "fit");
        if (t && (!n->text || strcmp(n->text, t) || (fit && !n->fitted))) {
            lv_label_set_text(n->obj, t);
            if (fit) fit_apply(v, n, fit);
            n->fitted = 1;
            free(n->text);
            n->text = t;
            t = NULL;
        }
        free(t);
    }
    if (n->type == T_RICH) {
        uint32_t i = 0;
        int dirty = 0;
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(d, "spans")) {
            lv_span_t *sp = lv_spangroup_get_child(n->obj, (int32_t) i++);
            char *t = expand(v, n, str(e, "text"));
            const char *was = sp ? lv_span_get_text(sp) : NULL;
            if (sp && t && (!was || strcmp(was, t))) {
                lv_span_set_text(sp, t);
                dirty = 1;
            }
            free(t);
        }
        if (dirty) lv_spangroup_refresh(n->obj);
    }
    for (int g = 0; n->dyn && g < 4; g++) {
        if (!(n->dyn & (1 << g))) continue;
        char *t = expand(v, n, str(d, GEO[g]));
        int32_t px = t ? atoi(t) : 0;
        free(t);
        if (g == 0) lv_obj_set_x(n->obj, px);
        else if (g == 1) lv_obj_set_y(n->obj, px);
        else if (g == 2) lv_obj_set_width(n->obj, px);
        else lv_obj_set_height(n->obj, px);
    }
    if (n->type == T_BAR && (s = str(d, "value"))) lv_bar_set_value(n->obj, atoi(lookup(v, n, s)), LV_ANIM_OFF);
    if (n->type == T_IMAGE && !n->busy && (s = str(d, "src"))) {
        char *u = expand(v, n, s);
        if (u && (!n->url || strcmp(n->url, u))) {
            free(n->url);
            n->url = u;
            n->loaded = 0;
            lv_obj_add_flag(n->obj, LV_OBJ_FLAG_HIDDEN);
            lv_image_set_src(n->obj, NULL); /* (the picture before may go from the cache) */
            const char *lk = str(d, "loaded");
            n->busy = 1;
            if (lk) skin_int(v, lk, 0);
            n->busy = 0;
            /* "transient": large pictures of which only the last few stay in the cache */
            if (*u && num(cJSON_GetObjectItemCaseSensitive(d, "transient"))) ui_image_fetch_transient(u, on_image, NULL);
            else if (*u) ui_image_fetch(u, on_image, NULL);
        } else {
            free(u);
        }
    }
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(d, "states");
    cJSON_ArrayForEach(e, st) {
        if (!cJSON_IsString(e)) continue;
        for (int i = 1; i < N_STATES; i++)
            if (!strcmp(e->string, STATE_NAME[i]))
                lv_obj_set_state(n->obj, STATE_FLAG[i], cond_eval(v, n, e->valuestring, NULL) != 0);
    }
    cond_styles(v, n, "style_if", "style", LV_PART_MAIN, &n->if_main);
    cond_styles(v, n, "indicator_if", "indicator", LV_PART_INDICATOR, &n->if_ind);
    if (n->obj != v->root) {
        s = str(d, "visible");
        int on = !s || cond_eval(v, n, s, NULL);
        if (n->type == T_IMAGE && str(d, "src")) on = on && n->loaded;
        if (n->type == T_IMAGE && (s = str(d, "picture"))) on = on && pic_get(v, s);
        flag(n->obj, LV_OBJ_FLAG_HIDDEN, !on);
    }
}

/* ---- building ---- */

/* the parent a node is built into: its size, the share its children go along with, and the room in it (-1 = not known) */
typedef struct {
    double zoom;
    int32_t w, h, row_h;
    uint8_t content; /* bit 0: it is as wide as what is in it, bit 1: as high */
} room;

/* A measure of a layout: a number; "N%" of the room in the parent; "content"; "fill": the room there is from its place
 * on, less what is to stay free after it ("right", "bottom"); "row": the height of a row of the list ("row_h").
 * *px: in pixels, -1 = only LVGL knows. */
static int32_t size_of(const skin_view *v, const cJSON *e, int32_t all, int32_t before, int32_t after, int32_t row_h, int z, int32_t *px) {
    const char *s = cJSON_IsString(e) ? e->valuestring : "";
    size_t n = strlen(s);
    *px = -1;
    if (cJSON_IsNumber(e)) return *px = zoomed(e->valueint, z);
    if (n > 1 && s[n - 1] == '%') {
        int pc = LV_CLAMP(0, atoi(s), 1000);
        if (all >= 0) *px = (int32_t) ((int64_t) all * pc / 100);
        return lv_pct(pc);
    }
    if (!strcmp(s, "fill") && all >= 0) return *px = LV_MAX(all - before - after, 0);
    if (!strcmp(s, "row") && row_h > 0) return *px = row_h;
    if (!strcmp(s, "fill") || !strcmp(s, "row")) mt_log("[skin] %s: \"%s\" in %s has no size to go by", v->sk->id, s, v->screen);
    return LV_SIZE_CONTENT;
}

static const struct {
    const char *name;
    lv_align_t a;
} ALIGNS[] = {{"top_left", LV_ALIGN_TOP_LEFT},       {"top_mid", LV_ALIGN_TOP_MID},       {"top_right", LV_ALIGN_TOP_RIGHT},
              {"left_mid", LV_ALIGN_LEFT_MID},       {"center", LV_ALIGN_CENTER},         {"right_mid", LV_ALIGN_RIGHT_MID},
              {"bottom_left", LV_ALIGN_BOTTOM_LEFT}, {"bottom_mid", LV_ALIGN_BOTTOM_MID}, {"bottom_right", LV_ALIGN_BOTTOM_RIGHT}};

static lv_flex_align_t flex_align(const char *s) {
    if (!s) return LV_FLEX_ALIGN_START;
    if (!strcmp(s, "center")) return LV_FLEX_ALIGN_CENTER;
    if (!strcmp(s, "end")) return LV_FLEX_ALIGN_END;
    if (!strcmp(s, "between")) return LV_FLEX_ALIGN_SPACE_BETWEEN;
    if (!strcmp(s, "around")) return LV_FLEX_ALIGN_SPACE_AROUND;
    if (!strcmp(s, "evenly")) return LV_FLEX_ALIGN_SPACE_EVENLY;
    return LV_FLEX_ALIGN_START;
}

/* is the node as wide (high) as what is in it? (not when it grows in a row or column, or a value gives the size) */
static int by_content(const node *n, int high) {
    const lv_obj_t *o = n->obj;
    if (n->dyn & (high ? 8 : 4)) return 0;
    if ((high ? lv_obj_get_style_height(o, LV_PART_MAIN) : lv_obj_get_style_width(o, LV_PART_MAIN)) != LV_SIZE_CONTENT) return 0;
    const lv_obj_t *p = lv_obj_get_parent(o);
    if (!p || !lv_obj_get_style_flex_grow(o, LV_PART_MAIN) || lv_obj_get_style_layout(p, LV_PART_MAIN) != LV_LAYOUT_FLEX) return 1;
    int column = (lv_obj_get_style_flex_flow(p, LV_PART_MAIN) & LV_FLEX_FLOW_COLUMN) != 0;
    return column != high;
}

/* a share of a parent that is itself as large as its content: LVGL would lay both out for ever */
static int32_t share(const skin_view *v, const room *in, int32_t size, int high) {
    if (!LV_COORD_IS_PCT(size) || !(in->content & (high ? 2 : 1))) return size;
    mt_log("[skin] %s: \"%s\" in %% of a parent that is as %s as its content, in %s", v->sk->id, high ? "h" : "w",
           high ? "high" : "wide", v->screen);
    return LV_SIZE_CONTENT;
}

/* where and how large: x, y, w, h, align; as a child of a row or column: grow, float */
static void place(const skin_view *v, node *n, const cJSON *d, const room *in, int z) {
    const cJSON *w = cJSON_GetObjectItemCaseSensitive(d, "w"), *h = cJSON_GetObjectItemCaseSensitive(d, "h");
    const cJSON *jx = cJSON_GetObjectItemCaseSensitive(d, "x"), *jy = cJSON_GetObjectItemCaseSensitive(d, "y");
    int32_t x = zoomed(num(jx), z), y = zoomed(num(jy), z), px;
    lv_obj_t *o = n->obj;
    if (w) {
        lv_obj_set_width(o, share(v, in, size_of(v, w, in->w, x, zoomed(num(cJSON_GetObjectItemCaseSensitive(d, "right")), z), 0, z, &px), 0));
        n->w = px < 0 ? -1 : LV_MAX(px - lv_obj_get_style_space_left(o, LV_PART_MAIN) - lv_obj_get_style_space_right(o, LV_PART_MAIN), 0);
    }
    if (h) {
        lv_obj_set_height(o, share(v, in, size_of(v, h, in->h, y, zoomed(num(cJSON_GetObjectItemCaseSensitive(d, "bottom")), z), in->row_h, z, &px), 1));
        n->h = px < 0 ? -1 : LV_MAX(px - lv_obj_get_style_space_top(o, LV_PART_MAIN) - lv_obj_get_style_space_bottom(o, LV_PART_MAIN), 0);
    }
    const char *al = str(d, "align");
    if (al) {
        for (size_t i = 0; i < sizeof(ALIGNS) / sizeof(ALIGNS[0]); i++)
            if (!strcmp(ALIGNS[i].name, al)) lv_obj_align(o, ALIGNS[i].a, x, y);
    } else if (jx || jy) {
        lv_obj_set_pos(o, x, y);
    }
    const cJSON *g = cJSON_GetObjectItemCaseSensitive(d, "grow");
    if (g) lv_obj_set_flex_grow(o, (uint8_t) num(g));
    if (num(cJSON_GetObjectItemCaseSensitive(d, "float"))) lv_obj_add_flag(o, LV_OBJ_FLAG_IGNORE_LAYOUT);
}

/* a list with "row_h" and a height: as many rows as fit, stretched to fill it. One more than fits when only a little
 * of it is missing: then they are that much lower. */
static void rows_fit(node *n, int gap) {
    int32_t want = zoomed(num(cJSON_GetObjectItemCaseSensitive(n->def, "row_h")), n->z);
    if (want < 1 || n->h < 1) return;
    n->rows = (int) LV_MAX((n->h + gap + want / 5) / (want + gap), 1);
    n->row_h = (n->h - (n->rows - 1) * gap) / n->rows;
}

/* the height of so many lines of text of the object, with its padding */
static int32_t lines_h(const lv_obj_t *o, int lines) {
    return lines * lv_font_get_line_height(lv_obj_get_style_text_font(o, LV_PART_MAIN)) +
           (lines - 1) * lv_obj_get_style_text_line_space(o, LV_PART_MAIN) + lv_obj_get_style_pad_top(o, LV_PART_MAIN) +
           lv_obj_get_style_pad_bottom(o, LV_PART_MAIN);
}

static node *build(skin_view *v, const cJSON *d, lv_obj_t *parent, node *owner, int li, int ii, int depth, const room *in);

static void list_fill(skin_view *v, node *ln, int depth) {
    list *l = ln->lkey ? list_find(v, ln->lkey) : NULL;
    const cJSON *ts = cJSON_GetObjectItemCaseSensitive(ln->def, "templates");
    const room in = {ln->zoom, ln->w, ln->h, ln->row_h, (uint8_t) (by_content(ln, 0) | by_content(ln, 1) << 1)};
    for (int i = 0; l && i < l->n; i++) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(ts, l->it[i].kind);
        if (!t) t = cJSON_GetObjectItemCaseSensitive(ts, "item");
        if (t) build(v, t, ln->obj, ln, (int) (l - v->lists), i, depth + 1, &in);
    }
}

static node *build(skin_view *v, const cJSON *d, lv_obj_t *parent, node *owner, int li, int ii, int depth, const room *in) {
    if (!cJSON_IsObject(d) || depth > 24) return NULL;
    /* another layout file in this place; x, y, align of this entry move it */
    const char *inc = str(d, "include");
    if (inc) {
        const cJSON *sub = layout_of(v->sk, inc);
        if (!sub) {
            mt_log("[skin] %s: no layout \"%s\" to include", v->sk->id, inc);
            return NULL;
        }
        static const cJSON *open[32]; /* the layouts this one is in */
        static int nopen;
        for (int i = 0; i < nopen; i++)
            if (open[i] == sub) {
                mt_log("[skin] %s: the layout \"%s\" includes itself", v->sk->id, inc);
                return NULL;
            }
        if (nopen == 32) return NULL;
        open[nopen++] = sub;
        node *n = build(v, sub, parent, owner, li, ii, depth + 1, in);
        nopen--;
        if (n) place(v, n, d, in, Z1 + (int) lround((g_size - 100) * 10 * in->zoom));
        return n;
    }
    const char *type = str(d, "type");
    node *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    n->def = d;
    n->owner = owner;
    n->li = li;
    n->ii = ii;
    const cJSON *zm = cJSON_GetObjectItemCaseSensitive(d, "zoom");
    n->zoom = cJSON_IsNumber(zm) ? LV_CLAMP(0, zm->valuedouble, 1) : in->zoom;
    n->z = Z1 + (int) lround((g_size - 100) * 10 * n->zoom);
    n->w = n->h = -1;
    if (type && !strcmp(type, "label")) {
        n->type = T_LABEL;
        n->obj = lv_label_create(parent);
        lv_label_set_text(n->obj, "");
    } else if (type && !strcmp(type, "image")) {
        n->type = T_IMAGE;
        n->obj = lv_image_create(parent);
        const char *fit = str(d, "fit");
        lv_image_set_inner_align(n->obj, fit && !strcmp(fit, "cover")     ? LV_IMAGE_ALIGN_COVER
                                         : fit && !strcmp(fit, "stretch") ? LV_IMAGE_ALIGN_STRETCH
                                         : fit && !strcmp(fit, "center")  ? LV_IMAGE_ALIGN_CENTER
                                                                          : LV_IMAGE_ALIGN_CONTAIN);
    } else if (type && !strcmp(type, "rich")) {
        n->type = T_RICH;
        n->obj = lv_spangroup_create(parent);
    } else if (type && !strcmp(type, "bar")) {
        n->type = T_BAR;
        n->obj = lv_bar_create(parent);
        lv_bar_set_range(n->obj, 0, 1000);
    } else if (type && !strcmp(type, "spinner")) {
        n->type = T_SPINNER;
        n->obj = lv_spinner_create(parent);
        const cJSON *ms = cJSON_GetObjectItemCaseSensitive(d, "ms"), *arc = cJSON_GetObjectItemCaseSensitive(d, "arc");
        lv_spinner_set_anim_params(n->obj, ms ? (uint32_t) num(ms) : 1000, arc ? (uint32_t) num(arc) : 200);
    } else { /* box, list, slot */
        n->type = type && !strcmp(type, "list") ? T_LIST : T_BOX;
        n->obj = lv_obj_create(parent);
        lv_obj_remove_style_all(n->obj);
        lv_obj_set_size(n->obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_remove_flag(n->obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(n->obj, LV_OBJ_FLAG_CLICKABLE);
        /* "scroll": what does not fit can be scrolled to (skin_item_show), without a scrollbar */
        if (num(cJSON_GetObjectItemCaseSensitive(d, "scroll"))) {
            lv_obj_add_flag(n->obj, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_scrollbar_mode(n->obj, LV_SCROLLBAR_MODE_OFF);
        }
        const char *items = n->type == T_LIST ? str(d, "items") : NULL;
        if (items) { /* in an item of a list: the list of that item */
            char k[200];
            if (owner && owner->lkey) snprintf(k, sizeof(k), "%.120s.%d.%.60s", owner->lkey, ii, items);
            else snprintf(k, sizeof(k), "%.190s", items);
            n->lkey = dup(k);
        }
    }
    for (int g = 0; g < 4; g++) {
        const char *gs = str(d, GEO[g]);
        if (gs && strchr(gs, '{')) n->dyn |= (uint8_t) (1 << g);
    }
    n->next = v->nodes;
    v->nodes = n;

    styles_put(v->sk, n->obj, cJSON_GetObjectItemCaseSensitive(d, "style"), LV_PART_MAIN, 1, n->z);
    styles_put(v->sk, n->obj, cJSON_GetObjectItemCaseSensitive(d, "indicator"), LV_PART_INDICATOR, 1, n->z);
    place(v, n, d, in, n->z);

    const char *flow = str(d, "flow");
    if (flow) {
        lv_obj_set_flex_flow(n->obj, !strcmp(flow, "column")     ? LV_FLEX_FLOW_COLUMN
                                     : !strcmp(flow, "row_wrap") ? LV_FLEX_FLOW_ROW_WRAP
                                                                 : LV_FLEX_FLOW_ROW);
        /* (the items sit in a track as wide as the widest of them: it goes where they go, unless told otherwise) */
        const char *cross = str(d, "cross"), *track = str(d, "track");
        lv_obj_set_flex_align(n->obj, flex_align(str(d, "main")), flex_align(cross), flex_align(track ? track : cross));
    }
    const cJSON *gap = cJSON_GetObjectItemCaseSensitive(d, "gap");
    if (gap) {
        lv_obj_set_style_pad_row(n->obj, zoomed(num(gap), n->z), 0);
        lv_obj_set_style_pad_column(n->obj, zoomed(num(gap), n->z), 0);
    }
    if (n->type == T_LIST) rows_fit(n, lv_obj_get_style_pad_row(n->obj, LV_PART_MAIN));
    if (n->type == T_LABEL) {
        /* long: "dots", "scroll", "clip" keep the label at "lines" lines (1), "wrap" lets it grow */
        const char *lg = str(d, "long");
        const cJSON *lines = cJSON_GetObjectItemCaseSensitive(d, "lines");
        if (lg && strcmp(lg, "wrap")) {
            lv_label_set_long_mode(n->obj, !strcmp(lg, "scroll")  ? LV_LABEL_LONG_MODE_SCROLL
                                           : !strcmp(lg, "clip") ? LV_LABEL_LONG_MODE_CLIP
                                                                 : LV_LABEL_LONG_MODE_DOTS);
            const cJSON *ml = cJSON_GetObjectItemCaseSensitive(d, "max_lines");
            if (ml) lv_obj_set_style_max_height(n->obj, lines_h(n->obj, num(ml)), 0); /* as high as its text, up to here */
            else lv_obj_set_height(n->obj, lines_h(n->obj, lines ? num(lines) : 1));
        }
    }
    if (n->type == T_RICH) {
        /* as a label: one line cut with dots unless told otherwise; each span with the text properties of its style */
        const char *lg = str(d, "long");
        const cJSON *lines = cJSON_GetObjectItemCaseSensitive(d, "lines"), *sp;
        if (!lg || strcmp(lg, "wrap")) {
            lv_spangroup_set_overflow(n->obj, lg && !strcmp(lg, "clip") ? LV_SPAN_OVERFLOW_CLIP : LV_SPAN_OVERFLOW_ELLIPSIS);
            lv_spangroup_set_max_lines(n->obj, lines ? num(lines) : 1);
            lv_obj_set_height(n->obj, lines_h(n->obj, lines ? num(lines) : 1));
        }
        cJSON_ArrayForEach(sp, cJSON_GetObjectItemCaseSensitive(d, "spans"))
            span_style(v->sk, lv_span_get_style(lv_spangroup_add_span(n->obj)), cJSON_GetObjectItemCaseSensitive(sp, "style"), n->z);
    }
    const cJSON *c;
    const room mine = {n->zoom, n->w, n->h, 0, (uint8_t) (by_content(n, 0) | by_content(n, 1) << 1)};
    const cJSON *fixed = cJSON_GetObjectItemCaseSensitive(d, "children");
    if (n->type == T_LIST && fixed) mt_log("[skin] %s: a list in %s has \"children\": not shown", v->sk->id, v->screen);
    else cJSON_ArrayForEach(c, fixed) build(v, c, n->obj, owner, li, ii, depth + 1, &mine);
    if (n->type == T_LIST) list_fill(v, n, depth); /* (what is in it is its items only: list_clean) */
    if (n->type == T_IMAGE && pic_get(v, str(d, "picture"))) lv_image_set_src(n->obj, pic_get(v, str(d, "picture")));
    node_apply(v, n);
    return n;
}

static int owned_by(const node *n, const node *ln) {
    for (const node *o = n->owner; o; o = o->owner)
        if (o == ln) return 1;
    return 0;
}

static void node_free(node *n) {
    free(n->url);
    free(n->text);
    free(n->lkey);
    free(n);
}

/* the items of a list node go: their objects and nodes */
static void list_clean(skin_view *v, node *ln) {
    lv_obj_clean(ln->obj);
    for (node **pp = &v->nodes; *pp;) {
        node *n = *pp;
        if (owned_by(n, ln)) {
            *pp = n->next;
            node_free(n);
        } else {
            pp = &n->next;
        }
    }
}

static void view_drop(skin_view *v) {
    if (v->root) {
        v->index = (int) lv_obj_get_index(v->root);
        lv_obj_delete(v->root);
    }
    v->root = NULL;
    while (v->nodes) {
        node *n = v->nodes;
        v->nodes = n->next;
        node_free(n);
    }
}

static void view_build(skin_view *v) {
    view_drop(v);
    v->sk = skin_for(v->screen);
    v->def = v->sk ? layout_of(v->sk, v->screen) : NULL;
    if (!v->def) return;
    const room screen = {0, lv_display_get_horizontal_resolution(NULL), lv_display_get_vertical_resolution(NULL), 0, 0};
    node *n = build(v, v->def, v->parent, NULL, 0, 0, 0, &screen);
    if (!n) return;
    v->root = n->obj;
    if (v->index >= 0) lv_obj_move_to_index(v->root, v->index); /* behind and before what it was */
    /* what comes in from beyond the edge is not a reason for its parent to scroll (and to show a scrollbar) */
    if (cJSON_GetObjectItemCaseSensitive(v->def, "show") || cJSON_GetObjectItemCaseSensitive(v->def, "hide"))
        lv_obj_add_flag(v->root, LV_OBJ_FLAG_FLOATING);
    flag(v->root, LV_OBJ_FLAG_HIDDEN, !v->shown);
    if (v->built) v->built(v, v->user);
}

skin_view *skin_view_new(const char *screen, lv_obj_t *parent, skin_built_cb built, void *user) {
    skin_view *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    snprintf(v->screen, sizeof(v->screen), "%s", screen);
    v->parent = parent ? parent : lv_screen_active();
    v->built = built;
    v->user = user;
    v->index = -1;
    view_build(v);
    if (!v->root) {
        mt_log("[skin] no layout for \"%s\"", screen);
        free(v);
        return NULL;
    }
    v->next = g_views;
    g_views = v;
    return v;
}

static void changed(skin_view *v, const char *key) {
    for (node *n = v->nodes; n; n = n->next)
        if (node_refs(n, key)) node_apply(v, n);
}

void skin_str(skin_view *v, const char *key, const char *val) {
    if (v && kv_set(&v->vals, &v->nvals, key, val)) changed(v, key);
}

void skin_int(skin_view *v, const char *key, int val) {
    char b[16];
    snprintf(b, sizeof(b), "%d", val);
    skin_str(v, key, b);
}

void skin_fmt(skin_view *v, const char *key, const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    skin_str(v, key, b);
}

static void items_free(item *it, int n) {
    for (int i = 0; i < n; i++) {
        for (int f = 0; f < it[i].nf; f++) {
            free(it[i].f[f].k);
            free(it[i].f[f].v);
        }
        free(it[i].f);
        free(it[i].kind);
    }
    free(it);
}

/* a list is filled anew between begin and end; its widgets stay until the end, and stay for good when the new
 * items are of the same kinds in the same order (then they only show the new values) */
void skin_list_begin(skin_view *v, const char *key) {
    if (!v) return;
    list *l = list_find(v, key);
    if (!l) {
        list *nl = realloc(v->lists, (size_t) (v->nlists + 1) * sizeof(list));
        if (!nl) return;
        v->lists = nl;
        memset(&nl[v->nlists], 0, sizeof(list));
        nl[v->nlists].key = dup(key);
        if (!nl[v->nlists].key) return;
        l = &nl[v->nlists++];
    } else {
        items_free(l->old, l->nold); /* (a begin without its end) */
        l->old = l->it;
        l->nold = l->n;
        l->it = NULL;
        l->n = 0;
    }
    l->open = 1;
}

int skin_list_add(skin_view *v, const char *key, const char *kind) {
    list *l = v ? list_find(v, key) : NULL;
    if (!l) return -1;
    item *ni = realloc(l->it, (size_t) (l->n + 1) * sizeof(item));
    if (!ni) return -1;
    l->it = ni;
    memset(&ni[l->n], 0, sizeof(item));
    ni[l->n].kind = dup(kind ? kind : "item");
    return ni[l->n].kind ? l->n++ : -1;
}

/* is the node part of the item? (also inside a list of that item) */
static int in_item(const node *n, int li, int index) {
    for (const node *o = n; o && o->owner; o = o->owner)
        if (o->li == li && o->ii == index) return 1;
    return 0;
}

void skin_item_str(skin_view *v, const char *key, int index, const char *field, const char *val) {
    list *l = v ? list_find(v, key) : NULL;
    if (!l || index < 0 || index >= l->n) return;
    if (!kv_set(&l->it[index].f, &l->it[index].nf, field, val) || l->open) return;
    /* a field of an item that stands: what shows it follows */
    int li = (int) (l - v->lists);
    for (node *n = v->nodes; n; n = n->next)
        if (in_item(n, li, index) && node_refs(n, field)) node_apply(v, n);
}

void skin_item_int(skin_view *v, const char *key, int index, const char *field, int val) {
    char b[16];
    snprintf(b, sizeof(b), "%d", val);
    skin_item_str(v, key, index, field, b);
}

void skin_item_fmt(skin_view *v, const char *key, int index, const char *field, const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    skin_item_str(v, key, index, field, b);
}

void skin_list_end(skin_view *v, const char *key) {
    list *l = v ? list_find(v, key) : NULL;
    if (!l) return;
    int same = l->nold == l->n;
    for (int i = 0; same && i < l->n; i++) same = !strcmp(l->old[i].kind, l->it[i].kind);
    items_free(l->old, l->nold);
    l->old = NULL;
    l->nold = 0;
    l->open = 0;
    for (node *n = v->nodes; n; n = n->next) {
        if (n->type != T_LIST || !n->lkey || strcmp(n->lkey, key)) continue;
        if (same && (int) lv_obj_get_child_count(n->obj) == l->n) {
            for (node *m = v->nodes; m; m = m->next)
                if (owned_by(m, n)) node_apply(v, m);
        } else {
            list_clean(v, n);
            list_fill(v, n, 0);
        }
    }
    char nk[220];
    snprintf(nk, sizeof(nk), "%s.n", key);
    skin_int(v, nk, l->n);
}

static node *list_node(skin_view *v, const char *key) {
    for (node *n = v ? v->nodes : NULL; n; n = n->next)
        if (n->type == T_LIST && n->lkey && !strcmp(n->lkey, key)) return n;
    return NULL;
}

lv_obj_t *skin_item_obj(skin_view *v, const char *key, int index, const char *id) {
    node *ln = list_node(v, key);
    if (!ln || index < 0) return NULL;
    if (!id) return index < (int) lv_obj_get_child_count(ln->obj) ? lv_obj_get_child(ln->obj, index) : NULL;
    for (node *n = v->nodes; n; n = n->next) {
        const char *i = str(n->def, "id");
        if (i && n->owner == ln && n->ii == index && !strcmp(i, id)) return n->obj;
    }
    return NULL;
}

int skin_item_at(skin_view *v, const char *key, int x, int y) {
    node *ln = list_node(v, key);
    if (!ln) return -1;
    lv_obj_update_layout(ln->obj);
    /* (what is scrolled out of its box is not there) */
    for (lv_obj_t *p = ln->obj; p && p != v->root; p = lv_obj_get_parent(p))
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_SCROLLABLE) && !ui_hit(p, x, y)) return -1;
    int n = (int) lv_obj_get_child_count(ln->obj);
    for (int i = 0; i < n; i++)
        if (ui_hit(lv_obj_get_child(ln->obj, i), x, y)) return i;
    return -1;
}

void skin_item_show(skin_view *v, const char *key, int index) {
    lv_obj_t *o = skin_item_obj(v, key, index, NULL);
    if (!o) return;
    lv_obj_update_layout(v->root);
    if (index > 0) {
        lv_obj_scroll_to_view_recursive(o, LV_ANIM_OFF);
        return;
    }
    /* the first item: with what is above it (a title) */
    for (lv_obj_t *p = o; p && p != v->root; p = lv_obj_get_parent(p))
        if (lv_obj_has_flag(lv_obj_get_parent(p), LV_OBJ_FLAG_SCROLLABLE)) lv_obj_scroll_to_y(lv_obj_get_parent(p), 0, LV_ANIM_OFF);
}

void skin_front(skin_view *v) {
    if (v && v->root) lv_obj_move_foreground(v->root);
}

lv_color_t skin_color(const skin_view *v, const char *name) {
    lv_color_t c = lv_color_white();
    int a;
    if (v && v->sk) color_of(v->sk, name, &c, &a);
    return c;
}

/* a number, or "@<list>.count" (the rows there is room for) / "@<list>.width" (of the room in the list) */
int skin_param(const skin_view *v, const char *name, int def) {
    const cJSON *e = v ? cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(v->def, "params"), name) : NULL;
    if (cJSON_IsNumber(e)) return e->valueint;
    if (!cJSON_IsString(e) || e->valuestring[0] != '@') return def;
    const char *what = strrchr(e->valuestring, '.');
    for (const node *n = v->nodes; what && n; n = n->next) {
        if (n->type != T_LIST || !n->lkey || strncmp(n->lkey, e->valuestring + 1, (size_t) (what - e->valuestring - 1)) ||
            n->lkey[what - e->valuestring - 1])
            continue;
        int r = !strcmp(what, ".count") ? n->rows : !strcmp(what, ".width") ? (int) n->w : 0;
        if (r > 0) return r;
    }
    mt_log("[skin] %s: param \"%s\" of %s: nothing known of %s", v->sk->id, name, v->screen, e->valuestring);
    return def;
}

lv_obj_t *skin_root(skin_view *v) { return v ? v->root : NULL; }

lv_obj_t *skin_obj(skin_view *v, const char *id) {
    for (node *n = v ? v->nodes : NULL; n; n = n->next) {
        const char *i = str(n->def, "id");
        if (i && !strcmp(i, id)) return n->obj;
    }
    return NULL;
}

/* ---- showing and hiding ---- */

static void a_opa(void *o, int32_t x) { lv_obj_set_style_opa(o, (lv_opa_t) x, 0); }
static void a_tx(void *o, int32_t x) { lv_obj_set_style_translate_x(o, x, 0); }
static void a_ty(void *o, int32_t x) { lv_obj_set_style_translate_y(o, x, 0); }

static void rest(lv_obj_t *o) {
    lv_anim_delete(o, NULL);
    lv_obj_set_style_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_x(o, 0, 0);
    lv_obj_set_style_translate_y(o, 0, 0);
}

static void hidden(lv_anim_t *a) {
    skin_view *v = lv_anim_get_user_data(a);
    if (!v || v->shown || a->var != v->root) return;
    lv_obj_add_flag(v->root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_opa(v->root, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_x(v->root, 0, 0);
    lv_obj_set_style_translate_y(v->root, 0, 0);
}

static void run(skin_view *v, lv_anim_exec_xcb_t cb, int32_t from, int32_t to, int ms, int last) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, v->root);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, (uint32_t) ms);
    lv_anim_set_path_cb(&a, v->shown ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    lv_anim_set_user_data(&a, v);
    if (last && !v->shown) lv_anim_set_completed_cb(&a, hidden);
    lv_anim_start(&a);
}

void skin_picture(skin_view *v, const char *key, const lv_image_dsc_t *dsc) {
    int i = 0;
    while (v && i < N_PICS && v->pics[i].key[0] && strcmp(v->pics[i].key, key) != 0) i++;
    if (!v || i == N_PICS) return;
    snprintf(v->pics[i].key, sizeof(v->pics[i].key), "%s", key);
    v->pics[i].dsc = dsc;
    for (node *n = v->nodes; n; n = n->next) {
        const char *p = n->type == T_IMAGE ? str(n->def, "picture") : NULL;
        if (!p || strcmp(p, key) != 0) continue;
        lv_image_set_src(n->obj, dsc);
        node_apply(v, n);
    }
}

/* "show"/"hide" of the layout: {"ms": 200, "fade": true, "x": 0, "y": 40} - from (show) or to (hide) there */
void skin_show(skin_view *v, int on) {
    if (!v || !v->root) return;
    on = on != 0;
    if (v->shown == on) return;
    v->shown = on;
    rest(v->root);
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(v->def, on ? "show" : "hide");
    int ms = num(cJSON_GetObjectItemCaseSensitive(t, "ms"));
    if (ms <= 0) {
        flag(v->root, LV_OBJ_FLAG_HIDDEN, !on);
        return;
    }
    int x = num(cJSON_GetObjectItemCaseSensitive(t, "x")), y = num(cJSON_GetObjectItemCaseSensitive(t, "y"));
    int fade = num(cJSON_GetObjectItemCaseSensitive(t, "fade"));
    lv_obj_remove_flag(v->root, LV_OBJ_FLAG_HIDDEN);
    if (x) run(v, a_tx, on ? x : 0, on ? 0 : x, ms, 0);
    if (y) run(v, a_ty, on ? y : 0, on ? 0 : y, ms, 0);
    /* (the fade always, if only to have the end of the hiding) */
    run(v, a_opa, on ? (fade ? 0 : 255) : 255, on ? 255 : (fade ? 0 : 255), ms, 1);
}

int skin_shown(const skin_view *v) { return v && v->shown; }

/* ---------------- The skins there are ---------------- */

/* the sizes a skin is in use at */
typedef struct {
    int z;
    uint32_t skins; /* a bit each */
} zuse;
#define MAX_ZUSE 32

static uint32_t users(const zuse *u, int n, int z) {
    for (int i = 0; i < n; i++)
        if (u[i].z == z) return u[i].skins;
    return 0;
}

/* the styles of a skin go, but for those of a size it is in use at */
static void styles_sweep(skin *sk, const zuse *u, int nu) {
    uint32_t bit = 1u << (sk - g_skins);
    for (cstyle **pp = &sk->styles; *pp;) {
        cstyle *cs = *pp;
        if (users(u, nu, cs->z) & bit) {
            pp = &cs->next;
            continue;
        }
        *pp = cs->next;
        for (int s = 0; s < N_STATES; s++) lv_style_reset(&cs->st[s]);
        free(cs);
    }
}

/* the styles and the fonts no view has any more: of skins not in use, and of sizes (each font keeps the glyphs it has
 * drawn) */
static void sweep(void) {
    zuse u[MAX_ZUSE];
    int nu = 0;
    for (const skin_view *v = g_views; v; v = v->next) {
        uint32_t bit = v->root && v->sk ? 1u << (v->sk - g_skins) : 0;
        for (const node *n = bit ? v->nodes : NULL; n; n = n->next) {
            int i = 0;
            while (i < nu && u[i].z != n->z) i++;
            if (i == MAX_ZUSE) return; /* (more sizes than any set of skins has: all stays) */
            if (i == nu) u[nu++] = (zuse) {n->z, 0};
            u[i].skins |= bit;
        }
    }
    for (int i = 0; i < g_nskins; i++) styles_sweep(&g_skins[i], u, nu);
    int k = 0;
    for (int i = 0; i < g_nfonts; i++) {
        g_fonts[i].skins &= users(u, nu, g_fonts[i].z);
        if (g_fonts[i].skins) g_fonts[k++] = g_fonts[i];
        else lv_tiny_ttf_destroy(g_fonts[i].font);
    }
    g_nfonts = k;
}

static void skin_free(skin *sk) {
    styles_sweep(sk, NULL, 0);
    for (layout *l = sk->layouts; l;) {
        layout *nx = l->next;
        cJSON_Delete(l->doc);
        free(l);
        l = nx;
    }
    cJSON_Delete(sk->doc);
    sk->doc = NULL;
    sk->layouts = NULL;
}

static int by_name(const void *a, const void *b) {
    const skin *x = a, *y = b;
    int cx = !strcmp(x->id, "classic"), cy = !strcmp(y->id, "classic");
    return cx != cy ? cy - cx : strcmp(x->name, y->name);
}

static void skin_read(const char *dir, const char *id) {
    skin *sk = &g_skins[g_nskins];
    memset(sk, 0, sizeof(*sk));
    snprintf(sk->id, sizeof(sk->id), "%.*s", (int) sizeof(sk->id) - 1, id);
    snprintf(sk->dir, sizeof(sk->dir), "%s/%.31s", dir, id);
    char path[400];
    snprintf(path, sizeof(path), "%s/skin.json", sk->dir);
    sk->doc = read_json(path, 0);
    if (!cJSON_IsObject(sk->doc)) {
        cJSON_Delete(sk->doc);
        sk->doc = NULL;
        return;
    }
    const char *nm = str(sk->doc, "name");
    snprintf(sk->name, sizeof(sk->name), "%s", nm ? nm : sk->id);
    g_nskins++;
}

static void skins_read(void) {
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/skins", g_res);
    skin_read(dir, "classic"); /* first: what all others fall back on */
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(g_skins[0].id) || !strcmp(e->d_name, "classic")) continue;
        if (g_nskins == MAX_SKINS) {
            mt_log("[skin] more than %d skins: the others are not there", MAX_SKINS);
            break;
        }
        skin_read(dir, e->d_name);
    }
    if (d) closedir(d);
    qsort(g_skins, (size_t) g_nskins, sizeof(skin), by_name);
    for (int i = 0; i < g_nskins; i++) {
        const char *p = str(g_skins[i].doc, "inherits");
        g_skins[i].parent = p ? skin_find(p) : NULL;
        if (g_skins[i].parent == &g_skins[i]) g_skins[i].parent = NULL;
        if (p && !g_skins[i].parent) mt_log("[skin] %s: inherits from \"%s\", which is not there", g_skins[i].id, p);
    }
    /* (a ring of skins that inherit from each other: cut) */
    for (int i = 0; i < g_nskins; i++) {
        int depth = 0;
        for (skin *k = &g_skins[i]; k; k = k->parent)
            if (++depth > MAX_SKINS) {
                g_skins[i].parent = NULL;
                break;
            }
    }
    mt_log("[skin] %d skins in %s", g_nskins, dir);
}

void skin_init(const char *res_dir) {
    snprintf(g_res, sizeof(g_res), "%s", res_dir);
    ui_image_in_use(image_in_use);
    skins_read();
}

int skin_count(void) { return g_nskins; }
const char *skin_id(int i) { return i >= 0 && i < g_nskins ? g_skins[i].id : ""; }
const char *skin_name(int i) { return i >= 0 && i < g_nskins ? g_skins[i].name : ""; }

static void rebuild_all(void) {
    for (skin_view *v = g_views; v; v = v->next)
        if (skin_for(v->screen) != v->sk || !v->root) view_build(v);
    sweep();
}

void skin_select(const char *group, const char *id) {
    if (!group) {
        if (!id || !*id || !skin_find(id)) id = skin_find(SKIN_DEFAULT) ? SKIN_DEFAULT : "classic";
        snprintf(g_all, sizeof(g_all), "%s", id);
    } else {
        for (int i = 0; i < N_GROUPS; i++)
            if (!strcmp(GROUPS[i], group)) snprintf(g_group[i], sizeof(g_group[i]), "%s", id && skin_find(id) ? id : "");
    }
    rebuild_all();
}

void skin_size(int percent) {
    percent = LV_CLAMP(50, percent, 200);
    if (percent == g_size) return;
    g_size = percent;
    for (skin_view *v = g_views; v; v = v->next) {
        int zoom = !v->root;
        for (const node *n = v->nodes; n && !zoom; n = n->next) zoom = n->zoom > 0;
        if (zoom) view_build(v);
    }
    sweep();
}

/* the one dropped last first: each gets its place among the others back */
static void build_back(skin_view *v) {
    if (!v) return;
    build_back(v->next);
    view_build(v);
}

void skin_reload(void) {
    for (skin_view *v = g_views; v; v = v->next) view_drop(v);
    sweep();
    if (!g_nfonts) { /* the font files are read again too */
        for (int i = 0; i < g_nfaces; i++) free(g_faces[i].data);
        g_nfaces = 0;
    }
    for (int i = 0; i < g_nskins; i++) skin_free(&g_skins[i]);
    g_nskins = 0;
    skins_read();
    build_back(g_views);
}
