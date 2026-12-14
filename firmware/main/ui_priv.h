/* Shared between the ui*.c files: palette, fonts, icons and small widget helpers. */
#pragma once

#include <time.h>
#include "lvgl.h"
#include "dash.h"

/* Navigation style, chosen at build time (0.5.0-rc10, menuconfig "Dashboard" -> "Navigation"; the sim compiles a
 * second binary with -DCONFIG_DASH_NAV_SLIDE=1): slide = 0.5.0-rc6's sliding tileview with page dots; otherwise
 * (CONFIG_DASH_NAV_MENU, the default) 0.5.0-rc9's page picker and instant cuts. */
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_DASH_NAV_SLIDE) && CONFIG_DASH_NAV_SLIDE
#define NAV_SLIDE 1
#else
#define NAV_SLIDE 0
#endif

/* Palette (0.2.2): neutral grayscale, every value a multiple of 8 so R5/G6/B5 stay exactly neutral
 * in RGB565. Colour is reserved for temperature values on the stats tile (T_*), the mic-muted badge and the bomb's
 * kit-only/too-late, per the owner; the top bar's connection health (0.5.0-rc4) borrows T_WARM/T_HOT for warnings. */
#define C_BG 0x000000
#define C_CARD 0x181818
#define C_BORDER 0x282828
#define C_TRACK 0x282828
#define C_CHIP 0x202020
#define C_CHIP_PRESSED 0x383838
#define C_LABEL 0x888888
#define C_LABEL_HEX "888888" /* the same, for label recolour strings */
#define C_DIM 0x585858
#define C_SOFT 0xd0d0d0
#define C_WHITE 0xffffff
#define C_ACCENT 0xe8e8e8  /* arcs, link dot, active page dot, icons */
#define C_ACCENT2 0xc0c0c0 /* RAM bar, DIMM and mem chips */
#define C_ARTIST 0xa0a0a0
#define C_DOT_OFF 0x383838
#define C_SEG_ON 0xf0f0f0  /* lit 7-segment */
#define C_SEG_OFF 0x303030 /* unlit 7-segment: dim but visible ("half-lit") */
/* The gaming tab's text (0.5.0-rc3, owner: "no light grey on grey"): on C_CARD, values 13.5:1, quiet values 7.5:1,
 * labels 6.2:1 (WCAG; the sim checks every label there). */
#define C_VALUE 0xe0e0e0 /* about 87 % white: pure white blooms on the IPS panel */
#define C_QUIET 0xa8a8a8 /* a value slot with nothing coming */
#define C_KEY 0x989898   /* labels */
/* Temperature scale, the only colour in the UI. */
#define T_COOL 0x99ffdd
#define T_WARM 0xffcc66
#define T_HOT 0xff6666

LV_FONT_DECLARE(font_nav48); /* the page picker's icons (0.5.0-rc8) */
LV_FONT_DECLARE(font_dig36);
LV_FONT_DECLARE(font_dig56);
LV_FONT_DECLARE(font_dig96);
LV_FONT_DECLARE(font_time150);
LV_FONT_DECLARE(font_inter28);
LV_FONT_DECLARE(font_icon18);
LV_FONT_DECLARE(font_icon28);
LV_FONT_DECLARE(font_icon36);
LV_FONT_DECLARE(font_icon56);
LV_FONT_DECLARE(font_icon64);
LV_FONT_DECLARE(font_icon18x); /* monitor and Bluetooth only (tools/fonts/ttf2lvgl.py), metrics as font_icon18 */
LV_FONT_DECLARE(font_icon64x); /* the same two, metrics as font_icon64 */
LV_FONT_DECLARE(font_noto16);
LV_FONT_DECLARE(font_noto22);

