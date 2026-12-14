/**
 * Tile 0 (0.4.0): the panel's own settings, stored in NVS by settings.c, and a read-only info card.
 *   Brightness     the slider from the controls tile (0.3.2), moved as it was: 5-100 % (perceptual, backlight.c),
 *                  live while dragging, saved once it has been still for a moment. It works without the PC.
 *   Game auto-switch  (0.5.0, in the place of 0.4.0's "Bomb timer") slide to the gaming tab when a game starts or a
 *                  CS2 bomb is planted, and back when it ends (ui.c, ui_auto_gaming()), default on.
 *   Back to clock  after 1 min without touch on another tile, slide to the clock (ui.c's tick), default off.
 *   Sleep with PC  dark while the PC is off (link.c: `PWR off`, or 60 s without a host line), default on.
 *   Info           a compact two-column card: firmware, uptime, last reset, internal RAM free, PC link; ui.c
 *                  refreshes it every 2 s, only while this tile is the active one.
 * A toggle card is one big tap target, like the controls tile's buttons; its switch only shows the state. The
 * switches carry no theme style at all (lv_obj_remove_style_all), only the shared grayscale styles below, so no
 * LVGL default colour can show in any part or state.
 */
#include <stdio.h>
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "ui_priv.h"

#define CARD_X 8
#define CARD_W 464
#define CARD_Y BAR_H /* below the top bar */
#define CARD_GAP 8
#define BRIGHT_H 64
#define TOGGLE_H 68
#define TOGGLE_Y(i) (CARD_Y + BRIGHT_H + CARD_GAP + (i) * (TOGGLE_H + CARD_GAP))
#define INFO_Y TOGGLE_Y(3)
#define INFO_H (448 - INFO_Y) /* ends where the controls tile's cards ended before 0.4.0, above the page dots */
#define INFO_ROW_Y 20
#define INFO_ROW_H 24
#define BRIGHT_FADE_MS 120 /* a jump to a tapped spot on the track (the bedside's preview fade) */
#define LINK_OK_S 5        /* a host line within this long = connected (the stats tile greys out after 5 s too) */

typedef struct {
    lv_obj_t *sw;
    setting_t set;
} toggle_t;

static toggle_t gamesw_toggle, home_toggle, sleep_toggle;
static lv_style_t sw_track, sw_track_on, sw_knob, sw_knob_on; /* shared by both switches */
static lv_obj_t *bright_val, *up_val, *ram_val, *link_val;

static void bright_show(int pct)
{
    char buf[8];
    snprintf(buf, sizeof(buf), "%d %%", pct);
    ui_set_text(bright_val, buf);
}

/* While a finger drags the knob the backlight follows it step by step (each step is a few %; a fade per
 * step would restart from zero speed every frame and trail the finger). A tap on the track lands on
 * release, possibly far away, so that one fades. */
static void bright_changed(lv_event_t *e)
{
    lv_obj_t *s = lv_event_get_target_obj(e);
    int v = lv_slider_get_value(s);
    bright_show(v);
    bl_set(v, lv_obj_has_state(s, LV_STATE_PRESSED) ? 0 : BRIGHT_FADE_MS);
    setting_set(SET_BRIGHT, v); /* saved, debounced, by ui.c's tick */
}

/* [sun] ====o------ 60 %   The slider is styled as the bedside's (ui_settings.c style_slider). */
static void bright_build(lv_obj_t *tile, int y)
{
    lv_obj_t *card = ui_card(tile, CARD_X, y, CARD_W, BRIGHT_H);
    lv_obj_t *icon = ui_label(card, &font_icon28, C_SOFT, ICON_SUN);
    lv_obj_align(icon, LV_ALIGN_LEFT_MID, 24, 0);

    lv_obj_t *s = lv_slider_create(card);
    lv_obj_set_size(s, 288, 8);
    lv_obj_align(s, LV_ALIGN_LEFT_MID, 72, 0);
    lv_slider_set_range(s, BRIGHT_MIN, BRIGHT_MAX);
    lv_slider_set_value(s, setting_get(SET_BRIGHT), LV_ANIM_OFF);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, lv_color_hex(C_ACCENT2), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, lv_color_hex(C_WHITE), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 6, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s, 0, LV_PART_KNOB);
    lv_obj_set_style_outline_width(s, 0, LV_STATE_FOCUS_KEY);
    lv_obj_set_ext_click_area(s, 14);
