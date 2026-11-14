/**
 * Tile 2: header (clock, network rates, date, link state) and four cards fed by `S`:
 * CPU and GPU arc gauges (the CPU card adds a thin bar per logical CPU, the GPU card power and clocks),
 * memory (RAM and VRAM bars, DIMM temperatures), and a 2-column storage grid of up to 8 drives.
 * Temperatures are coloured mint / amber / red, loads glide over 300 ms; everything else is grayscale.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "ui_priv.h"

#define GAUGE_W 228
#define GAUGE_H 176
#define MEM_BAR_X 196 /* RAM and VRAM bars start here; their width depends on the DIMM chip columns */
#define DRIVE_ROW_Y 36
#define DRIVE_ROW_H 28

/* Per-thread bars on the CPU card (owner's pick, 13.11.2026): two groups of 8 beside the fan reading, cpu0-7 on
 * the left and their SMT siblings cpu8-15 on the right. */
#define TH_PER (CPU_TH_MAX / 2) /* bars per group */
#define TH_W 5
#define TH_GAP 3
#define TH_Y 130
#define TH_H 36
#define TH_SIDE 14 /* each group's distance from the card's side */
#define TH_GROUP_W (TH_PER * TH_W + (TH_PER - 1) * TH_GAP)

typedef struct {
    lv_obj_t *arc, *temp, *unit, *load, *fan;
    int load_shown;
} gauge_t;

typedef struct {
    lv_obj_t *box, *kind, *name, *temp, *rd_icon, *rd, *wr_icon, *wr;
} drive_t;

static lv_obj_t *hdr_time, *hdr_date, *hdr_right, *link_dot, *stale_pill;
static lv_obj_t *net_row, *net_rx_icon, *net_rx, *net_tx_icon, *net_tx;
static lv_obj_t *cards[4];
static gauge_t cpu, gpu;
static lv_obj_t *gpu_edge, *gpu_mem, *gpu_pw, *gpu_clk;
static lv_obj_t *th_box[2], *th_bar[CPU_TH_MAX];
static int th_n_shown = -1;

typedef struct {
    lv_obj_t *used, *total, *bar, *pct;
} mem_row_t;
static mem_row_t ram, vram;
static lv_obj_t *dimm_chip[DIMM_MAX], *dimm_val[DIMM_MAX];
static int dimm_shown = -1;
static lv_obj_t *more_pill;
static drive_t drives[DISK_MAX];
static char drive_sig[DISK_MAX * 10 + 8];
static int mday_shown = -1;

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
static void fmt_rate(char *buf, size_t n, float v)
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
        th_box[b] = ui_box(card, b == 0 ? TH_SIDE : GAUGE_W - TH_SIDE - TH_GROUP_W, TH_Y, TH_GROUP_W, TH_H);
    }
    for (int i = 0; i < CPU_TH_MAX; i++) {
        int slot = i % TH_PER;
        /* Square ends (radius 0): a few % stays a thin line instead of a dot, and plain fills need no masks. */
        lv_obj_t *bar = th_bar[i] = lv_bar_create(th_box[i / TH_PER]);
        lv_obj_remove_style_all(bar);
        lv_obj_add_style(bar, &track, LV_PART_MAIN);
        lv_obj_add_style(bar, &fill, LV_PART_INDICATOR);
        lv_obj_set_pos(bar, slot * (TH_W + TH_GAP), 0);
        lv_obj_set_size(bar, TH_W, TH_H); /* h > w: a vertical bar, filling upwards */
        lv_bar_set_range(bar, 0, 100);
    }
}

/* Shows the first n bars (a PC with fewer logical CPUs leaves the rest of the right group empty). */
static void threads_layout(int n)
{
    for (int i = 0; i < CPU_TH_MAX; i++) lv_obj_set_hidden(th_bar[i], i >= n);
    for (int b = 0; b < 2; b++) lv_obj_set_hidden(th_box[b], n <= b * TH_PER);
}

/* Current values only, no glide: 16 small redraws a second at most. */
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

