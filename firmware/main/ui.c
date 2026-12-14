/**
 * UI shell: a six-tile tileview (settings, controls, clock, stats, weather, gaming; boots on the clock), the page
 * picker, the one-second tick and the shared widget helpers. Tiles live in ui_settings.c, ui_controls.c, ui_clock.c,
 * ui_stats.c, ui_weather.c and ui_gaming.c (with ui_bomb.c).
 * Navigation is a build-time choice (0.5.0-rc10, menuconfig "Dashboard" -> "Navigation"; NAV_SLIDE in ui_priv.h). Only
 * the differences are under #if; every other line is shared.
 *   - Menu (CONFIG_DASH_NAV_MENU, the default; 0.5.0-rc9; no navigation animation, nothing at the bottom):
 *       - a swipe up (bottom to top) opens the picker, an opaque overlay of big buttons, one per page in two rows of
 *         three, the current one highlighted; Gaming is greyed out and does nothing while its tab is hidden. A button
 *         switches there; a tap outside the buttons closes it.
 *       - a left/right swipe cuts to the neighbour at once (the content does not follow the finger: the tileview never
 *         scrolls by touch, LV_EVENT_GESTURE does it), no wrap, the hidden gaming tab skipped.
 *       - a press that travels more than TAP_SLOP never clicks anything (touch_read_track() + click_filter()).
 *   - Slide (CONFIG_DASH_NAV_SLIDE; 0.5.0-rc6): the tileview scrolls with the finger (no wrap), page dots at the
 *     bottom, and the automatic switches slide (LV_ANIM_ON).
 *   - Either way every programmatic switch is nav_goto(), and tile_activated() is the one place a switch lands (dots
 *     or picker, auto-switch bookkeeping).
 * The tick also saves changed settings once they have been still for a moment, refreshes the settings tile's
 * info card while that tile is active, runs the gaming tab's Dota clock, and, with "Back to clock" on, switches back to
 * the clock after HOME_IDLE_MS without touch (a live game on the active gaming tab counts as activity: the minute
 * starts again when it ends).
 * The gaming tab is there only while a game client runs (`G cs2` / `G dota`): hidden, no swipe stops there, and its
 * picker button is greyed out (menu) or it has no page dot (slide) (ui_gaming_show(); the tile is hidden, not deleted,
 * so nothing is allocated).
 * "Game auto-switch" (0.5.0, ui_auto_gaming()): a game starting (CS2 or Dota connecting, a Dota match going in progress) or a
 * bomb being planted switches to the gaming tab once. A match ending stays there (its summary shows); the client going
 * away switches back to the tile the switch came from (or weather) and then hides the tab; a bomb's end returns from a
 * bomb's switch. A swipe away from the gaming tab cancels any return, and nothing else moves it.
 * ui_set_dark() puts the whole UI to sleep while the PC is off (link.c) and wakes it like a boot.
 * Swipe cost (0.5.0-rc5): each non-clock tile carries its own top bar (ui_bar.c), so nothing above the tileview changes
 * during a swipe; the screen paints its black only around the cards (screen_draw()); the frame times of every swipe
 * are kept for the HEAP line (ui_frame_stats()).
 * Everything here runs under the LVGL port lock.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "src/misc/lv_area_private.h"                  /* lv_area_intersect() */
#include "src/widgets/tileview/lv_tileview_private.h" /* a tile's scroll directions (no setter in the API) */
#include "ui_priv.h"

#define STALE_US (5LL * 1000 * 1000)
#define INFO_EVERY_US (2LL * 1000 * 1000)
#define HOME_IDLE_MS (60 * 1000)
#define DARK_FADE_MS 300
#define WAKE_LIGHT_US (150 * 1000LL) /* as at boot (main.c): the first frame is drawn before the light comes on */
enum { TILE_SETTINGS, TILE_CONTROLS, TILE_CLOCK, TILE_STATS, TILE_WEATHER, TILE_GAMING, TILES };
#define TILE_BOOT TILE_CLOCK
#if !NAV_SLIDE
/* The picker: big buttons in two rows of three, centred on the screen. */
#define PICK_W 140
#define PICK_H 140
#define PICK_GAP 14
#define PICK_AREA_H 480
#define C_PICK_ON 0x303030 /* the current page's button (white text on it: 13.4:1) */
#define TAP_SLOP 12        /* px: a press that travels farther is a drag, never a click */

