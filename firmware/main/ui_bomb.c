/**
 * The CS2 bomb timer: a full-screen overlay above every tile, fed by `B` lines (PROTOCOL.md).
 *   B planted <ms> <total_ms> <margin_ms> <measured>   show it (or re-sync it) and count down on the panel's own
 *                               clock from total_ms - ms; a repeat while counting only moves the start
 *   B clear <result>            freeze, show the result for RESULT_MS, then hide; the tile underneath never moved
 * The host derives the plant time from CS2's game state integration (round.bomb turning "planted", corrected by
 * what past explosions measured); the game gives a player no countdown. The digits show that best estimate. The
 * hints are conservative: a defuse without a kit needs 10 s, with a kit 5 s, and each zone ends margin_ms early (the
 * worst error measured, or a default until it is measured), so the panel never offers a defuse that cannot finish.
 * A measured margin is shown under the bar as "± x.x s"; the bar's marks sit where the hints switch. The owner's pick
 * (13.11.2026): kit-only digits, hint and bar in temperature amber, too-late in red.
 * The settings tile's "Bomb timer" switch (NVS `bomb`, 0.4.0): off, the `B` lines are still tracked (plant time,
 * result, the stale timeout), but nothing is shown, results included. Switched off while showing, the overlay hides
 * at once; switched on while a countdown is live, it shows with the right remaining time. Tracking runs on
 * timestamps, so while nothing is shown no timer runs.
 * Cost: nothing until a countdown is first shown (the overlay is built then, ~2 KB); while hidden its timer is
 * paused. While counting, the tenths and the bar redraw every 100 ms and the big seconds once a second; about 10
 * objects.
 */
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "ui_priv.h"

#define RESULT_MS 3000
#define STALE_MS 10000 /* still no `B clear` this long after zero: the host is gone, hide anyway */
#define BAR_W 400
#define BAR_Y 392

static lv_obj_t *screen, *ov, *title, *secs, *tenths, *hint, *bar, *tick_mark[2], *err;
static lv_timer_t *timer;
static int64_t plant_us, result_until;
static int total_ms, margin_t; /* margin in tenths */
static bool measured_margin;
static int result_ms;           /* where a RESULT froze */
static const char *result_text; /* its title */
static uint32_t bar_colour = C_ACCENT2;
static enum { OFF, COUNTING, RESULT } state; /* tracked whether shown or not */

/* t = tenths of a second on screen; a zone holds while the time minus the margin still covers the defuse */
static const char *zone_text(int t)
{
    return t - margin_t > 100 ? "defuse without kit" : t - margin_t > 50 ? "kit only" : "too late";
}

static uint32_t zone_colour(int t, uint32_t neutral)
{
    if (t - margin_t <= 50) return T_HOT;
    if (t - margin_t <= 100) return T_WARM;
    return neutral;
}

static void show_time(int ms)
{
    int t = ms < 0 ? 0 : ms / 100;
    char buf[8];
    snprintf(buf, sizeof(buf), "%d", t / 10);
    ui_set_text(secs, buf);
    snprintf(buf, sizeof(buf), ".%d", t % 10);
    ui_set_text(tenths, buf);
    if (lv_bar_get_value(bar) != t) lv_bar_set_value(bar, t, LV_ANIM_OFF);
    if (state != COUNTING) return;
    ui_set_text(hint, zone_text(t));
    lv_color_t c = lv_color_hex(zone_colour(t, C_WHITE));
    ui_set_color(secs, c);
    ui_set_color(tenths, c);
    ui_set_color(hint, lv_color_hex(zone_colour(t, C_SOFT)));
    uint32_t bc = zone_colour(t, C_ACCENT2);
    if (bc != bar_colour) { /* setting a style redraws the bar, so only on a change */
        bar_colour = bc;
        lv_obj_set_style_bg_color(bar, lv_color_hex(bc), LV_PART_INDICATOR);
    }
}

static int remaining_ms(void)
{
    return total_ms - (int)((esp_timer_get_time() - plant_us) / 1000);
}

/* The time-driven transitions, from timestamps: a countdown the host never cleared ends STALE_MS after zero, a result
 * after RESULT_MS. */
static void advance(void)
{
    if (state == COUNTING && remaining_ms() < -STALE_MS) state = OFF;
    if (state == RESULT && esp_timer_get_time() >= result_until) state = OFF;
}

bool ui_bomb_showing(void)
{
    return ov != NULL && !lv_obj_is_hidden(ov);
}

static void hide(void)
{
    if (!ui_bomb_showing()) return;
    lv_obj_set_hidden(ov, true);
    lv_timer_pause(timer);
}

static void tick(lv_timer_t *t)
{
    advance();
    if (state == COUNTING) show_time(remaining_ms());
    if (state == OFF) hide();
}

static void build(void);

