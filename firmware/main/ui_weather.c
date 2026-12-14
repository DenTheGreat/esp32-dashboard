/**
 * Tile 3: weather fed by `W`, all grayscale.
 *   Hero: big Digital-7 temperature, condition text and today's high/low, WMO icon (day/night), "updated HH:MM".
 *   Details: feels-like, humidity, wind, sunrise, sunset.
 *   Hourly card: 6 columns of hour, icon, temperature and rain % (only when >= 30).
 *   Daily card: 5 rows of weekday, icon, rain % (>= 30) and a min-max range bar on one scale for all days,
 *               with a dot for the current temperature on today's bar.
 * Until the first `W` a quiet "waiting for weather" placeholder shows instead.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "ui_priv.h"

#define RAIN_SHOWN 30 /* rain probability % at which the umbrella appears */

/* Below the top bar since 0.4.0: the content box starts at CONTENT_Y; the daily rows went from 38 to 32 px. */
#define CONTENT_Y 32
#define DETAILS_Y 92
#define HOURLY_Y 128
#define HOURLY_H 112
#define DAILY_Y 248
#define DAILY_H (456 - CONTENT_Y - DAILY_Y)
#define DAY_ROW_Y 9
#define DAY_ROW_H 32
#define DAY_DY (-3) /* the row contents, re-centred in the shorter rows */
#define RANGE_X 226
#define RANGE_W 170

static lv_obj_t *content, *placeholder;
static lv_obj_t *now_minus, *now_temp, *now_deg, *now_icon, *now_text, *now_hilo, *updated;
static lv_obj_t *feels, *humidity, *wind, *sunrise, *sunset;

static struct {
    lv_obj_t *col, *hour, *icon, *temp, *rain, *rain_val;
} hours[WX_HOURS];

static struct {
    lv_obj_t *row, *name, *icon, *rain, *rain_val, *lo, *bar, *hi;
} days[WX_DAYS];
static lv_obj_t *now_dot;

/* ---------- WMO code -> icon / text (PROTOCOL.md table) ---------- */

static const char *wx_icon(int c, bool day)
{
    if (c == 0) return day ? ICON_WX_SUNNY : ICON_WX_NIGHT;
    if (c == 1 || c == 2) return day ? ICON_WX_PARTLY : ICON_WX_PARTLY_NIGHT;
    if (c == 45 || c == 48) return ICON_WX_FOG;
    if ((c >= 51 && c <= 57) || (c >= 61 && c <= 63) || c == 80 || c == 81) return ICON_WX_RAINY;
    if ((c >= 65 && c <= 67) || c == 82) return ICON_WX_POURING;
    if ((c >= 71 && c <= 77) || c == 85 || c == 86) return ICON_WX_SNOWY;
    if (c == 95) return ICON_WX_LIGHTNING;
    if (c >= 96 && c <= 99) return ICON_WX_LIGHTNING_RAINY;
    return ICON_WX_CLOUDY; /* 3, and anything unknown */
}

static const char *wx_text(int c)
{
    if (c == 0) return "Clear";
    if (c == 1 || c == 2) return "Partly cloudy";
    if (c == 3) return "Overcast";
    if (c == 45 || c == 48) return "Fog";
    if (c >= 51 && c <= 57) return "Drizzle";
    if (c == 61 || c == 63 || c == 66) return "Rain";
    if (c == 65 || c == 67) return "Heavy rain";
    if ((c >= 71 && c <= 77) || c == 85 || c == 86) return "Snow";
    if (c >= 80 && c <= 82) return "Showers";
    if (c >= 95 && c <= 99) return "Thunderstorm";
    return "";
}