static const char *const tile_names[TILES] = {"Settings", "Controls", "Clock", "Stats", "Weather", "Gaming"};
/* MDI cog, tune-vertical, clock-outline, gauge, weather-partly-cloudy, gamepad-variant (font_nav48). */
static const char *const tile_icons[TILES] = {"\xF3\xB0\x92\x93", "\xF3\xB0\x99\xAA", "\xF3\xB0\x85\x90",
                                              "\xF3\xB0\x8A\x9A", "\xF3\xB0\x96\x95", "\xF3\xB0\x8A\x97"};
#endif

static lv_obj_t *tv, *tiles[TILES];
#if NAV_SLIDE
static lv_obj_t *dots[TILES];
#else
static lv_obj_t *picker, *pick_btn[TILES];
static uint32_t tile_seq; /* VALUE_CHANGED events: nav_goto() sees whether the tileview reported its switch */
#endif
static int64_t last_stats_us, last_info_us;
static bool dark;
static int64_t light_at; /* after a wake: when the stored brightness starts to fade in, 0 = not pending */
static bool have_stats, stale = true;
static int auto_from = -1; /* the tile an auto-switch came from, -1 = no return due */
static bool auto_bomb;     /* that switch was for a bomb: its end returns, a game's end too */
static bool gaming_shown = true, hide_pending; /* the gaming tab; hide it once the slide away from it ends */
static time_t shown_sec = -1;
#define CARDS_MAX 40 /* ui_card()'s cards, for screen_draw() (0.5.0-rc5) */
#define CUTS_MAX (3 * 10) /* 3 rects per card on screen (two tiles mid-swipe show at most 7); more are just not cut */
static lv_obj_t *cards[CARDS_MAX];
static int n_cards;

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
    if (n_cards < CARDS_MAX) cards[n_cards++] = card; /* screen_draw() leaves it out of the background */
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

#if NAV_SLIDE
static void dots_update(lv_obj_t *active)
{
    for (int i = 0; i < TILES; i++) {
        bool on = tiles[i] == active;
        lv_obj_set_size(dots[i], on ? 22 : 8, 8);
        lv_obj_set_style_bg_color(dots[i], lv_color_hex(on ? C_ACCENT : C_DOT_OFF), 0);
    }
}
#else
static int tile_index(lv_obj_t *tile)
{
    return (int)lv_obj_get_index(tile);
}

static bool picker_shown(void)
{
    return picker != NULL && !lv_obj_is_hidden(picker);
}

/* The picker's buttons: every page in two rows of three; the current page highlighted. Gaming is always there
 * (0.5.0-rc9, owner: "game tab grayed out if its not there"): greyed out (C_DIM, no pressed look) while its tab is
 * hidden, and a tap on it does nothing (nav_goto() refuses a hidden tile, so the picker stays open). */