/* Puts the tracked countdown on screen (building the overlay on its first use). */
static void show(void)
{
    if (ov == NULL) build();
    lv_bar_set_range(bar, 0, total_ms / 100);
    for (int i = 0; i < 2; i++) { /* where the hints switch: 10 s and 5 s plus the margin */
        int x = (BAR_W * ((i == 0 ? 100 : 50) + margin_t)) / (total_ms / 100);
        lv_obj_set_x(tick_mark[i], (480 - BAR_W) / 2 + x - 1);
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "\xC2\xB1 %d.%d s", margin_t / 10, margin_t % 10);
    ui_set_text(err, buf);
    lv_obj_set_hidden(err, !measured_margin);
    ui_set_text(title, "BOMB PLANTED");
    lv_obj_set_hidden(hint, false);
    lv_obj_set_style_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_hidden(ov, false);
    lv_obj_move_foreground(ov);
    lv_timer_resume(timer);
    tick(timer);
}

void ui_bomb_planted(int elapsed_ms, int c4_ms, int margin_ms, bool measured)
{
    plant_us = esp_timer_get_time() - (int64_t)elapsed_ms * 1000;
    advance();
    if (state == COUNTING && c4_ms == total_ms && (margin_ms + 99) / 100 == margin_t) {
        if (ui_bomb_showing()) tick(timer); /* a re-sync: only the start moved */
        return;
    }
    total_ms = c4_ms;
    margin_t = (margin_ms + 99) / 100; /* rounded up: the hints stay on the safe side */
    measured_margin = measured;
    state = COUNTING;
    if (setting_get(SET_BOMB)) show();
}

/* The result on the overlay, frozen where it stopped. */
static void show_result(void)
{
    show_time(result_ms);
    ui_set_text(title, result_text);
    ui_set_color(secs, lv_color_hex(C_LABEL));
    ui_set_color(tenths, lv_color_hex(C_LABEL));
    lv_obj_set_hidden(hint, true);
    lv_obj_set_hidden(err, true);
    lv_obj_set_style_opa(bar, LV_OPA_40, 0);
}

void ui_bomb_clear(const char *result)
{
    advance();
    if (state != COUNTING) return;
    static const char *const names[][2] = {
        {"defused", "DEFUSED"}, {"exploded", "EXPLODED"}, {"over", "ROUND OVER"}, {"gone", "GAME CLOSED"}};
    result_text = "ROUND OVER";
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(result, names[i][0]) == 0) result_text = names[i][1];
    }
    result_ms = strcmp(result, "exploded") == 0 ? 0 : remaining_ms(); /* for a defuse, the time that was left */
    state = RESULT;
    result_until = esp_timer_get_time() + RESULT_MS * 1000LL;
    if (ui_bomb_showing()) show_result();
}

/* The settings switch moved: hide at once, or show a countdown that is live right now (a result is not brought
 * back: that bomb is over). */
void ui_bomb_setting_changed(void)
{
    advance();
    if (!setting_get(SET_BOMB)) hide();
    else if (state == COUNTING && !ui_bomb_showing()) show();
}

void bomb_build(lv_obj_t *scr)
{
    screen = scr; /* built on first use: no RAM for a bomb timer that never shows */
}

static void build(void)
{
    ov = ui_box(screen, 0, 0, 480, 480);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(ov, lv_color_hex(C_BG), 0);
    lv_obj_set_clickable(ov, true); /* swallows touches: no swiping the tiles underneath */

    title = ui_label(ov, &lv_font_montserrat_20, C_LABEL, "BOMB PLANTED");
    lv_obj_set_style_text_letter_space(title, 3, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 64);

    /* Big seconds (the clock's Inter 150) and small tenths beside them, sharing a baseline. */
    lv_obj_t *row = ui_row(ov, 4);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 116);
    secs = ui_label(row, &font_time150, C_WHITE, "40");
    tenths = ui_label(row, &font_inter28, C_WHITE, ".0");
    lv_obj_set_style_pad_bottom(tenths, 30, 0); /* lift to the digits' baseline (Inter 150 has deep descent room) */

    hint = ui_label(ov, &font_inter28, C_SOFT, "");
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 326);

    bar = ui_bar(ov, (480 - BAR_W) / 2, BAR_Y, BAR_W, 8, C_ACCENT2);
    for (int i = 0; i < 2; i++) {
        tick_mark[i] = ui_box(ov, 0, BAR_Y - 6, 2, 20);
        lv_obj_set_style_bg_opa(tick_mark[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(tick_mark[i], lv_color_hex(C_LABEL), 0);
    }

    err = ui_label(ov, &font_noto16, C_LABEL, ""); /* Noto has the ± sign */
    lv_obj_align(err, LV_ALIGN_TOP_MID, 0, BAR_Y + 22);

    lv_obj_set_hidden(ov, true);
    timer = lv_timer_create(tick, 50, NULL);
    lv_timer_pause(timer);
}
