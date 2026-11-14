/* The layout sweep (0.4.0), included by sim2.c: every screen through the realistic extremes of what it shows,
 * fed through the real protocol lines. For every frame, every visible text, icon and graphic (bars, sliders,
 * switches, images, small plain boxes) is rendered alone with lv_snapshot, so its real ink is known, then:
 *   overlap  no two inks touch where one of them is text or an icon (alpha >= 64 in both);
 *   arc      no ink within 3 px of a gauge arc's ink;
 *   clip     every ink inside its card (the nearest bordered rounded ancestor) and inside the screen; a label that
 *            ellipsizes, clips or scrolls (long mode) does that inside its own box, so its ink is checked the same.
 * Ranges are sampled at every distinct string width, not every value. Mid-swipe frames check overlaps only (their
 * tiles cross the screen edge by design). Prints one line per screen; a failing frame is saved as out/sweep_*.rgb565.
 */
#include <stdarg.h>
#include "src/core/lv_obj_draw_private.h"
#include "src/misc/lv_area_private.h"
#include "src/misc/lv_text_private.h"
LV_FONT_DECLARE(font_inter28);
LV_FONT_DECLARE(font_icon18);
LV_FONT_DECLARE(font_icon28);
LV_FONT_DECLARE(font_icon36);
LV_FONT_DECLARE(font_icon64);
LV_FONT_DECLARE(font_icon18x);
LV_FONT_DECLARE(font_icon64x);
bool bar_mic_shown(void);
void settings_tile_info(void);
#define T2358 1795910280 /* Sat 28.11.2026 23:58 (as UTC = local) */

#define INK_MAX 320
#define A_MIN 64
#define NO_CLIP 1

typedef struct {
    lv_obj_t *obj;
    lv_area_t area; /* the snapshot's area, screen coordinates */
    lv_area_t ink;  /* the ink's bounding box, within vis */
    lv_area_t vis;  /* what its ancestors (and the screen) let show of it */
    bool cut;       /* an ancestor or the screen cuts its ink */
    bool glyph_cut; /* an icon whose glyph is wider than what its label draws (from the font's metrics) */
    int w, h;
    uint8_t *a;     /* w * h alpha */
    bool text, arc;
} ink_t;

static ink_t ink[INK_MAX];
static int n_ink;
static uint8_t arc_near[480 * 480];
static struct {
    const char *name;
    int frames, overlaps, arcs, clips;
} sw[16];
static int n_sw, sweep_shots, n_sigs;
static char sweep_what[96], sigs[60][160];

static int sw_find(const char *name)
{
    for (int i = 0; i < n_sw; i++)
        if (!strcmp(sw[i].name, name)) return i;
    sw[n_sw].name = name;
    return n_sw++;
}

static bool is_card(lv_obj_t *o)
{
    return lv_obj_get_style_border_width(o, 0) >= 1 && lv_obj_get_style_radius(o, 0) >= 10 &&
           lv_obj_get_style_bg_opa(o, 0) == LV_OPA_COVER;
}

static bool ancestor_of(lv_obj_t *a, lv_obj_t *b)
{
    for (lv_obj_t *p = lv_obj_get_parent(b); p; p = lv_obj_get_parent(p))
        if (p == a) return true;
    return false;
}

/* A plain filled box with no children (a dot, a bar segment, a tick mark): a graphic too. */
static bool is_plain_box(lv_obj_t *o)
{
    return lv_obj_get_class(o) == &lv_obj_class && lv_obj_get_child_count(o) == 0 &&
           lv_obj_get_style_bg_opa(o, 0) >= LV_OPA_50 && !is_card(o) && lv_obj_get_width(o) < 480;
}