/* Material Design Icons from JetBrainsMono Nerd Font (UTF-8 of U+Fxxxx). */
#define ICON_CPU "\xF3\xB0\xBB\xA0"        /* U+F0EE0 cpu_64_bit */
#define ICON_GPU "\xF3\xB0\xA2\xAE"        /* U+F08AE expansion_card */
#define ICON_RAM "\xF3\xB0\x8D\x9B"        /* U+F035B memory */
#define ICON_DISK "\xF3\xB0\x8B\x8A"       /* U+F02CA harddisk */
#define ICON_USB "\xF3\xB1\x8A\x9E"        /* U+F129E usb_flash_drive */
#define ICON_FAN "\xF3\xB0\x88\x90"        /* U+F0210 fan */
#define ICON_SUN "\xF3\xB0\x96\xA8"        /* U+F05A8 white_balance_sunny */
#define ICON_DOWN "\xF3\xB1\xA6\xB3"       /* U+F19B3 arrow_down_thin */
#define ICON_UP "\xF3\xB1\xA6\xB2"         /* U+F19B2 arrow_up_thin */
#define ICON_LINK_LOST "\xF3\xB0\x8C\x99"  /* U+F0319 lan_disconnect */
#define ICON_MUSIC "\xF3\xB0\x8E\x87"      /* U+F0387 music_note */
#define ICON_PREV "\xF3\xB0\x92\xAE"       /* U+F04AE skip_previous */
#define ICON_PLAY "\xF3\xB0\x90\x8A"       /* U+F040A play */
#define ICON_PAUSE "\xF3\xB0\x8F\xA4"      /* U+F03E4 pause */
#define ICON_NEXT "\xF3\xB0\x92\xAD"       /* U+F04AD skip_next */
#define ICON_HEADPHONES "\xF3\xB0\x8B\x8B" /* U+F02CB headphones */
#define ICON_SPEAKER "\xF3\xB0\x93\x83"    /* U+F04C3 speaker */
#define ICON_MONITOR "\xF3\xB0\x8D\xB9"    /* U+F0379 monitor (HDMI/DP output), font_icon18x/64x */
#define ICON_BLUETOOTH "\xF3\xB0\x82\xAF"  /* U+F00AF bluetooth, font_icon18x/64x */
#define ICON_MIC "\xF3\xB0\x8D\xAC"        /* U+F036C microphone */
#define ICON_MIC_OFF "\xF3\xB0\x8D\xAD"    /* U+F036D microphone_off */
#define ICON_NET_DOWN "\xF3\xB0\x9B\xB4"   /* U+F06F4 download_network */
#define ICON_NET_UP "\xF3\xB0\x9B\xB6"     /* U+F06F6 upload_network */
#define ICON_THERMO "\xF3\xB0\x94\x8F"     /* U+F050F thermometer */
#define ICON_HUMIDITY "\xF3\xB0\x96\x8E"   /* U+F058E water_percent */
#define ICON_WIND "\xF3\xB0\x96\x9D"       /* U+F059D weather_windy */
#define ICON_UMBRELLA "\xF3\xB0\x95\x8A"   /* U+F054A umbrella */
#define ICON_SUNRISE "\xF3\xB0\x96\x9C"    /* U+F059C weather_sunset_up */
#define ICON_SUNSET "\xF3\xB0\x96\x9B"     /* U+F059B weather_sunset_down */
/* Weather (font_icon18/28/36/64), picked by WMO code in ui_weather.c. */
#define ICON_WX_SUNNY "\xF3\xB0\x96\x99"           /* U+F0599 */
#define ICON_WX_NIGHT "\xF3\xB0\x96\x94"           /* U+F0594 */
#define ICON_WX_PARTLY "\xF3\xB0\x96\x95"          /* U+F0595 */
#define ICON_WX_PARTLY_NIGHT "\xF3\xB0\xBC\xB1"    /* U+F0F31 */
#define ICON_WX_CLOUDY "\xF3\xB0\x96\x90"          /* U+F0590 */
#define ICON_WX_FOG "\xF3\xB0\x96\x91"             /* U+F0591 */
#define ICON_WX_RAINY "\xF3\xB0\x96\x97"           /* U+F0597 */
#define ICON_WX_POURING "\xF3\xB0\x96\x96"         /* U+F0596 */
#define ICON_WX_SNOWY "\xF3\xB0\x96\x98"           /* U+F0598 */
#define ICON_WX_LIGHTNING "\xF3\xB0\x96\x93"       /* U+F0593 */
#define ICON_WX_LIGHTNING_RAINY "\xF3\xB0\x99\xBE" /* U+F067E */