static void picker_layout(void)
{
    int cur = tile_index(lv_tileview_get_tile_active(tv));
    int y0 = (PICK_AREA_H - (2 * PICK_H + PICK_GAP)) / 2, x0 = (480 - (3 * PICK_W + 2 * PICK_GAP)) / 2;
    for (int i = 0; i < TILES; i++) {
        lv_obj_t *b = pick_btn[i];
        bool there = !lv_obj_is_hidden(tiles[i]);
        lv_obj_set_pos(b, x0 + (i % 3) * (PICK_W + PICK_GAP), y0 + i / 3 * (PICK_H + PICK_GAP));
        lv_obj_set_style_bg_color(b, lv_color_hex(there ? C_CHIP_PRESSED : C_CARD), LV_STATE_PRESSED);
        if (!there) {
            lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD), 0);
            lv_obj_set_style_border_color(b, lv_color_hex(C_BORDER), 0);
            lv_obj_set_style_outline_width(b, 0, 0);
            for (uint32_t c = 0; c < lv_obj_get_child_count(b); c++)
                ui_set_color(lv_obj_get_child(b, (int32_t)c), lv_color_hex(C_DIM));
            continue;
        }
        bool on = i == cur;
        lv_obj_set_style_bg_color(b, lv_color_hex(on ? C_PICK_ON : C_CARD), 0);
        /* A 2 px light ring: the border (1 px, as on every card) plus an outline just outside it, so the button's
         * content does not move by a pixel as it would with a thicker border. */
        lv_obj_set_style_border_color(b, lv_color_hex(on ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_outline_color(b, lv_color_hex(C_ACCENT), 0);
        lv_obj_set_style_outline_width(b, on ? 1 : 0, 0);
        for (uint32_t c = 0; c < lv_obj_get_child_count(b); c++)
            ui_set_color(lv_obj_get_child(b, (int32_t)c), lv_color_hex(on ? C_WHITE : c == 0 ? C_SOFT : C_VALUE));
    }
}

static void picker_set(bool open)
{
    if (open == picker_shown()) return;
    if (open) picker_layout();
    lv_obj_set_hidden(picker, !open);
}
#endif

/* Where every tile switch lands: the dots (slide) or the picker closed (menu), the auto-switch's return cancelled when
 * the owner left the gaming tab, the gaming tab hidden after a switch away from it that ui_gaming_show() asked for. */
static void tile_activated(void)
{
    lv_obj_t *active = lv_tileview_get_tile_active(tv);
#if NAV_SLIDE
    dots_update(active);
#else
    picker_set(false);
#endif
    if (active != tiles[TILE_GAMING]) {
        auto_from = -1; /* switched away: no return, no pulling back */
        if (hide_pending) ui_gaming_show(false);
    }
}

static void tile_changed(lv_event_t *e)
{
    (void)e;
#if !NAV_SLIDE
    tile_seq++;
#endif
    tile_activated();
}

#if NAV_SLIDE
/* Every programmatic switch slides (LV_ANIM_ON); tile_changed() lands it when the slide ends. */
static void nav_goto(int i)
{
    lv_tileview_set_tile_by_index(tv, (uint32_t)i, 0, LV_ANIM_ON);
}
#else
/* Every switch: instant. The tileview reports it (VALUE_CHANGED -> tile_changed()) except while a finger is down (a
 * swipe cuts mid-press), and not at all for the page already shown: then tile_activated() runs here. */
static void nav_goto(int i)
{
    if (i < 0 || i >= TILES || lv_obj_is_hidden(tiles[i])) return;
    uint32_t seq = tile_seq;
    lv_tileview_set_tile_by_index(tv, (uint32_t)i, 0, LV_ANIM_OFF);
    if (tile_seq == seq) tile_activated();
}
#endif

/* The gaming tab there or not (hidden: no swipe stops there; menu: its picker button greys out; slide: its dot goes,
 * and the weather tile may scroll only toward stats, as a hidden child adds nothing to the scroll range). Hiding it
 * while it is on screen switches away first, back where an auto-switch came from, else to weather; tile_activated()
 * then hides it, re-entering here (slide: when the slide ends). */
