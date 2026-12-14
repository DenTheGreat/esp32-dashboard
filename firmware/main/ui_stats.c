/**
 * Tile 3: four cards fed by `S`, below the top bar (ui_bar.c, which carries the clock, rates, date and link state
 * since 0.4.0): CPU and GPU arc gauges (the CPU card adds a thin bar per logical CPU, the GPU card power and
 * clocks), memory (htop's breakdown, swap, VRAM, DIMM temperatures), and a 2-column storage grid of up to 8 drives.
 * Temperatures are coloured mint / amber / red, loads glide over 300 ms; everything else is grayscale.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "ui_priv.h"

#define GAUGE_W 228
#define GAUGE_H 176
#define MEM_BAR_X 196 /* swap and VRAM bars start here; their width depends on the DIMM chip column */
#define MEM_H 96
#define DRIVE_ROW_Y 30
#define DRIVE_ROW_H 24

/* Per-thread bars on the CPU card (owner's pick, 13.11.2026): two groups beside the fan reading, the first half of
 * `th` on the left and the second half on the right (the host sends each core's first thread, then their SMT
 * siblings). 16 threads are 8 + 8 bars of 5 px with 3 px gaps, as since 0.3.3; fewer get wider bars (up to TH_W_MAX),
 * more get thinner ones and tighter gaps, a group never wider than TH_BOX_W. */
#define TH_BOX_W 61 /* 8 bars of 5 px with 3 px gaps: clear of the fan reading between the groups */
#define TH_W_MAX 8
#define TH_Y 130
#define TH_H 36
#define TH_SIDE 14 /* each group's distance from the card's side */

typedef struct {
    lv_obj_t *arc, *temp, *unit, *load, *fan;
    int load_shown;
} gauge_t;

typedef struct {
    lv_obj_t *box, *kind, *name, *temp, *rd_icon, *rd, *wr_icon, *wr;
} drive_t;

static lv_obj_t *cards[4];
static gauge_t cpu, gpu;
static lv_obj_t *gpu_edge, *gpu_mem, *gpu_pw, *gpu_clk;
static lv_obj_t *th_box[2], *th_bar[CPU_TH_MAX];
static int th_n_shown = -1;

typedef struct {
    lv_obj_t *tag, *row, *used, *total, *bar, *pct;
} mem_row_t;
static mem_row_t swap, vram;
/* htop's memory meter, light to dark: used, compressed (zswap), shared, buffers, cache (htop: green, ..., yellow) */
#define SEGS 5
static const uint32_t seg_color[SEGS] = {0xd0d0d0, 0xb0b0b0, 0x909090, 0x707070, 0x505050};
static lv_obj_t *ram_tag, *ram_track, *ram_seg[SEGS], *ram_pct, *ram_text, *ram_icon;
static int16_t seg_x[SEGS], seg_w[SEGS], track_w; /* track_w: set by mem_layout (get_width lags a layout) */
static lv_obj_t *dimm_chip[DIMM_MAX], *dimm_val[DIMM_MAX];
static int dimm_shown = -1, swap_shown = -1;
static lv_obj_t *more_pill;
static drive_t drives[DISK_MAX];
static char drive_sig[DISK_MAX * 10 + 8];

/* ---------- formatting ---------- */

/* "45#7f8a89 °#": the number in the label's colour, the unit in C_LABEL (label recolour on). */
static void fmt_unit(char *buf, size_t n, float v, const char *unit)
{
    if (isnan(v)) {
        snprintf(buf, n, "--");
    } else {
        snprintf(buf, n, "%ld#" C_LABEL_HEX " %s#", lroundf(v), unit);
    }
}

