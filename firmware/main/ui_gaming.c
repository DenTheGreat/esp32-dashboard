/**
 * Tile 5 (0.5.0): the game being played. It is there only while a game client posts (`G cs2` / `G dota`, menu
 * included); ui.c hides it on `G none` (ui_gaming_show()).
 * Type and colour (0.5.0-rc3, owner: "bigger, no light grey on grey"): labels in Montserrat 20 (C_KEY), values in
 * Inter Medium 28 with tabular digits (font_val28, C_VALUE), the Dota clock and the CS2 rounds in Inter Display
 * SemiBold 40 (font_num40, tabular), all on dark cards. Every text reaches 4.5:1 against its own background, every
 * value 7:1 (the sim checks it). Amber (T_WARM) marks a countdown in its last 15 s.
 *   CS2     in a match (`C`): map, match clock, mode and series; both sides' rounds and loss bonus, ours marked; our
 *           K/D/A, MVPs, score and headshot %. While a bomb ticks (`B`), the countdown (ui_bomb.c) takes the tab.
 *   Dota 2  in a match (`D`): the game clock and the time to day or night; the toml's timers, each in its own slot that
 *           never moves (quiet, "–", when nothing is coming); Roshan (the respawn window, or "alive" with a "Killed"
 *           tap target: `CMD rosh`) and the Aegis; K/D/A, GPM/XPM, net worth. Every time in D is a game-clock second;
 *           the panel runs the clock on its own (not while paused), so the countdowns tick without the host.
 *   After a match (CS2 `C{}`, Dota post-game or `D{}`): the last match of that game (`L`), or "CS2: in menu" /
 *           "Dota 2: in menu" before one in this session.
 * With "Game auto-switch" on (ui.c), a game client connecting (CS2 or Dota), a Dota match going in progress or a fresh
 * bomb plant slides here.
 * Built at boot with the other tiles (PSRAM); the copies of the last C, D and L lines it renders from are PSRAM too.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "ui_priv.h"

LV_FONT_DECLARE(font_num40); /* Inter Display SemiBold 40: tabular digits, ':', '-', en dash, space */
LV_FONT_DECLARE(font_val28); /* Inter Medium 28: ASCII and the en dash, tabular digits */

#define CX 8
#define CW 464
#define LABEL (&lv_font_montserrat_20)
#define VALUE (&font_val28)
#define TIMERS_Y 104
#define TIMER_PITCH 36
#define ROSH_Y 270
#define STATS_Y 360
#define CHIP_W 92
#define SOON_S 15
#define LABEL_DROP 10 /* a Montserrat 20 label 10 px below a font_val28 value shares its baseline */
#define EN_DASH "\xE2\x80\x93"

typedef struct {
    lv_obj_t *label, *value;
} pair_t;

static lv_obj_t *cs2_live, *dota_live, *sum, *menu_msg;
/* Dota */
static lv_obj_t *clk, *day_row, *day_icon, *day_label, *day_value, *timers_msg, *rosh_value, *chip, *chip_label;
static pair_t slot[DOTA_TIMERS], aegis;
static pair_t dstat[3];
/* CS2 */
static lv_obj_t *c_map, *c_len, *c_mode, *c_side[2], *c_rounds[2], *c_bonus[2];
static pair_t cstat[4];
/* the summary */
static lv_obj_t *s_cap, *s_name, *s_result, *s_meta;
static pair_t sstat[8];

static game_t game;
static dota_t *dd;       /* the last D line (PSRAM) */
static cs2_t *cc;        /* the last C line (PSRAM) */
static matches_t *ms;    /* the last L line (PSRAM) */
static bool have_dota, have_cs2;
static int64_t dota_us, cs2_us; /* when they came */
static int shown_clock = DOTA_NA, shown_len = DOTA_NA;
static bool dota_in_game; /* the auto-switch's second edge: a Dota match going in progress (after a swipe away) */

/* ---------- formatting ---------- */

static void fmt_clock(char *b, size_t n, int s) /* 1421 -> "23:41", -75 -> "-1:15" */
{
    int a = s < 0 ? -s : s;
    snprintf(b, n, "%s%d:%02d", s < 0 ? "-" : "", a / 60, a % 60);
}