void ui_gaming_show(bool show)
{
    lv_obj_t *active = lv_tileview_get_tile_active(tv);
    if (!show && active == tiles[TILE_GAMING]) {
        int back = auto_from >= 0 ? auto_from : TILE_WEATHER;
        auto_from = -1;
        hide_pending = true;
        nav_goto(back);
        return;
    }
    hide_pending = false;
    if (show == gaming_shown) return;
    gaming_shown = show;
    if (!show) auto_from = -1;
    lv_obj_set_hidden(tiles[TILE_GAMING], !show);
#if NAV_SLIDE
    lv_obj_set_hidden(dots[TILE_GAMING], !show);
    lv_dir_t dir = show ? LV_DIR_HOR : LV_DIR_LEFT;
    ((lv_tileview_tile_t *)tiles[TILE_WEATHER])->dir = dir;
    if (active == tiles[TILE_WEATHER]) lv_obj_set_scroll_dir(tv, dir);
#else
    if (picker_shown()) picker_layout();
#endif
}

/* start: a game started or a bomb was planted (bomb); slide to the gaming tab, once. !start: the bomb's result went
 * away: slide back where its switch came from if the owner is still on the gaming tab. (The client going away is
 * ui_gaming_show(false).) */
void ui_auto_gaming(bool start, bool bomb)
{
    if (!setting_get(SET_GAMESW)) {
        auto_from = -1;
        return;
    }
    int active = (int)lv_obj_get_index(lv_tileview_get_tile_active(tv));
    if (start) {
        if (active == TILE_GAMING || !gaming_shown) return;
        auto_from = active;
        auto_bomb = bomb;
        nav_goto(TILE_GAMING);
        return;
    }
    if (auto_from < 0 || !bomb || !auto_bomb) return;
    int back = auto_from;
    auto_from = -1;
    if (active == TILE_GAMING) nav_goto(back);
}

/* Frame times while the tileview scrolls (0.5.0-rc5: a swipe, its settle animation, a slide by the auto-switch or
 * "Back to clock"), for the HEAP line (link.c, ui_frame_stats()). esp_lvgl_port's flush (direct mode, avoid_tearing)
 * hands the frame over and returns at the vsync that shows it, so:
 *   render   = refresh start -> the frame's last flush starts (the vsync wait not included);
 *   interval = presented -> presented (flush done), only between two such frames with no idle gap between them (the
 *              next refresh started within one refresh period, LV_DEF_REFR_PERIOD, of the last present).
 * The frame drawn after the scroll ends (its final position) counts too. Whole-ms bins, the last holds all longer. */
#define FR_BINS 128
typedef struct {
    uint16_t render[FR_BINS], interval[FR_BINS];
    uint32_t n, n_iv, render_max_us, iv_max_us;
} frame_stats_t;
static frame_stats_t *fs; /* PSRAM, from ui_create's build window; NULL = no stats */
static bool scrolling, scroll_last, frame_counts, frame_flushed, prev_counted;
static int64_t refr_start_us, prev_present_us;

static void scroll_ev(lv_event_t *e)
{
    scrolling = lv_event_get_code(e) == LV_EVENT_SCROLL_BEGIN;
    if (!scrolling) scroll_last = true;
}

static void fs_add(uint16_t *hist, uint32_t *max_us, int64_t us)
{
    uint32_t ms = (uint32_t)(us / 1000);
    hist[ms < FR_BINS ? ms : FR_BINS - 1]++;
    if ((uint32_t)us > *max_us) *max_us = (uint32_t)us;
}

static void frame_ev(lv_event_t *e)
{
    lv_display_t *disp = lv_event_get_target(e);
    int64_t now = esp_timer_get_time();
    switch (lv_event_get_code(e)) {
    case LV_EVENT_REFR_START:
        refr_start_us = now;
        frame_flushed = false;
        frame_counts = fs != NULL && (scrolling || scroll_last);
        scroll_last = false;
        break;
    case LV_EVENT_FLUSH_START:
        if (frame_counts && lv_display_flush_is_last(disp) && fs->n < UINT16_MAX) {
            fs_add(fs->render, &fs->render_max_us, now - refr_start_us);
            fs->n++;
        }
        break;
    case LV_EVENT_FLUSH_FINISH:
        if (!lv_display_flush_is_last(disp)) break;
        frame_flushed = true;
        if (frame_counts && prev_counted && refr_start_us - prev_present_us <= LV_DEF_REFR_PERIOD * 1000 &&
            fs->n_iv < UINT16_MAX) {
            fs_add(fs->interval, &fs->iv_max_us, now - prev_present_us);
            fs->n_iv++;
        }
        prev_present_us = now;
        break;
    case LV_EVENT_REFR_READY:
        if (frame_flushed) prev_counted = frame_counts;
        break;
    default:
        break;
    }
}

