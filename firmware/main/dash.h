#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DISK_MAX 8   /* rows shown on tile 2; `disk_total` counts the rest for "+N" */
#define DIMM_MAX 4
#define CPU_TH_MAX 32 /* logical CPUs shown as bars (the owner's 7800X3D has 16) */

/* One `S` snapshot. Any value the PC sent as null, or did not send, is NAN. */
typedef struct {
    float cpu_load, cpu_temp, cpu_fan;
    int8_t cpu_th[CPU_TH_MAX]; /* busy % per logical CPU (cpu0, cpu1, ...), -1 = unknown */
    int cpu_th_n;              /* 0: the host sent none (before 0.3.3) */
    float gpu_load, gpu_edge, gpu_hot, gpu_mem, gpu_fan;
    float gpu_pw, gpu_pcap;   /* W */
    float gpu_sclk, gpu_mclk; /* MHz */
    float gpu_vram, gpu_vramt; /* GiB */
    float net_rx, net_tx;     /* bytes/s */
    float ram_used, ram_total, ram_pct;        /* GiB, %: htop's "used" (0.3.5-rc3) */
    float ram_buf, ram_shared, ram_cache, ram_cmp; /* GiB: htop's buffers, shared, cache, compressed (zswap) */
    float swap_used, swap_total;               /* GiB; swap_total 0 or NAN = no swap */
    float dimm[DIMM_MAX];
    int dimm_n;
    struct {
        char name[8];
        float temp, rd, wr;
        bool usb;
    } disk[DISK_MAX];
    int disk_n;     /* entries in disk[] */
    int disk_total; /* entries the PC sent */
} stats_t;

/* One `M` snapshot. `present` is false for `M{}`. Unknown numbers are -1. */
typedef struct {
    bool present;
    bool playing;
    char title[124];
    char artist[124];
    char player[24];
    char art[9]; /* cover art id, "" when the player has none */
    int pos, len;
} media_t;

/* One `X` snapshot (audio controls). */
#define OUT_MAX 8 /* the host sends at most this many outputs, labels at most 31 bytes */
typedef enum { OUT_HEADPHONES, OUT_SPEAKER, OUT_HDMI, OUT_BLUETOOTH } out_icon_t;
typedef struct {
    int out;   /* index into outs[], -1 = none of them (null) */
    int outs_n;
    struct {
        char name[32];
        out_icon_t icon; /* "headphones" (also anything unknown), "speaker", "hdmi", "bluetooth" */
    } outs[OUT_MAX];
    int mic; /* 1 = muted, 0 = live, -1 = no mic found (null) */
    char mic_name[32]; /* the host's label for it ("micname"), "" = none sent */
} audio_t;

/* One `W` snapshot (weather). Unknown numbers are NAN, unknown codes -1, unknown text "". */
#define WX_HOURS 6
#define WX_DAYS 5
typedef struct {
    float t, fl, h, w, p;
    int code;
    bool day;
    char sr[6], ss[6], at[6]; /* "HH:MM" */
    int hr_n;
    struct {
        int hour, code;
        float t, rain;
    } hr[WX_HOURS];
    int dy_n;
    struct {
        char wd[8];
        int code;
        float max, min, rain;
    } dy[WX_DAYS];
} weather_t;

/* backlight.c (from bedside/main): GPIO38 through LEDC at 25 kHz, perceptual 0..100, fades monotonically.
 * bl_dark() first (pin low), bl_init() after the panel; dark until the first bl_set(); 100 % holds the pin
 * high (no PWM). The fade timer runs only while fading. bl_set() is safe from any task. */
void bl_dark(void);
void bl_init(void);
void bl_set(int pct, int fade_ms);
int bl_duty_for(float pct); /* the perceptual curve, for the host tests */

/* settings.c: the panel's settings in NVS (namespace "dash", one u8 key each). setting_set() only remembers a
 * value; settings_service() (ui.c's tick, LVGL task) writes each key once it has been still for a moment. */
#define BRIGHT_MIN 5
#define BRIGHT_MAX 100
#define BRIGHT_DEFAULT 50 /* nothing stored yet (owner: 100 % is too bright for a dashboard) */
typedef enum {
    SET_BRIGHT, /* "bright": backlight %, BRIGHT_MIN..BRIGHT_MAX, default BRIGHT_DEFAULT */
    SET_BOMB,   /* "bomb": the CS2 bomb overlay, 0/1, default 1 */
    SET_HOME,   /* "home": back to the clock after 1 min without touch, 0/1, default 0 (opt-in) */
    SET_SLEEP,  /* "sleep": dark while the PC is off (`PWR off`, or 60 s without a host line), 0/1, default 1 */
    SET_COUNT
} setting_t;
void settings_init(void); /* nvs_flash_init + load; before ui_create() */
int setting_get(setting_t s); /* clamped to its range; the default until one is stored */
void setting_set(setting_t s, int v);
void settings_service(void);

/* link.c: link_send() writes one protocol line; safe from any task. */
void link_start(void);
void link_send(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *link_reset_reason(void); /* esp_reset_reason() as READY/HEAP's rst=: POWERON, BROWNOUT, PANIC, ... */
int link_host_age_s(void);           /* seconds since the host's last line, -1 = none since boot */

/* ui*.c: every function must be called with the LVGL port lock held. */
void ui_create(void);
void ui_set_synced(void);
void ui_show_stats(const stats_t *s);
void ui_show_media(const media_t *m);
bool ui_show_art(const char *id, int w, int h, const uint8_t *rgb565); /* true = it is on screen */
void ui_show_audio(const audio_t *a);
void ui_show_weather(const weather_t *w);
/* `B planted`: the bomb overlay counts down from c4_ms - elapsed_ms; the defuse hints switch margin_ms early, and a
 * measured margin is shown as "± x.x s". A repeat re-syncs a running countdown. */
void ui_bomb_planted(int elapsed_ms, int c4_ms, int margin_ms, bool measured);
void ui_bomb_clear(const char *result);         /* `B clear`: defused / exploded / over / gone, then back to the tile */
/* link.c: the PC went off (dark: backlight 0, no redraws, touch ignored) or came back (the clock, then the stored
 * brightness faded in, as at boot). */
void ui_set_dark(bool dark);