#define DEG "\xC2\xB0"

/* The top bar (ui_bar.c): every tile's content starts below BAR_H, except the clock's. Each non-clock tile builds its
 * own (bar_create(), first thing in its builder); the clock tile builds the sticky slots only (bar_create_sticky()). */
#define BAR_H 40
lv_obj_t *bar_create(lv_obj_t *tile);
lv_obj_t *bar_create_sticky(lv_obj_t *tile);
lv_obj_t *bar_slot_add(bool sticky); /* in ui_bar.c's build(): a new status slot at the right end of the row; sticky =
                                      * also on the clock tile (NULL there for a non-sticky one) */
void bar_tick(const struct tm *tm);
void bar_net(float rx, float tx);
void bar_stale(bool stale);
void bar_mic(bool muted);
bool bar_mic_shown(void);

/* ui.c helpers */
lv_obj_t *ui_box(lv_obj_t *parent, int x, int y, int w, int h);
lv_obj_t *ui_card(lv_obj_t *parent, int x, int y, int w, int h);
lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text);
lv_obj_t *ui_row(lv_obj_t *parent, int gap);
void ui_set_text(lv_obj_t *label, const char *text);
void ui_set_color(lv_obj_t *label, lv_color_t color);
lv_color_t ui_temp_color(float celsius);
lv_color_t ui_load_color(int pct);
void ui_fmt_rate(char *buf, size_t n, float v); /* bytes/s, at most 4 characters: 0B 999B 340K 1.2M 12M 1.5G */
void ui_anim_value(void *var, int32_t from, int32_t to, lv_anim_exec_xcb_t exec);
void ui_bar_glide(lv_obj_t *bar, int32_t target);
lv_obj_t *ui_bar(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color);
void ui_mic_badge(bool muted);

/* Per-tile builders and per-second ticks. */
void clock_tile_build(lv_obj_t *tile);
void clock_tile_tick(const struct tm *tm);
void clock_tile_synced(void);
void clock_tile_media(const media_t *m);
bool clock_tile_art(const char *id, int w, int h, const uint8_t *rgb565);

void stats_tile_build(lv_obj_t *tile);
void stats_tile_show(const stats_t *s);
void stats_tile_stale(bool stale);

void settings_tile_build(lv_obj_t *tile);
void settings_tile_info(void); /* refresh the info card (ui.c: every 2 s while the tile is active) */

void controls_tile_build(lv_obj_t *tile);
void controls_tile_show(const audio_t *a);

void weather_tile_build(lv_obj_t *tile);

void weather_tile_show(const weather_t *w);

void bomb_build(lv_obj_t *tile); /* the CS2 bomb countdown (ui_bomb.c), on the gaming tab */
bool ui_bomb_showing(void);

void gaming_tile_build(lv_obj_t *tile); /* the gaming tab (ui_gaming.c, 0.5.0) */
void gaming_tile_tick(void);            /* ui.c's tick: the Dota clock and countdowns */
void gaming_tile_refresh(void);         /* the bomb came or went: pick the view */
bool gaming_tile_live(void);            /* a game client runs, or a bomb ticks: "Back to clock" waits */
void ui_auto_gaming(bool start, bool bomb); /* ui.c: "Game auto-switch"; a game/bomb started, or a bomb ended */
void ui_gaming_show(bool show);             /* ui.c: the gaming tab there (a game client runs) or not */