static void add_ink(lv_obj_t *o, bool text, bool arc)
{
    if (n_ink == INK_MAX || !lv_obj_is_visible(o)) return;
    lv_draw_buf_t *b = lv_snapshot_take(o, LV_COLOR_FORMAT_ARGB8888);
    if (!b) return;
    ink_t *k = &ink[n_ink];
    int32_t ext = lv_obj_get_ext_draw_size(o);
    lv_obj_get_coords(o, &k->area);
    lv_area_increase(&k->area, ext, ext);
    k->w = b->header.w;
    k->h = b->header.h;
    k->a = malloc((size_t)k->w * k->h);
    int x1 = 1 << 20, y1 = 1 << 20, x2 = -1, y2 = -1;
    for (int y = 0; y < k->h; y++)
        for (int x = 0; x < k->w; x++) {
            uint8_t a = b->data[y * b->header.stride + x * 4 + 3];
            k->a[y * k->w + x] = a;
            if (a >= A_MIN) {
                if (x < x1) x1 = x;
                if (x > x2) x2 = x;
                if (y < y1) y1 = y;
                if (y > y2) y2 = y;
            }
        }
    lv_draw_buf_destroy(b);
    if (x2 < 0) {
        free(k->a);
        return;
    }
    k->ink = (lv_area_t){k->area.x1 + x1, k->area.y1 + y1, k->area.x1 + x2, k->area.y1 + y2};
    /* As on screen: every ancestor clips its children (none here has overflow visible but the clock's group). */
    k->vis = (lv_area_t){0, 0, 479, 479};
    for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p)) {
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) continue;
        lv_area_t c;
        lv_obj_get_coords(p, &c);
        if (!lv_area_intersect(&k->vis, &k->vis, &c)) k->vis = (lv_area_t){0, 0, -1, -1};
    }
    k->cut = !lv_area_is_in(&k->ink, &k->vis, 0);
    /* A snapshot only shows what the label draws, so an icon glyph wider than its label's draw area looks fine in
     * it: check the glyph's real ink from the font (the 0.4.0 fan-icon bug: advance 10.8 px, ink 17 px). */
    k->glyph_cut = false;
    const lv_font_t *f = text ? lv_obj_get_style_text_font(o, 0) : NULL;
    if (f == &font_icon18 || f == &font_icon28 || f == &font_icon36 || f == &font_icon64 || f == &font_icon18x ||
        f == &font_icon64x) {
        const unsigned char *t = (const unsigned char *)lv_label_get_text(o);
        uint32_t cp = t[0] >= 0xF0 ? (t[0] & 7u) << 18 | (t[1] & 63u) << 12 | (t[2] & 63u) << 6 | (t[3] & 63u) : t[0];
        lv_font_glyph_dsc_t g;
        lv_point_t p;
        if (lv_font_get_glyph_dsc(f, &g, cp, 0)) {
            lv_label_get_letter_pos(o, 0, &p);
            int x0 = p.x + g.ofs_x, x1 = x0 + g.box_w - 1;
            k->glyph_cut = x0 < -ext || x1 > lv_obj_get_width(o) - 1 + ext;
        }
    }
    if (!lv_area_intersect(&k->ink, &k->ink, &k->vis)) {
        free(k->a);
        return;
    }
    k->obj = o;
    k->text = text;
    k->arc = arc;
    n_ink++;
}

static void collect(lv_obj_t *o)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) || lv_obj_get_style_opa(o, 0) < LV_OPA_MIN) return;
    bool text = lv_obj_check_type(o, &lv_label_class);
    bool arc = lv_obj_check_type(o, &lv_arc_class);
    bool gfx = lv_obj_check_type(o, &lv_bar_class) || lv_obj_check_type(o, &lv_slider_class) ||
               lv_obj_check_type(o, &lv_switch_class) || lv_obj_check_type(o, &lv_image_class) || is_plain_box(o);
    if ((text && lv_label_get_text(o)[0]) || arc || gfx) add_ink(o, text, arc);
    if (text || arc || gfx) return;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) collect(lv_obj_get_child(o, (int32_t)i));
}

static uint8_t ink_at(const ink_t *k, int x, int y)
{
    x -= k->area.x1;
    y -= k->area.y1;
    return x < 0 || y < 0 || x >= k->w || y >= k->h ? 0 : k->a[y * k->w + x];
}

/* A short name for a failure line: the label's text (icons as U+XXXXX), else the widget class. */
static const char *describe(const ink_t *k, char *buf, size_t n)
{
    if (!k->text) {
        snprintf(buf, n, "%s", k->arc ? "arc" : lv_obj_check_type(k->obj, &lv_bar_class) ? "bar"
                               : lv_obj_check_type(k->obj, &lv_switch_class) ? "switch"
                               : lv_obj_check_type(k->obj, &lv_slider_class) ? "slider"
                               : lv_obj_check_type(k->obj, &lv_image_class) ? "image" : "box");
        return buf;
    }
    const unsigned char *t = (const unsigned char *)lv_label_get_text(k->obj);
    if (t[0] >= 0xF0) {
        unsigned cp = (t[0] & 7u) << 18 | (t[1] & 63u) << 12 | (t[2] & 63u) << 6 | (t[3] & 63u);
        snprintf(buf, n, "icon U+%X", cp);
    } else {
        snprintf(buf, n, "\"%.40s\"", (const char *)t);
    }
    return buf;
}