/* Bytes per second in binary units like waybar, at most 4 characters: 0B 999B 340K 1.2M 12M 1.5G. */
void ui_fmt_rate(char *buf, size_t n, float v)
{
    const float k = 1024.0f, m = k * k, g = m * k;
    if (isnan(v) || v < 0) {
        snprintf(buf, n, "--");
    } else if (v < 999.5f) {
        snprintf(buf, n, "%dB", (int)v);
    } else if (v < k * 999.5f) {
        snprintf(buf, n, "%ldK", lroundf(v / k));
    } else if (v < m * 9.95f) {
        snprintf(buf, n, "%.1fM", v / m);
    } else if (v < m * 999.5f) {
        snprintf(buf, n, "%ldM", lroundf(v / m));
    } else if (v < g * 9.95f) {
        snprintf(buf, n, "%.1fG", v / g);
    } else {
        snprintf(buf, n, "%ldG", lroundf(v / g));
    }
}

static void set_temp(lv_obj_t *label, float v)
{
    char buf[32];
    fmt_unit(buf, sizeof(buf), v, DEG);
    ui_set_text(label, buf);
    ui_set_color(label, ui_temp_color(v));
}

static lv_obj_t *recolor_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = ui_label(parent, font, color, "--");
    lv_label_set_recolor(l, true);
    return l;
}

/* ---------- gauges ---------- */

static void gauge_anim(void *var, int32_t v)
{
    gauge_t *g = var;
    g->load_shown = v;
    lv_arc_set_value(g->arc, v);
    lv_obj_set_style_arc_color(g->arc, ui_load_color(v), LV_PART_INDICATOR);
}