#if !NAV_SLIDE
    /* Its drags are its own: a sideways drag on it must not reach the screen as a page swipe (0.5.0-rc8, ui.c). */
    lv_obj_set_gesture_bubble(s, false);
#endif
    lv_obj_add_event_cb(s, bright_changed, LV_EVENT_VALUE_CHANGED, NULL);

    bright_val = ui_label(card, &lv_font_montserrat_20, C_WHITE, "");
    lv_obj_set_width(bright_val, 64);
    lv_obj_set_style_text_align(bright_val, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(bright_val, LV_ALIGN_RIGHT_MID, -24, 0);
    bright_show(setting_get(SET_BRIGHT));
}

/* Off: a dark track with a grey knob on the left. On: a grey track with a white knob on the right (the slider's
 * white knob). The knob slides in 150 ms. */
static void switch_styles(void)
{
    lv_style_init(&sw_track);
    lv_style_set_radius(&sw_track, LV_RADIUS_CIRCLE);
    lv_style_set_bg_opa(&sw_track, LV_OPA_COVER);
    lv_style_set_bg_color(&sw_track, lv_color_hex(C_TRACK));
    lv_style_set_anim_duration(&sw_track, 150);
    lv_style_init(&sw_track_on);
    lv_style_set_bg_color(&sw_track_on, lv_color_hex(C_LABEL));
    lv_style_init(&sw_knob);
    lv_style_set_radius(&sw_knob, LV_RADIUS_CIRCLE);
    lv_style_set_bg_opa(&sw_knob, LV_OPA_COVER);
    lv_style_set_bg_color(&sw_knob, lv_color_hex(C_LABEL));
    lv_style_set_pad_all(&sw_knob, -4); /* the knob sits 4 px inside the track */
    lv_style_init(&sw_knob_on);
    lv_style_set_bg_color(&sw_knob_on, lv_color_hex(C_WHITE));
}

static void toggle_clicked(lv_event_t *e)
{
    /* A swipe this first tile cannot scroll (to the right, or up/down) still ends in a click: not a tap. */
    lv_indev_t *in = lv_indev_active();
    if (in != NULL && lv_indev_get_press_moved(in)) return;
    toggle_t *t = lv_event_get_user_data(e);
    bool on = !setting_get(t->set);
    setting_set(t->set, on); /* saved, debounced, by ui.c's tick */
    lv_obj_set_state(t->sw, LV_STATE_CHECKED, on);
}

/* Title              (  o)
 * subline                    The whole card toggles; pressed, it lights a step like the controls tile's cards. */
static void toggle_build(toggle_t *t, lv_obj_t *tile, int y, setting_t set, const char *title, const char *sub)
{
    t->set = set;
    lv_obj_t *card = ui_card(tile, CARD_X, y, CARD_W, TOGGLE_H);
    lv_obj_set_clickable(card, true);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_BORDER), LV_STATE_PRESSED);
    lv_obj_add_event_cb(card, toggle_clicked, LV_EVENT_CLICKED, t);

    const int text_y = (TOGGLE_H - 22 - 4 - 16) / 2; /* montserrat 20 and 14 line heights, 4 px apart */
    lv_obj_t *l = ui_label(card, &lv_font_montserrat_20, C_WHITE, title);
    lv_obj_set_pos(l, 24, text_y);
    l = ui_label(card, &lv_font_montserrat_14, C_LABEL, sub);
    lv_obj_set_pos(l, 24, text_y + 22 + 4);

    t->sw = lv_switch_create(card);
    lv_obj_remove_style_all(t->sw);
    lv_obj_set_clickable(t->sw, false); /* taps go to the card */
    lv_obj_set_state(t->sw, LV_STATE_CHECKED, setting_get(set)); /* before the styles: no knob animation at boot */
    lv_obj_set_size(t->sw, 60, 32);
    lv_obj_align(t->sw, LV_ALIGN_RIGHT_MID, -24, 0);
    lv_obj_add_style(t->sw, &sw_track, LV_PART_MAIN);
    lv_obj_add_style(t->sw, &sw_track_on, LV_PART_MAIN | LV_STATE_CHECKED);
    lv_obj_add_style(t->sw, &sw_knob, LV_PART_KNOB);
    lv_obj_add_style(t->sw, &sw_knob_on, LV_PART_KNOB | LV_STATE_CHECKED);
}