/* Prints each distinct failure (kind and the texts involved) once. */
static void sweep_fail(int s, const char *kind, const ink_t *a, const ink_t *b)
{
    char d1[64], d2[64], sig[160];
    snprintf(sig, sizeof sig, "%s %s %s %s", sw[s].name, kind, describe(a, d1, sizeof d1), b ? describe(b, d2, sizeof d2) : "");
    for (int i = 0; i < n_sigs; i++)
        if (!strcmp(sigs[i], sig)) return;
    if (n_sigs < 60) strcpy(sigs[n_sigs++], sig);
    {
        printf("  SWEEP %s [%s] %s: %s at %d,%d-%d,%d", sw[s].name, sweep_what, kind, describe(a, d1, sizeof d1),
               (int)a->ink.x1, (int)a->ink.y1, (int)a->ink.x2, (int)a->ink.y2);
        if (b) printf(" / %s at %d,%d-%d,%d", describe(b, d2, sizeof d2), (int)b->ink.x1, (int)b->ink.y1,
                      (int)b->ink.x2, (int)b->ink.y2);
        printf("\n");
    }
}

/* One frame of the current screen. */
static void sweep_check(const char *screen, unsigned flags, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(sweep_what, sizeof sweep_what, fmt, ap);
    va_end(ap);
    int s = sw_find(screen);
    int bad0 = sw[s].overlaps + sw[s].arcs + sw[s].clips;
    sw[s].frames++;
    lv_obj_update_layout(lv_screen_active());
    n_ink = 0;
    collect(bomb_shown() ? bomb_ov() : lv_screen_active());

    memset(arc_near, 0, sizeof arc_near);
    for (int i = 0; i < n_ink; i++) {
        if (!ink[i].arc) continue;
        for (int y = ink[i].ink.y1; y <= ink[i].ink.y2; y++)
            for (int x = ink[i].ink.x1; x <= ink[i].ink.x2; x++) {
                if (ink_at(&ink[i], x, y) < A_MIN) continue;
                for (int dy = -3; dy <= 3; dy++)
                    for (int dx = -3; dx <= 3; dx++)
                        if (dx * dx + dy * dy <= 9 && x + dx >= 0 && x + dx < 480 && y + dy >= 0 && y + dy < 480)
                            arc_near[(y + dy) * 480 + x + dx] = 1;
            }
    }
    for (int i = 0; i < n_ink; i++) {
        ink_t *a = &ink[i];
        if (a->arc) continue;
        bool hit = false;
        for (int y = a->ink.y1; y <= a->ink.y2 && !hit; y++)
            for (int x = a->ink.x1; x <= a->ink.x2 && !hit; x++)
                hit = x >= 0 && x < 480 && y >= 0 && y < 480 && arc_near[y * 480 + x] && ink_at(a, x, y) >= A_MIN;
        if (hit) {
            sw[s].arcs++;
            sweep_fail(s, "within 3 px of an arc", a, NULL);
        }
        for (int j = i + 1; j < n_ink; j++) {
            ink_t *b = &ink[j];
            if (b->arc || (!a->text && !b->text) || ancestor_of(a->obj, b->obj) || ancestor_of(b->obj, a->obj)) continue;
            lv_area_t x;
            if (!lv_area_intersect(&x, &a->ink, &b->ink)) continue;
            bool touch = false;
            for (int yy = x.y1; yy <= x.y2 && !touch; yy++)
                for (int xx = x.x1; xx <= x.x2 && !touch; xx++)
                    touch = ink_at(a, xx, yy) >= A_MIN && ink_at(b, xx, yy) >= A_MIN;
            if (touch) {
                sw[s].overlaps++;
                sweep_fail(s, "overlap", a, b);
            }
        }
        if (flags & NO_CLIP) continue;
        lv_area_t lim = {0, 0, 479, 479};
        for (lv_obj_t *p = lv_obj_get_parent(a->obj); p; p = lv_obj_get_parent(p)) {
            if (!is_card(p)) continue;
            lv_obj_get_coords(p, &lim);
            lv_area_increase(&lim, -1, -1); /* inside the border */
            break;
        }
        if (a->glyph_cut || a->cut || a->ink.x1 < lim.x1 || a->ink.y1 < lim.y1 || a->ink.x2 > lim.x2 || a->ink.y2 > lim.y2) {
            sw[s].clips++;
            sweep_fail(s, a->glyph_cut ? "icon wider than its label" : a->cut ? "cut by its container or the screen"
                                                                         : "outside its card", a, NULL);
        }
    }
    for (int i = 0; i < n_ink; i++) free(ink[i].a);
    if (sw[s].overlaps + sw[s].arcs + sw[s].clips > bad0 && sweep_shots < 20) {
        char name[64];
        snprintf(name, sizeof name, "sweep_%02d_%s", sweep_shots++, screen);
        shot(name);
    }
}