/* "HH:MM" -> minutes since midnight, -1 if malformed. */
static int hhmm(const char *s)
{
    int h, m;
    if (sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 60 + m;
}

static void fmt_temp(char *buf, size_t n, float v)
{
    if (isnan(v)) {
        snprintf(buf, n, "--");
    } else {
        snprintf(buf, n, "%ld" DEG, lroundf(v));
    }
}

/* ---------- build ---------- */

static lv_obj_t *detail(lv_obj_t *parent, const char *icon)
{
    lv_obj_t *row = ui_row(parent, 4);
    ui_label(row, &font_icon18, C_LABEL, icon);
    return ui_label(row, &lv_font_montserrat_14, C_SOFT, "--");
}

/* An umbrella and a percentage, hidden until the probability reaches RAIN_SHOWN. */
static lv_obj_t *rain_row(lv_obj_t *parent, lv_obj_t **val)
{
    lv_obj_t *row = ui_row(parent, 4); /* 2 px let the umbrella's ink touch the digits (layout sweep) */
    ui_label(row, &font_icon18, C_LABEL, ICON_UMBRELLA);
    *val = ui_label(row, &lv_font_montserrat_12, C_SOFT, "");
    lv_obj_set_hidden(row, true);
    return row;
}

static void rain_show(lv_obj_t *row, lv_obj_t *val, float pct)
{
    bool shown = !isnan(pct) && pct >= RAIN_SHOWN;
    lv_obj_set_hidden(row, !shown);
    if (shown) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%ld%%", lroundf(pct));
        ui_set_text(val, buf);
    }
}

