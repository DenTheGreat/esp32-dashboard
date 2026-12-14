/**
 * The top bar (0.5.0-rc5): a status strip that each non-clock tile builds into itself with bar_create(), so it slides
 * with its page during a swipe (until rc4 it was one bar above the tileview whose opacity followed the swipe). The
 * clock tile builds only the sticky slots, the mic-muted badge, with bar_create_sticky(), in the same place.
 *   Left:  the time, Digital-7 36 (the stats tile's header before rc3).
 *   Right: a flex row of status slots that show and hide by themselves and reflow: network rates, "no PC data",
 *          the link dot or the connection health (0.5.0-rc4, `N`), the date, the mic-muted badge. A new indicator is
 *          one bar_slot_add() call in build() and a line in each setter.
 * Every update goes to every instance, and the state is kept here, so an instance built later starts from it. An
 * instance on a tile off the screen invalidates nothing (LVGL drops invalidations outside the screen; the sim checks
 * it), so only the visible one redraws. Labels change only when their text does: the time once a minute, the date
 * once a day, the rates when they change.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "ui_priv.h"

#define SLOT_ROW_H 34 /* the tallest slot (the ping's two lines, 18 + 15); every slot is centred in it */
#define SLOT_ROW_Y 2  /* centre y 19, as the 24 px row at y 7 before rc4: the other slots did not move */
#define BARS_MAX 6    /* settings, controls, clock (sticky slots only), stats, weather, gaming */

typedef struct {
    lv_obj_t *root, *time, *slots; /* time NULL: the clock tile's (sticky slots only) */
    lv_obj_t *net_slot, *net_rx_icon, *net_rx, *net_tx_icon, *net_tx, *stale_slot, *dot_slot, *link_dot;
    lv_obj_t *ping_slot, *ping_rtt, *ping_loss, *date, *mic_slot;
} bar_t;

static bar_t bars[BARS_MAX];
static int n_bars;
static bar_t *building;     /* the instance bar_slot_add() adds to */
static bool building_sticky; /* ... and it takes sticky slots only */
/* What every instance shows. */
static char time_text[48] = "00:00", date_text[48]; /* 48: what the formats can produce from any int */
static float net_rx = NAN, net_tx = NAN;
static int ping_rtt_ms, ping_loss_pct, mday_shown = -1;
static bool link_stale = true, have_rates, have_ping, mic_muted;

lv_obj_t *bar_slot_add(bool sticky)
{
    if (building == NULL || (building_sticky && !sticky)) return NULL;
    return ui_row(building->slots, 4);
}