/* ---------- feeding ---------- */

typedef struct {
    int load, temp, fan, th_n, th_v;
    int gload, gedge, ghot, gmem, gfan, gpw, gcap, sclk, mclk;
    double vram, vramt, used, total, buf, shr, cache, cmp, swap, swapt;
    int dimm_n, dimm_t;
    double rx, tx;
    int disk_n, disk_total, dtemp;
    double rate;
    bool nulls; /* every reading null */
} sv_t;

static const sv_t SV_BASE = {41, 62, 48, 16, 37, 30, 50, 58, 60, 40, 212, 304, 2450, 1249, 3.2, 16, 9.8, 31.2, 0.2, 0.5, 14.1,
                             0, 0.4, 8, 2, 38, 33910, 5197, 8, 8, 44, 829339, false};

static void feed_sv(const sv_t *v)
{
    static char s[1100];
    char th[200] = "", disks[700] = "", dimm[40] = "";
    for (int i = 0; i < v->th_n; i++) snprintf(th + strlen(th), sizeof th - strlen(th), "%s%d", i ? "," : "", v->th_v);
    for (int i = 0; i < v->dimm_n; i++) snprintf(dimm + strlen(dimm), sizeof dimm - strlen(dimm), "%s%d", i ? "," : "", v->dimm_t);
    static const char *names[] = {"n0", "n1", "n10", "sda", "sdb", "sdy", "sdz", "n2", "n3", "n4"};
    for (int i = 0; i < v->disk_total && i < 10; i++) {
        char t[8];
        if (v->dtemp < 0 || i % 3 == 2) strcpy(t, "null"); else snprintf(t, sizeof t, "%d", v->dtemp);
        snprintf(disks + strlen(disks), sizeof disks - strlen(disks), "%s{\"n\":\"%s\",\"t\":%s,\"r\":%.0f,\"w\":%.0f%s}",
                 i ? "," : "", names[i], t, v->rate, v->rate, i >= 4 ? ",\"u\":1" : "");
    }
    if (v->nulls) {
        snprintf(s, sizeof s, "S{\"cpu\":{\"load\":null,\"temp\":null,\"fan\":null},\"gpu\":{},\"ram\":{},\"net\":{},\"disk\":[%s]}", disks);
    } else {
        snprintf(s, sizeof s,
                 "S{\"cpu\":{\"load\":%d,\"temp\":%d,\"fan\":%d,\"th\":[%s]},\"gpu\":{\"load\":%d,\"edge\":%d,\"hot\":%d,\"mem\":%d,"
                 "\"fan\":%d,\"pw\":%d,\"pcap\":%d,\"sclk\":%d,\"mclk\":%d,\"vram\":%.1f,\"vramt\":%.0f},\"ram\":{\"used\":%.1f,"
                 "\"total\":%.1f,\"pct\":%d,\"buf\":%.1f,\"shr\":%.1f,\"cache\":%.1f,\"cmp\":%.1f,\"swap\":%.1f,\"swapt\":%.1f,"
                 "\"dimm\":[%s]},\"net\":{\"rx\":%.0f,\"tx\":%.0f},\"disk\":[%s]}",
                 v->load, v->temp, v->fan, th, v->gload, v->gedge, v->ghot, v->gmem, v->gfan, v->gpw, v->gcap, v->sclk, v->mclk,
                 v->vram, v->vramt, v->used, v->total, v->total > 0 ? (int)(v->used * 100 / v->total) : 0, v->buf, v->shr,
                 v->cache, v->cmp, v->swap, v->swapt, dimm, v->rx, v->tx, disks);
    }
    feed(s);
}

/* The values in lo..hi whose formatted text has a width not seen yet (with `font`), so every distinct width is tried. */
static int widths(const lv_font_t *font, const char *fmt, int lo, int hi, int step, int *out, int max)
{
    int seen[64], n_seen = 0, n = 0;
    for (int v = lo; v <= hi && n < max; v += step) {
        char buf[64];
        snprintf(buf, sizeof buf, fmt, v);
        lv_text_attributes_t at;
        lv_text_attributes_init(&at);
        int w = lv_text_get_width(buf, strlen(buf), font, &at);
        bool dup = false;
        for (int i = 0; i < n_seen; i++) dup |= seen[i] == w;
        if (dup || n_seen == 64) continue;
        seen[n_seen++] = w;
        out[n++] = v;
    }
    return n;
}

/* ---------- screens ---------- */