static void gauge_build(gauge_t *g, lv_obj_t *card, const char *icon, const char *name)
{
    lv_obj_t *ic = ui_label(card, &font_icon28, C_ACCENT, icon);
    lv_obj_set_pos(ic, 10, 8);
    lv_obj_t *nm = ui_label(card, &lv_font_montserrat_12, C_LABEL, name);
    lv_obj_set_style_text_letter_space(nm, 1, 0);
    lv_obj_set_pos(nm, 11, 38);

    g->arc = lv_arc_create(card);
    lv_obj_remove_style_all(g->arc);
    lv_obj_set_clickable(g->arc, false);
    lv_obj_set_pos(g->arc, (GAUGE_W - 128) / 2, 8);
    lv_obj_set_size(g->arc, 128, 128);
    lv_arc_set_bg_angles(g->arc, 135, 45);
    lv_arc_set_range(g->arc, 0, 100);
    lv_arc_set_value(g->arc, 0);
    lv_obj_set_style_arc_width(g->arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(g->arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(g->arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(g->arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(g->arc, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_color(g->arc, lv_color_hex(C_ACCENT), LV_PART_INDICATOR);

    /* Centre: the big temperature with a small dim degree sign, the load % underneath. */
    lv_obj_t *centre = ui_box(card, (GAUGE_W - 128) / 2, 8, 128, 128);
    lv_obj_set_flex_flow(centre, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(centre, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *row = ui_row(centre, 2);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    g->temp = ui_label(row, &font_dig56, C_DIM, "--");
    g->unit = ui_label(row, &lv_font_montserrat_20, C_LABEL, DEG);
    g->load = recolor_label(centre, &lv_font_montserrat_16, C_SOFT);

    lv_obj_t *fan = ui_row(card, 4);
    lv_obj_align(fan, LV_ALIGN_TOP_MID, 0, 132);
    ui_label(fan, &font_icon18, C_LABEL, ICON_FAN);
    g->fan = recolor_label(fan, &lv_font_montserrat_16, C_WHITE);
}

static void gauge_show(gauge_t *g, float load, float temp, float fan)
{
    char buf[32];
    if (isnan(temp)) {
        ui_set_text(g->temp, "--");
    } else {
        snprintf(buf, sizeof(buf), "%ld", lroundf(temp));
        ui_set_text(g->temp, buf);
    }
    ui_set_color(g->temp, ui_temp_color(temp));
    lv_obj_set_hidden(g->unit, isnan(temp));

    fmt_unit(buf, sizeof(buf), load, "%");
    ui_set_text(g->load, buf);
    int target = isnan(load) ? 0 : (int)lroundf(load);
    target = target < 0 ? 0 : target > 100 ? 100 : target;
    if (target != g->load_shown) ui_anim_value(g, g->load_shown, target, gauge_anim);

    fmt_unit(buf, sizeof(buf), fan, "%");
    ui_set_text(g->fan, buf);
}

/* ---------- per-thread bars ---------- */

/* The bars sit in tight boxes (one child of the card per group), so the stale fade costs one small layer each.
 * Their look is two shared styles rather than per-bar local ones; all 16 cost about 3.3 KB of internal RAM. */
static void threads_build(lv_obj_t *card)
{
    static lv_style_t track, fill;
    lv_style_init(&track);
    lv_style_set_bg_opa(&track, LV_OPA_COVER);
    lv_style_set_bg_color(&track, lv_color_hex(C_TRACK));
    lv_style_init(&fill);
    lv_style_set_bg_opa(&fill, LV_OPA_COVER);
    lv_style_set_bg_color(&fill, lv_color_hex(C_ACCENT2));
    for (int b = 0; b < 2; b++) {
        th_box[b] = ui_box(card, b == 0 ? TH_SIDE : GAUGE_W - TH_SIDE - TH_BOX_W, TH_Y, TH_BOX_W, TH_H);
    }
    for (int i = 0; i < CPU_TH_MAX; i++) {
        /* Square ends (radius 0): a few % stays a thin line instead of a dot, and plain fills need no masks. */
        lv_obj_t *bar = th_bar[i] = lv_bar_create(th_box[i < CPU_TH_MAX / 2 ? 0 : 1]);
        lv_obj_remove_style_all(bar);
        lv_obj_add_style(bar, &track, LV_PART_MAIN);
        lv_obj_add_style(bar, &fill, LV_PART_INDICATOR);
        lv_bar_set_range(bar, 0, 100);
    }
}

/* n bars in two groups: the left gets the first (n + 1) / 2, the right the rest; one bar width and gap for both,
 * the widest that fits TH_BOX_W with a gap of 3, else 2, else 1 px (never a gap wider than the bars). Runs only when
 * n changes. */
static void threads_layout(int n)
{
    int per = (n + 1) / 2, w = 1, gap = 1;
    for (int g = 3; g >= 1 && per > 0; g--) {
        int fit = (TH_BOX_W - (per - 1) * g) / per;
        if (fit > TH_W_MAX) fit = TH_W_MAX;
        if (fit >= g) {
            w = fit;
            gap = g;
            break;
        }
    }
    for (int b = 0; b < 2; b++) {
        int count = b == 0 ? per : n / 2, box_w = count * w + (count - 1) * gap;
        lv_obj_set_hidden(th_box[b], count == 0);
        if (count == 0) continue;
        lv_obj_set_size(th_box[b], box_w, TH_H);
        lv_obj_set_x(th_box[b], b == 0 ? TH_SIDE : GAUGE_W - TH_SIDE - box_w); /* both hug the card's sides */
    }
    for (int i = 0; i < CPU_TH_MAX; i++) {
        lv_obj_set_hidden(th_bar[i], i >= n);
        if (i >= n) continue;
        int b = i < per ? 0 : 1;
        if (lv_obj_get_parent(th_bar[i]) != th_box[b]) lv_obj_set_parent(th_bar[i], th_box[b]);
        lv_obj_set_pos(th_bar[i], (b == 0 ? i : i - per) * (w + gap), 0);
        lv_obj_set_size(th_bar[i], w, TH_H); /* h > w: a vertical bar, filling upwards */
    }
}

/* Current values only, no glide: one small redraw per thread a second at most. */
static void threads_show(const stats_t *s)
{
    if (s->cpu_th_n != th_n_shown) {
        th_n_shown = s->cpu_th_n;
        threads_layout(th_n_shown);
    }
    for (int i = 0; i < s->cpu_th_n; i++) {
        int v = s->cpu_th[i] < 0 ? 0 : s->cpu_th[i];
        if (lv_bar_get_value(th_bar[i]) != v) lv_bar_set_value(th_bar[i], v, LV_ANIM_OFF);
    }
}

/* A small rounded chip: an accent-coloured tag and a temperature. Returns the value label. */
static lv_obj_t *chip(lv_obj_t *parent, const char *tag, uint32_t tag_color, lv_obj_t **chip_out)
{
    lv_obj_t *c = ui_row(parent, 4);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CHIP), 0);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_pad_hor(c, 7, 0);
    lv_obj_set_style_pad_ver(c, 2, 0);
    ui_label(c, &lv_font_montserrat_12, tag_color, tag);
    if (chip_out) *chip_out = c;
    return recolor_label(c, &lv_font_montserrat_14, C_DIM);
}

/* ---------- memory ---------- */

/* One "SWAP 0.4 / 8 GB [bar] 5%" row (swap and VRAM). */
static void mem_row_build(mem_row_t *r, lv_obj_t *card, const char *tag)
{
    r->tag = ui_label(card, &lv_font_montserrat_12, C_LABEL, tag);
    lv_obj_set_style_text_letter_space(r->tag, 1, 0);
    r->row = ui_row(card, 4);
    lv_obj_set_flex_align(r->row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    r->used = ui_label(r->row, &lv_font_montserrat_16, C_WHITE, "--");
    r->total = ui_label(r->row, &lv_font_montserrat_12, C_LABEL, "/ -- GB");
    r->bar = ui_bar(card, MEM_BAR_X, 0, 100, 8, C_ACCENT2);
    r->pct = recolor_label(card, &lv_font_montserrat_14, C_WHITE);
    lv_obj_set_width(r->pct, 40);
    lv_obj_set_style_text_align(r->pct, LV_TEXT_ALIGN_RIGHT, 0);
}

static void mem_row_place(mem_row_t *r, int y, bool shown)
{
    lv_obj_t *parts[] = {r->tag, r->row, r->bar, r->pct};
    for (int i = 0; i < 4; i++) lv_obj_set_hidden(parts[i], !shown);
    lv_obj_set_pos(r->tag, 52, y + 4);
    lv_obj_set_pos(r->row, 98, y);
    lv_obj_set_y(r->bar, y + 6);
    lv_obj_set_y(r->pct, y + 1);
}

static void mem_row_show(mem_row_t *r, float used, float total, float pct)
{
    char buf[32];
    if (isnan(used)) {
        ui_set_text(r->used, "--");
    } else {
        snprintf(buf, sizeof(buf), "%.1f", used);
        ui_set_text(r->used, buf);
    }
    if (isnan(total)) {
        ui_set_text(r->total, "/ -- GB");
    } else {
        snprintf(buf, sizeof(buf), "/ %ld GB", lroundf(total));
        ui_set_text(r->total, buf);
    }
    fmt_unit(buf, sizeof(buf), pct, "%");
    ui_set_text(r->pct, buf);
    ui_bar_glide(r->bar, isnan(pct) ? 0 : (int32_t)lroundf(pct));
}

/* Rows top to bottom: RAM (segmented bar, the text line under it), swap (only with swap), VRAM; the DIMM chips one
 * column on the right, their temperatures. */
static void mem_layout(int dimms, bool has_swap)
{
    const int chip_w = 66, right = 464 - 12, chips_x = right - chip_w;
    int pct_right = dimms > 0 ? chips_x - 10 : right;
    int bar_right = pct_right - 40 - 8;
    for (int i = 0; i < DIMM_MAX; i++) {
        lv_obj_set_hidden(dimm_chip[i], i >= dimms);
        lv_obj_set_pos(dimm_chip[i], chips_x, (MEM_H - dimms * 22 + 2) / 2 + i * 22);
    }
    int y = has_swap ? 6 : 12;
    lv_obj_set_pos(ram_tag, 52, y + 4);
    lv_obj_set_pos(ram_track, 98, y + 6);
    track_w = (int16_t)(bar_right - 98);
    lv_obj_set_width(ram_track, track_w);
    lv_obj_set_pos(ram_pct, pct_right - 40, y + 1);
    lv_obj_set_pos(ram_text, 98, y + 20);
    lv_obj_set_width(ram_text, pct_right - 98);
    for (int i = 0; i < SEGS; i++) seg_w[i] = -1; /* re-place the segments */
    mem_row_place(&swap, has_swap ? 46 : 0, has_swap);
    mem_row_place(&vram, has_swap ? 70 : 60, true);
    mem_row_t *rows[2] = {&swap, &vram};
    for (int i = 0; i < 2; i++) {
        lv_obj_set_width(rows[i]->bar, bar_right - MEM_BAR_X);
        lv_obj_set_x(rows[i]->pct, pct_right - 40);
    }
}

static void ram_build(lv_obj_t *card)
{
    ram_icon = ui_label(card, &font_icon28, C_ACCENT2, ICON_RAM);
    lv_obj_set_pos(ram_icon, 12, (MEM_H - 28) / 2);
    ram_tag = ui_label(card, &lv_font_montserrat_12, C_LABEL, "RAM");
    lv_obj_set_style_text_letter_space(ram_tag, 1, 0);
    /* A square-ended track (like the thread bars: plain fills, no masks) with the segments side by side in it. */
    ram_track = ui_box(card, 98, 0, 100, 8);
    lv_obj_set_style_bg_opa(ram_track, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(ram_track, lv_color_hex(C_TRACK), 0);
    for (int i = 0; i < SEGS; i++) {
        ram_seg[i] = ui_box(ram_track, 0, 0, 0, 8);
        lv_obj_set_style_bg_opa(ram_seg[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(ram_seg[i], lv_color_hex(seg_color[i]), 0);
    }
    ram_pct = recolor_label(card, &lv_font_montserrat_14, C_WHITE);
    lv_obj_set_width(ram_pct, 40);
    lv_obj_set_style_text_align(ram_pct, LV_TEXT_ALIGN_RIGHT, 0);
    ram_text = recolor_label(card, &lv_font_montserrat_12, C_SOFT);
    lv_label_set_long_mode(ram_text, LV_LABEL_LONG_MODE_CLIP);
    mem_row_build(&swap, card, "SWAP");
    mem_row_build(&vram, card, "VRAM");
    for (int i = 0; i < DIMM_MAX; i++) {
        char tag[4] = {'D', (char)('1' + i), 0};
        lv_obj_t *c;
        dimm_val[i] = chip(card, tag, C_ACCENT2, &c);
        dimm_chip[i] = c;
        lv_obj_set_width(c, 66);
        lv_obj_set_flex_align(c, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
    mem_layout(2, false);
}

static float nz(float v)
{
    return isnan(v) || v < 0 ? 0 : v;
}

/* The segments' x and width from the GiB values, rounded on the running sum so they never gap or overlap; set only
 * when they move (a moved box redraws). */
static void ram_segments(const stats_t *s)
{
    float v[SEGS] = {nz(s->ram_used), nz(s->ram_cmp), nz(s->ram_shared), nz(s->ram_buf), nz(s->ram_cache)};
    int w = track_w;
    float sum = 0, total = isnan(s->ram_total) || s->ram_total <= 0 ? 0 : s->ram_total;
    for (int i = 0; i < SEGS; i++) {
        int x0 = total > 0 ? (int)lroundf(sum * w / total) : 0;
        sum += v[i];
        if (sum > total) sum = total;
        int x1 = total > 0 ? (int)lroundf(sum * w / total) : 0;
        if (x0 != seg_x[i] || x1 - x0 != seg_w[i]) {
            seg_x[i] = (int16_t)x0;
            seg_w[i] = (int16_t)(x1 - x0);
            lv_obj_set_x(ram_seg[i], x0);
            lv_obj_set_width(ram_seg[i], x1 - x0);
        }
    }
}

static void gib(char *buf, size_t n, float v)
{
    if (isnan(v)) snprintf(buf, n, "--");
    else snprintf(buf, n, "%.1f", v);
}

static void ram_show(const stats_t *s)
{
    bool has_swap = !isnan(s->swap_total) && s->swap_total > 0;
    if (s->dimm_n != dimm_shown || has_swap != swap_shown) {
        dimm_shown = s->dimm_n;
        swap_shown = has_swap;
        mem_layout(s->dimm_n, has_swap);
    }
    for (int i = 0; i < s->dimm_n; i++) set_temp(dimm_val[i], s->dimm[i]);
    ram_segments(s);
    char buf[96], used[12], cache[12], total[12];
    gib(used, sizeof(used), s->ram_used);
    gib(cache, sizeof(cache), s->ram_cache);
    gib(total, sizeof(total), s->ram_total);
    snprintf(buf, sizeof(buf), "#" C_LABEL_HEX " used# %s #" C_LABEL_HEX " / cache# %s #" C_LABEL_HEX " / total# %s #" C_LABEL_HEX " GB#",
             used, cache, total);
    ui_set_text(ram_text, buf);
    fmt_unit(buf, sizeof(buf), s->ram_pct, "%");
    ui_set_text(ram_pct, buf);
    if (has_swap) mem_row_show(&swap, s->swap_used, s->swap_total, s->swap_used * 100.0f / s->swap_total);
    float vpct = s->gpu_vramt > 0 ? s->gpu_vram * 100.0f / s->gpu_vramt : NAN;
    mem_row_show(&vram, s->gpu_vram, s->gpu_vramt, vpct);
}

/* ---------- storage ---------- */

static lv_obj_t *icon18(lv_obj_t *parent, int x, int y, const char *icon)
{
    lv_obj_t *l = ui_label(parent, &font_icon18, C_DIM, icon);
    lv_obj_set_pos(l, x, y);
    return l;
}

static lv_obj_t *fixed_label(lv_obj_t *parent, const lv_font_t *font, int x, int y, int w, lv_text_align_t align)
{
    lv_obj_t *l = ui_label(parent, font, C_DIM, "--");
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_align(l, align, 0);
    lv_obj_set_pos(l, x, y);
    return l;
}

static void storage_build(lv_obj_t *card)
{
    lv_obj_t *ic = ui_label(card, &font_icon28, C_SOFT, ICON_DISK);
    lv_obj_set_pos(ic, 12, 2);
    lv_obj_t *nm = ui_label(card, &lv_font_montserrat_12, C_LABEL, "DRIVES");
    lv_obj_set_style_text_letter_space(nm, 1, 0);
    lv_obj_set_pos(nm, 46, 10);

    more_pill = ui_label(card, &lv_font_montserrat_12, C_SOFT, "");
    lv_obj_set_style_bg_opa(more_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(more_pill, lv_color_hex(C_CHIP), 0);
    lv_obj_set_style_radius(more_pill, 8, 0);
    lv_obj_set_style_pad_hor(more_pill, 7, 0);
    lv_obj_set_style_pad_ver(more_pill, 2, 0);
    lv_obj_align(more_pill, LV_ALIGN_TOP_RIGHT, -12, 8);
    lv_obj_set_hidden(more_pill, true);

    for (int i = 0; i < DISK_MAX; i++) {
        drive_t *d = &drives[i];
        d->box = ui_box(card, 12 + (i % 2) * 224, DRIVE_ROW_Y + (i / 2) * DRIVE_ROW_H, 216, DRIVE_ROW_H);
        d->kind = icon18(d->box, 0, 3, ICON_DISK);
        d->name = fixed_label(d->box, &lv_font_montserrat_14, 22, 2, 40, LV_TEXT_ALIGN_CENTER);
        ui_set_color(d->name, lv_color_hex(C_SOFT));
        lv_obj_set_style_bg_opa(d->name, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(d->name, lv_color_hex(C_CHIP), 0);
        lv_obj_set_style_radius(d->name, 8, 0);
        lv_obj_set_style_pad_ver(d->name, 2, 0);
        d->temp = fixed_label(d->box, &lv_font_montserrat_16, 64, 3, 38, LV_TEXT_ALIGN_RIGHT);
        lv_label_set_recolor(d->temp, true);
        d->rd_icon = icon18(d->box, 106, 3, ICON_DOWN);
        d->rd = fixed_label(d->box, &lv_font_montserrat_14, 122, 4, 40, LV_TEXT_ALIGN_LEFT);
        d->wr_icon = icon18(d->box, 162, 3, ICON_UP);
        d->wr = fixed_label(d->box, &lv_font_montserrat_14, 178, 4, 38, LV_TEXT_ALIGN_LEFT);
        lv_obj_set_hidden(d->box, true);
    }
}

static void rate_show(lv_obj_t *icon, lv_obj_t *label, float v)
{
    char buf[16];
    ui_fmt_rate(buf, sizeof(buf), v);
    ui_set_text(label, buf);
    lv_color_t c = lv_color_hex(!isnan(v) && v > 0 ? C_WHITE : C_DIM); /* idle drives recede */
    ui_set_color(label, c);
    ui_set_color(icon, c);
}

static void storage_show(const stats_t *s)
{
    /* Re-label rows only when the set of drives changes (USB drives come and go). */
    char sig[sizeof(drive_sig)] = "";
    for (int i = 0; i < s->disk_n; i++) {
        size_t at = strlen(sig);
        snprintf(sig + at, sizeof(sig) - at, "%s%c,", s->disk[i].name, s->disk[i].usb ? 'u' : 'i');
    }
    if (strcmp(sig, drive_sig) != 0) {
        strcpy(drive_sig, sig);
        for (int i = 0; i < DISK_MAX; i++) {
            lv_obj_set_hidden(drives[i].box, i >= s->disk_n);
            if (i >= s->disk_n) continue;
            ui_set_text(drives[i].name, s->disk[i].name);
            ui_set_text(drives[i].kind, s->disk[i].usb ? ICON_USB : ICON_DISK);
            ui_set_color(drives[i].kind, lv_color_hex(s->disk[i].usb ? C_ACCENT : C_DIM));
        }
    }
    int more = s->disk_total - s->disk_n;
    lv_obj_set_hidden(more_pill, more <= 0);
    if (more > 0) {
        char buf[16];
        snprintf(buf, sizeof(buf), "+%d", more);
        ui_set_text(more_pill, buf);
    }
    for (int i = 0; i < s->disk_n; i++) {
        set_temp(drives[i].temp, s->disk[i].temp);
        rate_show(drives[i].rd_icon, drives[i].rd, s->disk[i].rd);
        rate_show(drives[i].wr_icon, drives[i].wr, s->disk[i].wr);
    }
}

/* ---------- GPU power and clocks ---------- */

/* Top-right of the GPU card, level with its icon: "23 W" (no bar, and no bolt icon: it touched the arc, owner
 * 13.11.2026); clocks along the bottom. */
static void gpu_extra_build(lv_obj_t *card)
{
    /* The watts with a small "W" under them, mirroring the icon and "GPU" on the left, so three digits stay
     * clear of the arc (owner 14.11.2026: "341 W" on one line nearly touched it). */
    gpu_pw = ui_label(card, &lv_font_montserrat_16, C_WHITE, "--");
    lv_obj_align(gpu_pw, LV_ALIGN_TOP_RIGHT, -12, 12);
    lv_obj_t *w = ui_label(card, &lv_font_montserrat_12, C_LABEL, "W");
    lv_obj_align(w, LV_ALIGN_TOP_RIGHT, -12, 38);

    gpu_clk = recolor_label(card, &lv_font_montserrat_12, C_SOFT);
    lv_obj_align(gpu_clk, LV_ALIGN_TOP_MID, 0, 156);
}

static void gpu_extra_show(const stats_t *s)
{
    char buf[64];
    if (isnan(s->gpu_pw)) snprintf(buf, sizeof(buf), "--");
    else snprintf(buf, sizeof(buf), "%ld", lroundf(s->gpu_pw));
    ui_set_text(gpu_pw, buf);

    char sclk[12] = "--", mclk[12] = "--";
    if (!isnan(s->gpu_sclk)) snprintf(sclk, sizeof(sclk), "%ld", lroundf(s->gpu_sclk));
    if (!isnan(s->gpu_mclk)) snprintf(mclk, sizeof(mclk), "%ld", lroundf(s->gpu_mclk));
    snprintf(buf, sizeof(buf), "%s#" C_LABEL_HEX "  / #%s#" C_LABEL_HEX "  MHz#", sclk, mclk);
    ui_set_text(gpu_clk, buf);
}

/* ---------- tile ---------- */

/* CPU, GPU, memory, storage: x, y, w, h. */
static const int16_t card_rects[4][4] = {{8, 40, GAUGE_W, GAUGE_H}, {244, 40, GAUGE_W, GAUGE_H},
                                         {8, 224, 464, MEM_H}, {8, 328, 464, 128}};
#define CARD_RECT(i) card_rects[i][0], card_rects[i][1], card_rects[i][2], card_rects[i][3]

void stats_tile_build(lv_obj_t *tile)
{
    bar_create(tile);
    cards[0] = ui_card(tile, CARD_RECT(0));
    gauge_build(&cpu, cards[0], ICON_CPU, "CPU");
    threads_build(cards[0]);
    threads_layout(0); /* hidden until the host sends `th` */
    cards[1] = ui_card(tile, CARD_RECT(1));
    gauge_build(&gpu, cards[1], ICON_GPU, "GPU");
    gpu_edge = chip(cards[1], "edge", C_SOFT, NULL);
    lv_obj_align(lv_obj_get_parent(gpu_edge), LV_ALIGN_TOP_LEFT, 8, 130);
    gpu_mem = chip(cards[1], "mem", C_ACCENT2, NULL);
    lv_obj_align(lv_obj_get_parent(gpu_mem), LV_ALIGN_TOP_RIGHT, -8, 130);
    gpu_extra_build(cards[1]);

    cards[2] = ui_card(tile, CARD_RECT(2));
    ram_build(cards[2]);
    cards[3] = ui_card(tile, CARD_RECT(3));
    storage_build(cards[3]);
}

void stats_tile_show(const stats_t *s)
{
    gauge_show(&cpu, s->cpu_load, s->cpu_temp, s->cpu_fan);
    threads_show(s);
    /* The junction temperature, or the edge where the GPU reports no junction (NVIDIA through NVML, Intel). */
    gauge_show(&gpu, s->gpu_load, isnan(s->gpu_hot) ? s->gpu_edge : s->gpu_hot, s->gpu_fan);
    set_temp(gpu_edge, s->gpu_edge);
    set_temp(gpu_mem, s->gpu_mem);
    gpu_extra_show(s);
    ram_show(s);
    storage_show(s);
}

void stats_tile_stale(bool stale)
{
    /* Fade every card's contents (not the card itself); the top bar flags it (ui.c). */
    for (int c = 0; c < 4; c++) {
        uint32_t n = lv_obj_get_child_count(cards[c]);
        for (uint32_t i = 0; i < n; i++) {
            lv_obj_set_style_opa(lv_obj_get_child(cards[c], (int32_t)i), stale ? LV_OPA_40 : LV_OPA_COVER, 0);
        }
    }
}