static void fmt_big(char *b, size_t n, int v) /* 999 -> "999", 12345 -> "12.3k" */
{
    if (v == DOTA_NA) snprintf(b, n, "--");
    else if (v < 10000) snprintf(b, n, "%d", v);
    else snprintf(b, n, "%d.%dk", v / 1000, v / 100 % 10);
}

static void fmt_pair(char *b, size_t n, int x, int y, const char *sep)
{
    if (x == DOTA_NA || y == DOTA_NA) snprintf(b, n, "--");
    else snprintf(b, n, "%d%s%d", x, sep, y);
}

static int dota_clock(void)
{
    return dd->paused ? dd->clock : dd->clock + (int)((esp_timer_get_time() - dota_us) / 1000000);
}

static void set_hidden(lv_obj_t *o, bool hidden)
{
    if (lv_obj_is_hidden(o) != hidden) lv_obj_set_hidden(o, hidden);
}

/* ---------- building ---------- */

static lv_obj_t *fixed(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int x, int y, int w, lv_text_align_t align)
{
    lv_obj_t *l = ui_label(parent, font, color, "");
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(l, w, lv_font_get_line_height(font));
    lv_obj_set_style_text_align(l, align, 0);
    lv_obj_set_pos(l, x, y);
    return l;
}

/* A label over its value. */
static pair_t stacked(lv_obj_t *card, int x, int y, int w)
{
    pair_t p = {fixed(card, LABEL, C_KEY, x, y, w, LV_TEXT_ALIGN_LEFT),
                fixed(card, VALUE, C_VALUE, x, y + 22, w, LV_TEXT_ALIGN_LEFT)};
    return p;
}

/* A label and its value on one line, the value right-aligned in a fixed box (tabular digits: nothing jiggles). */
static pair_t inline_pair(lv_obj_t *card, int x, int y, int w, int value_w)
{
    pair_t p = {fixed(card, LABEL, C_KEY, x, y + LABEL_DROP, w - value_w - 4, LV_TEXT_ALIGN_LEFT),
                fixed(card, VALUE, C_VALUE, x + w - value_w, y, value_w, LV_TEXT_ALIGN_RIGHT)};
    return p;
}

static void pair_set(pair_t *p, const char *label, const char *value)
{
    bool show = label != NULL;
    set_hidden(p->label, !show);
    set_hidden(p->value, !show);
    if (!show) return;
    ui_set_text(p->label, label);
    ui_set_text(p->value, value);
}

static void rosh_clicked(lv_event_t *e)
{
    lv_indev_t *in = lv_indev_active(); /* a swipe this last tile cannot scroll still ends in a click: not a tap */
    if (in != NULL && lv_indev_get_press_moved(in)) return;
    link_send("CMD rosh");
}

static void build_dota(lv_obj_t *tile)
{
    dota_live = ui_box(tile, 0, 0, 480, 480);
    clk = ui_label(dota_live, &font_num40, C_VALUE, "");
    lv_obj_set_pos(clk, 16, 48);
    day_row = ui_row(dota_live, 8);
    lv_obj_align(day_row, LV_ALIGN_TOP_RIGHT, -16, 56);
    day_icon = ui_label(day_row, &font_icon28, C_VALUE, ICON_WX_SUNNY);
    day_label = ui_label(day_row, LABEL, C_KEY, "");
    day_value = ui_label(day_row, VALUE, C_VALUE, "");

    /* The timers: two columns, one fixed slot each in the toml's order. */
    lv_obj_t *card = ui_card(dota_live, CX, TIMERS_Y, CW, 4 * TIMER_PITCH + 16);
    for (int i = 0; i < DOTA_TIMERS; i++) slot[i] = inline_pair(card, 16 + i % 2 * 224, 8 + i / 2 * TIMER_PITCH, 208, 92);
    timers_msg = fixed(card, VALUE, C_QUIET, 0, (4 * TIMER_PITCH + 16 - 35) / 2 - 1, CW - 2, LV_TEXT_ALIGN_CENTER);

    /* Roshan, then the Aegis. */
    card = ui_card(dota_live, CX, ROSH_Y, CW, 2 * TIMER_PITCH + 12);
    lv_obj_t *l = fixed(card, LABEL, C_KEY, 16, 8 + LABEL_DROP, 90, LV_TEXT_ALIGN_LEFT);
    lv_label_set_text(l, "Roshan");
    rosh_value = fixed(card, VALUE, C_VALUE, 110, 8, 230, LV_TEXT_ALIGN_LEFT);
    chip = ui_box(card, CW - 2 - 16 - CHIP_W, 9, CHIP_W, 32);
    lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(chip, lv_color_hex(C_CHIP_PRESSED), 0);
    lv_obj_set_style_bg_color(chip, lv_color_hex(C_DIM), LV_STATE_PRESSED);
    lv_obj_set_style_radius(chip, 16, 0);
    lv_obj_set_clickable(chip, true);
    lv_obj_set_ext_click_area(chip, 8);
    lv_obj_add_event_cb(chip, rosh_clicked, LV_EVENT_CLICKED, NULL);
    chip_label = ui_label(chip, LABEL, C_VALUE, "Killed");
    lv_obj_center(chip_label);
    aegis = inline_pair(card, 16, 8 + TIMER_PITCH, 216, 92);
    lv_label_set_text(aegis.label, "Aegis");

    card = ui_card(dota_live, CX, STATS_Y, CW, 78);
    for (int i = 0; i < 3; i++) dstat[i] = stacked(card, 16 + i * 152, 6, 140);
}