static void sweep_stats(void)
{
    tile(TILE_STATS);
    sv_t v = SV_BASE;
    for (int p = 0; p <= 100; p++) { /* every %: loads, fans, thread bars, RAM, VRAM */
        v = SV_BASE;
        v.load = v.fan = v.gload = v.gfan = v.th_v = p;
        v.used = v.total * p / 100;
        feed_sv(&v);
        sweep_check("stats", 0, "%d %%", p);
        if (p == 36) shot("v_cpu_fan_36"); /* the owner's report: "36 covers it" */
    }
    for (int t = 0; t <= 110; t++) { /* every temperature */
        v = SV_BASE;
        v.temp = v.gedge = v.ghot = v.gmem = v.dimm_t = v.dtemp = t;
        feed_sv(&v);
        sweep_check("stats", 0, "%d C", t);
    }
    int vals[64], n = widths(&lv_font_montserrat_16, "%d", 0, 999, 1, vals, 64);
    for (int i = 0; i < n; i++) {
        v = SV_BASE;
        v.gpw = vals[i];
        feed_sv(&v);
        sweep_check("stats", 0, "GPU %d W", vals[i]);
    }
    n = widths(&lv_font_montserrat_12, "%d", 0, 9999, 1, vals, 64);
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j += 3) {
            v = SV_BASE;
            v.sclk = vals[i];
            v.mclk = vals[j];
            feed_sv(&v);
            sweep_check("stats", 0, "clocks %d/%d MHz", vals[i], vals[j]);
        }
    static const double totals[] = {3.8, 7.6, 15.5, 31.2, 62.6, 125.5, 251.9, 503.8};
    for (size_t i = 0; i < sizeof totals / sizeof totals[0]; i++)
        for (int sw_ = 0; sw_ < 3; sw_++)
            for (int d = 0; d <= DIMM_MAX; d++) {
                v = SV_BASE;
                v.total = totals[i];
                v.used = totals[i] * 0.88;
                v.cache = totals[i] * 0.07;
                v.buf = totals[i] * 0.01;
                v.shr = totals[i] * 0.02;
                v.cmp = sw_ == 2 ? totals[i] * 0.01 : 0;
                v.swapt = sw_ == 0 ? 0 : sw_ == 1 ? 8 : 128;
                v.swap = v.swapt * 0.99;
                v.dimm_n = d;
                v.dimm_t = 99;
                v.vram = 47.9;
                v.vramt = 48;
                feed_sv(&v);
                sweep_check("stats", 0, "RAM %.1f GB, swap %.0f, %d DIMMs", totals[i], v.swapt, d);
            }
    static const double rates[] = {0, 999, 999 * 1024.0, 9.9 * 1048576, 999 * 1048576.0, 9.9 * 1073741824.0,
                                   99 * 1073741824.0, 999 * 1073741824.0};
    for (int d = 1; d <= DISK_MAX + 2; d++)
        for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
            v = SV_BASE;
            v.disk_total = d;
            v.rate = rates[r];
            v.rx = v.tx = rates[r];
            v.dtemp = r % 2 ? 110 : -1;
            feed_sv(&v);
            sweep_check("stats", 0, "%d drives, rate %.0f", d, rates[r]);
        }
    static const int ths[] = {8, 12, 16, 24, 32};
    static const int fans[] = {0, 9, 36, 99, 100};
    for (int i = 0; i < 5; i++)
        for (int f = 0; f < 5; f++) {
            v = SV_BASE;
            v.th_n = ths[i];
            v.th_v = 100;
            v.fan = fans[f];
            feed_sv(&v);
            sweep_check("stats", 0, "%d threads, fan %d %%", ths[i], fans[f]);
        }
    v = SV_BASE;
    v.nulls = true;
    feed_sv(&v);
    sweep_check("stats", 0, "every reading null");
    feed(S_REAL);
    run(6000); /* no S for 6 s: stale, "no PC data" in the bar */
    sweep_check("stats", 0, "stale");
    feed(S_REAL);
    run(100);
}

/* The bar on each tile but the clock: the widest rates, every weekday, the pill and the mic badge together; mid-swipe
 * frames between the clock and its neighbours. */
