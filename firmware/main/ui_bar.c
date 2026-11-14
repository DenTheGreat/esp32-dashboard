/**
 * The top bar (0.3.5-rc3): the one status strip, drawn once above the tileview. It shows on every tile but the
 * clock; its opacity follows the swipe, fully shown one tile away from the clock and gone on it.
 *   Left:  the time, Digital-7 36 (the stats tile's header before rc3).
 *   Right: a flex row of status slots that show and hide by themselves and reflow: network rates, "no PC data",
 *          the link dot, the date, the mic-muted badge. A new indicator is one bar_slot_add() call.
 * A sticky slot (the mic badge) stays on the clock tile too, at full opacity; the rest fade. Labels change only
 * when their text does: the time once a minute, the date once a day, the rates when they change.
 */
#include <math.h>
#include <stdio.h>
#include "ui_priv.h"

#define SLOT_ROW_H 24 /* the tallest slot (the "no PC data" pill); every slot is centred in it */
#define FADERS_MAX 12

static lv_obj_t *bar, *bar_time, *slots;
static lv_obj_t *faders[FADERS_MAX]; /* everything that fades with the swipe: the time and non-sticky slots */
static int n_faders, opa_shown = -1;
static lv_obj_t *net_slot, *net_rx_icon, *net_rx, *net_tx_icon, *net_tx, *stale_slot, *link_dot, *date, *mic_slot;
static int mday_shown = -1;

lv_obj_t *bar_slot_add(bool sticky)
{
    lv_obj_t *s = ui_row(slots, 4);
    if (!sticky && n_faders < FADERS_MAX) faders[n_faders++] = s;
    return s;
}

static lv_obj_t *rate(lv_obj_t *slot, const char *icon, lv_obj_t **icon_out)
{
    *icon_out = ui_label(slot, &font_icon18, C_DIM, icon);
    lv_obj_t *l = ui_label(slot, &lv_font_montserrat_16, C_DIM, "--");
    lv_obj_set_width(l, 52); /* the widest rate ("1.5G", "999K"): the row never shifts with the numbers */
    return l;
}

void bar_build(lv_obj_t *scr)
{
    bar = ui_box(scr, 0, 0, 480, BAR_H);
    bar_time = ui_label(bar, &font_dig36, C_WHITE, "00:00");
    lv_obj_set_pos(bar_time, 16, 7);
    faders[n_faders++] = bar_time;

    slots = ui_row(bar, 8);
    lv_obj_set_height(slots, SLOT_ROW_H);
    lv_obj_align(slots, LV_ALIGN_TOP_RIGHT, -16, 7);

    net_slot = bar_slot_add(false);
    net_rx = rate(net_slot, ICON_DOWN, &net_rx_icon);
    net_tx = rate(net_slot, ICON_UP, &net_tx_icon);

    stale_slot = bar_slot_add(false); /* takes the rates' place while the link is stale */
    lv_obj_set_style_bg_opa(stale_slot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(stale_slot, lv_color_hex(C_CHIP), 0);
    lv_obj_set_style_radius(stale_slot, 12, 0);
    lv_obj_set_style_pad_hor(stale_slot, 8, 0);
    lv_obj_set_style_pad_ver(stale_slot, 3, 0);
    ui_label(stale_slot, &font_icon18, C_SOFT, ICON_LINK_LOST);
    ui_label(stale_slot, &lv_font_montserrat_12, C_SOFT, "no PC data");

    lv_obj_t *s = bar_slot_add(false);
    link_dot = ui_box(s, 0, 0, 8, 8);
    lv_obj_set_style_radius(link_dot, 4, 0);
    lv_obj_set_style_bg_opa(link_dot, LV_OPA_COVER, 0);
    date = ui_label(bar_slot_add(false), &lv_font_montserrat_16, C_LABEL, "");

    mic_slot = bar_slot_add(true);
    ui_label(mic_slot, &font_icon18, T_HOT, ICON_MIC_OFF);
    lv_obj_set_hidden(mic_slot, true);
    bar_stale(true);
}

/* scroll_x: the tileview's; clock_x: the clock tile's. Fully shown at a tile's width away, gone on the clock. */
void bar_fade(int32_t scroll_x, int32_t clock_x)
{
    int32_t d = scroll_x > clock_x ? scroll_x - clock_x : clock_x - scroll_x;
    int opa = d >= 480 ? LV_OPA_COVER : (int)(d * LV_OPA_COVER / 480);
    if (opa == opa_shown) return;
    opa_shown = opa;
    for (int i = 0; i < n_faders; i++) lv_obj_set_style_opa(faders[i], (lv_opa_t)opa, 0);
}

void bar_tick(const struct tm *tm)
{
    static const char wdays[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    char buf[48];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm->tm_hour, tm->tm_min);
    ui_set_text(bar_time, buf);
    if (tm->tm_mday != mday_shown) {
        mday_shown = tm->tm_mday;
        snprintf(buf, sizeof(buf), "%s %02d.%02d.%04d", wdays[tm->tm_wday], tm->tm_mday, tm->tm_mon + 1,
                 tm->tm_year + 1900);
        ui_set_text(date, buf);
    }
}

static void rate_show(lv_obj_t *icon, lv_obj_t *label, float v)
{
    char buf[16];
    ui_fmt_rate(buf, sizeof(buf), v);
    ui_set_text(label, buf);
    lv_color_t c = lv_color_hex(!isnan(v) && v > 0 ? C_WHITE : C_DIM);
    ui_set_color(label, c);
    ui_set_color(icon, c);
}

void bar_net(float rx, float tx)
{
    rate_show(net_rx_icon, net_rx, rx);
    rate_show(net_tx_icon, net_tx, tx);
}

void bar_stale(bool stale)
{
    lv_obj_set_hidden(stale_slot, !stale);
    lv_obj_set_hidden(net_slot, stale);
    lv_obj_set_style_bg_color(link_dot, lv_color_hex(stale ? C_DIM : C_ACCENT), 0);
}

void bar_mic(bool muted)
{
    lv_obj_set_hidden(mic_slot, !muted);
}

bool bar_mic_shown(void)
{
    return !lv_obj_is_hidden(mic_slot);
}