static void build_cs2(lv_obj_t *tile)
{
    cs2_live = ui_box(tile, 0, 0, 480, 480);
    c_map = fixed(cs2_live, VALUE, C_VALUE, 16, 50, 296, LV_TEXT_ALIGN_LEFT);
    c_len = fixed(cs2_live, VALUE, C_VALUE, 316, 50, 148, LV_TEXT_ALIGN_RIGHT);
    c_mode = fixed(cs2_live, LABEL, C_KEY, 16, 88, 448, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *card = ui_card(cs2_live, CX, 118, CW, 150);
    for (int i = 0; i < 2; i++) {
        int x = 16 + i * 224;
        c_side[i] = fixed(card, LABEL, C_KEY, x, 10, 208, LV_TEXT_ALIGN_LEFT);
        c_rounds[i] = fixed(card, &font_num40, C_VALUE, x, 34, 208, LV_TEXT_ALIGN_LEFT);
        lv_obj_t *l = fixed(card, LABEL, C_KEY, x, 88, 208, LV_TEXT_ALIGN_LEFT);
        lv_label_set_text(l, "Loss bonus");
        c_bonus[i] = fixed(card, VALUE, C_VALUE, x, 110, 208, LV_TEXT_ALIGN_LEFT);
    }
    card = ui_card(cs2_live, CX, 274, CW, 136);
    for (int i = 0; i < 4; i++) cstat[i] = stacked(card, 16 + i % 2 * 224, 8 + i / 2 * 64, 208);
}

static void build_summary(lv_obj_t *tile)
{
    sum = ui_box(tile, 0, 0, 480, 480);
    s_cap = fixed(sum, LABEL, C_KEY, 16, 48, 448, LV_TEXT_ALIGN_LEFT);
    s_name = fixed(sum, VALUE, C_VALUE, 16, 74, 296, LV_TEXT_ALIGN_LEFT);
    s_result = fixed(sum, VALUE, C_VALUE, 316, 74, 148, LV_TEXT_ALIGN_RIGHT);
    s_meta = fixed(sum, LABEL, C_KEY, 16, 112, 448, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *card = ui_card(sum, CX, 142, CW, 308);
    for (int i = 0; i < 8; i++) sstat[i] = stacked(card, 16 + i % 2 * 224, 8 + i / 2 * 72, 208);
}

void gaming_tile_build(lv_obj_t *tile)
{
    bar_create(tile);
    dd = heap_caps_malloc(sizeof(dota_t), MALLOC_CAP_SPIRAM);
    cc = heap_caps_malloc(sizeof(cs2_t), MALLOC_CAP_SPIRAM);
    ms = heap_caps_malloc(sizeof(matches_t), MALLOC_CAP_SPIRAM);
    if (ms != NULL) ms->n = 0;
    build_dota(tile);
    build_cs2(tile);
    build_summary(tile);
    menu_msg = fixed(tile, VALUE, C_KEY, 16, 206, 448, LV_TEXT_ALIGN_CENTER);
    bomb_build(tile); /* last: in front of the views it replaces */
    gaming_tile_refresh();
}

/* ---------- the last match ---------- */

typedef typeof(((matches_t *)0)->m[0]) match_t;

/* The last match of that game in this client session (the host sends only those), or NULL. */
static const match_t *last_match(bool dota)
{
    for (int i = 0; ms != NULL && i < ms->n && i < MATCHES_MAX; i++)
        if (ms->m[i].dota == dota) return &ms->m[i];
    return NULL;
}

static void show_summary(bool dota)
{
    const match_t *m = last_match(dota);
    char b[64], t[16];
    if (m == NULL) return;
    if (dota) snprintf(b, sizeof(b), "Last match, Dota 2");
    else snprintf(b, sizeof(b), "Last match, CS2%s%s", m->mode[0] ? " " : "", m->mode);
    ui_set_text(s_cap, b);
    ui_set_text(s_name, m->name[0] ? m->name : dota ? "Dota 2" : "CS2");
    snprintf(b, sizeof(b), "%s", m->result);
    if (b[0] >= 'a' && b[0] <= 'z') b[0] = (char)(b[0] - 32); /* "win" -> "Win" */
    ui_set_text(s_result, b);
    if (m->dur != DOTA_NA) fmt_clock(t, sizeof(t), m->dur);
    snprintf(b, sizeof(b), "%s%s%s%s", m->at[0] ? "Ended " : "", m->at,
             m->dur != DOTA_NA ? (m->at[0] ? " after " : "Lasted ") : "", m->dur != DOTA_NA ? t : "");
    ui_set_text(s_meta, b);
    char v[8][24];
    const char *caps[8] = {0};
    int n = 0;
    snprintf(v[n], sizeof(v[0]), "--");
    if (m->k != DOTA_NA) snprintf(v[n], sizeof(v[0]), "%d/%d/%d", m->k, m->d, m->a);
    caps[n++] = "K / D / A";
    if (dota) {
        fmt_pair(v[n], sizeof(v[0]), m->gpm, m->xpm, "/");
        caps[n++] = "GPM / XPM";
        fmt_pair(v[n], sizeof(v[0]), m->lh, m->dn, "/");
        caps[n++] = "LH / DN";
        fmt_big(v[n], sizeof(v[0]), m->nw);
        caps[n++] = "Net worth";
        if (m->hd != DOTA_NA) {
            fmt_big(v[n], sizeof(v[0]), m->hd);
            caps[n++] = "Damage dealt";
        }
        if (m->hh != DOTA_NA) {
            fmt_big(v[n], sizeof(v[0]), m->hh);
            caps[n++] = "Healing";
        }
    } else {
        fmt_pair(v[n], sizeof(v[0]), m->sc1, m->sc2, " : ");
        caps[n++] = "Rounds";
        fmt_big(v[n], sizeof(v[0]), m->mvp);
        caps[n++] = "MVPs";
        if (m->hs != DOTA_NA) snprintf(v[n], sizeof(v[0]), "%d %%", m->hs);
        else snprintf(v[n], sizeof(v[0]), "--");
        caps[n++] = "Headshots";
        fmt_big(v[n], sizeof(v[0]), m->pts);
        caps[n++] = "Score";
    }
    for (int i = 0; i < 8; i++) pair_set(&sstat[i], i < n ? caps[i] : NULL, i < n ? v[i] : "");
}

/* ---------- the view ---------- */

static bool dota_live_now(void)
{
    return have_dota && dd->match && strcmp(dd->state, "post") != 0;
}

void gaming_tile_refresh(void)
{
    bool bomb = ui_bomb_showing();
    bool cs2 = !bomb && game == GAME_CS2, dota = !bomb && game == GAME_DOTA;
    bool cs2_on = cs2 && have_cs2 && cc->match, dota_on = dota && dota_live_now();
    bool summary = (cs2 && !cs2_on && last_match(false)) || (dota && !dota_on && last_match(true));
    set_hidden(cs2_live, !cs2_on);
    set_hidden(dota_live, !dota_on);
    set_hidden(sum, !summary);
    if (summary) show_summary(dota);
    set_hidden(menu_msg, !((cs2 && !cs2_on) || (dota && !dota_on)) || summary);
    ui_set_text(menu_msg, cs2 ? "CS2: in menu" : "Dota 2: in menu");
}

bool gaming_tile_live(void)
{
    return ui_bomb_showing() || game != GAME_NONE;
}

void ui_show_game(game_t g, const char *map)
{
    (void)map; /* the map comes with the C line */
    game_t prev = game;
    game = g;
    if (g != GAME_DOTA) have_dota = dota_in_game = false; /* Dota's next appearance starts from its next D line */
    if (g != GAME_CS2) have_cs2 = false;
    if (g != GAME_NONE) ui_gaming_show(true);
    gaming_tile_refresh();
    if (g != GAME_NONE && g != prev) ui_auto_gaming(true, false); /* a game client connected (CS2 or Dota, 0.5.0-rc6) */
    if (g == GAME_NONE && prev != GAME_NONE) ui_gaming_show(false);      /* the client went away */
}

void ui_show_matches(const matches_t *m)
{
    if (ms == NULL) return;
    memcpy(ms, m, sizeof(*ms));
    gaming_tile_refresh();
}

/* ---------- CS2 ---------- */

static void show_len(int len)
{
    char b[16];
    shown_len = len;
    if (len == DOTA_NA) b[0] = '\0';
    else fmt_clock(b, sizeof(b), len);
    ui_set_text(c_len, b);
}

void ui_show_cs2(const cs2_t *c)
{
    if (cc == NULL) return;
    memcpy(cc, c, sizeof(*cc));
    cs2_us = esp_timer_get_time();
    have_cs2 = true;
    gaming_tile_refresh();
    if (!cc->match) return;
    char b[64], v[24];
    ui_set_text(c_map, cc->map[0] ? cc->map : "CS2");
    int o = snprintf(b, sizeof(b), "%s", cc->mode[0] ? cc->mode : "CS2");
    if (!strcmp(cc->phase, "warmup")) o += snprintf(b + o, sizeof(b) - o, ", warmup");
    if (cc->ser_ct != DOTA_NA)
        snprintf(b + o, sizeof(b) - o, ", maps %d : %d of Bo%d", cc->ser_ct, cc->ser_t, 2 * cc->ser_to - 1);
    ui_set_text(c_mode, b);
    for (int i = 0; i < 2; i++) {
        snprintf(b, sizeof(b), "%s%s", i ? "T" : "CT", cc->side == i ? " (you)" : "");
        ui_set_text(c_side[i], b);
        ui_set_color(c_side[i], lv_color_hex(cc->side == i ? C_VALUE : C_KEY)); /* ours a step brighter */
        int r = i ? cc->t : cc->ct;
        if (r == DOTA_NA) snprintf(b, sizeof(b), "--");
        else snprintf(b, sizeof(b), "%d", r);
        ui_set_text(c_rounds[i], b);
        int lb = i ? cc->lb_t : cc->lb_ct;
        if (lb == DOTA_NA) snprintf(b, sizeof(b), "--");
        else snprintf(b, sizeof(b), "$%d", lb);
        ui_set_text(c_bonus[i], b);
    }
    snprintf(v, sizeof(v), "--");
    if (cc->k != DOTA_NA) snprintf(v, sizeof(v), "%d/%d/%d", cc->k, cc->d, cc->a);
    pair_set(&cstat[0], "K / D / A", v);
    fmt_big(v, sizeof(v), cc->mvp);
    pair_set(&cstat[1], "MVPs", v);
    fmt_big(v, sizeof(v), cc->pts);
    pair_set(&cstat[2], "Score", v);
    if (cc->hs != DOTA_NA) snprintf(v, sizeof(v), "%d %%", cc->hs);
    else snprintf(v, sizeof(v), "--");
    pair_set(&cstat[3], "Headshots", v);
    show_len(cc->len);
}

/* ---------- Dota ---------- */

/* A countdown value: amber in its last SOON_S seconds, quiet "–" with nothing coming. */
static void countdown(lv_obj_t *value, int at, int c)
{
    char b[16];
    if (at == DOTA_NA) {
        ui_set_text(value, EN_DASH);
        ui_set_color(value, lv_color_hex(C_QUIET));
        return;
    }
    int left = at - c > 0 ? at - c : 0;
    fmt_clock(b, sizeof(b), left);
    ui_set_text(value, b);
    ui_set_color(value, lv_color_hex(left <= SOON_S ? T_WARM : C_VALUE));
}

/* Everything that depends on the running clock. */
static void show_clock(int c)
{
    char b[48], l[16], r[16];
    shown_clock = c;
    fmt_clock(b, sizeof(b), c);
    ui_set_text(clk, b);
    set_hidden(day_row, dd->day == DOTA_NA && !dd->paused);
    set_hidden(day_icon, dd->paused);
    set_hidden(day_value, dd->paused);
    if (dd->paused) {
        ui_set_text(day_label, "Paused");
    } else if (dd->day != DOTA_NA) {
        ui_set_text(day_icon, dd->day ? ICON_WX_SUNNY : ICON_WX_NIGHT);
        ui_set_text(day_label, dd->day ? "Night in" : "Day in");
        fmt_clock(b, sizeof(b), dd->day_switch - c > 0 ? dd->day_switch - c : 0);
        ui_set_text(day_value, b);
    }

    for (int i = 0; i < DOTA_TIMERS; i++) { /* slot i is the toml's timer i: it never moves */
        bool shown = i < dd->timers_n;
        set_hidden(slot[i].label, !shown);
        set_hidden(slot[i].value, !shown);
        if (!shown) continue;
        ui_set_text(slot[i].label, dd->timer[i].label);
        countdown(slot[i].value, dd->timer[i].at, c);
    }

    bool window = dd->rosh == ROSH_GAME || dd->rosh == ROSH_EVENT || dd->rosh == ROSH_TAP;
    if (window && dd->rosh_b - c > 0) {
        fmt_clock(l, sizeof(l), dd->rosh_a - c > 0 ? dd->rosh_a - c : 0);
        fmt_clock(r, sizeof(r), dd->rosh_b - c);
        snprintf(b, sizeof(b), "%s " EN_DASH " %s", l, r); /* "7:39 – 10:39": the earliest and latest respawn */
        ui_set_text(rosh_value, b);
    } else {
        ui_set_text(rosh_value, dd->rosh == ROSH_UNKNOWN ? EN_DASH : "alive");
    }
    ui_set_color(rosh_value, lv_color_hex(dd->rosh == ROSH_UNKNOWN ? C_QUIET : C_VALUE));
    set_hidden(chip, !(dd->rosh == ROSH_UP || dd->rosh == ROSH_TAP));
    ui_set_text(chip_label, dd->rosh == ROSH_TAP ? "Clear" : "Killed");
    countdown(aegis.value, dd->aegis != DOTA_NA && dd->aegis - c > 0 ? dd->aegis : DOTA_NA, c);
}

void ui_show_dota(const dota_t *d)
{
    if (dd == NULL) return;
    memcpy(dd, d, sizeof(*dd));
    dota_us = esp_timer_get_time();
    have_dota = true;
    bool in_game = dd->match && !strcmp(dd->state, "game");
    gaming_tile_refresh();
    if (in_game && !dota_in_game) ui_auto_gaming(true, false); /* a match going in progress */
    dota_in_game = in_game;
    if (!dota_live_now()) return;

    set_hidden(timers_msg, dd->timers_n > 0);
    ui_set_text(timers_msg, !strcmp(dd->state, "pick") ? "Hero selection" : "");
    char b[3][24];
    snprintf(b[0], sizeof(b[0]), "--");
    if (dd->kills != DOTA_NA) snprintf(b[0], sizeof(b[0]), "%d/%d/%d", dd->kills, dd->deaths, dd->assists);
    fmt_pair(b[1], sizeof(b[1]), dd->gpm, dd->xpm, "/");
    fmt_big(b[2], sizeof(b[2]), dd->nw);
    pair_set(&dstat[0], "K / D / A", b[0]);
    pair_set(&dstat[1], "GPM / XPM", b[1]);
    pair_set(&dstat[2], "Net worth", b[2]);
    show_clock(dota_clock());
}

void gaming_tile_tick(void)
{
    if (game == GAME_DOTA && dota_live_now()) {
        int c = dota_clock();
        if (c != shown_clock) show_clock(c);
    } else if (game == GAME_CS2 && have_cs2 && cc->match && cc->len != DOTA_NA) {
        int len = cc->len + (int)((esp_timer_get_time() - cs2_us) / 1000000);
        if (len != shown_len) show_len(len);
    }
}