static void sweep_bar(void)
{
    static const int tiles_[] = {TILE_SETTINGS, TILE_CONTROLS, TILE_STATS, TILE_WEATHER};
    static const char *names[] = {"settings", "controls", "stats", "weather"};
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":1,\"micname\":\"HyperX SoloCast\"}");
    time_t base0 = base;
    for (int t = 0; t < 4; t++) {
        tile(tiles_[t]);
        for (int d = 0; d < 7; d++) {
            base = T2358 + d * 86400 - now_ms / 1000; /* 28.11.2026 .. 04.12.2026, 23:58: every weekday */
            sv_t v = SV_BASE;
            v.rx = 999 * 1024.0;
            v.tx = 9.9 * 1048576;
            feed_sv(&v);
            run(1100);
            sweep_check(names[t], 0, "bar, day %d, rates", d);
        }
        run(6000); /* stale: the pill and the muted badge both on */
        sweep_check(names[t], 0, "bar, stale, mic muted");
        feed(S_REAL);
        run(100);
    }
    base = base0;
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    for (int side = -1; side <= 1; side += 2)
        for (int q = 1; q <= 3; q++) {
            tile(TILE_CLOCK);
            lv_obj_scroll_to_x(tv(), TILE_CLOCK * 480 + side * 480 * q / 4, LV_ANIM_OFF);
            lv_refr_now(NULL);
            sweep_check("swipe", NO_CLIP, "clock %s %d %%", side < 0 ? "<-> controls" : "<-> stats", q * 25);
            if (q == 2) {
                char name[40];
                snprintf(name, sizeof name, "u_midswipe_clock_%s", side < 0 ? "controls" : "stats");
                shot(name);
            }
        }
    tile(TILE_CLOCK);
}

static void sweep_clock(void)
{
    tile(TILE_CLOCK);
    media_t m = {.present = false};
    ui_show_media(&m);
    run(400);
    time_t base0 = base;
    int seen[64], n_seen = 0;
    for (int day = 0; day < 366; day++) { /* every date width, at the widest time */
        base = 1767225600 + day * 86400 + 8 * 3600 + 8 * 60 - now_ms / 1000; /* 2026, 08:08 */
        time_t now = time(NULL);
        struct tm tm;
        gmtime_r(&now, &tm);
        static const char *const WD[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
        static const char *const MO[] = {"January", "February", "March", "April", "May", "June", "July", "August",
                                         "September", "October", "November", "December"};
        char buf[48];
        snprintf(buf, sizeof buf, "%s, %d %s", WD[tm.tm_wday], tm.tm_mday, MO[tm.tm_mon]);
        lv_text_attributes_t at;
        lv_text_attributes_init(&at);
        int w = lv_text_get_width(buf, strlen(buf), &font_inter28, &at);
        bool dup = false;
        for (int i = 0; i < n_seen; i++) dup |= seen[i] == w;
        if (dup || n_seen == 64) continue;
        seen[n_seen++] = w;
        run(1100);
        sweep_check("clock", 0, "%s", buf);
    }
    for (int hm = 0; hm < 24 * 60; hm += 37) { /* times */
        base = T2358 - 23 * 3600 - 58 * 60 + hm * 60 - now_ms / 1000;
        run(1100);
        sweep_check("clock", 0, "time %02d:%02d", hm / 60, hm % 60);
    }
    base = base0;
    static const char *titles[] = {"A", "How SCP: Containment Breach Made So Much Out of So Little",
                                   "\xD0\x9A\xD0\xB8\xD0\xBD\xD0\xBE \xE2\x80\x94 \xD0\x93\xD1\x80\xD1\x83\xD0\xBF\xD0\xBF\xD0\xB0 "
                                   "\xD0\xBA\xD1\x80\xD0\xBE\xD0\xB2\xD0\xB8 (\xD0\xA0\xD0\xB5\xD0\xBC\xD0\xB0\xD1\x81\xD1\x82\xD0\xB5\xD1\x80)",
                                   "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW"};
    static const char *artists[] = {"", "Clixlux", "\xD0\x9C\xD1\x83\xD0\xBC\xD0\xB8\xD0\xB9 \xD0\xA2\xD1\x80\xD0\xBE\xD0\xBB\xD0\xBB\xD1\x8C "
                                    "\xD0\xB8 \xD0\x97\xD0\xB5\xD0\xBC\xD1\x84\xD0\xB8\xD1\x80\xD0\xB0", "MMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMM"};
    static const char *players[] = {"", "mpv", "firefox", "chromium.instance12345"};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            media_t mm = {.present = true, .playing = j % 2 == 0, .pos = j ? 3599 : -1, .len = j ? 7200 : -1};
            snprintf(mm.title, sizeof mm.title, "%s", titles[i]);
            snprintf(mm.artist, sizeof mm.artist, "%s", artists[j]);
            snprintf(mm.player, sizeof mm.player, "%s", players[(i + j) % 4]);
            ui_show_media(&mm);
            run(400);
            sweep_check("clock", 0, "media %d/%d", i, j);
        }
    ui_show_media(&(media_t){0});
    run(400);
    sweep_check("clock", 0, "no media");
}