/* One "name value" pair; the value is cut with "..." at its column's edge. */
static lv_obj_t *info_item(lv_obj_t *card, int x, int val_x, int val_w, int row, const char *name, const char *value)
{
    lv_obj_t *l = ui_label(card, &lv_font_montserrat_14, C_LABEL, name);
    lv_obj_set_pos(l, x, INFO_ROW_Y + row * INFO_ROW_H);
    lv_obj_t *v = ui_label(card, &lv_font_montserrat_14, C_SOFT, value);
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(v, val_w, lv_font_get_line_height(&lv_font_montserrat_14));
    lv_obj_set_pos(v, val_x, INFO_ROW_Y + row * INFO_ROW_H);
    return v;
}

void settings_tile_info(void)
{
    char buf[40];
    unsigned min = (unsigned)(esp_timer_get_time() / 60000000);
    if (min < 60) snprintf(buf, sizeof(buf), "%u min", min);
    else if (min < 24 * 60) snprintf(buf, sizeof(buf), "%u h %u min", min / 60, min % 60);
    else snprintf(buf, sizeof(buf), "%u d %u h", min / (24 * 60), min / 60 % 24);
    ui_set_text(up_val, buf);

    snprintf(buf, sizeof(buf), "%u KB free", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    ui_set_text(ram_val, buf);

    int age = link_host_age_s();
    if (age < 0) snprintf(buf, sizeof(buf), "no data since boot");
    else if (age < LINK_OK_S) snprintf(buf, sizeof(buf), "connected");
    else if (age < 120) snprintf(buf, sizeof(buf), "no data for %d s", age);
    else if (age < 120 * 60) snprintf(buf, sizeof(buf), "no data for %d min", age / 60);
    else snprintf(buf, sizeof(buf), "no data for %d h", age / 3600);
    ui_set_text(link_val, buf);
}

void settings_tile_build(lv_obj_t *tile)
{
    bar_create(tile);
    bright_build(tile, CARD_Y);

    switch_styles();
    toggle_build(&gamesw_toggle, tile, TOGGLE_Y(0), SET_GAMESW, "Game auto-switch", "go to Gaming when a game starts");
    toggle_build(&home_toggle, tile, TOGGLE_Y(1), SET_HOME, "Back to clock", "after 1 min without touch");
    toggle_build(&sleep_toggle, tile, TOGGLE_Y(2), SET_SLEEP, "Sleep with PC", "screen off when the PC shuts down");

    /* Firmware    0.4.0      Uptime        2 h 14 min
     * Last reset  POWERON        Internal RAM  131 KB free
     * PC link     connected                                   */
    lv_obj_t *card = ui_card(tile, CARD_X, INFO_Y, CARD_W, INFO_H);
    info_item(card, 24, 112, 112, 0, "Firmware", esp_app_get_description()->version);
    up_val = info_item(card, 232, 348, 92, 0, "Uptime", "");
    info_item(card, 24, 112, 112, 1, "Last reset", link_reset_reason());
    ram_val = info_item(card, 232, 348, 92, 1, "Internal RAM", "");
    link_val = info_item(card, 24, 112, 328, 2, "PC link", "");
    settings_tile_info();
}