/* One "RAM 7.5 / 31 GB [bar] 24%" row. */
static void mem_row_build(mem_row_t *r, lv_obj_t *card, int y, const char *tag)
{
    lv_obj_t *t = ui_label(card, &lv_font_montserrat_12, C_LABEL, tag);
    lv_obj_set_style_text_letter_space(t, 1, 0);
    lv_obj_set_pos(t, 52, y + 4);

    lv_obj_t *row = ui_row(card, 4);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_pos(row, 98, y);
    r->used = ui_label(row, &lv_font_montserrat_16, C_WHITE, "--");
    r->total = ui_label(row, &lv_font_montserrat_12, C_LABEL, "/ -- GB");

    r->bar = ui_bar(card, MEM_BAR_X, y + 6, 100, 8, C_ACCENT2);
    r->pct = recolor_label(card, &lv_font_montserrat_14, C_WHITE);
    lv_obj_set_width(r->pct, 40);
    lv_obj_set_style_text_align(r->pct, LV_TEXT_ALIGN_RIGHT, 0);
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

/* DIMM chips sit in a right-hand column (two per column, spanning both rows); the bars fill the rest. */
static void mem_layout(int n)
{
    const int chip_w = 66, gap = 6, right = 464 - 12;
    int cols = n <= 0 ? 0 : (n + 1) / 2;
    int chips_x = right - cols * chip_w - (cols > 0 ? (cols - 1) * gap : 0);
    int pct_right = cols ? chips_x - 10 : right;
    int bar_w = pct_right - 40 - 8 - MEM_BAR_X;
    for (int i = 0; i < DIMM_MAX; i++) {
        lv_obj_set_hidden(dimm_chip[i], i >= n);
        lv_obj_set_pos(dimm_chip[i], chips_x + (i / 2) * (chip_w + gap), 10 + (i % 2) * 30);
    }
    mem_row_t *rows[2] = {&ram, &vram};
    for (int i = 0; i < 2; i++) {
        lv_obj_set_width(rows[i]->bar, bar_w);
        lv_obj_set_x(rows[i]->pct, pct_right - 40);
    }
}

static void ram_build(lv_obj_t *card)
{
    lv_obj_t *ic = ui_label(card, &font_icon28, C_ACCENT2, ICON_RAM);
    lv_obj_set_pos(ic, 12, 22);
    mem_row_build(&ram, card, 10, "RAM");
    mem_row_build(&vram, card, 40, "VRAM");
    for (int i = 0; i < DIMM_MAX; i++) {
        char tag[4] = {'D', (char)('1' + i), 0};
        lv_obj_t *c;
        dimm_val[i] = chip(card, tag, C_ACCENT2, &c);
        dimm_chip[i] = c;
        lv_obj_set_width(c, 66);
        lv_obj_set_flex_align(c, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
    mem_layout(2);
}

static void ram_show(const stats_t *s)
{
    if (s->dimm_n != dimm_shown) {
        dimm_shown = s->dimm_n;
        mem_layout(s->dimm_n);
    }
    for (int i = 0; i < s->dimm_n; i++) set_temp(dimm_val[i], s->dimm[i]);
    mem_row_show(&ram, s->ram_used, s->ram_total, s->ram_pct);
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
    lv_obj_set_pos(ic, 12, 5);
    lv_obj_t *nm = ui_label(card, &lv_font_montserrat_12, C_LABEL, "DRIVES");
    lv_obj_set_style_text_letter_space(nm, 1, 0);
    lv_obj_set_pos(nm, 46, 13);

    more_pill = ui_label(card, &lv_font_montserrat_12, C_SOFT, "");
    lv_obj_set_style_bg_opa(more_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(more_pill, lv_color_hex(C_CHIP), 0);
    lv_obj_set_style_radius(more_pill, 8, 0);
    lv_obj_set_style_pad_hor(more_pill, 7, 0);
    lv_obj_set_style_pad_ver(more_pill, 2, 0);
    lv_obj_align(more_pill, LV_ALIGN_TOP_RIGHT, -12, 11);
    lv_obj_set_hidden(more_pill, true);

    for (int i = 0; i < DISK_MAX; i++) {
        drive_t *d = &drives[i];
        d->box = ui_box(card, 12 + (i % 2) * 224, DRIVE_ROW_Y + (i / 2) * DRIVE_ROW_H, 216, DRIVE_ROW_H);
        d->kind = icon18(d->box, 0, 5, ICON_DISK);
        d->name = fixed_label(d->box, &lv_font_montserrat_14, 22, 4, 40, LV_TEXT_ALIGN_CENTER);
        ui_set_color(d->name, lv_color_hex(C_SOFT));
        lv_obj_set_style_bg_opa(d->name, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(d->name, lv_color_hex(C_CHIP), 0);
        lv_obj_set_style_radius(d->name, 8, 0);
        lv_obj_set_style_pad_ver(d->name, 2, 0);
        d->temp = fixed_label(d->box, &lv_font_montserrat_16, 64, 5, 38, LV_TEXT_ALIGN_RIGHT);
        lv_label_set_recolor(d->temp, true);
        d->rd_icon = icon18(d->box, 106, 5, ICON_DOWN);
        d->rd = fixed_label(d->box, &lv_font_montserrat_14, 122, 6, 40, LV_TEXT_ALIGN_LEFT);
        d->wr_icon = icon18(d->box, 162, 5, ICON_UP);
        d->wr = fixed_label(d->box, &lv_font_montserrat_14, 178, 6, 38, LV_TEXT_ALIGN_LEFT);
        lv_obj_set_hidden(d->box, true);
    }
}

static void rate_show(lv_obj_t *icon, lv_obj_t *label, float v)
{
    char buf[16];
    fmt_rate(buf, sizeof(buf), v);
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
                                         {8, 224, 464, 72}, {8, 304, 464, 152}};
#define CARD_RECT(i) card_rects[i][0], card_rects[i][1], card_rects[i][2], card_rects[i][3]

void stats_tile_build(lv_obj_t *tile)
{
    hdr_time = ui_label(tile, &font_dig36, C_WHITE, "00:00");
    lv_obj_set_pos(hdr_time, 16, 7);

    /* Network rates; the "no PC data" pill takes their place while the link is stale. */
    net_row = ui_row(tile, 4);
    lv_obj_set_pos(net_row, 108, 10);
    net_rx_icon = ui_label(net_row, &font_icon18, C_DIM, ICON_DOWN);
    net_rx = ui_label(net_row, &lv_font_montserrat_16, C_DIM, "--");
    lv_obj_set_width(net_rx, 52);
    net_tx_icon = ui_label(net_row, &font_icon18, C_DIM, ICON_UP);
    net_tx = ui_label(net_row, &lv_font_montserrat_16, C_DIM, "--");
    lv_obj_set_width(net_tx, 52);

    stale_pill = ui_row(tile, 4);
    lv_obj_set_pos(stale_pill, 104, 6);
    lv_obj_set_style_bg_opa(stale_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(stale_pill, lv_color_hex(C_CHIP), 0);
    lv_obj_set_style_radius(stale_pill, 12, 0);
    lv_obj_set_style_pad_hor(stale_pill, 8, 0);
    lv_obj_set_style_pad_ver(stale_pill, 3, 0);
    ui_label(stale_pill, &font_icon18, C_SOFT, ICON_LINK_LOST);
    ui_label(stale_pill, &lv_font_montserrat_12, C_SOFT, "no PC data");

    lv_obj_t *right = hdr_right = ui_row(tile, 8);
    lv_obj_align(right, LV_ALIGN_TOP_RIGHT, -16, 10);
    link_dot = ui_box(right, 0, 0, 8, 8);
    lv_obj_set_style_radius(link_dot, 4, 0);
    lv_obj_set_style_bg_opa(link_dot, LV_OPA_COVER, 0);
    hdr_date = ui_label(right, &lv_font_montserrat_16, C_LABEL, "");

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

void stats_tile_tick(const struct tm *tm)
{
    static const char wdays[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    char buf[48];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm->tm_hour, tm->tm_min);
    ui_set_text(hdr_time, buf);
    if (tm->tm_mday != mday_shown) {
        mday_shown = tm->tm_mday;
        snprintf(buf, sizeof(buf), "%s %02d.%02d.%04d", wdays[tm->tm_wday], tm->tm_mday, tm->tm_mon + 1,
                 tm->tm_year + 1900);
        ui_set_text(hdr_date, buf);
    }
}

void stats_tile_show(const stats_t *s)
{
    gauge_show(&cpu, s->cpu_load, s->cpu_temp, s->cpu_fan);
    threads_show(s);
    gauge_show(&gpu, s->gpu_load, s->gpu_hot, s->gpu_fan);
    set_temp(gpu_edge, s->gpu_edge);
    set_temp(gpu_mem, s->gpu_mem);
    gpu_extra_show(s);
    rate_show(net_rx_icon, net_rx, s->net_rx);
    rate_show(net_tx_icon, net_tx, s->net_tx);
    ram_show(s);
    storage_show(s);
}

/* The global mic badge sits at the header's right end: slide the date left to make room. */
void stats_tile_badge(bool shown)
{
    lv_obj_align(hdr_right, LV_ALIGN_TOP_RIGHT, shown ? -36 : -16, 10);
}

void stats_tile_stale(bool stale)
{
    /* Fade every card's contents (not the card itself) and flag the header. */
    for (int c = 0; c < 4; c++) {
        uint32_t n = lv_obj_get_child_count(cards[c]);
        for (uint32_t i = 0; i < n; i++) {
            lv_obj_set_style_opa(lv_obj_get_child(cards[c], (int32_t)i), stale ? LV_OPA_40 : LV_OPA_COVER, 0);
        }
    }
    lv_obj_set_hidden(stale_pill, !stale);
    lv_obj_set_hidden(net_row, stale);
    lv_obj_set_style_bg_color(link_dot, lv_color_hex(stale ? C_DIM : C_ACCENT), 0);
}