static void hero_build(lv_obj_t *parent)
{
    /* [temperature] [condition / high-low], the text column centred on the digits. */
    lv_obj_t *hero = ui_row(parent, 18);
    lv_obj_set_pos(hero, 18, 10);
    lv_obj_t *t = ui_row(hero, 4);
    lv_obj_set_flex_align(t, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    /* Digital-7 Mono gives '-' a whole digit cell; a segment-like bar sits tighter. */
    now_minus = ui_box(t, 0, 0, 24, 7);
    lv_obj_set_style_radius(now_minus, 2, 0);
    lv_obj_set_style_bg_opa(now_minus, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(now_minus, lv_color_hex(C_WHITE), 0);
    lv_obj_set_style_margin_top(now_minus, 29, 0);
    lv_obj_set_style_margin_right(now_minus, 4, 0);
    lv_obj_set_hidden(now_minus, true);
    now_temp = ui_label(t, &font_dig96, C_WHITE, "--");
    now_deg = ui_label(t, &lv_font_montserrat_28, C_LABEL, DEG);

    lv_obj_t *text = ui_box(hero, 0, 0, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(text, 4, 0);
    now_text = ui_label(text, &lv_font_montserrat_20, C_WHITE, "");
    now_hilo = ui_label(text, &lv_font_montserrat_14, C_LABEL, "");

    now_icon = ui_label(parent, &font_icon64, C_ACCENT, ICON_WX_CLOUDY);
    lv_obj_set_pos(now_icon, 360, 6);

    updated = ui_label(parent, &lv_font_montserrat_12, C_DIM, "");
    lv_obj_set_width(updated, 120);
    lv_obj_set_style_text_align(updated, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(updated, 332, 68);

    lv_obj_t *row = ui_box(parent, 8, DETAILS_Y, 464, 26);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    feels = detail(row, ICON_THERMO);
    humidity = detail(row, ICON_HUMIDITY);
    wind = detail(row, ICON_WIND);
    sunrise = detail(row, ICON_SUNRISE);
    sunset = detail(row, ICON_SUNSET);
}

static void hourly_build(lv_obj_t *parent)
{
    lv_obj_t *card = ui_card(parent, 8, HOURLY_Y, 464, HOURLY_H);
    const int col_w = 456 / WX_HOURS;
    for (int i = 0; i < WX_HOURS; i++) {
        lv_obj_t *col = hours[i].col = ui_box(card, 4 + i * col_w, 0, col_w, HOURLY_H);
        hours[i].hour = ui_label(col, &lv_font_montserrat_14, C_LABEL, "");
        lv_obj_align(hours[i].hour, LV_ALIGN_TOP_MID, 0, 10);
        hours[i].icon = ui_label(col, &font_icon28, C_SOFT, "");
        lv_obj_align(hours[i].icon, LV_ALIGN_TOP_MID, 0, 32);
        hours[i].temp = ui_label(col, &lv_font_montserrat_16, C_WHITE, "");
        lv_obj_align(hours[i].temp, LV_ALIGN_TOP_MID, 0, 62);
        hours[i].rain = rain_row(col, &hours[i].rain_val);
        lv_obj_align(hours[i].rain, LV_ALIGN_TOP_MID, 0, 86);
    }
}

static void daily_build(lv_obj_t *parent)
{
    lv_obj_t *card = ui_card(parent, 8, DAILY_Y, 464, DAILY_H);
    for (int i = 0; i < WX_DAYS; i++) {
        lv_obj_t *row = days[i].row = ui_box(card, 0, DAY_ROW_Y + i * DAY_ROW_H, 464, DAY_ROW_H);
        days[i].name = ui_label(row, &lv_font_montserrat_16, C_SOFT, "");
        lv_label_set_long_mode(days[i].name, LV_LABEL_LONG_MODE_CLIP);
        lv_obj_set_size(days[i].name, 56, lv_font_get_line_height(&lv_font_montserrat_16));
        lv_obj_set_pos(days[i].name, 18, 10 + DAY_DY);
        days[i].icon = ui_label(row, &font_icon28, C_SOFT, "");
        lv_obj_set_pos(days[i].icon, 80, 6 + DAY_DY);
        days[i].rain = rain_row(row, &days[i].rain_val);
        lv_obj_set_pos(days[i].rain, 116, 11 + DAY_DY);

        days[i].lo = ui_label(row, &lv_font_montserrat_16, C_LABEL, "");
        lv_obj_set_width(days[i].lo, 48);
        lv_obj_set_style_text_align(days[i].lo, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(days[i].lo, RANGE_X - 58, 10 + DAY_DY);

        days[i].bar = ui_bar(row, RANGE_X, 16 + DAY_DY, RANGE_W, 6, C_ACCENT2);
        lv_bar_set_mode(days[i].bar, LV_BAR_MODE_RANGE);

        days[i].hi = ui_label(row, &lv_font_montserrat_16, C_WHITE, "");
        lv_obj_set_pos(days[i].hi, RANGE_X + RANGE_W + 12, 10 + DAY_DY);
    }
    /* Today's current temperature on its range bar. */
    now_dot = ui_box(days[0].row, RANGE_X, 13 + DAY_DY, 12, 12);
    lv_obj_set_style_radius(now_dot, 6, 0);
    lv_obj_set_style_bg_opa(now_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(now_dot, lv_color_hex(C_WHITE), 0);
    lv_obj_set_style_border_width(now_dot, 3, 0);
    lv_obj_set_style_border_color(now_dot, lv_color_hex(C_CARD), 0);
    lv_obj_set_hidden(now_dot, true);
}

void weather_tile_build(lv_obj_t *tile)
{
    bar_create(tile);
    placeholder = ui_box(tile, 0, BAR_H, 480, 456 - BAR_H);
    lv_obj_set_flex_flow(placeholder, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(placeholder, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(placeholder, 12, 0);
    ui_label(placeholder, &font_icon64, C_DIM, ICON_WX_PARTLY);
    ui_label(placeholder, &lv_font_montserrat_16, C_LABEL, "waiting for weather");

    content = ui_box(tile, 0, CONTENT_Y, 480, 456 - CONTENT_Y);
    hero_build(content);
    hourly_build(content);
    daily_build(content);
    lv_obj_set_hidden(content, true);
}

/* ---------- show ---------- */

void weather_tile_show(const weather_t *w)
{
    char buf[32];
    lv_obj_set_hidden(placeholder, true);
    lv_obj_set_hidden(content, false);

    long t = isnan(w->t) ? 0 : lroundf(w->t);
    if (isnan(w->t)) {
        snprintf(buf, sizeof(buf), "--");
    } else {
        snprintf(buf, sizeof(buf), "%ld", t < 0 ? -t : t);
    }
    ui_set_text(now_temp, buf);
    lv_obj_set_hidden(now_minus, isnan(w->t) || t >= 0);
    lv_obj_set_hidden(now_deg, isnan(w->t));
    ui_set_text(now_icon, wx_icon(w->code, w->day));
    ui_set_text(now_text, wx_text(w->code));
    buf[0] = '\0';
    if (w->dy_n > 0 && !isnan(w->dy[0].max) && !isnan(w->dy[0].min)) {
        snprintf(buf, sizeof(buf), "H %ld" DEG "   L %ld" DEG, lroundf(w->dy[0].max), lroundf(w->dy[0].min));
    }
    ui_set_text(now_hilo, buf);
    snprintf(buf, sizeof(buf), w->at[0] ? "updated %s" : "", w->at);
    ui_set_text(updated, buf);

    fmt_temp(buf, sizeof(buf), w->fl);
    ui_set_text(feels, buf);
    if (isnan(w->h)) {
        snprintf(buf, sizeof(buf), "--");
    } else {
        snprintf(buf, sizeof(buf), "%ld%%", lroundf(w->h));
    }
    ui_set_text(humidity, buf);
    if (isnan(w->w)) {
        snprintf(buf, sizeof(buf), "--");
    } else {
        snprintf(buf, sizeof(buf), "%ld km/h", lroundf(w->w));
    }
    ui_set_text(wind, buf);
    ui_set_text(sunrise, w->sr[0] ? w->sr : "--");
    ui_set_text(sunset, w->ss[0] ? w->ss : "--");

    /* Hourly: night icons outside today's sunrise..sunset. */
    int sr = hhmm(w->sr), ss = hhmm(w->ss);
    for (int i = 0; i < WX_HOURS; i++) {
        bool shown = i < w->hr_n;
        lv_obj_set_hidden(hours[i].col, !shown);
        if (!shown) continue;
        int hour = w->hr[i].hour;
        bool day = sr < 0 || ss < 0 || hour < 0 || (hour * 60 >= sr && hour * 60 < ss);
        if (hour >= 0 && hour <= 23) {
            snprintf(buf, sizeof(buf), "%02d", hour);
        } else {
            snprintf(buf, sizeof(buf), "--");
        }
        ui_set_text(hours[i].hour, buf);
        ui_set_text(hours[i].icon, wx_icon(w->hr[i].code, day));
        fmt_temp(buf, sizeof(buf), w->hr[i].t);
        ui_set_text(hours[i].temp, buf);
        rain_show(hours[i].rain, hours[i].rain_val, w->hr[i].rain);
    }

    /* Daily: one shared scale from the coldest minimum to the warmest maximum. */
    float lo = NAN, hi = NAN;
    for (int i = 0; i < w->dy_n; i++) {
        if (!isnan(w->dy[i].min) && !(w->dy[i].min >= lo)) lo = w->dy[i].min;
        if (!isnan(w->dy[i].max) && !(w->dy[i].max <= hi)) hi = w->dy[i].max;
    }
    int scale_lo = isnan(lo) ? 0 : (int)floorf(lo), scale_hi = isnan(hi) ? 1 : (int)ceilf(hi);
    if (scale_hi <= scale_lo) scale_hi = scale_lo + 1;
    for (int i = 0; i < WX_DAYS; i++) {
        bool shown = i < w->dy_n;
        lv_obj_set_hidden(days[i].row, !shown);
        if (!shown) continue;
        ui_set_text(days[i].name, i == 0 ? "Today" : w->dy[i].wd);
        ui_set_text(days[i].icon, wx_icon(w->dy[i].code, true));
        rain_show(days[i].rain, days[i].rain_val, w->dy[i].rain);
        fmt_temp(buf, sizeof(buf), w->dy[i].min);
        ui_set_text(days[i].lo, buf);
        fmt_temp(buf, sizeof(buf), w->dy[i].max);
        ui_set_text(days[i].hi, buf);
        bool range = !isnan(w->dy[i].min) && !isnan(w->dy[i].max) && w->dy[i].min <= w->dy[i].max;
        lv_obj_set_hidden(days[i].bar, !range);
        if (range) {
            /* LVGL clamps value >= start and start <= value: drop the start to the floor first. */
            lv_bar_set_range(days[i].bar, scale_lo * 10, scale_hi * 10);
            lv_bar_set_start_value(days[i].bar, scale_lo * 10, LV_ANIM_OFF);
            lv_bar_set_value(days[i].bar, (int32_t)lroundf(w->dy[i].max * 10), LV_ANIM_OFF);
            lv_bar_set_start_value(days[i].bar, (int32_t)lroundf(w->dy[i].min * 10), LV_ANIM_OFF);
        }
    }
    bool dot = w->dy_n > 0 && !isnan(w->t) && !lv_obj_is_hidden(days[0].bar);
    lv_obj_set_hidden(now_dot, !dot);
    if (dot) {
        float t = w->t < scale_lo ? scale_lo : w->t > scale_hi ? scale_hi : w->t;
        int x = RANGE_X + (int)lroundf((t - scale_lo) * RANGE_W / (scale_hi - scale_lo)) - 6;
        lv_obj_set_x(now_dot, x);
    }
}