static void sweep_weather(void)
{
    tile(TILE_WEATHER);
    static const int codes[] = {0, 1, 2, 3, 45, 48, 51, 53, 55, 56, 57, 61, 63, 65, 66, 67, 71, 73, 75, 77, 80, 81, 82, 85, 86, 95, 96, 99, -1};
    static const char *days[] = {"Today", "Wed", "Sat", "Mon", "Thu"};
    for (int t = -30; t <= 45; t++) {
        int c = codes[(t + 30) % 29];
        char w[1100], hr[400] = "", dy[400] = "";
        for (int i = 0; i < 6; i++)
            snprintf(hr + strlen(hr), sizeof hr - strlen(hr), "%s[%d,%d,%d,%d]", i ? "," : "", (i * 4 + 20) % 24, t, codes[(t + 30 + i) % 29], 100 - i * 14);
        for (int i = 0; i < 5; i++)
            snprintf(dy + strlen(dy), sizeof dy - strlen(dy), "%s[\"%s\",%d,%d,%d,%d]", i ? "," : "", days[i], codes[(t + 31 + i) % 29], t, t - 15 < -30 ? -30 : t - 15, 100 - i * 17);
        snprintf(w, sizeof w, "W{\"t\":%d,\"fl\":%d,\"c\":%d,\"d\":%d,\"h\":%d,\"w\":%d,\"p\":%.1f,\"sr\":\"08:08\",\"ss\":\"20:28\",\"hr\":[%s],\"dy\":[%s],\"at\":\"23:58\"}",
                 t, t < 0 ? t - 8 : -t, c, t % 2 != 0, (t + 30) * 100 / 75, (t + 30) * 3, (t + 30) / 7.0, hr, dy);
        feed(w);
        run(60);
        sweep_check("weather", 0, "%d C, code %d", t, c);
    }
    feed(W_REAL);
    run(100);
}

static void sweep_settings(void)
{
    tile(TILE_SETTINGS);
    static const int brights[] = {5, 9, 10, 55, 99, 100};
    for (int i = 0; i < 6; i++) {
        setting_set(SET_BRIGHT, brights[i]);
        lv_obj_t *card = settings_card(SLIDER_Y);
        lv_obj_t *val = lv_obj_get_child(card, 2); /* icon, slider, value */
        char b[8];
        snprintf(b, sizeof b, "%d %%", brights[i]);
        lv_label_set_text(val, b);
        sweep_check("settings", 0, "brightness %d %%", brights[i]);
    }
    /* The info card's longest values (labels set directly: uptime and the reset reason have no other knob). */
    lv_obj_t *info = settings_card(INFO_CARD_Y);
    static const char *ups[] = {"0 min", "59 min", "23 h 59 min", "48 d 23 h"};
    static const char *rsts[] = {"POWERON", "CPU_LOCKUP", "PWR_GLITCH", "DEEPSLEEP", "TASK_WDT"};
    static const char *links[] = {"connected", "no data since boot", "no data for 119 s", "no data for 119 min", "no data for 48 h"};
    static const size_t frees[] = {9 * 1024, 99 * 1024, 999 * 1024};
    for (int i = 0; i < 5; i++) {
        lv_label_set_text(lv_obj_get_child(info, 1 + 2 * INFO_FW), i ? "0.3.10-rc12" : "0.4.0");
        lv_label_set_text(lv_obj_get_child(info, 1 + 2 * INFO_UP), ups[i % 4]);
        lv_label_set_text(lv_obj_get_child(info, 1 + 2 * INFO_RST), rsts[i]);
        lv_label_set_text(lv_obj_get_child(info, 1 + 2 * INFO_LINK), links[i]);
        char b[24];
        snprintf(b, sizeof b, "%u KB free", (unsigned)(frees[i % 3] / 1024));
        lv_label_set_text(lv_obj_get_child(info, 1 + 2 * INFO_RAM), b);
        sweep_check("settings", 0, "info %d", i);
    }
    settings_tile_info();
    run(1600); /* the brightness writes, before the toggles count theirs */
    for (int k = 0; k < 8; k++) { /* every switch combination */
        int want[3] = {k & 1, (k >> 1) & 1, (k >> 2) & 1};
        int ys[3] = {BOMB_CARD_Y, HOME_CARD_Y, SLEEP_CARD_Y};
        setting_t ss[3] = {SET_BOMB, SET_HOME, SET_SLEEP};
        for (int i = 0; i < 3; i++)
            if (setting_get(ss[i]) != want[i]) tap(120, ys[i]);
        run(400);
        sweep_check("settings", 0, "switches %d%d%d", want[0], want[1], want[2]);
    }
    for (int i = 0; i < 3; i++) /* back to bomb on, home off, sleep off */
        if (setting_get((setting_t[]){SET_BOMB, SET_HOME, SET_SLEEP}[i]) != (i == 0))
            tap(120, (int[]){BOMB_CARD_Y, HOME_CARD_Y, SLEEP_CARD_Y}[i]);
    run(1600);
}

