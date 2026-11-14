/**
 * UI shell: a five-tile tileview (settings, controls, clock, stats, weather; swipe left/right, no wrap, boots
 * on the clock), the page indicator, the global mic-muted badge, the one-second tick and the shared widget
 * helpers. Tiles live in ui_settings.c, ui_controls.c, ui_clock.c, ui_stats.c and ui_weather.c.
 * The tick also saves changed settings once they have been still for a moment, refreshes the settings tile's
 * info card while that tile is active, and, with "Back to clock" on, slides back to the clock after HOME_IDLE_MS
 * without touch (the bomb overlay counts as activity: the minute starts again when it hides).
 * ui_set_dark() puts the whole UI to sleep while the PC is off (link.c) and wakes it like a boot.
 * Everything here runs under the LVGL port lock.
 */
#include <math.h>
#include <string.h>
#include "esp_timer.h"
#include "ui_priv.h"

#define STALE_US (5LL * 1000 * 1000)
#define INFO_EVERY_US (2LL * 1000 * 1000)
#define HOME_IDLE_MS (60 * 1000)
#define DARK_FADE_MS 300
#define WAKE_LIGHT_US (150 * 1000LL) /* as at boot (main.c): the first frame is drawn before the light comes on */
enum { TILE_SETTINGS, TILE_CONTROLS, TILE_CLOCK, TILE_STATS, TILE_WEATHER, TILES };
#define TILE_BOOT TILE_CLOCK

static lv_obj_t *tv, *tiles[TILES], *dots[TILES];
static int64_t last_stats_us, last_info_us;
static bool dark;
static int64_t light_at; /* after a wake: when the stored brightness starts to fade in, 0 = not pending */
static bool have_stats, stale = true;
static time_t shown_sec = -1;

lv_obj_t *ui_box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_clickable(obj, false);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    return obj;
}

lv_obj_t *ui_card(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *card = ui_box(parent, x, y, w, h);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    return card;
}

lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

/* A content-sized horizontal flex row whose children are vertically centred. */
lv_obj_t *ui_row(lv_obj_t *parent, int gap)
{
    lv_obj_t *row = ui_box(parent, 0, 0, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, gap, 0);
    return row;
}

/* Only touch labels whose text really changed, so unchanged values are never redrawn. */
void ui_set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

void ui_set_color(lv_obj_t *label, lv_color_t color)
{
    if (!lv_color_eq(lv_obj_get_style_text_color(label, 0), color)) {
        lv_obj_set_style_text_color(label, color, 0);
    }
}

lv_color_t ui_temp_color(float celsius)
{
    if (isnan(celsius)) return lv_color_hex(C_DIM);
    if (celsius < 60) return lv_color_hex(T_COOL);
    if (celsius < 80) return lv_color_hex(T_WARM);
    return lv_color_hex(T_HOT);
}

lv_color_t ui_load_color(int pct)
{
    (void)pct; /* grayscale UI: load arcs are always the accent grey */
    return lv_color_hex(C_ACCENT);
}

/* A thin rounded 0-100 bar: C_TRACK track, `color` fill. */
lv_obj_t *ui_bar(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *bar = lv_bar_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, x, y);
    lv_obj_set_size(bar, w, h);
    lv_bar_set_range(bar, 0, 100);
    lv_obj_set_style_radius(bar, h / 2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_radius(bar, h / 2, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, lv_color_hex(color), LV_PART_INDICATOR);
    return bar;
}

static void bar_anim(void *bar, int32_t v)
{
    lv_bar_set_value(bar, v, LV_ANIM_OFF);
}

/* Glide a ui_bar() to `target` (clamped to 0-100). */
void ui_bar_glide(lv_obj_t *bar, int32_t target)
{
    target = target < 0 ? 0 : target > 100 ? 100 : target;
    ui_anim_value(bar, lv_bar_get_value(bar), target, bar_anim);
}

/* Glide a value from `from` to `to` in 300 ms with ease-out, replacing any running glide. */
void ui_anim_value(void *var, int32_t from, int32_t to, lv_anim_exec_xcb_t exec)
{
    lv_anim_delete(var, exec);
    if (from == to) {
        exec(var, to);
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, var);
    lv_anim_set_exec_cb(&a, exec);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, 300);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void dots_update(lv_obj_t *active)
{
    for (int i = 0; i < TILES; i++) {
        bool on = tiles[i] == active;
        lv_obj_set_size(dots[i], on ? 22 : 8, 8);
        lv_obj_set_style_bg_color(dots[i], lv_color_hex(on ? C_ACCENT : C_DOT_OFF), 0);
    }
}

static void tile_changed(lv_event_t *e)
{
    dots_update(lv_tileview_get_tile_active(lv_event_get_target_obj(e)));
}

/* The top bar fades with the swipe toward or away from the clock tile. */
static void scrolled(lv_event_t *e)
{
    bar_fade(lv_obj_get_scroll_x(tv), TILE_CLOCK * 480);
}