static lv_obj_t *rate(lv_obj_t *slot, const char *icon, lv_obj_t **icon_out)
{
    *icon_out = ui_label(slot, &font_icon18, C_DIM, icon);
    lv_obj_t *l = ui_label(slot, &lv_font_montserrat_16, C_DIM, "--");
    lv_obj_set_width(l, 52); /* the widest rate ("1.5G", "999K"): the row never shifts with the numbers */
    return l;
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

static void rates_apply(bar_t *b)
{
    if (b->net_slot == NULL || !have_rates) return;
    rate_show(b->net_rx_icon, b->net_rx, net_rx);
    rate_show(b->net_tx_icon, b->net_tx, net_tx);
}

/* The connection health takes the link dot's place while shown: at their widest strings the bar has no room for both. */
static void ping_place(bar_t *b)
{
    if (b->ping_slot == NULL) return;
    bool on = have_ping && !link_stale;
    lv_obj_set_hidden(b->ping_slot, !on);
    lv_obj_set_hidden(b->dot_slot, on);
}

static void stale_apply(bar_t *b)
{
    if (b->stale_slot == NULL) return;
    lv_obj_set_hidden(b->stale_slot, !link_stale);
    lv_obj_set_hidden(b->net_slot, link_stale);
    lv_obj_set_style_bg_color(b->link_dot, lv_color_hex(link_stale ? C_DIM : C_ACCENT), 0);
    ping_place(b);
}

/* Amber and red are the temperature scale's: amber over 80 ms or from 2 % loss, red over 150 ms, from 10 % or offline. */
static void ping_apply(bar_t *b)
{
    if (b->ping_slot == NULL || !have_ping) return;
    char buf[16];
    bool off = ping_rtt_ms < 0;
    if (off) snprintf(buf, sizeof(buf), "offline");
    else snprintf(buf, sizeof(buf), "%d ms", ping_rtt_ms);
    ui_set_text(b->ping_rtt, buf);
    snprintf(buf, sizeof(buf), "%d%% loss", ping_loss_pct);
    ui_set_text(b->ping_loss, buf);
    lv_obj_set_hidden(b->ping_loss, off || ping_loss_pct == 0);
    lv_color_t c = lv_color_hex(off || ping_rtt_ms > 150 || ping_loss_pct >= 10 ? T_HOT
                                : ping_rtt_ms > 80 || ping_loss_pct >= 2   ? T_WARM
                                                                           : C_WHITE);
    ui_set_color(b->ping_rtt, c);
    ui_set_color(b->ping_loss, c);
    ping_place(b);
}

static lv_obj_t *build(lv_obj_t *parent, bool sticky_only)
{
    if (n_bars == BARS_MAX) return NULL;
    bar_t *b = &bars[n_bars++];
    b->root = ui_box(parent, 0, 0, 480, BAR_H);
    if (!sticky_only) {
        b->time = ui_label(b->root, &font_dig36, C_WHITE, time_text);
        lv_obj_set_pos(b->time, 16, 7);
    }
    b->slots = ui_row(b->root, 8);
    lv_obj_set_height(b->slots, SLOT_ROW_H);
    lv_obj_align(b->slots, LV_ALIGN_TOP_RIGHT, -16, SLOT_ROW_Y);
    building = b;
    building_sticky = sticky_only;

    if ((b->net_slot = bar_slot_add(false)) != NULL) {
        b->net_rx = rate(b->net_slot, ICON_DOWN, &b->net_rx_icon);
        b->net_tx = rate(b->net_slot, ICON_UP, &b->net_tx_icon);
    }

    if ((b->stale_slot = bar_slot_add(false)) != NULL) { /* takes the rates' place while the link is stale */
        lv_obj_set_style_bg_opa(b->stale_slot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b->stale_slot, lv_color_hex(C_CHIP), 0);
        lv_obj_set_style_radius(b->stale_slot, 12, 0);
        lv_obj_set_style_pad_hor(b->stale_slot, 8, 0);
        lv_obj_set_style_pad_ver(b->stale_slot, 3, 0);
        ui_label(b->stale_slot, &font_icon18, C_SOFT, ICON_LINK_LOST);
        ui_label(b->stale_slot, &lv_font_montserrat_12, C_SOFT, "no PC data");
    }

    if ((b->dot_slot = bar_slot_add(false)) != NULL) {
        b->link_dot = ui_box(b->dot_slot, 0, 0, 8, 8);
        lv_obj_set_style_radius(b->link_dot, 4, 0);
        lv_obj_set_style_bg_opa(b->link_dot, LV_OPA_COVER, 0);
    }

    /* Connection health (`N`): "23 ms", with "3% loss" under it while probes are lost, or "offline". Hidden until the
     * first N (an older host sends none) and while the link is stale. */
    if ((b->ping_slot = bar_slot_add(false)) != NULL) {
        lv_obj_set_flex_flow(b->ping_slot, LV_FLEX_FLOW_COLUMN);
        b->ping_rtt = ui_label(b->ping_slot, &lv_font_montserrat_16, C_WHITE, "");
        b->ping_loss = ui_label(b->ping_slot, &lv_font_montserrat_12, C_WHITE, "");
        lv_obj_set_hidden(b->ping_slot, true);
    }

    lv_obj_t *s = bar_slot_add(false);
    if (s != NULL) b->date = ui_label(s, &lv_font_montserrat_16, C_LABEL, date_text);

    b->mic_slot = bar_slot_add(true);
    ui_label(b->mic_slot, &font_icon18, T_HOT, ICON_MIC_OFF);
    lv_obj_set_hidden(b->mic_slot, !mic_muted);

    building = NULL;
    stale_apply(b);
    rates_apply(b);
    ping_apply(b);
    return b->root;
}

lv_obj_t *bar_create(lv_obj_t *parent)
{
    return build(parent, false);
}

lv_obj_t *bar_create_sticky(lv_obj_t *parent)
{
    return build(parent, true);
}

void bar_tick(const struct tm *tm)
{
    static const char wdays[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    char buf[48];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm->tm_hour, tm->tm_min);
    if (strcmp(buf, time_text) != 0) {
        snprintf(time_text, sizeof(time_text), "%s", buf);
        for (int i = 0; i < n_bars; i++)
            if (bars[i].time != NULL) ui_set_text(bars[i].time, time_text);
    }
    if (tm->tm_mday != mday_shown) {
        mday_shown = tm->tm_mday;
        snprintf(date_text, sizeof(date_text), "%s %02d.%02d.%04d", wdays[tm->tm_wday], tm->tm_mday, tm->tm_mon + 1,
                 tm->tm_year + 1900);
        for (int i = 0; i < n_bars; i++)
            if (bars[i].date != NULL) ui_set_text(bars[i].date, date_text);
    }
}

void bar_net(float rx, float tx)
{
    net_rx = rx;
    net_tx = tx;
    have_rates = true;
    for (int i = 0; i < n_bars; i++) rates_apply(&bars[i]);
}

void bar_stale(bool stale)
{
    link_stale = stale;
    for (int i = 0; i < n_bars; i++) stale_apply(&bars[i]);
}

/* `N` (link.c): the median RTT to 1.1.1.1 and the loss % over the host's last 30 probes; rtt_ms -1 = offline. */
void ui_show_net(int rtt_ms, int loss_pct)
{
    ping_rtt_ms = rtt_ms;
    ping_loss_pct = loss_pct;
    have_ping = true;
    for (int i = 0; i < n_bars; i++) ping_apply(&bars[i]);
}

void bar_mic(bool muted)
{
    mic_muted = muted;
    for (int i = 0; i < n_bars; i++) lv_obj_set_hidden(bars[i].mic_slot, !muted);
}

/* The badge on the tile on screen (the sim's check that every tile shows it). */
bool bar_mic_shown(void)
{
    for (int i = 0; i < n_bars; i++)
        if (lv_obj_is_visible(bars[i].root)) return !lv_obj_is_hidden(bars[i].mic_slot);
    return false;
}