static void sweep_controls(void)
{
    tile(TILE_CONTROLS);
    sweep_check("controls", 0, "as left");
    static const char *labels[] = {"FiiO K5 Pro", "Onboard", "Navi 48 HDMI/DP Audio Controll", "WH-1000XM4",
                                   "Ryzen HD Audio Controller Anal", "USB Speakers"};
    static const char *icons[] = {"headphones", "speaker", "hdmi", "bluetooth", "speaker", "speaker"};
    static const char *mics[] = {"", "HyperX SoloCast", "Yeti Stereo Microphone Analog S"};
    for (int n = 0; n <= 6; n++)
        for (int mi = 0; mi < 3; mi++)
            for (int mic = -1; mic <= 1; mic++) {
                char x[900] = "X{\"out\":", outs[500] = "", ics[200] = "";
                for (int i = 0; i < n; i++) {
                    snprintf(outs + strlen(outs), sizeof outs - strlen(outs), "%s\"%s\"", i ? "," : "", labels[i]);
                    snprintf(ics + strlen(ics), sizeof ics - strlen(ics), "%s\"%s\"", i ? "," : "", icons[i]);
                }
                snprintf(x + strlen(x), sizeof x - strlen(x), "%d,\"outs\":[%s],\"icons\":[%s],\"mic\":%s%s%s%s}",
                         n ? (n + mi) % n : 0, outs, ics, mic < 0 ? "null" : mic ? "1" : "0",
                         mics[mi][0] ? ",\"micname\":\"" : "", mics[mi], mics[mi][0] ? "\"" : "");
                feed(x);
                run(60);
                sweep_check("controls", 0, "%d outputs, mic %d, label %d", n, mic, mi);
            }
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    run(100);
}

static void sweep_bomb(void)
{
    tile(TILE_STATS);
    static const int left[] = {40000, 39950, 20000, 11100, 10300, 10000, 7200, 5200, 1100, 0};
    for (int m = 0; m < 2; m++)
        for (size_t i = 0; i < sizeof left / sizeof left[0]; i++) {
            char b[64];
            snprintf(b, sizeof b, "B planted %d 40000 %d %d", 40000 - left[i], m ? 150 : 1050, m);
            feed(b);
            run(60);
            sweep_check("bomb", 0, "%d ms left, measured %d", left[i], m);
        }
    static const char *results[] = {"defused", "exploded", "over", "gone"};
    for (int r = 0; r < 4; r++) {
        feed("B planted 2000 40000 150 1");
        run(60);
        char b[32];
        snprintf(b, sizeof b, "B clear %s", results[r]);
        feed(b);
        run(60);
        sweep_check("bomb", 0, "%s", results[r]);
        run(3100);
    }
}

/* The mic-muted badge on every tile, and dark/wake. */
static void sweep_badge_dark(void)
{
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":1,\"micname\":\"HyperX SoloCast\"}");
    feed(S_REAL);
    static const char *names[] = {"settings", "controls", "clock", "stats", "weather"};
    for (int t = 0; t < TILE_COUNT; t++) {
        tile(t);
        assert(bar_mic_shown());
        sweep_check(names[t], 0, "mic muted badge");
    }
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    if (!setting_get(SET_SLEEP)) setting_set(SET_SLEEP, 1);
    tile(TILE_STATS);
    feed("PWR off");
    run(400);
    assert(dark);
    feed("PWR on");
    run(800);
    assert(!dark && active_tile() == TILE_STATS); /* rc4: wakes on the tile it went dark on, top bar included */
    sweep_check("dark", 0, "wake");
    setting_set(SET_SLEEP, 0);
    run(1600);
}

/* Returns the number of failing checks. */
static int layout_sweep(void)
{
    printf("layout sweep:\n");
    sweep_stats();
    sweep_bar();
    sweep_clock();
    sweep_weather();
    sweep_settings();
    sweep_controls();
    sweep_bomb();
    sweep_badge_dark();
    int bad = 0;
    for (int i = 0; i < n_sw; i++) {
        printf("  %-9s %4d frames, %d overlaps, %d near an arc, %d clipped\n", sw[i].name, sw[i].frames, sw[i].overlaps,
               sw[i].arcs, sw[i].clips);
        bad += sw[i].overlaps + sw[i].arcs + sw[i].clips;
    }
    return bad;
}