static void tick(lv_timer_t *timer)
{
    if (light_at != 0 && esp_timer_get_time() >= light_at) {
        light_at = 0;
        bl_set(setting_get(SET_BRIGHT), 300);
    }
    if (dark) { /* nothing on screen changes while dark */
        settings_service();
        return;
    }
    time_t now = time(NULL);
    if (now != shown_sec) {
        shown_sec = now;
        struct tm tm;
        gmtime_r(&now, &tm); /* the PC sends local time already, so treat it as UTC */
        clock_tile_tick(&tm);
        bar_tick(&tm);
    }
    int64_t now_us = esp_timer_get_time();
    bool want_stale = !have_stats || now_us - last_stats_us > STALE_US;
    if (want_stale != stale) {
        stale = want_stale;
        stats_tile_stale(stale);
        bar_stale(stale);
    }
    lv_obj_t *active = lv_tileview_get_tile_active(tv);
    if (active == tiles[TILE_SETTINGS] && now_us - last_info_us >= INFO_EVERY_US) {
        last_info_us = now_us;
        settings_tile_info();
    }
    if (setting_get(SET_HOME) && active != tiles[TILE_CLOCK]) {
        lv_display_t *disp = lv_obj_get_display(tv);
        if (ui_bomb_showing()) lv_display_trigger_activity(disp);
        else if (lv_display_get_inactive_time(disp) >= HOME_IDLE_MS)
            lv_tileview_set_tile_by_index(tv, TILE_CLOCK, 0, LV_ANIM_ON); /* the active tile is the clock from now on */
    }
    settings_service();
}

void ui_create(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(scr, false);

    tv = lv_tileview_create(scr);
    lv_obj_set_size(tv, 480, 480);
    lv_obj_set_style_bg_opa(tv, LV_OPA_TRANSP, 0); /* the screen already paints the background */
    lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);
    for (int i = 0; i < TILES; i++) {
        tiles[i] = lv_tileview_add_tile(tv, i, 0, i == 0 ? LV_DIR_RIGHT : i == TILES - 1 ? LV_DIR_LEFT : LV_DIR_HOR);
        lv_obj_set_style_pad_all(tiles[i], 0, 0);
        lv_obj_set_scrollbar_mode(tiles[i], LV_SCROLLBAR_MODE_OFF);
    }

    /* The top bar, above every tile (a screen child after the tileview); built before the tiles, which already set
     * its mic badge while being built. */
    bar_build(scr);

    settings_tile_build(tiles[TILE_SETTINGS]);
    controls_tile_build(tiles[TILE_CONTROLS]);
    clock_tile_build(tiles[TILE_CLOCK]);
    stats_tile_build(tiles[TILE_STATS]);
    weather_tile_build(tiles[TILE_WEATHER]);
    lv_tileview_set_tile_by_index(tv, TILE_BOOT, 0, LV_ANIM_OFF);

    /* Page indicator, overlaid on the tiles: the active tile is a wider light-grey pill. */
    lv_obj_t *dot_row = ui_row(scr, 6);
    lv_obj_align(dot_row, LV_ALIGN_BOTTOM_MID, 0, -10);
    for (int i = 0; i < TILES; i++) {
        dots[i] = ui_box(dot_row, 0, 0, 8, 8);
        lv_obj_set_style_radius(dots[i], 4, 0);
        lv_obj_set_style_bg_opa(dots[i], LV_OPA_COVER, 0);
    }
    dots_update(tiles[TILE_BOOT]);
    bomb_build(scr); /* last: the overlay covers the tiles, the dots and the top bar */
    lv_obj_add_event_cb(tv, tile_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(tv, scrolled, LV_EVENT_SCROLL, NULL);
    bar_fade(lv_obj_get_scroll_x(tv), TILE_CLOCK * 480); /* off at boot on the clock */

    stats_tile_stale(true);
    bar_stale(true);
    tick(NULL);
    lv_timer_create(tick, 50, NULL);
}

/* Dark (link.c: the PC is off): the backlight to 0 by bl_set(), i.e. LEDC duty 0 with the pin low and no PWM, as
 * before the first frame at boot; no redraws (invalidation off, so LVGL renders nothing); touch off (the GT911's
 * ghost touches must neither act nor wake it). Waking keeps the tile it went dark on (the panel never rebooted;
 * owner 14.11.2026: "shows same screen"), drawn in full, then the stored brightness faded in. */
void ui_set_dark(bool on)
{
    lv_display_t *disp = lv_obj_get_display(tv);
    if (on == dark) return;
    dark = on;
    lv_indev_reset(NULL, NULL); /* a finger down at the switch neither clicks nor drags afterwards */
    lv_indev_enable(NULL, !on);
    if (on) {
        light_at = 0;
        bl_set(0, DARK_FADE_MS);
        lv_display_enable_invalidation(disp, false);
        return;
    }
    bar_fade(lv_obj_get_scroll_x(tv), TILE_CLOCK * 480); /* the top bar as the kept tile needs it */
    lv_display_enable_invalidation(disp, true);
    lv_obj_invalidate(lv_screen_active());
    shown_sec = -1; /* both clocks catch up on the next tick */
    lv_display_trigger_activity(disp);
    light_at = esp_timer_get_time() + WAKE_LIGHT_US;
}

void ui_set_synced(void)
{
    clock_tile_synced();
    shown_sec = -1; /* redraw both clocks on the next tick */
}

void ui_show_stats(const stats_t *s)
{
    stats_tile_show(s);
    bar_net(s->net_rx, s->net_tx);
    last_stats_us = esp_timer_get_time();
    have_stats = true;
    if (stale) {
        stale = false;
        stats_tile_stale(false);
        bar_stale(false);
    }
}

void ui_show_media(const media_t *m)
{
    clock_tile_media(m);
}

bool ui_show_art(const char *id, int w, int h, const uint8_t *rgb565)
{
    return clock_tile_art(id, w, h, rgb565);
}

void ui_mic_badge(bool muted)
{
    bar_mic(muted);
}

void ui_show_audio(const audio_t *a)
{
    controls_tile_show(a); /* also sets the badge */
}

void ui_show_weather(const weather_t *w)
{
    weather_tile_show(w);
}