static int fs_pct(const uint16_t *hist, uint32_t n, int pct)
{
    uint32_t want = (n * (uint32_t)pct + 99) / 100, sum = 0;
    for (int i = 0; i < FR_BINS; i++)
        if ((sum += hist[i]) >= want) return i;
    return FR_BINS - 1;
}

/* "fr=<p50>/<p95>/<max>ms iv=<p50>/<p95>/<max>ms n=<frames>" since the last call (link.c: each HEAP line, every 5 min),
 * then starts over. Whole ms, truncated; all 0 without a swipe. */
void ui_frame_stats(char *buf, size_t len)
{
    if (fs == NULL || fs->n == 0) {
        snprintf(buf, len, "fr=0/0/0ms iv=0/0/0ms n=0");
    } else {
        snprintf(buf, len, "fr=%d/%d/%ums iv=%d/%d/%ums n=%u", fs_pct(fs->render, fs->n, 50),
                 fs_pct(fs->render, fs->n, 95), (unsigned)(fs->render_max_us / 1000),
                 fs->n_iv ? fs_pct(fs->interval, fs->n_iv, 50) : 0, fs->n_iv ? fs_pct(fs->interval, fs->n_iv, 95) : 0,
                 (unsigned)(fs->iv_max_us / 1000), (unsigned)fs->n);
    }
    if (fs != NULL) memset(fs, 0, sizeof(*fs));
}

/* The screen's black, painted only where no card covers it (0.5.0-rc5). LVGL paints a parent before its children, so
 * a full-screen fill went under every card and was painted over by it: on the stats tile ~180 K of a frame's ~480 K
 * pixel writes, and PSRAM bandwidth is what limits a frame here. Every card from ui_card() that is on screen and fully
 * opaque is left out as a cross, its rect minus the four radius x radius corner squares, which stay in the fill under
 * the card's rounded corners. The pixels are the same as with the full fill (the sim compares every render). */

static void bg_fill(lv_layer_t *layer, lv_area_t *a)
{
    lv_draw_fill_dsc_t d;
    lv_draw_fill_dsc_init(&d);
    d.color = lv_color_hex(C_BG);
    d.opa = LV_OPA_COVER;
    lv_draw_fill(layer, &d, a);
}

static void screen_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    const lv_area_t clip = layer->_clip_area;
    lv_area_t cut[CUTS_MAX];
    int n = 0;
    for (int i = 0; i < n_cards && n + 3 <= CUTS_MAX; i++) {
        lv_obj_t *c = cards[i];
        if (!lv_obj_is_visible(c) || lv_obj_get_style_opa_recursive(c, LV_PART_MAIN) < LV_OPA_COVER ||
            lv_obj_get_style_bg_opa(c, LV_PART_MAIN) < LV_OPA_COVER)
            continue;
        lv_area_t a;
        lv_obj_get_coords(c, &a);
        int32_t r = LV_MIN(lv_obj_get_style_radius(c, LV_PART_MAIN), LV_MIN(lv_area_get_width(&a), lv_area_get_height(&a)) / 2);
        lv_area_t part[3] = {{a.x1, a.y1 + r, a.x2, a.y2 - r}, {a.x1 + r, a.y1, a.x2 - r, a.y1 + r - 1},
                             {a.x1 + r, a.y2 - r + 1, a.x2 - r, a.y2}};
        for (int k = 0; k < 3; k++)
            if (lv_area_intersect(&cut[n], &part[k], &clip)) n++;
    }
    /* Horizontal bands between every cut's top and bottom edge; in each, fill the gaps between the cuts spanning it,
     * growing a gap's rect downward while the band below has the same gap. */
    int32_t ys[2 * CUTS_MAX + 2];
    int ny = 0;
    ys[ny++] = clip.y1;
    ys[ny++] = clip.y2 + 1;
    for (int i = 0; i < n; i++) {
        ys[ny++] = cut[i].y1;
        ys[ny++] = cut[i].y2 + 1;
    }
    for (int i = 1; i < ny; i++) /* insertion sort: a few dozen values */
        for (int j = i; j > 0 && ys[j - 1] > ys[j]; j--) {
            int32_t t = ys[j];
            ys[j] = ys[j - 1];
            ys[j - 1] = t;
        }
    lv_area_t open[CUTS_MAX + 1], next[CUTS_MAX + 1];
    int n_open = 0;
    for (int b = 0; b + 1 < ny; b++) {
        int32_t y1 = ys[b], y2 = ys[b + 1] - 1;
        if (y2 < y1) continue;
        int32_t xs[CUTS_MAX][2]; /* the cuts spanning this band, sorted by x1 */
        int nx = 0;
        for (int i = 0; i < n; i++) {
            if (cut[i].y1 > y1 || cut[i].y2 < y2) continue;
            int j = nx++;
            for (; j > 0 && xs[j - 1][0] > cut[i].x1; j--) {
                xs[j][0] = xs[j - 1][0];
                xs[j][1] = xs[j - 1][1];
            }
            xs[j][0] = cut[i].x1;
            xs[j][1] = cut[i].x2;
        }
        int n_next = 0;
        int32_t x = clip.x1;
        for (int i = 0; i <= nx; i++) {
            int32_t gap_end = i < nx ? xs[i][0] - 1 : clip.x2;
            if (gap_end >= x) {
                lv_area_t g = {x, y1, gap_end, y2};
                for (int k = 0; k < n_open; k++)
                    if (open[k].x1 == g.x1 && open[k].x2 == g.x2 && open[k].y2 + 1 == y1) {
                        g.y1 = open[k].y1;
                        open[k].x1 = 1;
                        open[k].x2 = 0; /* continued below: not drawn as it was */
                        break;
                    }
                next[n_next++] = g;
            }
            if (i < nx && xs[i][1] + 1 > x) x = xs[i][1] + 1;
        }
        for (int k = 0; k < n_open; k++)
            if (open[k].x1 <= open[k].x2) bg_fill(layer, &open[k]);
        memcpy(open, next, sizeof(lv_area_t) * (size_t)n_next);
        n_open = n_next;
    }
    for (int k = 0; k < n_open; k++) bg_fill(layer, &open[k]);
}

/* ---------- navigation input, menu (0.5.0-rc8/rc9) ---------- */
#if !NAV_SLIDE

static void pick_clicked(lv_event_t *e)
{
    nav_goto((int)(intptr_t)lv_event_get_user_data(e)); /* tile_activated() closes the picker */
}

static void picker_bg_clicked(lv_event_t *e)
{
    (void)e;
    picker_set(false); /* a tap outside the buttons */
}

/* A left/right swipe anywhere (the gesture bubbles up from whatever was pressed; the brightness slider keeps its own)
 * cuts to the neighbour: left = the next page, right = the previous; no wrap, a hidden gaming tab is skipped. The rest
 * of that touch does nothing (no click, no second cut). An upward swipe opens the picker. Not while the picker is open. */
static void gesture_ev(lv_event_t *e)
{
    (void)e;
    lv_indev_t *in = lv_indev_active();
    if (in == NULL || dark || picker_shown()) return;
    lv_dir_t d = lv_indev_get_gesture_dir(in);
    if (d == LV_DIR_TOP) { /* a swipe from bottom to top opens the picker (0.5.0-rc9, owner) */
        lv_indev_wait_release(in);
        picker_set(true);
        return;
    }
    if (d != LV_DIR_LEFT && d != LV_DIR_RIGHT) return;
    int step = d == LV_DIR_LEFT ? 1 : -1, n = tile_index(lv_tileview_get_tile_active(tv)) + step;
    while (n >= 0 && n < TILES && lv_obj_is_hidden(tiles[n])) n += step;
    if (n < 0 || n >= TILES) return;
    lv_indev_wait_release(in);
    nav_goto(n);
}

/* A drag is never a click: the touch read is wrapped to note how far the finger got from where it went down, and the
 * pointer's click events are stopped (before any widget sees them) when that is beyond TAP_SLOP or a swipe was seen.
 * One place for every button: cards, chips, media buttons, toggles and the picker's. */
static lv_indev_read_cb_t touch_read;
static lv_point_t press_at;
static int32_t press_travel;
static bool was_pressed;

static void touch_read_track(lv_indev_t *in, lv_indev_data_t *d)
{
    touch_read(in, d);
    if (d->state != LV_INDEV_STATE_PRESSED) {
        was_pressed = false;
        return;
    }
    if (!was_pressed) {
        press_at = d->point;
        press_travel = 0;
        was_pressed = true;
    }
    int32_t t = LV_MAX(LV_ABS(d->point.x - press_at.x), LV_ABS(d->point.y - press_at.y));
    if (t > press_travel) press_travel = t;
}

static void click_filter(lv_event_t *e)
{
    (void)e;
    lv_indev_t *in = lv_indev_active();
    if (in != NULL && (press_travel > TAP_SLOP || lv_indev_get_gesture_dir(in) != LV_DIR_NONE)) lv_indev_stop_processing(in);
}

/* The picker (hidden until a swipe up): an opaque full-screen overlay of page buttons in the card style. */
static void nav_build(lv_obj_t *scr)
{
    picker = ui_box(scr, 0, 0, 480, 480);
    lv_obj_set_style_bg_color(picker, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(picker, LV_OPA_COVER, 0);
    lv_obj_set_clickable(picker, true);
    lv_obj_add_event_cb(picker, picker_bg_clicked, LV_EVENT_CLICKED, NULL);
    for (int i = 0; i < TILES; i++) {
        lv_obj_t *b = ui_box(picker, 0, 0, PICK_W, PICK_H);
        lv_obj_set_clickable(b, true);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(C_CHIP_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_radius(b, 18, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(C_BORDER), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_t *icon = ui_label(b, &font_nav48, C_SOFT, tile_icons[i]);
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 16);
        lv_obj_t *name = ui_label(b, &lv_font_montserrat_20, C_VALUE, tile_names[i]);
        lv_obj_align(name, LV_ALIGN_BOTTOM_MID, 0, -22);
        lv_obj_add_event_cb(b, pick_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        pick_btn[i] = b;
    }
    lv_obj_set_hidden(picker, true);
}
#endif /* !NAV_SLIDE */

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
    gaming_tile_tick(); /* redraws only when the game clock's second changes */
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
        if (active == tiles[TILE_GAMING] && gaming_tile_live()) lv_display_trigger_activity(disp);
        else if (lv_display_get_inactive_time(disp) >= HOME_IDLE_MS)
            nav_goto(TILE_CLOCK); /* the active tile is the clock from now on */
    }
    settings_service();
}

void ui_create(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, 0); /* its black comes from screen_draw(), around the cards */
    lv_obj_add_event_cb(scr, screen_draw, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_set_scrollable(scr, false);
    lv_display_t *disp = lv_obj_get_display(scr);
    /* LVGL paints the display's bottom layer (opaque white on RGB565) wherever the screen does not report covering an
     * area, which a transparent screen never does; screen_draw() paints all of it, so the bottom layer stays empty. */
    lv_obj_set_style_bg_opa(lv_display_get_layer_bottom(disp), LV_OPA_TRANSP, 0);
    fs = lv_malloc_zeroed(sizeof(*fs));
    lv_display_add_event_cb(disp, frame_ev, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(disp, frame_ev, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(disp, frame_ev, LV_EVENT_FLUSH_FINISH, NULL);
    lv_display_add_event_cb(disp, frame_ev, LV_EVENT_REFR_READY, NULL);

    tv = lv_tileview_create(scr);
    lv_obj_set_size(tv, 480, 480);
    lv_obj_set_style_bg_opa(tv, LV_OPA_TRANSP, 0); /* the screen already paints the background */
    lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);
    for (int i = 0; i < TILES; i++) {
#if NAV_SLIDE
        tiles[i] = lv_tileview_add_tile(tv, i, 0, i == 0 ? LV_DIR_RIGHT : i == TILES - 1 ? LV_DIR_LEFT : LV_DIR_HOR);
#else
        /* No scroll direction: a finger never moves the tileview (0.5.0-rc8); swipes are gestures, cut by nav_goto(). */
        tiles[i] = lv_tileview_add_tile(tv, i, 0, LV_DIR_NONE);
#endif
        lv_obj_set_style_pad_all(tiles[i], 0, 0);
        lv_obj_set_scrollbar_mode(tiles[i], LV_SCROLLBAR_MODE_OFF);
    }

    settings_tile_build(tiles[TILE_SETTINGS]);
    controls_tile_build(tiles[TILE_CONTROLS]);
    clock_tile_build(tiles[TILE_CLOCK]);
    stats_tile_build(tiles[TILE_STATS]);
    weather_tile_build(tiles[TILE_WEATHER]);
    gaming_tile_build(tiles[TILE_GAMING]);
    lv_tileview_set_tile_by_index(tv, TILE_BOOT, 0, LV_ANIM_OFF);

#if NAV_SLIDE
    /* Page indicator, overlaid on the tiles: the active tile is a wider light-grey pill. */
    lv_obj_t *dot_row = ui_row(scr, 6);
    lv_obj_align(dot_row, LV_ALIGN_BOTTOM_MID, 0, -10);
    for (int i = 0; i < TILES; i++) {
        dots[i] = ui_box(dot_row, 0, 0, 8, 8);
        lv_obj_set_style_radius(dots[i], 4, 0);
        lv_obj_set_style_bg_opa(dots[i], LV_OPA_COVER, 0);
    }
    dots_update(tiles[TILE_BOOT]);
#else
    nav_build(scr); /* the screen's children: tileview, picker */
    lv_obj_add_event_cb(scr, gesture_ev, LV_EVENT_GESTURE, NULL);
    lv_indev_t *in = lv_indev_get_next(NULL); /* the touch panel (main.c adds it before ui_create()) */
    if (in != NULL) {
        touch_read = lv_indev_get_read_cb(in);
        lv_indev_set_read_cb(in, touch_read_track);
        lv_indev_add_event_cb(in, click_filter, LV_EVENT_SHORT_CLICKED, NULL);
        lv_indev_add_event_cb(in, click_filter, LV_EVENT_CLICKED, NULL);
        lv_indev_add_event_cb(in, click_filter, LV_EVENT_LONG_PRESSED, NULL);
    }
#endif
    ui_gaming_show(false); /* until a game client posts */
    lv_obj_add_event_cb(tv, tile_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(tv, scroll_ev, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(tv, scroll_ev, LV_EVENT_SCROLL_END, NULL);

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
#if !NAV_SLIDE
    if (on) picker_set(false); /* it wakes on its page, the picker closed */
#endif
    dark = on;
    lv_indev_reset(NULL, NULL); /* a finger down at the switch neither clicks nor drags afterwards */
    lv_indev_enable(NULL, !on);
    if (on) {
        light_at = 0;
        bl_set(0, DARK_FADE_MS);
        lv_display_enable_invalidation(disp, false);
        return;
    }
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
