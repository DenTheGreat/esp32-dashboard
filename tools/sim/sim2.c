/* Host renderer for the dash UI (0.5.0): draws tiles into a 480x480 RGB565 buffer and dumps raw frames.
 * link.c is compiled in (host stubs in inc/), so real protocol lines go through the firmware's parser.
 * backlight.c and settings.c are linked too, against the LEDC, NVS and esp_timer fakes below (as
 * tools/sim-bedside does): boot fade-in, the brightness slider, its debounced NVS write and the reboot.
 *   SIM_BRIGHT=30 ./sim2   boots with 30 % already stored, renders the settings tile and exits. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <assert.h>
#include "lvgl.h"
#include "src/misc/lv_area_private.h"
#include "dash.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "nvs.h"
void ui_mic_badge(bool muted); /* ui_priv.h */
/* The navigation style (0.5.0-rc10, ui_priv.h): `make sim2` = menu (the default), `make sim2_slide` builds everything
 * with -DCONFIG_DASH_NAV_SLIDE=1. Only the navigation tests differ; every other test runs in both. */
#if defined(CONFIG_DASH_NAV_SLIDE) && CONFIG_DASH_NAV_SLIDE
#define NAV_SLIDE 1
#else
#define NAV_SLIDE 0
#endif

char sim_tx_log[4096];
int sim_baud, sim_first_tx_baud;
size_t sim_internal_free = 40000;
#include "link.c"
#include <zlib.h>
#include <stdlib.h>
#include <malloc.h>

static uint32_t now_ms;
static uint16_t fb[480 * 480];
static uint8_t drawbuf[480 * 480 * 2] __attribute__((aligned(64)));
static time_t base = 1794573070; /* Fri 13 Nov 2026 12:31:10 (as UTC = local) */

time_t time(time_t *t) { time_t v = base + now_ms / 1000; if (t) *t = v; return v; }
int64_t esp_timer_get_time(void) { return (int64_t)now_ms * 1000; }

/* Heap accounting (linked with --wrap=malloc,calloc,realloc,free): what ui_create() and the first frame
 * allocate, split at the desk's CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (16384): smaller blocks go to internal
 * RAM first, larger ones to PSRAM. live_* follow the blocks still allocated (usable sizes). Pointers are 8
 * bytes here; a -m32 build (all of LVGL rebuilt with -m32 too) is closer to the device: 0.3.2 measured 77 KB
 * live in small blocks there, against 110 KB in this 64-bit build (13.11.2026). */
void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
void *__real_realloc(void *p, size_t n);
void __real_free(void *p);
static bool counting;
static size_t small_n, small_bytes, big_n, big_bytes;
static long live_small, live_big;
static void count_alloc(size_t n) { if (!counting) return; if (n < 16384) { small_n++; small_bytes += n; } else { big_n++; big_bytes += n; } }
static void track(void *p, int sign) { if (!p) return; long u = (long)malloc_usable_size(p); if (u < 16384) live_small += sign * u; else live_big += sign * u; }
void *__wrap_malloc(size_t n) { count_alloc(n); void *p = __real_malloc(n); track(p, +1); return p; }
void *__wrap_calloc(size_t n, size_t s) { count_alloc(n * s); void *p = __real_calloc(n, s); track(p, +1); return p; }
void *__wrap_realloc(void *p, size_t n)
{
    count_alloc(n);
    track(p, -1);
    void *q = __real_realloc(p, n);
    if (q) track(q, +1); else if (n) track(p, +1);
    return q;
}
void __wrap_free(void *p) { track(p, -1); __real_free(p); }

/* ---------- esp_timer (periodic only; run() fires them) ---------- */
struct sim_timer { esp_timer_cb_t cb; void *arg; uint64_t period_ms, next_ms; };
static struct sim_timer timers[4];
static int n_timers, sim_timer_starts;
esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out)
{ assert(n_timers < 4); timers[n_timers] = (struct sim_timer){a->callback, a->arg, 0, 0}; *out = &timers[n_timers++]; return ESP_OK; }
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t us)
{ assert(t->period_ms == 0); /* IDF: ESP_ERR_INVALID_STATE */ sim_timer_starts++; t->period_ms = us / 1000; t->next_ms = now_ms + t->period_ms; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t t) { assert(t->period_ms != 0); t->period_ms = 0; return ESP_OK; }
int sim_gpio38 = -1;
/* The backlight's fade timer (the only esp_timer here) runs only while a fade is in progress. */
static bool bl_timer_running(void) { return n_timers == 1 && timers[0].period_ms != 0; }

/* ---------- NVS: one namespace, values kept as strings (from tools/sim-bedside) ---------- */
int sim_nvs_commits;
static struct { char key[16]; char val[80]; bool used; } kv[8];
static int kv_find(const char *k) { for (int i = 0; i < 8; i++) if (kv[i].used && !strcmp(kv[i].key, k)) return i; return -1; }
static esp_err_t kv_set(const char *k, const char *v)
{
    int i = kv_find(k);
    for (int j = 0; i < 0 && j < 8; j++) if (!kv[j].used) i = j;
    kv[i].used = true; snprintf(kv[i].key, sizeof kv[i].key, "%s", k); snprintf(kv[i].val, sizeof kv[i].val, "%s", v);
    return ESP_OK;
}
const char *sim_nvs_str(const char *k) { int i = kv_find(k); return i < 0 ? NULL : kv[i].val; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h) { assert(!strcmp(ns, "dash")); *h = 1; return ESP_OK; }
void nvs_close(nvs_handle_t h) {}
esp_err_t nvs_commit(nvs_handle_t h) { sim_nvs_commits++; return ESP_OK; }
static esp_err_t get_int(const char *k, long *v) { const char *s = sim_nvs_str(k); if (!s) return ESP_ERR_NVS_NOT_FOUND; *v = atol(s); return ESP_OK; }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *v) { long x; esp_err_t e = get_int(k, &x); if (!e) *v = (uint8_t)x; return e; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v) { char b[8]; snprintf(b, sizeof b, "%d", v); return kv_set(k, b); }

/* ---------- LEDC (from tools/sim-bedside) ---------- */
int sim_duty = -1, sim_held_high, sim_ledc_freq, sim_ledc_bits;
static int pending_duty;
esp_err_t ledc_timer_config(const ledc_timer_config_t *c) { sim_ledc_freq = c->freq_hz; sim_ledc_bits = c->duty_resolution; return ESP_OK; }
esp_err_t ledc_channel_config(const ledc_channel_config_t *c) { assert(c->gpio_num == 38); sim_duty = c->duty; return ESP_OK; }
/* As the S3 computes it: APB 80 MHz through an 18-bit divider with 8 fractional bits. */
uint32_t ledc_get_freq(ledc_mode_t m, ledc_timer_t t)
{
    uint64_t div = (80000000ull * 256 / (1u << sim_ledc_bits) + sim_ledc_freq / 2) / sim_ledc_freq;
    return (uint32_t)(80000000ull * 256 / (1u << sim_ledc_bits) / div);
}
esp_err_t ledc_set_duty(ledc_mode_t m, ledc_channel_t c, uint32_t d) { assert(d < (1u << sim_ledc_bits)); pending_duty = d; return ESP_OK; }
esp_err_t ledc_update_duty(ledc_mode_t m, ledc_channel_t c) { sim_duty = pending_duty; sim_held_high = 0; return ESP_OK; }
esp_err_t ledc_stop(ledc_mode_t m, ledc_channel_t c, uint32_t idle) { assert(idle == 1); sim_held_high = 1; sim_duty = 1 << sim_ledc_bits; return ESP_OK; }
static int duty_log[8192], duty_n;

static void run(int ms);
static uint32_t tick_cb(void) { return now_ms; }
static int tx, ty; static bool tdown;
enum { TILE_SETTINGS, TILE_CONTROLS, TILE_CLOCK, TILE_STATS, TILE_WEATHER, TILE_GAMING, TILE_COUNT }; /* ui.c's order (0.5.0) */
static void touch_read(lv_indev_t *i, lv_indev_data_t *d) { d->point.x = tx; d->point.y = ty; d->state = tdown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED; }
static lv_obj_t *tv(void) { return lv_obj_get_child(lv_screen_active(), 0); }
static int active_tile(void) { return lv_obj_get_index(lv_tileview_get_tile_active(tv())); }

static int frames, flushes;
static double frame_ms_sum, frame_ms_max;
static bool log_flush;
static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    flushes++;
    if (log_flush) printf("  flush t=%u ms: x %d-%d, y %d-%d\n", now_ms, a->x1, a->x2, a->y1, a->y2);
    int w = lv_area_get_width(a);
    for (int y = a->y1; y <= a->y2; y++) memcpy(&fb[y * 480 + a->x1], px + ((y - a->y1) * w) * 2, w * 2);
    lv_display_flush_ready(d);
}

static double now_real_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }
static void run(int ms)
{
    for (int i = 0; i < ms; i += 5) {
        now_ms += 5;
        for (int k = 0; k < n_timers; k++) {
            while (timers[k].period_ms && timers[k].next_ms <= now_ms) { timers[k].cb(timers[k].arg); timers[k].next_ms += timers[k].period_ms; }
        }
        if (duty_n < 8192) duty_log[duty_n++] = sim_duty;
        art_check(); /* the link task runs these after every UART read (<= 20 ms) */
        ready_check();
        heap_check();
        dark_check();
        double t0 = now_real_ms();
        lv_timer_handler();
        double dt = now_real_ms() - t0;
        if (dt > 0.05) { frames++; frame_ms_sum += dt; if (dt > frame_ms_max) frame_ms_max = dt; }
    }
}

static void shot(const char *name)
{
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
    char path[256]; snprintf(path, sizeof(path), "out/%s.rgb565", name);
    FILE *f = fopen(path, "wb"); fwrite(fb, 2, 480 * 480, f); fclose(f);
    printf("shot %s (tile %d)\n", name, active_tile());
}

static void tile(int i) { lv_tileview_set_tile_by_index(tv(), i, 0, LV_ANIM_OFF); run(400); }

static void feed(const char *line)
{
    static char buf[LINE_LEN];
    size_t n = strlen(line);
    assert(n < sizeof(buf));
    memcpy(buf, line, n + 1);
    handle_line(buf, n);
}

static void feed_dota(int clock, const char *extra); /* the gaming tab's tests, below */

static void tap(int x, int y)
{
    sim_tx_log[0] = 0;
    tx = x; ty = y; tdown = true; run(80);
    tdown = false; run(200);
}

/* Press at x0, move to x1 in 300 ms, lift: a finger on the brightness slider. */
static void drag(int x0, int x1, int y)
{
    tx = x0; ty = y; tdown = true; run(60);
    for (int t = 0; t <= 300; t += 15) { tx = x0 + (x1 - x0) * t / 300; run(15); }
    tdown = false; run(100);
}

static void swipe(int x0, int x1, int ms)
{
    tx = x0; ty = 240; tdown = true; run(30);
    for (int t = 0; t <= ms; t += 15) { tx = x0 + (x1 - x0) * t / ms; run(15); }
    tdown = false; run(700);
}

static int count(const char *needle)
{
    int n = 0;
    for (const char *p = sim_tx_log; (p = strstr(p, needle)) != NULL; p++) n++;
    return n;
}

/* Sends one cover the way the host does: AB, AD lines of 750 raw bytes in base64, AE with the CRC-32.
 * `ad_gap_ms` > 0 spaces the AD lines out in sim time; `stop_after` >= 0 abandons it after that many AD lines. */
static void send_art(const char *id, const uint8_t *px, int ad_gap_ms, int stop_after)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char line[1100];
    const int n = 96 * 96 * 2;
    snprintf(line, sizeof line, "AB%s 96 96 %d", id, n); feed(line);
    int sent = 0;
    for (int at = 0; at < n; at += 750) {
        if (stop_after >= 0 && sent == stop_after) return;
        int len = n - at < 750 ? n - at : 750, o = 2;
        line[0] = 'A'; line[1] = 'D';
        for (int i = 0; i < len; i += 3) {
            unsigned v = px[at + i] << 16 | (i + 1 < len ? px[at + i + 1] : 0) << 8 | (i + 2 < len ? px[at + i + 2] : 0);
            line[o++] = b64[v >> 18 & 63]; line[o++] = b64[v >> 12 & 63];
            line[o++] = i + 1 < len ? b64[v >> 6 & 63] : '=';
            line[o++] = i + 2 < len ? b64[v & 63] : '=';
        }
        line[o] = 0; feed(line); sent++;
        if (ad_gap_ms) run(ad_gap_ms);
    }
    snprintf(line, sizeof line, "AE%s %08lx", id, crc32(0, px, n)); feed(line);
}

static void feed_m(const char *art)
{
    char line[300];
    snprintf(line, sizeof line, "M{\"st\":\"playing\",\"ti\":\"Cover %s\",\"ar\":\"Cache test\",\"pos\":10,\"len\":200,\"pl\":\"mpv\",\"art\":\"%s\"}", art, art);
    feed(line);
}

/* Cover cache: LRU, immediate show on a cached id, `CMD art` only when neither cached nor arriving. */
static void art_cache_test(const uint8_t *base)
{
    static uint8_t img[10][96 * 96 * 2];
    char ids[10][9];
    for (int k = 0; k < 10; k++) {
        snprintf(ids[k], 9, "c0ffee%02x", k);
        for (int i = 0; i < 96 * 96; i++) { /* k = 0 is the real cover; others are shifted and darkened */
            uint16_t v = ((const uint16_t *)base)[(i + k * 997) % (96 * 96)];
            ((uint16_t *)img[k])[i] = k ? (uint16_t)((v >> 1) & 0x7BEF) : v;
        }
    }
    bool cache_on = cache.px != NULL;
    printf("art cache: %s\n", cache_on ? "on (8 slots)" : "OFF (allocation failed)");
    tile(TILE_CLOCK);
    sim_tx_log[0] = 0;
    feed_m(ids[0]); run(300);
    assert(strcmp(art_shown, ids[0]) != 0);      /* not cached yet: music note */
    run(4000); assert(count("CMD art") == 0);    /* < 6 s: no re-request yet */
    send_art(ids[0], img[0], 0, -1); run(300);
    assert(strcmp(art_shown, ids[0]) == 0);
    shot("l1_clock_art_received");

    feed_m(ids[1]); run(200); send_art(ids[1], img[1], 0, -1); run(300);
    assert(strcmp(art_shown, ids[1]) == 0);
    sim_tx_log[0] = 0;
    feed_m(ids[0]); run(100);                    /* back to cover 0 */
    if (cache_on) {
        assert(strcmp(art_shown, ids[0]) == 0); /* straight from the cache, no transfer */
        shot("l2_clock_art_from_cache");
        run(12000); assert(count("CMD art") == 0);
    } else {
        assert(strcmp(art_shown, ids[0]) != 0);
        run(7000); assert(count("CMD art") == 1); /* cache off: falls back to asking */
        send_art(ids[0], img[0], 0, -1); run(300); assert(strcmp(art_shown, ids[0]) == 0);
        run(10000); /* let the once-per-10-s limit lapse before the next check */
    }

    /* 7 more covers arrive while cover 0 plays (cached, not shown): 9 covers for 8 slots, so cover 1,
     * the least recently used (cover 0 was used after it), is the one overwritten. */
    for (int k = 2; k < 9; k++) send_art(ids[k], img[k], 0, -1);
    run(200);
    if (cache_on) {
        assert(cache_find(ids[0]) >= 0 && cache_find(ids[1]) < 0 && cache_find(ids[8]) >= 0);
        int used = 0; for (int i = 0; i < ART_SLOTS; i++) used += cache.slot[i].used != 0;
        assert(used == ART_SLOTS);
        printf("LRU ok: cover 1 evicted, 0 and 2..8 cached\n");
    }
    sim_tx_log[0] = 0;
    feed_m(ids[1]); run(5900); assert(count("CMD art") == 0);
    run(600); assert(count("CMD art") == 1);     /* evicted -> asked after 6 s */
    run(9000); assert(count("CMD art") == 1);    /* at most once per 10 s */
    run(1500); assert(count("CMD art") == 2);

    /* A slow transfer that keeps arriving is never re-requested; a stalled one is, once it stalls. */
    sim_tx_log[0] = 0;
    feed_m(ids[1]); run(10);
    send_art(ids[1], img[1], 800, -1);           /* 25 AD lines over 20 s */
    run(200);
    printf("slow transfer: %d CMD art\n", count("CMD art"));
    assert(count("CMD art") == 0 && strcmp(art_shown, ids[1]) == 0);
    char stall_id[9] = "deadbeef";
    sim_tx_log[0] = 0;
    feed_m(stall_id); run(10);
    send_art(stall_id, img[2], 500, 6);          /* 6 AD lines over 3 s, then silence */
    run(2500); assert(count("CMD art") == 0);    /* 5.5 s since M */
    run(1000); assert(count("CMD art") == 1);    /* > 6 s and > 3 s since the last AD */
    printf("art cache tests ok\n");
}

static const char *S_REAL =
    "S{\"cpu\":{\"load\":2,\"temp\":55,\"fan\":42,\"th\":[4,1,0,2,9,0,1,0,3,0,0,1,6,0,0,2]},"
    "\"gpu\":{\"load\":0,\"edge\":38,\"hot\":42,\"mem\":42,\"fan\":0,\"pw\":23,\"pcap\":360,\"sclk\":0,\"mclk\":96,\"vram\":1.6,\"vramt\":16},"
    "\"ram\":{\"used\":7.5,\"total\":31,\"pct\":24,\"dimm\":[38,37]},\"net\":{\"rx\":33910,\"tx\":5197},"
    "\"disk\":[{\"n\":\"n0\",\"t\":49,\"r\":0,\"w\":829339},{\"n\":\"n1\",\"t\":44,\"r\":0,\"w\":0},"
    "{\"n\":\"n2\",\"t\":36,\"r\":0,\"w\":0},{\"n\":\"sda\",\"t\":null,\"r\":0,\"w\":0},"
    "{\"n\":\"sdb\",\"t\":null,\"r\":0,\"w\":0},{\"n\":\"sdc\",\"t\":null,\"r\":0,\"w\":0,\"u\":1},"
    "{\"n\":\"sdd\",\"t\":null,\"r\":52428800,\"w\":0,\"u\":1},{\"n\":\"sde\",\"t\":null,\"r\":0,\"w\":1536,\"u\":1}]}";

static const char *S_HOT =
    "S{\"cpu\":{\"load\":78,\"temp\":83,\"fan\":100,\"th\":[100,96,88,71,93,64,82,77,99,58,90,69,85,74,61,80]},"
    "\"gpu\":{\"load\":99,\"edge\":66,\"hot\":91,\"mem\":88,\"fan\":100,\"pw\":341,\"pcap\":360,\"sclk\":3120,\"mclk\":1258,\"vram\":15.2,\"vramt\":16},"
    "\"ram\":{\"used\":28.3,\"total\":31,\"pct\":91,\"dimm\":[52,61,49,58]},\"net\":{\"rx\":118489088,\"tx\":2411724},"
    "\"disk\":[{\"n\":\"n0\",\"t\":71,\"r\":1932735283,\"w\":829339},{\"n\":\"n1\",\"t\":44,\"r\":0,\"w\":0},"
    "{\"n\":\"n2\",\"t\":36,\"r\":0,\"w\":0},{\"n\":\"sda\",\"t\":null,\"r\":0,\"w\":0},"
    "{\"n\":\"sdb\",\"t\":null,\"r\":0,\"w\":0},{\"n\":\"sdc\",\"t\":null,\"r\":0,\"w\":0,\"u\":1},"
    "{\"n\":\"sdd\",\"t\":null,\"r\":52428800,\"w\":0,\"u\":1},{\"n\":\"sde\",\"t\":null,\"r\":0,\"w\":1536,\"u\":1},"
    "{\"n\":\"sdf\",\"t\":null,\"r\":0,\"w\":0,\"u\":1}]}";

/* Old host (0.2.x) S line without the new fields: everything new must show "--", not crash. */
static const char *S_OLD =
    "S{\"cpu\":{\"load\":12,\"temp\":45,\"fan\":30},\"gpu\":{\"load\":3,\"edge\":40,\"hot\":45,\"mem\":50,\"fan\":0},"
    "\"ram\":{\"used\":12.3,\"total\":62,\"pct\":19,\"dimm\":[38,39]},"
    "\"disk\":[{\"n\":\"n0\",\"t\":40,\"r\":1234567,\"w\":0},{\"n\":\"sda\",\"t\":null,\"r\":0,\"w\":4096}]}";

static const char *W_REAL =
    "W{\"t\":4,\"fl\":-1,\"c\":3,\"d\":1,\"h\":82,\"w\":21,\"p\":0.0,\"sr\":\"06:53\",\"ss\":\"15:46\","
    "\"hr\":[[16,4,3,0],[20,4,51,0],[0,4,3,2],[4,4,3,2],[8,3,3,0],[12,5,3,0]],"
    "\"dy\":[[\"Fri\",51,5,3,89],[\"Sat\",3,5,3,2],[\"Sun\",3,6,0,0],[\"Mon\",51,9,1,26],[\"Tue\",53,10,3,30]],\"at\":\"13:16\"}";

static const char *W_PROTO =
    "W{\"t\":7,\"fl\":4,\"c\":3,\"d\":1,\"h\":81,\"w\":14,\"p\":0.2,\"sr\":\"07:02\",\"ss\":\"15:52\","
    "\"hr\":[[16,7,3,10],[20,6,61,40],[0,5,63,70],[4,5,80,55],[8,4,2,20],[12,7,1,0]],"
    "\"dy\":[[\"Fri\",3,8,2,30],[\"Sat\",61,9,4,80],[\"Sun\",95,12,6,60],[\"Mon\",0,11,3,0],[\"Tue\",2,10,5,10]],\"at\":\"13:15\"}";

static const char *W_COLD_NIGHT =
    "W{\"t\":-12,\"fl\":-19,\"c\":73,\"d\":0,\"h\":93,\"w\":34,\"p\":1.4,\"sr\":\"07:41\",\"ss\":\"15:24\","
    "\"hr\":[[0,-12,73,80],[4,-13,75,90],[8,-14,71,60],[12,-11,0,10],[16,-13,1,0],[20,-15,85,40]],"
    "\"dy\":[[\"Wed\",73,-6,-16,90],[\"Thu\",71,-8,-18,40],[\"Fri\",0,-10,-21,0],[\"Sat\",45,-3,-12,20],[\"Sun\",96,2,-5,70]],\"at\":\"22:03\"}";

/* The duty log since duty_n = 0 never moves against `dir` (+1 up, -1 down). Returns the ms from the first to the
 * last change. */
static int fade_ms(int dir)
{
    int first = -1, last = -1;
    for (int i = 1; i < duty_n; i++) {
        assert(dir > 0 ? duty_log[i] >= duty_log[i - 1] : duty_log[i] <= duty_log[i - 1]);
        if (duty_log[i] != duty_log[i - 1]) { if (first < 0) first = i; last = i; }
    }
    return first < 0 ? 0 : (last - first + 1) * 5;
}

static void at_level(int pct)
{
    if (pct == 100) assert(sim_held_high && sim_duty == 1024);
    else assert(!sim_held_high && sim_duty == bl_duty_for(pct));
}

#define SLIDER_Y (40 + 32)                        /* the brightness card (settings tile): y 40, 64 high */
#define SLIDER_X(p) (81 + ((p) - 5) * 288 / 95)   /* its track: x 81..369 for 5..100 % */

/* Brightness (0.3.2): the slider sets the backlight live (monotonic, no swipe), one NVS write per adjustment,
 * the stored value comes back on the next boot. */
static void brightness_test(void)
{
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    tile(TILE_SETTINGS);
    assert(setting_get(SET_BRIGHT) == 50 && !sim_nvs_str("bright")); /* the first-boot default, nothing stored */
    at_level(50);
    shot("m0_settings_bright_50");
    drag(SLIDER_X(50), 470, SLIDER_Y);
    run(1600);
    assert(setting_get(SET_BRIGHT) == 100);
    at_level(100);
    assert(!strcmp(sim_nvs_str("bright"), "100"));
    shot("m1_settings_bright_100");

    int commits = sim_nvs_commits, starts = sim_timer_starts;
    duty_n = 0;
    drag(SLIDER_X(100), SLIDER_X(30), SLIDER_Y);
    /* Dragging restarts the fade timer for each step, and it stops again between steps (each step jumps). */
    printf("drag: fade timer started %d times\n", sim_timer_starts - starts);
    assert(sim_timer_starts - starts >= 10);
    const int release = (60 + 315) / 5; /* duty_log index of the lift */
    int v = setting_get(SET_BRIGHT);
    assert(active_tile() == TILE_SETTINGS && v >= 29 && v <= 31);
    int at_release = duty_log[release - 1];
    run(300);
    at_level(v);
    int settle = duty_n - 1;
    while (settle > 0 && duty_log[settle - 1] == sim_duty) settle--;
    printf("drag 100 -> %d %%: %d ms of fading, duty at the lift %d (target %d), settled %d ms after it\n", v,
           fade_ms(-1), at_release, sim_duty, settle > release ? (settle - release) * 5 : 0);
    assert(at_release <= bl_duty_for(v + 3)); /* the light followed the finger, not trailing behind it */
    assert(sim_nvs_commits == commits); /* debounced: nothing written yet */
    run(1500);
    char want[8];
    snprintf(want, sizeof want, "%d", v);
    assert(sim_nvs_commits == commits + 1 && !strcmp(sim_nvs_str("bright"), want));
    shot("m2_settings_bright_30");

    /* A tap on the track jumps there on release (a fade, not a step) and sends nothing to the PC. */
    duty_n = 0;
    tap(SLIDER_X(60), SLIDER_Y);
    assert(!strstr(sim_tx_log, "CMD") && active_tile() == TILE_SETTINGS);
    v = setting_get(SET_BRIGHT);
    assert(v >= 59 && v <= 61);
    run(300);
    at_level(v);
    int tap_fade = fade_ms(+1);
    printf("tap at 60 %%: %d %%, fade %d ms\n", v, tap_fade);
    assert(tap_fade >= 90 && tap_fade <= 130); /* a jump fades (BRIGHT_FADE_MS), it does not step */
    run(1600);
    assert(sim_nvs_commits == commits + 2);

    /* Past either end: 5 % (dim, still PWM, never off) and 100 % (pin held high again). */
    drag(SLIDER_X(60), 20, SLIDER_Y);
    run(300);
    assert(setting_get(SET_BRIGHT) == 5 && sim_duty > 0);
    at_level(5);
    shot("m3_settings_bright_5");
    drag(SLIDER_X(5), 470, SLIDER_Y);
    run(300);
    assert(setting_get(SET_BRIGHT) == 100);
    at_level(100);
    run(1600);
    assert(sim_nvs_commits == commits + 3 && !strcmp(sim_nvs_str("bright"), "100")); /* 5 % then 100 % within the debounce: one write */
    assert(!bl_timer_running()); /* after all that: steady again, timer off */
    printf("gamma: 5%%=%d 10%%=%d 30%%=%d 50%%=%d 80%%=%d 99%%=%d 100%%=%d of 1024\n", bl_duty_for(5), bl_duty_for(10),
           bl_duty_for(30), bl_duty_for(50), bl_duty_for(80), bl_duty_for(99), bl_duty_for(100));
    for (int p = 5; p < 100; p++) assert(bl_duty_for(p) < bl_duty_for(p + 1)); /* strictly monotonic */

    /* Reboot: settings_init() reads it back, clamped to 5..100. */
    settings_init(); assert(setting_get(SET_BRIGHT) == 100);
    kv_set("bright", "30"); settings_init(); assert(setting_get(SET_BRIGHT) == 30);
    kv_set("bright", "0"); settings_init(); assert(setting_get(SET_BRIGHT) == 5);
    kv_set("bright", "250"); settings_init(); assert(setting_get(SET_BRIGHT) == 100);
    printf("brightness tests ok\n");
}

/* ---------- CS2 bomb countdown on the gaming tab (`B` lines; an overlay over every tile before 0.5.0) ---------- */
static lv_obj_t *gaming(void) { return lv_obj_get_child(tv(), TILE_GAMING); }
static lv_obj_t *bomb_ov(void) /* the bomb view: the gaming tile's last child, built at boot */
{
    lv_obj_t *t = gaming();
    lv_obj_t *o = lv_obj_get_child(t, (int32_t)lv_obj_get_child_count(t) - 1);
    assert(lv_obj_get_width(o) == 480 && lv_obj_get_height(o) == 480 && lv_obj_get_child_count(o) == 7);
    return o;
}
/* 0 title, 1 big seconds, 2 tenths, 3 hint, 4 the "± x.x s" line */
static const char *bomb_text(int i)
{
    lv_obj_t *o = bomb_ov();
    lv_obj_t *l = i == 0 ? lv_obj_get_child(o, 0) : i == 3 ? lv_obj_get_child(o, 2) : i == 4 ? lv_obj_get_child(o, 6)
                : lv_obj_get_child(lv_obj_get_child(o, 1), i - 1);
    return lv_label_get_text(l);
}
static bool bomb_shown(void) { return !lv_obj_is_hidden(bomb_ov()); }
/* Is a label with exactly this text under obj, and not hidden (it or an ancestor up to obj)? */
static bool shows_text(lv_obj_t *obj, const char *text)
{
    if (lv_obj_is_hidden(obj)) return false;
    if (lv_obj_check_type(obj, &lv_label_class)) return !strcmp(lv_label_get_text(obj), text);
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++)
        if (shows_text(lv_obj_get_child(obj, (int32_t)i), text)) return true;
    return false;
}
static bool bomb_err_shown(void) { return !lv_obj_is_hidden(lv_obj_get_child(bomb_ov(), 6)); }
static void bomb_expect(const char *s, const char *t, const char *hint)
{
    if (strcmp(bomb_text(1), s) || strcmp(bomb_text(2), t) || (hint && strcmp(bomb_text(3), hint))) {
        printf("bomb shows %s%s \"%s\", expected %s%s \"%s\"\n", bomb_text(1), bomb_text(2), bomb_text(3), s, t, hint ? hint : "");
        assert(0);
    }
}

/* Countdown on the panel's own clock; the hints switch early by the margin (rounded up to tenths); results for 3 s.
 * 0.5.0: only on the gaming tab, in place of the CS2 view; nothing switches tiles, and swipes go through. */
static void bomb_test(void)
{
    feed("G cs2 de_mirage");
    tile(TILE_STATS);
    feed(S_REAL);
    run(300);
    sim_tx_log[0] = 0;
    feed("B clear defused"); run(100); /* nothing showing: ignored */
    assert(!bomb_shown() && sim_tx_log[0] == 0);

    feed("B planted 1300 40000 150 1"); /* joined 1.3 s late; measured margin 0.15 s -> 0.2 s */
    run(60);
    assert(bomb_shown() && !strcmp(bomb_text(0), "BOMB PLANTED"));
#if NAV_SLIDE
    shot("o0_bomb_sliding_in"); /* "Game auto-switch" (on): the stats tile with nothing over it, sliding away */
#else
    shot("o0_bomb_cut_in"); /* "Game auto-switch" (on): already on the gaming tab (0.5.0-rc8: a cut) */
#endif
    run(940);
    assert(active_tile() == TILE_GAMING);
    bomb_expect("37", ".7", "defuse without kit"); /* 40 - 1.3 - 1.0 */
    assert(bomb_err_shown() && !strcmp(bomb_text(4), "\xC2\xB1 0.2 s"));
    assert(!shows_text(gaming(), "CS2")); /* in place of the CS2 view */
    shot("o1_bomb_37s");
    swipe(80, 400, 200); /* not swallowed any more */
    assert(active_tile() == TILE_WEATHER);
    tile(TILE_GAMING);

    feed("B planted 0 40000 150 1"); /* a fresh plant: the zone edges sit 0.2 s early */
    run(29650); bomb_expect("10", ".3", "defuse without kit"); /* 10.35 s: 10.3 - 0.2 still covers 10 s */
    run(100);   bomb_expect("10", ".2", "kit only");           /* 10.25: 10.2 - 0.2 = 10.0 does not */
    run(3050);  bomb_expect("7", ".2", "kit only");
    shot("o2_bomb_kit_only");
    run(1900);  bomb_expect("5", ".3", "kit only");
    run(100);   bomb_expect("5", ".2", "too late");
    run(2800);  bomb_expect("2", ".4", "too late");
    shot("o3_bomb_too_late");
    feed("B clear defused"); run(60);
    assert(!strcmp(bomb_text(0), "DEFUSED") && !bomb_err_shown());
    bomb_expect("2", ".4", NULL); /* frozen at the time that was left */
    shot("o4_bomb_defused");
    run(2900); assert(bomb_shown());
    run(200);  assert(!bomb_shown() && active_tile() == TILE_GAMING && shows_text(gaming(), "CS2: in menu"));
    shot("o6_back_to_cs2");

    feed("B planted 0 40000 1050 0"); /* not measured yet: default 1.05 s -> 1.1 s early, no ± line */
    run(60); assert(!bomb_err_shown());
    shot("o7_bomb_unmeasured");
    run(28690); bomb_expect("11", ".2", "defuse without kit");
    run(100);   bomb_expect("11", ".1", "kit only");
    run(4900);  bomb_expect("6", ".2", "kit only");
    run(100);   bomb_expect("6", ".1", "too late");
    feed("B planted 34000 40000 1050 0"); run(60); /* a re-sync: the host moved the start 0.15 s */
    bomb_expect("5", ".9", "too late");
    run(5900); bomb_expect("0", ".0", "too late"); /* past zero: holds 0.0 until the host says */
    feed("B clear exploded"); run(60);
    assert(!strcmp(bomb_text(0), "EXPLODED"));
    shot("o5_bomb_exploded");
    run(3100); assert(!bomb_shown());

    feed("B planted 0 40000 150 1"); run(1000);
    feed("B clear gone"); run(60);
    assert(!strcmp(bomb_text(0), "GAME CLOSED"));
    run(3100); assert(!bomb_shown());

    feed("B planted 0 40000 150 1"); /* the host never clears: hidden 10 s after zero */
    run(49900); assert(bomb_shown());
    run(200);   assert(!bomb_shown());

    feed("G dota"); feed_dota(700, ",\"ro\":[5]"); run(60);
    feed("B planted 0 40000 150 1"); run(60); /* a bomb takes the tab whatever G says */
    assert(bomb_shown() && !shows_text(gaming(), "Roshan"));
    feed("B clear over"); run(3100);
    assert(!bomb_shown() && shows_text(gaming(), "Roshan"));
    feed("G cs2 de_mirage"); run(60);

    sim_tx_log[0] = 0;
    feed("B planted soon"); feed("B planted 0 99 150 1"); feed("B planted 0 40000"); feed("B planted 0 40000 150 2");
    feed("B boom");
    assert(count("ERR bomb") == 5 && !bomb_shown());
    printf("bomb on the gaming tab ok\n");
}

/* ---------- the settings tile (0.4.0; 0.5.0: "Game auto-switch" in the bomb switch's place) ---------- */
#define GAMESW_CARD_Y 146 /* the game auto-switch card: y 112..180 */
#define HOME_CARD_Y 222   /* the back-to-clock card: y 188..256 */
#define SLEEP_CARD_Y 298  /* the sleep-with-PC card: y 264..332 */
#define INFO_CARD_Y 390   /* the info card: y 340..444 */
#define SWITCH_X 418     /* the middle of the switches (x 388..448) */
enum { INFO_FW, INFO_UP, INFO_RST, INFO_RAM, INFO_LINK }; /* the info card's name/value pairs, in build order */

static lv_obj_t *settings_card(int y) /* the settings tile's card covering row y */
{
    lv_obj_t *t = lv_obj_get_child(tv(), TILE_SETTINGS);
    for (uint32_t i = 0; i < lv_obj_get_child_count(t); i++) {
        lv_obj_t *c = lv_obj_get_child(t, (int32_t)i);
        if (y >= lv_obj_get_y(c) && y < lv_obj_get_y(c) + lv_obj_get_height(c)) return c;
    }
    assert(0);
    return NULL;
}
static lv_obj_t *switch_in(int y)
{
    lv_obj_t *c = settings_card(y);
    for (uint32_t i = 0; i < lv_obj_get_child_count(c); i++)
        if (lv_obj_check_type(lv_obj_get_child(c, (int32_t)i), &lv_switch_class)) return lv_obj_get_child(c, (int32_t)i);
    assert(0);
    return NULL;
}
static bool switch_on(int y) { return lv_obj_has_state(switch_in(y), LV_STATE_CHECKED); }
static const char *info_text(int item) { return lv_label_get_text(lv_obj_get_child(settings_card(INFO_CARD_Y), 1 + 2 * item)); }

/* Pixels of the last frame that are not neutral grey: R5 == B5, and G6 within 2 of 2 * R5. LVGL's RGB565 blending
 * rounds anti-aliased text up to 2 green steps off (rc1's controls tile has 259 such pixels, and none with
 * R5 != B5); a blue, cyan or purple tint always shows as B5 != R5. */
static int non_grey_pixels(void)
{
    int n = 0;
    for (int i = 0; i < 480 * 480; i++) {
        unsigned r = fb[i] >> 11, g = fb[i] >> 5 & 63, b = fb[i] & 31;
        if (r != b || g + 2 < 2 * r || g > 2 * r + 2) n++;
    }
    return n;
}

/* The settings tile in grey only, also with every state LVGL's theme styles (pressed, focused, disabled, ...) forced
 * onto the switches and the toggle cards. */
static void settings_grey_test(const char *when)
{
    static const lv_state_t states[] = {LV_STATE_PRESSED, LV_STATE_FOCUSED, LV_STATE_FOCUS_KEY, LV_STATE_EDITED,
                                        LV_STATE_HOVERED, LV_STATE_SCROLLED, LV_STATE_DISABLED,
                                        LV_STATE_PRESSED | LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY | LV_STATE_DISABLED};
    lv_obj_invalidate(lv_screen_active()); lv_refr_now(NULL);
    int bad = non_grey_pixels();
    printf("settings tile, %s: %d non-grey pixels\n", when, bad);
    assert(bad == 0);
    for (size_t i = 0; i < sizeof states / sizeof states[0]; i++) {
        lv_obj_t *objs[] = {switch_in(GAMESW_CARD_Y), switch_in(HOME_CARD_Y), switch_in(SLEEP_CARD_Y),
                            settings_card(GAMESW_CARD_Y), settings_card(HOME_CARD_Y), settings_card(SLEEP_CARD_Y)};
        for (int k = 0; k < 6; k++) lv_obj_add_state(objs[k], states[i]);
        run(300); /* past any knob animation */
        lv_obj_invalidate(lv_screen_active()); lv_refr_now(NULL);
        bad = non_grey_pixels();
        for (int k = 0; k < 6; k++) lv_obj_remove_state(objs[k], states[i]);
        if (bad) printf("  state 0x%x: %d non-grey pixels\n", states[i], bad);
        assert(bad == 0);
    }
    run(300);
}

/* Taps the card, then lets the debounce write it: one NVS commit for this one change. */
static void toggle(int y, int x)
{
    int commits = sim_nvs_commits;
    tap(x, y);
    assert(count("CMD ") == count("CMD art") && sim_nvs_commits == commits); /* nothing to the PC (a cover request aside); debounced */
}

/* Runs until the clock tile is active; returns how long that took. */
static int ms_until_clock(int max_ms)
{
    int t0 = now_ms;
    while (active_tile() != TILE_CLOCK && (int)(now_ms - t0) < max_ms) run(5);
    return now_ms - t0;
}

static bool has_text(lv_obj_t *obj, const char *text);

/* Defaults, the three switches (taps on the card and on the switch, NVS, reboot), 0.4.0's retired "bomb" key, back to
 * clock (timing, touches, a live game on the gaming tab counting as activity), the info card. Leaves game auto-switch
 * on, home off, sleep off. */
static void settings_test(void)
{
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    tile(TILE_SETTINGS);
    assert(setting_get(SET_GAMESW) == 1 && setting_get(SET_HOME) == 0 && setting_get(SET_SLEEP) == 1);
    assert(!sim_nvs_str("gamesw") && !sim_nvs_str("home") && !sim_nvs_str("sleep"));
    assert(switch_on(GAMESW_CARD_Y) && !switch_on(HOME_CARD_Y) && switch_on(SLEEP_CARD_Y));
    lv_obj_t *t = lv_obj_get_child(tv(), TILE_SETTINGS);
    assert(!has_text(t, "Bomb timer") && has_text(t, "Game auto-switch") && has_text(t, "go to Gaming when a game starts")
           && has_text(t, "Back to clock") && has_text(t, "Sleep with PC"));
    /* Swipes this tile cannot scroll (right, up, down) over a toggle card toggle nothing. */
    tx = 100; ty = HOME_CARD_Y; tdown = true; run(30);
    for (int t2 = 0; t2 <= 200; t2 += 15) { tx = 100 + 300 * t2 / 200; run(15); }
    tdown = false; run(300);
    for (int dir = -1; dir <= 1; dir += 2) {
        tx = 240; ty = GAMESW_CARD_Y; tdown = true; run(30);
        for (int t2 = 0; t2 <= 200; t2 += 15) { ty = GAMESW_CARD_Y + dir * 30 * t2 / 200; run(15); }
        tdown = false; run(300);
    }
    assert(setting_get(SET_GAMESW) == 1 && setting_get(SET_SLEEP) == 1 && setting_get(SET_HOME) == 0 &&
           active_tile() == TILE_SETTINGS);
    feed(S_REAL); run(2100);
    shot("p1_settings_defaults");
    settings_grey_test("auto-switch on, home off, sleep on");

    /* 0.4.0's "bomb" key, stored off: ignored and left alone; the bomb still shows on the gaming tab. */
    kv_set("bomb", "0");
    settings_init();
    assert(setting_get(SET_GAMESW) == 1 && setting_get(SET_HOME) == 0 && setting_get(SET_SLEEP) == 1);
    feed("G cs2 de_mirage"); run(1000); /* CS2 starts: the gaming tab appears, "Game auto-switch" slides there */
    assert(active_tile() == TILE_GAMING);
    tile(TILE_SETTINGS);
    feed("B planted 0 40000 150 1"); run(1000);
    assert(bomb_shown() && active_tile() == TILE_GAMING); /* brought into view by "Game auto-switch" */
    feed("B clear defused"); run(4000);
    assert(!bomb_shown() && active_tile() == TILE_SETTINGS && !strcmp(sim_nvs_str("bomb"), "0")); /* and back */
    feed("G none"); run(1000);
    assert(active_tile() == TILE_SETTINGS); /* CS2 gone while elsewhere: the tab hides, nothing moves */

    /* Auto-switch off and back to clock on (taps on their switches), sleep off (a tap on its card). Sleep stays off for
     * the long silences below (dark_test() covers it). */
    toggle(GAMESW_CARD_Y, SWITCH_X);
    toggle(HOME_CARD_Y, SWITCH_X);
    toggle(SLEEP_CARD_Y, 120);
    assert(setting_get(SET_GAMESW) == 0 && !switch_on(GAMESW_CARD_Y) && setting_get(SET_HOME) == 1 && switch_on(HOME_CARD_Y)
           && setting_get(SET_SLEEP) == 0 && !switch_on(SLEEP_CARD_Y));
    run(1600);
    assert(!strcmp(sim_nvs_str("gamesw"), "0") && !strcmp(sim_nvs_str("home"), "1") && !strcmp(sim_nvs_str("sleep"), "0"));
    shot("p2_settings_autoswitch_off_home_on_sleep_off");
    settings_grey_test("auto-switch off, home on, sleep off");
    toggle(GAMESW_CARD_Y, 120); /* auto-switch on again (a tap on its card) */
    run(1600);
    /* Reboot: all three come back, clamped to 0/1. */
    settings_init(); assert(setting_get(SET_GAMESW) == 1 && setting_get(SET_HOME) == 1 && setting_get(SET_SLEEP) == 0);
    kv_set("home", "7"); settings_init(); assert(setting_get(SET_HOME) == 1);
    kv_set("home", "1");
    tap(440, 50); /* a touch on the brightness card's corner: nothing there, but it is the last touch */
    assert(setting_get(SET_HOME) == 1 && active_tile() == TILE_SETTINGS); /* (a "CMD art" may go out meanwhile) */
    run(1600);

    /* 60 s after the last touch on any other tile: a slide to the clock. */
    int took = ms_until_clock(70000) + 1600 + 280 - 80; /* from the release of that tap */
    printf("back to clock: %d ms after the last touch\n", took);
    assert(took >= 59950 && took <= 60100);
#if NAV_SLIDE
    assert(lv_obj_get_scroll_x(tv()) != TILE_CLOCK * 480); /* sliding, not jumping */
#else
    assert(lv_obj_get_scroll_x(tv()) == TILE_CLOCK * 480); /* 0.5.0-rc8: a cut, no slide */
#endif
    run(600); assert(lv_obj_get_scroll_x(tv()) == TILE_CLOCK * 480 && active_tile() == TILE_CLOCK);
    run(120000); assert(active_tile() == TILE_CLOCK); /* the clock itself: nothing happens */
    /* A touch starts the minute again. */
    swipe(400, 80, 200); assert(active_tile() == TILE_STATS);
    run(50000); assert(active_tile() == TILE_STATS);
    tap(240, 240);
    run(50000); assert(active_tile() == TILE_STATS);
    took = ms_until_clock(20000);
    printf("back to clock after a tap: %d ms more\n", took);
    assert(active_tile() == TILE_CLOCK && took >= 9700 && took <= 9900);
    /* A game client on the gaming tab counts as activity (a bomb, a match, its summary after it): the minute starts
     * when the client goes away and the panel has slid back. */
    run(1000);
    swipe(400, 80, 200); swipe(400, 80, 200); assert(active_tile() == TILE_WEATHER);
    feed("G cs2 de_mirage"); run(1000); assert(active_tile() == TILE_GAMING);
    run(30000);
    feed("B planted 0 40000 150 1"); run(42000);
    assert(bomb_shown() && active_tile() == TILE_GAMING);
    feed("B clear exploded");
    int t_clear = now_ms;
    while (bomb_shown()) run(5);
    assert(now_ms - t_clear >= 3000 && now_ms - t_clear <= 3060 && active_tile() == TILE_GAMING);
    run(90000); assert(active_tile() == TILE_GAMING); /* CS2 still in its menu */
    feed("G none"); run(1000); assert(active_tile() == TILE_WEATHER); /* gone: back where the switch came from */
    took = ms_until_clock(70000) + 1000;
    printf("back to clock %d ms after CS2 went away\n", took);
    assert(took >= 59900 && took <= 60100);
    feed("G dota"); feed_dota(600, ""); run(1000); assert(active_tile() == TILE_GAMING); /* a Dota match starts */
    run(90000); assert(active_tile() == TILE_GAMING);
    feed("D{}"); run(90000); assert(active_tile() == TILE_GAMING); /* Dota in its menu: the summary stays */
    feed("G none"); run(1000); assert(active_tile() == TILE_CLOCK);

    /* The info card refreshes only while its tile is active. */
    run(1000);
    swipe(80, 400, 200); swipe(80, 400, 200); assert(active_tile() == TILE_SETTINGS);
    toggle(HOME_CARD_Y, 120); /* back to clock off */
    assert(setting_get(SET_HOME) == 0 && !switch_on(HOME_CARD_Y));
    run(1600); assert(!strcmp(sim_nvs_str("home"), "0"));
    feed(S_REAL); run(2100);
    assert(!strcmp(info_text(INFO_LINK), "connected"));
    char up[40];
    snprintf(up, sizeof up, "%s", info_text(INFO_UP));
    tile(TILE_STATS); run(180000);
    assert(active_tile() == TILE_STATS); /* home off: stays */
    assert(!strcmp(info_text(INFO_UP), up) && !strcmp(info_text(INFO_LINK), "connected")); /* not refreshed */
    tile(TILE_SETTINGS); run(60);
    printf("info after 3 min away: up %s -> %s, link \"%s\", RAM \"%s\", reset %s, firmware %s\n", up, info_text(INFO_UP),
           info_text(INFO_LINK), info_text(INFO_RAM), info_text(INFO_RST), info_text(INFO_FW));
    assert(strcmp(info_text(INFO_UP), up) && !strcmp(info_text(INFO_LINK), "no data for 3 min"));
    assert(!strcmp(info_text(INFO_RAM), "39 KB free") && !strcmp(info_text(INFO_RST), "POWERON"));
    shot("p3_settings_no_pc");
    feed(S_REAL); run(1000); assert(!strcmp(info_text(INFO_LINK), "no data for 3 min")); /* at most every 2 s */
    run(1100); assert(!strcmp(info_text(INFO_LINK), "connected"));
    printf("settings tile ok\n");
}

static int readies(void);

/* "Sleep with PC" (0.4.0): `PWR off`, or 60 s without a host line, makes the panel dark: backlight to duty 0 (the pin
 * low, no PWM, the fade timer stopped), nothing redrawn, touch ignored, READY still repeating. Any other host line wakes
 * it on the clock tile, the light fading in only after that tile is drawn. Off, neither darkens it. Leaves sleep off. */
static void dark_test(void)
{
    feed(S_REAL);
    tile(TILE_SETTINGS);
    assert(setting_get(SET_SLEEP) == 0 && !switch_on(SLEEP_CARD_Y));
    const int bright = setting_get(SET_BRIGHT);
    feed("PWR off"); run(500);
    assert(!dark); at_level(bright); /* off: ignored */
    run(120000); assert(!dark); at_level(bright); /* ... and so is the silence */

    /* On: the failsafe counts a full minute from the switch, though the host has been silent for 2 min. */
    toggle(SLEEP_CARD_Y, 120);
    int t_click = now_ms - 200;
    assert(setting_get(SET_SLEEP) == 1 && switch_on(SLEEP_CARD_Y) && !dark);
    media_t m = {.present = true, .playing = true, .pos = 10, .len = 640};
    strcpy(m.title, "A title long enough to scroll around the media bar for as long as it plays");
    strcpy(m.artist, "Nobody"); strcpy(m.player, "mpv");
    tile(TILE_CLOCK); ui_show_media(&m); /* the busiest tile: a scrolling title and a progress bar */
    while (!dark) run(5);
    int took = now_ms - t_click;
    printf("dark %d ms after sleep was switched on (host silent all along)\n", took);
    assert(took >= 59990 && took <= 60020);
    run(400);
    at_level(0); assert(sim_duty == 0 && !sim_held_high && !bl_timer_running());
    flushes = 0; sim_tx_log[0] = 0;
    run(30000);
    int ready_n = readies(); /* (the tx log holds about 35 of them) */
    run(100000); /* two minute changes in all, the title scrolling, the progress bar ticking */
    printf("dark for 130 s: %d flushes; %d READY in its first 30 s\n", flushes, ready_n);
    assert(flushes == 0 && ready_n >= 9 && sim_duty == 0);
    tap(310, 422); /* the media bar's prev button */
    run(1000);
    assert(dark && flushes == 0 && !strstr(sim_tx_log, "CMD") && sim_duty == 0); /* touch neither acts nor wakes */

    /* Any host line wakes it: the clock drawn first, then the light. */
    feed(S_REAL);
    assert(!dark && active_tile() == TILE_CLOCK);
    duty_n = 0;
    run(140);
    assert(flushes > 0 && sim_duty == 0);
    run(600);
    at_level(bright);
    printf("wake: drawn before the light; fade-in %d ms\n", fade_ms(+1));
    shot("q1_wake_on_clock");

    /* PWR off: dark at once, from any tile; a tap on a switch while dark changes nothing; PWR on wakes it on the same
     * tile (it never rebooted). */
    tile(TILE_SETTINGS);
    feed("PWR off");
    assert(dark);
    run(400); at_level(0);
    tap(120, SLEEP_CARD_Y);
    run(2000);
    assert(dark && setting_get(SET_SLEEP) == 1);
    feed("PWR on"); run(800);
    assert(!dark && active_tile() == TILE_SETTINGS); at_level(bright);
    printf("wake: back on the tile it went dark on\n");
    /* Lines keep it awake: 3 min of S lines, no dark. */
    for (int i = 0; i < 180; i++) { feed(S_REAL); run(1000); }
    assert(!dark);
    /* Silence after the last line: dark at 60 s. */
    int t_last = now_ms - 1000; /* the loop's last S line */
    while (!dark && now_ms - t_last < 70000) run(5);
    printf("dark %d ms after the last host line\n", now_ms - t_last);
    assert(dark && now_ms - t_last >= 59990 && now_ms - t_last <= 60010);
    feed("T1794573070"); run(800);
    assert(!dark); at_level(bright);

    tile(TILE_SETTINGS);
    toggle(SLEEP_CARD_Y, 120); /* off again for the rest */
    assert(setting_get(SET_SLEEP) == 0);
    run(1600); assert(!strcmp(sim_nvs_str("sleep"), "0"));
    printf("sleep with PC ok\n");
}

/* READY (with the heap fields) at boot, again every 3 s while the host is silent, never while it talks. */
static int readies(void) { return count("READY dash "); }
static void ready_again_test(void)
{
    sim_tx_log[0] = 0;
    for (int i = 0; i < 8; i++) { feed("T1794573070"); run(1000); }
    assert(readies() == 0);
    run(1950); assert(readies() == 0);           /* 2.95 s since the last host line */
    run(100); assert(readies() == 1);            /* 3 s: READY again */
    assert(strstr(sim_tx_log, "READY dash 0.5.0-sim heap int=40000/30000 min=35000 psram=7000000 lvgl_stack_free=0 rst=POWERON\n"));
    run(2900); assert(readies() == 1);
    sim_reset_reason = ESP_RST_BROWNOUT;
    run(200); assert(readies() == 2);            /* then every 3 s */
    assert(strstr(sim_tx_log, " lvgl_stack_free=0 rst=BROWNOUT\n"));
    sim_reset_reason = 99;                       /* not a reason this IDF knows */
    assert(!strcmp(link_reset_reason(), "UNKNOWN"));
    sim_reset_reason = ESP_RST_TASK_WDT;
    assert(!strcmp(link_reset_reason(), "TASK_WDT"));
    sim_reset_reason = ESP_RST_POWERON;
    feed("T1794573070"); run(2900); assert(readies() == 2); /* a host line resets the wait */
    printf("READY again ok\n");
    /* HEAP: the same fields plus uptime, every 5 min whatever the host does */
    sim_tx_log[0] = 0;
    for (int i = 0; i < 300; i++) { feed(S_REAL); run(2000); } /* S gets no reply: the log only holds HEAP */
    printf("HEAP lines in 10 min: %d\n", count("HEAP int="));
    assert(count("HEAP int=") == 2 && count("lvgl_stack_free=0 up=") == 2 && count("min rst=POWERON fr=") == 2 &&
           count("ms n=") == 2);
}

/* `th` (0.3.3): numbers clamped to 0..100, anything else (null, text, negative) = -1, at most CPU_TH_MAX kept. */
static void threads_parse_test(void)
{
    static const char j[] = "{\"cpu\":{\"load\":5,\"th\":[null,\"x\",150,-5,33.6,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14]}}";
    stats_t st;
    assert(parse_stats(j, strlen(j), &st));
    assert(st.cpu_th_n == 20);
    assert(st.cpu_th[0] == -1 && st.cpu_th[1] == -1 && st.cpu_th[2] == 100 && st.cpu_th[3] == -1 && st.cpu_th[4] == 34);
    assert(st.cpu_th[5] == 0 && st.cpu_th[15] == 10 && st.cpu_th[19] == 14);
    char big[400] = "{\"cpu\":{\"th\":[0";
    for (int i = 1; i < 40; i++) snprintf(big + strlen(big), sizeof big - strlen(big), ",%d", i);
    strcat(big, "]}}");
    assert(parse_stats(big, strlen(big), &st) && st.cpu_th_n == CPU_TH_MAX && CPU_TH_MAX == 32 && st.cpu_th[31] == 31);
    static const char old[] = "{\"cpu\":{\"load\":5}}";
    assert(parse_stats(old, strlen(old), &st) && st.cpu_th_n == 0);
    printf("th parse ok\n");
}

/* The smallest gap in px between an arc gauge's pixels and anything else its card draws, rendered for real: the
 * arc alone, then everything but the arc. Only pixels inside the card's rounded body count. */
static float arc_gap(lv_obj_t *card, int *close_px, int *near_x, int *near_y)
{
    static uint8_t arcm[480 * 480], restm[480 * 480];
    uint32_t n = lv_obj_get_child_count(card);
    bool hidden[32];
    lv_obj_t *arc = NULL;
    assert(n <= 32);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(card, (int32_t)i);
        hidden[i] = lv_obj_is_hidden(c);
        if (lv_obj_check_type(c, &lv_arc_class)) arc = c;
    }
    assert(arc);
    lv_area_t a;
    lv_obj_get_coords(card, &a);
    const uint16_t bg = 0x18c3; /* C_CARD in RGB565 */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < n; i++) {
            lv_obj_t *c = lv_obj_get_child(card, (int32_t)i);
            lv_obj_set_hidden(c, hidden[i] || (pass == 0 ? c != arc : c == arc));
        }
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(NULL);
        uint8_t *m = pass == 0 ? arcm : restm;
        for (int y = a.y1; y <= a.y2; y++)
            for (int x = a.x1; x <= a.x2; x++) {
                /* inside the body: 3 px in from the border, and inside the 18 px corner arcs */
                int ix = x - a.x1, iy = y - a.y1, w = a.x2 - a.x1, h = a.y2 - a.y1;
                int cx = ix < 18 ? 18 : ix > w - 18 ? w - 18 : ix, cy = iy < 18 ? 18 : iy > h - 18 ? h - 18 : iy;
                bool in = ix >= 3 && iy >= 3 && ix <= w - 3 && iy <= h - 3 && (ix - cx) * (ix - cx) + (iy - cy) * (iy - cy) <= 15 * 15;
                m[y * 480 + x] = in && fb[y * 480 + x] != bg;
            }
    }
    for (uint32_t i = 0; i < n; i++) lv_obj_set_hidden(lv_obj_get_child(card, (int32_t)i), hidden[i]);
    int best = 1 << 30;
    *close_px = 0;
    for (int y = a.y1; y <= a.y2; y++)
        for (int x = a.x1; x <= a.x2; x++) {
            if (!restm[y * 480 + x]) continue;
            int mine = 1 << 30;
            for (int v = a.y1; v <= a.y2; v++)
                for (int u = a.x1; u <= a.x2; u++)
                    if (arcm[v * 480 + u]) {
                        int d = (u - x) * (u - x) + (v - y) * (v - y);
                        if (d < mine) mine = d;
                    }
            if (mine < best) {
                best = mine;
                *near_x = x - a.x1;
                *near_y = y - a.y1;
            }
            if (mine <= 3 * 3) (*close_px)++;
        }
    return sqrtf((float)best);
}

/* Does any label under obj show exactly this text? */
static bool has_text(lv_obj_t *obj, const char *text)
{
    if (lv_obj_check_type(obj, &lv_label_class) && !strcmp(lv_label_get_text(obj), text)) return true;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++)
        if (has_text(lv_obj_get_child(obj, (int32_t)i), text)) return true;
    return false;
}

static void arc_gap_test(const char *when);

/* The CPU card's bars for 8 to 32 threads (two halves, the bar width adapting), the arc kept clear at both ends. */
static void threads_render_test(void)
{
    static const int ns[] = {8, 12, 16, 24, 32};
    tile(TILE_STATS);
    for (size_t k = 0; k < sizeof ns / sizeof ns[0]; k++) {
        char line[1100], th[200] = "";
        for (int i = 0; i < ns[k]; i++) snprintf(th + strlen(th), sizeof th - strlen(th), "%s%d", i ? "," : "", (i * 37 + 11) % 101);
        /* the CPU object with n threads, then S_REAL from its "gpu" key */
        snprintf(line, sizeof line, "S{\"cpu\":{\"load\":41,\"temp\":62,\"fan\":48,\"th\":[%s]},%s", th, strstr(S_REAL, "\"gpu\""));
        feed(line); run(800);
        char name[40];
        snprintf(name, sizeof name, "r%02d_stats_%d_threads", ns[k], ns[k]);
        shot(name);
        if (ns[k] == 8 || ns[k] == 32) arc_gap_test(name);
    }
    feed(S_REAL); run(800);
    printf("thread counts ok\n");
}

/* The controls tile on any PC (0.4.0): 0, 1, 2, 3 and 5 outputs (chips, icons, "+N"), no mic; a chip tap sends
 * `CMD out <i>`. */
static void audio_renders(void)
{
    tile(TILE_CONTROLS);
    static const char *x[] = {
        "X{\"out\":null,\"outs\":[],\"icons\":[],\"mic\":null}",
        "X{\"out\":0,\"outs\":[\"Built-in Audio Analog Stereo\"],\"icons\":[\"speaker\"],\"mic\":0,\"micname\":\"Built-in Audio Analog Stereo\"}",
        "X{\"out\":1,\"outs\":[\"Built-in Audio Analog Stereo\",\"WH-1000XM4\"],\"icons\":[\"speaker\",\"bluetooth\"],\"mic\":0,\"micname\":\"Built-in Audio Analog Stereo\"}",
        "X{\"out\":2,\"outs\":[\"Built-in Audio\",\"DELL U2723QE\",\"WH-1000XM4\"],\"icons\":[\"speaker\",\"hdmi\",\"bluetooth\"],\"mic\":1,\"micname\":\"Yeti Stereo Microphone\"}",
        "X{\"out\":3,\"outs\":[\"FiiO K5 Pro\",\"Onboard\",\"DELL U2723QE\",\"WH-1000XM4\",\"USB Speakers\"],\"icons\":[\"headphones\",\"speaker\",\"hdmi\",\"bluetooth\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}",
        "X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":null}"};
    static const char *names[] = {"w0_controls_0_outputs", "w1_controls_1_output", "w2_controls_2_outputs",
                                  "w3_controls_3_outputs", "w5_controls_5_outputs", "w6_controls_no_mic"};
    lv_obj_t *t = lv_obj_get_child(tv(), TILE_CONTROLS);
    for (int i = 0; i < 6; i++) {
        feed(x[i]);
        run(300);
        shot(names[i]);
    }
    feed(x[0]); run(100);
    assert(has_text(t, "No audio output") && has_text(t, "No microphone") && !has_text(t, "tap to switch"));
    feed(x[1]); run(100);
    assert(!has_text(t, "tap to switch"));
    feed(x[4]); run(100);
    assert(has_text(t, "+4") && has_text(t, "WH-1000XM4"));
    feed(x[5]); run(100);
    assert(has_text(t, "No microphone") && !has_text(t, "HyperX SoloCast unplugged"));
    /* A chip tap selects that output directly; the 3-output card's chips sit on the text column's chip row. */
    feed(x[3]); run(300);
    sim_tx_log[0] = 0;
    tap(184 + 8 + 20, 80 + 20 + 94 + 12); /* the first chip: Built-in Audio */
    printf("chip tap -> %s", sim_tx_log);
    assert(strstr(sim_tx_log, "CMD out 0\n"));
    tap(240, 120); /* the card: the next one */
    assert(strstr(sim_tx_log, "CMD out\n"));
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    run(300);
    printf("controls, any outputs ok\n");
}

/* The memory card as htop: low use without swap, high use with swap and zswap. */
static void ram_renders(void)
{
    tile(TILE_STATS);
    feed("S{\"cpu\":{\"load\":3,\"temp\":45,\"fan\":30,\"th\":[4,1,0,2,9,0,1,0,3,0,0,1,6,0,0,2]},\"gpu\":{\"load\":2,\"edge\":38,\"hot\":42,\"mem\":44,\"fan\":0,\"pw\":19,\"pcap\":304,\"sclk\":500,\"mclk\":96,\"vram\":0.8,\"vramt\":16},"
         "\"ram\":{\"used\":4.1,\"total\":31.2,\"pct\":13,\"buf\":0.1,\"shr\":0.3,\"cache\":3.0,\"avail\":26.8,\"swap\":0.0,\"swapt\":0.0,\"dimm\":[36,37]},\"net\":{\"rx\":2048,\"tx\":512},"
         "\"disk\":[{\"n\":\"n0\",\"t\":41,\"r\":0,\"w\":0},{\"n\":\"n1\",\"t\":39,\"r\":0,\"w\":0}]}");
    run(800);
    shot("x1_stats_ram_low");
    feed("S{\"cpu\":{\"load\":88,\"temp\":79,\"fan\":72,\"th\":[90,88,95,91,84,99,87,93,80,85,90,77,89,92,81,86]},\"gpu\":{\"load\":97,\"edge\":67,\"hot\":89,\"mem\":84,\"fan\":71,\"pw\":318,\"pcap\":340,\"sclk\":2870,\"mclk\":1249,\"vram\":14.6,\"vramt\":16},"
         "\"ram\":{\"used\":24.9,\"total\":31.2,\"pct\":79,\"buf\":0.2,\"shr\":1.1,\"cache\":2.6,\"cmp\":0.6,\"avail\":3.9,\"swap\":5.2,\"swapt\":8.0,\"dimm\":[52,54]},\"net\":{\"rx\":5767168,\"tx\":307200},"
         "\"disk\":[{\"n\":\"n0\",\"t\":63,\"r\":524288000,\"w\":104857600},{\"n\":\"n1\",\"t\":48,\"r\":0,\"w\":0},{\"n\":\"sda\",\"t\":39,\"r\":0,\"w\":4096}]}");
    run(800);
    shot("x2_stats_ram_high_swap");
    feed(S_REAL);
    run(300);
    printf("RAM renders ok\n");
}

/* The mic's name comes from the host (`micname`): another mic, it unplugged, and an old host that sends none. */
static void mic_label_test(void)
{
    lv_obj_t *t = lv_obj_get_child(tv(), TILE_CONTROLS);
    tile(TILE_CONTROLS);
    feed("X{\"out\":0,\"outs\":[\"Built-in Audio\",\"WH-1000XM4\"],\"icons\":[\"speaker\",\"headphones\"],\"mic\":0,\"micname\":\"Yeti Stereo Microphone\"}");
    run(300); shot("g8_controls_mic_label_yeti");
    assert(has_text(t, "Yeti Stereo Microphone") && !has_text(t, "HyperX SoloCast"));
    feed("X{\"out\":0,\"outs\":[\"Built-in Audio\",\"WH-1000XM4\"],\"icons\":[\"speaker\",\"headphones\"],\"mic\":null,\"micname\":\"Yeti Stereo Microphone\"}");
    run(300); shot("g9_controls_mic_unplugged_label");
    assert(has_text(t, "Yeti Stereo Microphone unplugged"));
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0}");
    run(300); shot("g10_controls_no_micname");
    assert(has_text(t, "Microphone"));
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    run(300);
    printf("mic label ok\n");
}

static void arc_gap_test(const char *when)
{
    lv_obj_t *t = lv_tileview_get_tile_active(tv());
    for (int c = 0; c < 2; c++) {
        lv_obj_t *card = NULL;
        int cards_seen = 0; /* the stats tile's first two cards are CPU and GPU */
        for (uint32_t i = 0; i < lv_obj_get_child_count(t) && !card; i++) {
            lv_obj_t *o = lv_obj_get_child(t, (int32_t)i);
            if (lv_obj_get_width(o) == 228 && lv_obj_get_height(o) == 176 && cards_seen++ == c) card = o;
        }
        assert(card);
        int close, nx, ny;
        float gap = arc_gap(card, &close, &nx, &ny);
        printf("%s, %s card: nothing else within %.1f px of the arc (nearest at %d,%d in the card; %d pixels within 3 px)\n",
               when, c ? "GPU" : "CPU", gap, nx, ny, close);
        assert(close == 0);
    }
}


/* ---------- the gaming tab (0.5.0): `G` and `D` lines ---------- */
static void feed_dota(int clock, const char *extra) /* a D line in a match at `clock`, plus `extra` fields */
{
    char line[1200];
    snprintf(line, sizeof line, "D{\"st\":\"game\",\"c\":%d,\"p\":0%s}", clock, extra);
    feed(line);
}

/* Lines as host/dota.py sends them for host/test_dota.py's replays (same payloads, same clocks). */
static const char *D_STATS = ",\"k\":[7,2,11],\"lh\":[143,12],\"g\":[512,604],\"nw\":12400,\"hd\":23456,\"hh\":1200";
static const char *D_EARLY = ",\"dn\":[1,300],\"t\":[[\"Power\",360],[\"Bounty\",180],[\"Wisdom\",420],[\"Lotus\",180],"
                             "[\"Stack\",173],[\"Neutral T1\",300],[\"Tormentor\",1200]],\"ro\":[5]";
static const char *D_MID = ",\"dn\":[1,1500],\"t\":[[\"Power\",1440],[\"Bounty\",1440],[\"Wisdom\",1680],[\"Lotus\",1440],"
                           "[\"Stack\",1433],[\"Neutral T3\",1500],[\"Tormentor\",null]],\"ro\":[3,1880,2060],\"ae\":1704";
static const char *C_LIVE = "C{\"map\":\"de_mirage\",\"mo\":\"Competitive\",\"ph\":\"live\",\"sc\":[7,5],\"side\":\"CT\","
                            "\"lb\":[1400,2400],\"k\":[12,8,3],\"mvp\":2,\"pts\":31,\"hs\":50,\"t\":1534}";
static const char *L_BOTH =
    "L{\"m\":[{\"g\":\"dota\",\"n\":\"Anti-Mage\",\"r\":\"win\",\"k\":[7,2,11],\"x\":[512,604],\"lh\":[143,12],\"nw\":12400,"
    "\"hd\":23456,\"hh\":1200,\"d\":2412,\"at\":\"14.11.2026 21:43\"},{\"g\":\"cs2\",\"n\":\"de_mirage\",\"mo\":\"Competitive\","
    "\"sc\":[13,9],\"r\":\"win\",\"k\":[21,15,4],\"mvp\":3,\"pts\":61,\"hs\":48,\"d\":2710,\"at\":\"14.11.2026 20:12\"}]}";

static void feed_dota_stats(int clock, const char *map_part)
{
    char extra[1100];
    snprintf(extra, sizeof extra, "%s%s", map_part, D_STATS);
    feed_dota(clock, extra);
}

static lv_obj_t *find_text(lv_obj_t *obj, const char *text) /* the label showing exactly this text */
{
    if (lv_obj_check_type(obj, &lv_label_class)) return strcmp(lv_label_get_text(obj), text) ? NULL : obj;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        lv_obj_t *l = find_text(lv_obj_get_child(obj, (int32_t)i), text);
        if (l) return l;
    }
    return NULL;
}

static void tap_text(const char *text)
{
    lv_obj_t *l = find_text(gaming(), text);
    assert(l && lv_obj_is_visible(l));
    lv_area_t a;
    lv_obj_get_coords(l, &a);
    tap((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
}

static void dump_texts(lv_obj_t *o) /* the texts shown under o, for a failing want() */
{
    if (lv_obj_is_hidden(o)) return;
    if (lv_obj_check_type(o, &lv_label_class)) printf(" [%s]", lv_label_get_text(o));
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) dump_texts(lv_obj_get_child(o, (int32_t)i));
}

static void want(lv_obj_t *o, ...) /* every text (NULL-terminated) is shown under o */
{
    va_list ap;
    va_start(ap, o);
    for (const char *t; (t = va_arg(ap, const char *)) != NULL;) {
        if (shows_text(o, t)) continue;
        printf("gaming tab: \"%s\" is not shown; shown:", t);
        dump_texts(o);
        printf("\n");
        assert(0);
    }
    va_end(ap);
}

/* Pixels that are neither neutral grey nor the warm amber of a countdown's last 15 s (R >= G >= B). */
static int not_grey_or_amber(void)
{
    int n = 0;
    for (int i = 0; i < 480 * 480; i++) {
        int r = (fb[i] >> 11) * 255 / 31, g = (fb[i] >> 5 & 63) * 255 / 63, b = (fb[i] & 31) * 255 / 31;
        unsigned r5 = fb[i] >> 11, g6 = fb[i] >> 5 & 63, b5 = fb[i] & 31;
        bool grey = r5 == b5 && g6 + 2 >= 2 * r5 && g6 <= 2 * r5 + 2;
        if (!grey && !(r >= g && g >= b)) n++;
    }
    return n;
}

static void grey_only(const char *what)
{
    lv_obj_invalidate(lv_screen_active()); lv_refr_now(NULL);
    int bad = non_grey_pixels();
    printf("gaming tab, %s: %d non-grey pixels\n", what, bad);
    assert(bad == 0);
}

/* WCAG contrast of a text against its own background (the nearest ancestor that paints one; the screen is black). */
static double lum(uint32_t c)
{
    double v[3];
    for (int i = 0; i < 3; i++) {
        double x = ((c >> (16 - 8 * i)) & 0xff) / 255.0;
        v[i] = x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
    }
    return 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
}
static double ratio(uint32_t a, uint32_t b)
{
    double x = lum(a) + 0.05, y = lum(b) + 0.05;
    return x > y ? x / y : y / x;
}
static uint32_t bg_of(lv_obj_t *o)
{
    for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p))
        if (lv_obj_get_style_bg_opa(p, 0) >= LV_OPA_COVER) return lv_color_to_u32(lv_obj_get_style_bg_color(p, 0)) & 0xffffff;
    return 0x000000;
}
LV_FONT_DECLARE(font_num40);
LV_FONT_DECLARE(font_val28);
static double min_value = 99, min_label = 99;
/* Every text shown on the gaming tab (the bomb's unchanged view aside): values (font_val28, font_num40) >= 7:1, labels
 * and icons >= 4.5:1 against their own background. */
static int contrast_walk(lv_obj_t *o)
{
    if (o == bomb_ov() || lv_obj_is_hidden(o)) return 0;
    if (lv_obj_check_type(o, &lv_label_class)) {
        if (!lv_label_get_text(o)[0]) return 0;
        const lv_font_t *f = lv_obj_get_style_text_font(o, 0);
        bool value = f == &font_val28 || f == &font_num40;
        uint32_t fg = lv_color_to_u32(lv_obj_get_style_text_color(o, 0)) & 0xffffff, bg = bg_of(o);
        double r = ratio(fg, bg);
        if (value && r < min_value) min_value = r;
        if (!value && r < min_label) min_label = r;
        if (r < (value ? 7.0 : 4.5)) {
            printf("  \"%s\": %06x on %06x, %.2f:1 (needs %s)\n", lv_label_get_text(o), fg, bg, r, value ? "7" : "4.5");
            return 1;
        }
        return 0;
    }
    int n = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) n += contrast_walk(lv_obj_get_child(o, (int32_t)i));
    return n;
}
static void contrast_check(lv_obj_t *g)
{
    int bad = contrast_walk(g);
    printf("gaming tab contrast: values >= %.2f:1, labels >= %.2f:1 so far\n", min_value, min_label);
    assert(bad == 0);
}

#if !NAV_SLIDE
/* ---------- 0.5.0-rc8/rc9: the page picker (a swipe up opens it), instant swipe cuts, no click from a drag ---------- */
static lv_obj_t *nav_picker(void) { return lv_obj_get_child(lv_screen_active(), 1); }
static bool picker_open(void) { return !lv_obj_is_hidden(nav_picker()); }
static lv_obj_t *pick_btn(int t) { return lv_obj_get_child(nav_picker(), t); }
/* A swipe from bottom to top (x 240, y 450 -> 210): opens the picker. */
static void swipe_up(void)
{
    tx = 240; ty = 450; tdown = true; run(30);
    for (int y = 450; y >= 210; y -= 30) { ty = y; run(15); }
    tdown = false; ty = 240; run(300);
}
static void picker_close(void) { tap(240, 30); } /* outside the buttons */
static void pick_tap(int t)
{
    lv_area_t c;
    lv_obj_get_coords(pick_btn(t), &c);
    tap((c.x1 + c.x2) / 2, (c.y1 + c.y2) / 2);
}
/* A slow drag (1-3 px per 15 ms read: under LVGL's gesture speed) from x0,y0 to x1,y1. */
static void drag_slow(int x0, int y0, int x1, int y1)
{
    sim_tx_log[0] = 0;
    int steps = (abs(x1 - x0) > abs(y1 - y0) ? abs(x1 - x0) : abs(y1 - y0)) / 2;
    tx = x0; ty = y0; tdown = true; run(30);
    for (int i = 1; i <= steps; i++) { tx = x0 + (x1 - x0) * i / steps; ty = y0 + (y1 - y0) * i / steps; run(15); }
    tdown = false; run(300);
}
static lv_obj_t *find_class(lv_obj_t *o, const lv_obj_class_t *cls)
{
    if (lv_obj_check_type(o, cls)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *r = find_class(lv_obj_get_child(o, (int32_t)i), cls);
        if (r) return r;
    }
    return NULL;
}
static const char *const page_names[] = {"Settings", "Controls", "Clock", "Stats", "Weather", "Gaming"};

/* The picker as shown: the visible buttons in their rows, exactly one highlighted (the current page), every text
 * readable (names >= 7:1, icons >= 4.5:1 on their button). Returns the number of buttons. */
static int picker_expect(int cur, bool gaming_there)
{
    int n = 0, lit = 0;
    for (int t = 0; t < TILE_COUNT; t++) {
        lv_obj_t *b = pick_btn(t);
        assert(!lv_obj_is_hidden(b)); /* every page has its button; Gaming greyed out without a game (0.5.0-rc9) */
        bool there = t != TILE_GAMING || gaming_there;
        lv_area_t c;
        lv_obj_get_coords(b, &c);
        assert(c.y1 >= 0 && c.y2 < 480 && c.x1 >= 0 && c.x2 < 480);
        bool on = lv_obj_get_style_outline_width(b, 0) == 1 && (lv_color_to_u32(lv_obj_get_style_border_color(b, 0)) & 0xffffff) == 0xe8e8e8; /* C_ACCENT */
        lit += on;
        assert(on == (t == cur));
        assert(!strcmp(lv_label_get_text(lv_obj_get_child(b, 1)), page_names[t]));
        uint32_t bg = lv_color_to_u32(lv_obj_get_style_bg_color(b, 0)) & 0xffffff;
        for (int k = 0; k < 2; k++) {
            uint32_t fg = lv_color_to_u32(lv_obj_get_style_text_color(lv_obj_get_child(b, k), 0)) & 0xffffff;
            if (!there) { /* greyed out: C_DIM on the plain card */
                assert(fg == 0x585858 && bg == 0x181818);
                continue;
            }
            double r = ratio(fg, bg);
            if (r < (k ? 7.0 : 4.5)) printf("  picker %s %s: %06x on %06x, %.2f:1\n", page_names[t], k ? "name" : "icon", fg, bg, r);
            assert(r >= (k ? 7.0 : 4.5));
        }
        n += there;
    }
    assert(lit == 1);
    return n; /* the pages that can be picked */
}

static void nav_test(void)
{
    lv_display_t *d = lv_display_get_default();
    setting_set(SET_HOME, 0);
    setting_set(SET_GAMESW, 1);
    feed("G none"); feed(S_REAL); feed(W_REAL); run(1000);

    /* Nothing at the bottom (0.5.0-rc9): the screen holds the tileview and the hidden picker only. */
    assert(lv_obj_get_child_count(lv_screen_active()) == 2 && !picker_open());

    /* Open from the clock (a swipe up): 5 pages to pick (no game: Gaming greyed out), the clock highlighted; a tap on
     * Gaming does nothing, a swipe up while open does nothing, a tap outside the buttons closes; nothing switches. */
    tile(TILE_CLOCK);
    swipe_up();
    assert(picker_open() && active_tile() == TILE_CLOCK && picker_expect(TILE_CLOCK, false) == 5);
    shot("nav_picker_from_clock_5_pages");
    pick_tap(TILE_GAMING); assert(picker_open() && active_tile() == TILE_CLOCK); /* greyed out: nothing */
    swipe_up(); assert(picker_open());
    picker_close(); assert(!picker_open() && active_tile() == TILE_CLOCK);
    /* Choosing: an instant switch, the picker closed; the current page just closes it. */
    swipe_up(); pick_tap(TILE_STATS);
    assert(active_tile() == TILE_STATS && lv_obj_get_scroll_x(tv()) == TILE_STATS * 480 && !picker_open());
    swipe_up(); assert(picker_expect(TILE_STATS, false) == 5);
    shot("nav_picker_from_stats_5_pages");
    pick_tap(TILE_STATS); assert(active_tile() == TILE_STATS && !picker_open());
    for (int t = 0; t < TILE_GAMING; t++) { swipe_up(); pick_tap(t); assert(active_tile() == t && !picker_open()); }
    printf("nav: picker with 5 pages ok\n");

    /* With a game (the auto-switch off, so the tab just appears): 6 pages; Gaming highlighted from there. */
    setting_set(SET_GAMESW, 0);
    tile(TILE_STATS);
    feed("G cs2 de_mirage"); run(1000);
    assert(active_tile() == TILE_STATS && !lv_obj_is_hidden(gaming()));
    swipe_up(); assert(picker_expect(TILE_STATS, true) == 6);
    shot("nav_picker_from_stats_6_pages");
    pick_tap(TILE_GAMING); assert(active_tile() == TILE_GAMING && !picker_open());
    swipe_up(); assert(picker_expect(TILE_GAMING, true) == 6);
    shot("nav_picker_from_gaming_6_pages");
    picker_close();
    tile(TILE_CLOCK);
    swipe_up(); assert(picker_expect(TILE_CLOCK, true) == 6);
    shot("nav_picker_from_clock_6_pages");
    /* The tab going away while the picker is open: its button greys out. */
    feed("G none"); run(200);
    assert(picker_open() && picker_expect(TILE_CLOCK, false) == 5);
    picker_close();
    printf("nav: picker with 6 pages, the tab coming and going ok\n");

    /* Switches from elsewhere are instant and close the picker: the auto-switch, its return, "Back to clock". */
    setting_set(SET_GAMESW, 1);
    tile(TILE_WEATHER);
    swipe_up(); assert(picker_open());
    feed("G cs2 de_mirage");
    assert(active_tile() == TILE_GAMING && lv_obj_get_scroll_x(tv()) == TILE_GAMING * 480 && !picker_open());
    swipe_up(); assert(picker_open());
    feed("G none");
    assert(active_tile() == TILE_WEATHER && lv_obj_is_hidden(gaming()) && !picker_open());
    setting_set(SET_HOME, 1);
    tile(TILE_STATS); run(100);
    swipe_up(); assert(picker_open());
    int took = ms_until_clock(70000);
    assert(active_tile() == TILE_CLOCK && lv_obj_get_scroll_x(tv()) == TILE_CLOCK * 480 && !picker_open());
    printf("nav: back to clock after %d ms, instant, picker closed\n", took);
    setting_set(SET_HOME, 0);

    /* Swipes cut at once, mid-touch (the content never follows the finger), both ways; no wrap at either end; a
     * hidden gaming tab is not there; nothing while the picker is open. */
    tile(TILE_CLOCK);
    tx = 400; ty = 240; tdown = true; run(30);
    for (int x = 400; x >= 300; x -= 20) { tx = x; run(15); assert(lv_obj_get_scroll_x(tv()) % 480 == 0); }
    assert(active_tile() == TILE_STATS); /* cut before the finger lifts */
    tdown = false; run(300); assert(active_tile() == TILE_STATS);
    swipe(80, 400, 200); assert(active_tile() == TILE_CLOCK);
    swipe(80, 400, 200); swipe(80, 400, 200); assert(active_tile() == TILE_SETTINGS);
    swipe(80, 400, 200); assert(active_tile() == TILE_SETTINGS);
    tile(TILE_WEATHER); swipe(400, 80, 200); assert(active_tile() == TILE_WEATHER);
    setting_set(SET_GAMESW, 0); feed("G cs2 de_mirage"); run(500);
    swipe(400, 80, 200); assert(active_tile() == TILE_GAMING);
    swipe(400, 80, 200); assert(active_tile() == TILE_GAMING);
    swipe(80, 400, 200); assert(active_tile() == TILE_WEATHER);
    feed("G none"); run(500); setting_set(SET_GAMESW, 1);
    tile(TILE_CLOCK); swipe_up();
    swipe(400, 80, 200); assert(active_tile() == TILE_CLOCK && picker_open()); /* no click either: still open */
    picker_close(); assert(!picker_open());
    printf("nav: swipe cuts and edges ok\n");

    /* A swipe from bottom to top opens the picker (0.5.0-rc9), on any page; started on a button it does not click it. */
    for (int t = TILE_SETTINGS; t <= TILE_WEATHER; t++) {
        tile(t); sim_tx_log[0] = 0;
        int y0 = t == TILE_CONTROLS ? 360 : 450; /* the controls tile: from on the mic card */
        tx = 240; ty = y0; tdown = true; run(30);
        for (int y = y0; y >= y0 - 240; y -= 30) { ty = y; run(15); }
        tdown = false; ty = 240; run(300);
        assert(picker_open() && active_tile() == t && count("CMD ") == count("CMD art"));
        picker_close(); assert(!picker_open());
    }
    printf("nav: swipe up opens the picker ok\n");

    /* A drag that starts on a button never clicks it: slow (no swipe) or fast (a swipe), any direction. Taps still do. */
    tile(TILE_CONTROLS);
    tap(240, 140); assert(count("CMD out") == 1);
    drag_slow(240, 140, 240, 170); assert(count("CMD ") == count("CMD art") && active_tile() == TILE_CONTROLS);
    drag_slow(200, 140, 230, 140); assert(count("CMD ") == count("CMD art") && active_tile() == TILE_CONTROLS);
    sim_tx_log[0] = 0;
    swipe(300, 60, 200); assert(count("CMD ") == count("CMD art") && active_tile() == TILE_CLOCK);
    tile(TILE_CONTROLS);
    tap(240, 350); assert(count("CMD mic") == 1);
    drag_slow(240, 350, 270, 330); assert(count("CMD ") == count("CMD art"));
    media_t m = {.present = true, .playing = true, .pos = 10, .len = 640};
    strcpy(m.title, "A title"); strcpy(m.artist, "Nobody"); strcpy(m.player, "mpv");
    tile(TILE_CLOCK); ui_show_media(&m); run(300);
    tap(310, 422); assert(count("CMD prev") == 1);
    drag_slow(310, 422, 330, 400); assert(count("CMD ") == count("CMD art"));
    ui_show_media(&(media_t){0}); run(300);
    /* ... the picker's buttons and its background too. */
    swipe_up(); assert(picker_open());
    lv_area_t c; lv_obj_get_coords(pick_btn(TILE_STATS), &c);
    drag_slow((c.x1 + c.x2) / 2, (c.y1 + c.y2) / 2, (c.x1 + c.x2) / 2 + 30, (c.y1 + c.y2) / 2);
    assert(picker_open() && active_tile() == TILE_CLOCK);
    drag_slow(240, 30, 270, 40); assert(picker_open()); /* a drag outside the buttons does not close it */
    picker_close(); assert(!picker_open());
    /* The brightness slider keeps its sideways drags: the level moves, the page stays. */
    tile(TILE_SETTINGS);
    lv_obj_t *s = find_class(lv_obj_get_child(tv(), TILE_SETTINGS), &lv_slider_class);
    assert(s);
    lv_obj_get_coords(s, &c);
    int before = setting_get(SET_BRIGHT), y = (c.y1 + c.y2) / 2;
    tx = c.x1 + 20; ty = y; tdown = true; run(30);
    for (int x = c.x1 + 20; x <= c.x2 - 10; x += 24) { tx = x; run(15); }
    tdown = false; run(300);
    assert(active_tile() == TILE_SETTINGS && setting_get(SET_BRIGHT) != before);
    setting_set(SET_BRIGHT, before); run(1700);
    printf("nav: no click from a drag, the slider keeps its drags ok\n");
    (void)d;
    printf("navigation ok\n");
}

#endif /* !NAV_SLIDE */

/* rc5: the swipe frame times since the last HEAP line (ui_frame_stats()), then a fresh window. Runs after every render
 * the pixel diff against rc4 compares (the last thing before "done"), so their timeline (the media title's marquee,
 * the clock) is rc4's. Sim time stands still
 * while a frame renders (fr 0 ms), so frames come one refresh period (LV_DEF_REFR_PERIOD, 15 ms) apart. */
static void frame_stats_test(void)
{
    char fr[64];
    tile(TILE_STATS);
    ui_frame_stats(fr, sizeof fr);
    swipe(400, 80, 200);
    assert(active_tile() == TILE_WEATHER);
    ui_frame_stats(fr, sizeof fr);
    int p50, p95, mx, i50, i95, imx, n = 0;
    assert(sscanf(fr, "fr=%d/%d/%dms iv=%d/%d/%dms n=%d", &p50, &p95, &mx, &i50, &i95, &imx, &n) == 7);
    printf("swipe frame stats: %s\n", fr);
#if NAV_SLIDE
    assert(n >= 10 && p50 == 0 && mx == 0 && i50 == 15 && i95 == 15 && imx == 15); /* the drag and the settle */
#else
    /* 0.5.0-rc8: a swipe is a cut, one frame (fr = its render; no back-to-back frames, so no intervals). */
    assert(n == 1 && p50 == 0 && mx == 0 && i50 == 0 && imx == 0);
#endif
    ui_frame_stats(fr, sizeof fr);
    assert(!strcmp(fr, "fr=0/0/0ms iv=0/0/0ms n=0"));
    run(5000); ui_frame_stats(fr, sizeof fr); /* the 1 s ticks without a swipe add nothing */
    assert(!strcmp(fr, "fr=0/0/0ms iv=0/0/0ms n=0"));
    tile(TILE_STATS);
}

#if NAV_SLIDE
static int pages_shown(void) /* the page dots on screen */
{
    lv_obj_t *row = lv_obj_get_child(lv_screen_active(), 1); /* after the tileview (rc5: no bar above it) */
    int n = 0;
    assert(lv_obj_get_child_count(row) == TILE_COUNT);
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); i++) n += !lv_obj_is_hidden(lv_obj_get_child(row, (int32_t)i));
    return n;
}
#else
static int pages_shown(void) /* the pages there are (the tiles not hidden; the picker greys out the others) */
{
    int n = 0;
    for (int t = 0; t < TILE_COUNT; t++) n += !lv_obj_is_hidden(lv_obj_get_child(tv(), t));
    return n;
}
#endif

/* The gaming tab: CS2 in its menu, in a match, after it (its last match, also one left early); Dota in its menu, early,
 * mid (Roshan from an event, the Aegis), a tapped window, paused, hero selection, after it; large white text; the
 * clock running on its own; the Roshan tap; malformed lines. */
static void gaming_test(void)
{
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    feed(S_REAL);
    lv_obj_t *g = gaming();
    contrast_check(g);
    feed("G none"); run(1000);
    tile(TILE_WEATHER);
    assert(lv_obj_is_hidden(g) && pages_shown() == 5);
    shot("y0_no_game_no_tab");
    feed("G cs2"); run(1000);
    assert(!lv_obj_is_hidden(g) && pages_shown() == 6 && active_tile() == TILE_GAMING); /* appeared, slid there */
    want(g, "CS2: in menu", NULL);
    shot("y1_gaming_cs2_menu");
    feed(C_LIVE); run(100);
    want(g, "de_mirage", "25:34", "Competitive", "CT (you)", "T", "7", "5", "Loss bonus", "$1400", "$2400", "K / D / A",
         "12/8/3", "MVPs", "2", "Score", "31", "Headshots", "50 %", NULL);
    assert(!shows_text(g, "CS2: in menu"));
    shot("y2_gaming_cs2_live");
    grey_only("CS2 live");
    contrast_check(g);
    run(5000);
    want(g, "25:39", NULL); /* the match clock runs on */
    feed("C{\"map\":\"de_ancient\",\"mo\":\"Competitive\",\"ph\":\"warmup\",\"side\":\"T\",\"ser\":[1,0,2],\"k\":[0,0,0]}"); run(100);
    want(g, "de_ancient", "Competitive, warmup, maps 1 : 0 of Bo3", "T (you)", "--", NULL);
    feed("C{}"); run(100);
    want(g, "CS2: in menu", NULL); /* no match seen yet */
    feed(L_BOTH); run(100);
    want(g, "Last match, CS2 Competitive", "de_mirage", "Win", "Ended 14.11.2026 20:12 after 45:10", "Rounds", "13 : 9",
         "21/15/4", "3", "48 %", "61", NULL);
    shot("y3_gaming_cs2_last_match");
    contrast_check(g);
    feed("L{\"m\":[{\"g\":\"cs2\",\"n\":\"de_nuke\",\"mo\":\"Wingman\",\"sc\":[3,3],\"r\":\"left\",\"k\":[4,6,1],\"mvp\":0,"
         "\"d\":600,\"at\":\"14.11.2026 22:05\"}]}");
    run(100);
    want(g, "Last match, CS2 Wingman", "de_nuke", "Left", "3 : 3", "4/6/1", "Ended 14.11.2026 22:05 after 10:00", NULL);
    shot("y4_gaming_cs2_left_early");

    /* Dota. */
    feed("G dota"); run(100);
    want(g, "Dota 2: in menu", NULL); /* no D yet, no Dota match in L */
    shot("y5_gaming_dota_menu");
    feed_dota_stats(130, D_EARLY); run(100);
    /* every timer in its own slot, in the toml's order */
    want(g, "2:10", "Night in", "2:50", "Power", "3:50", "Bounty", "0:50", "Wisdom", "4:50", "Lotus", "Stack", "0:43",
         "Neutral T1", "Tormentor", "17:50", "Roshan", "alive", "Killed", "Aegis", "\xE2\x80\x93", "K / D / A", "7/2/11",
         "GPM / XPM", "512/604", "Net worth", "12.4k", NULL);
    assert(!shows_text(g, "Dota 2: in menu") && !shows_text(g, "143/12") && !shows_text(g, "23.4k")); /* summary only */
    lv_obj_t *power = find_text(g, "Power"), *torm = find_text(g, "Tormentor");
    shot("y6_gaming_dota_early");
    grey_only("Dota early");
    contrast_check(g);
    run(5000);
    want(g, "2:15", "2:45", "0:38", "0:45", NULL); /* the clock and the countdowns run on */
    sim_tx_log[0] = 0;
    tap_text("Killed");
    assert(strstr(sim_tx_log, "CMD rosh\n"));
    feed_dota_stats(1421, D_MID); run(100); /* 23:41: a Roshan kill event at 23:20, the Aegis at 23:24 */
    want(g, "23:41", "Stack", "0:12", "Power", "0:19", "Bounty", "Neutral T3", "1:19", "Tormentor", "\xE2\x80\x93", "Roshan",
         "7:39 \xE2\x80\x93 10:39", "Aegis", "4:43", NULL);
    assert(!shows_text(g, "Killed"));
    assert((lv_color_to_u32(lv_obj_get_style_text_color(find_text(g, "0:12"), 0)) & 0xffffff) == 0xffcc66); /* amber */
    assert((lv_color_to_u32(lv_obj_get_style_text_color(find_text(g, "1:19"), 0)) & 0xffffff) == 0xe0e0e0);
    assert(find_text(g, "Power") == power && find_text(g, "Tormentor") == torm); /* the slots never moved */
    lv_area_t pa, ta;
    lv_obj_get_coords(power, &pa);
    lv_obj_get_coords(torm, &ta);
    assert(pa.y1 < ta.y1); /* Power above Tormentor, as in the toml, though Tormentor is done and Power not */
    shot("y7_gaming_dota_mid");
    lv_obj_invalidate(lv_screen_active()); lv_refr_now(NULL);
    printf("gaming tab, Dota mid game: %d pixels neither grey nor the countdown amber\n", not_grey_or_amber());
    assert(not_grey_or_amber() == 0);
    run(12000);
    want(g, "23:53", "0:00", NULL); /* the stack second */
    feed("D{\"st\":\"game\",\"c\":1440,\"p\":1,\"dn\":[1,1500],\"t\":[[\"Power\",1440]],\"ro\":[3,1880,2060]}");
    run(5000);
    want(g, "24:00", "Paused", NULL);
    feed("D{\"st\":\"game\",\"c\":1440,\"p\":0,\"dn\":[1,1500],\"t\":[[\"Power\",1560]],\"ro\":[3,1880,2060]}");
    run(2100);
    want(g, "24:02", "Night in", "0:58", NULL);
    feed_dota_stats(1500, ",\"dn\":[0,1800],\"t\":[[\"Power\",1560],[\"Bounty\",1620],[\"Stack\",1553]],\"ro\":[4,1980,2160],\"ae\":1800");
    run(100);
    want(g, "8:00 \xE2\x80\x93 11:00", "Aegis", "5:00", "Clear", "Day in", NULL);
    shot("y8_gaming_dota_rosh_tapped");
    sim_tx_log[0] = 0;
    tap_text("Clear");
    assert(strstr(sim_tx_log, "CMD rosh\n"));
    feed("D{\"st\":\"pick\",\"c\":0,\"p\":0}"); run(100);
    want(g, "Hero selection", "0:00", NULL);
    contrast_check(g);
    feed("D{\"st\":\"pre\",\"c\":-75,\"p\":0,\"dn\":[1,300],\"t\":[[\"Bounty\",0]],\"ro\":[5]}"); run(100);
    want(g, "-1:15", "Bounty", "1:15", NULL);
    feed(L_BOTH); /* the host's L after the match ended */
    feed("D{\"st\":\"post\",\"c\":2412,\"p\":0}"); run(100);
    want(g, "Last match, Dota 2", "Anti-Mage", "Win", "Ended 14.11.2026 21:43 after 40:12", "7/2/11", "512/604", "143/12",
         "12.4k", "Damage dealt", "23.4k", "Healing", "1200", NULL);
    shot("y9_gaming_dota_last_match");
    grey_only("Dota last match");
    contrast_check(g);
    feed("L{\"m\":[{\"g\":\"dota\",\"n\":\"Io\",\"r\":\"left\",\"k\":[0,1,2],\"d\":300,\"at\":\"14.11.2026 22:30\"}]}"); run(100);
    want(g, "Io", "Left", "0/1/2", "--", "Ended 14.11.2026 22:30 after 5:00", NULL);
    assert(!shows_text(g, "Damage dealt")); /* only what the game sent */
    shot("y10_gaming_dota_left_early");
    feed("D{}"); run(100);
    want(g, "Io", NULL); /* back in the menu: the last match stays */

    /* Malformed lines: ERR, nothing breaks. */
    sim_tx_log[0] = 0;
    feed("D"); feed("Dnope"); feed("D[1]"); feed("G"); feed("G chess"); feed("Lnope"); feed("L{\"m\":7}"); feed("Cnope");
    feed("C[2]");
    feed("D{\"st\":5,\"c\":\"x\",\"t\":{\"a\":1},\"ro\":\"up\",\"k\":[1],\"g\":null}");
    feed("C{\"sc\":\"x\",\"side\":4,\"lb\":[\"a\"],\"k\":7,\"ser\":[1]}");
    run(100);
    printf("malformed gaming lines -> %s", sim_tx_log);
    assert(count("ERR json") == 6 && count("ERR game") == 2);
    feed("G none"); run(1000);
    assert(lv_obj_is_hidden(g) && active_tile() != TILE_GAMING);
    printf("gaming tab ok\n");
}

/* "Game auto-switch" (default on) and the tab coming and going with the game client: CS2 starting slides there; a
 * match ending stays; the client going away slides back and hides the tab; a swipe away sticks; a bomb comes and goes;
 * a Dota match going in progress; off, nothing slides in (and a tab that goes from under the owner still slides out);
 * 500 appear/hide cycles leave the heap as it was. */
static void auto_switch_test(void)
{
    assert(setting_get(SET_GAMESW) == 1);
    setting_set(SET_HOME, 0);
    lv_obj_t *g = gaming();
    feed("G none"); feed(S_REAL);
    run(1000);
    tile(TILE_STATS);
    assert(lv_obj_is_hidden(g) && pages_shown() == 5);
#if NAV_SLIDE
    feed("G cs2 de_mirage"); run(100); /* CS2 starts: the tab appears and the panel slides there, not a jump */
    int x = lv_obj_get_scroll_x(tv());
    assert(x > TILE_STATS * 480 && x < TILE_GAMING * 480 && pages_shown() == 6);
    shot("z0_auto_switch_sliding");
    run(900); assert(active_tile() == TILE_GAMING && lv_obj_get_scroll_x(tv()) == TILE_GAMING * 480);
#else
    feed("G cs2 de_mirage"); /* CS2 starts: the tab appears and the panel cuts there at once (0.5.0-rc8: no slide) */
    assert(active_tile() == TILE_GAMING && lv_obj_get_scroll_x(tv()) == TILE_GAMING * 480 && pages_shown() == 6);
    run(100);
    shot("z0_auto_switch_cut");
    run(900); assert(active_tile() == TILE_GAMING);
#endif
    feed("G cs2 de_mirage"); feed("G cs2 de_dust2"); run(1000); assert(active_tile() == TILE_GAMING);
    feed(C_LIVE); feed("C{}"); run(1000); assert(active_tile() == TILE_GAMING); /* the match ended: stay */
#if NAV_SLIDE
    feed("G none"); run(100);
    assert(!lv_obj_is_hidden(g)); /* sliding back first */
    run(900); assert(active_tile() == TILE_STATS && lv_obj_is_hidden(g) && pages_shown() == 5);
#else
    feed("G none"); /* back where the switch came from, the tab hidden, at once (hide_pending, re-entrant) */
    assert(active_tile() == TILE_STATS && lv_obj_is_hidden(g) && pages_shown() == 5);
    run(1000);
#endif
    tile(TILE_WEATHER);
    swipe(400, 80, 200); assert(active_tile() == TILE_WEATHER); /* nothing past the weather tile */
    printf("auto-switch: in, stay at the match's end, out with the client\n");

    /* No yanking: swiped away mid-game, it stays away; the client going away just hides the tab. */
    feed("G cs2 de_mirage"); run(1000); assert(active_tile() == TILE_GAMING);
    swipe(80, 400, 200); assert(active_tile() == TILE_WEATHER);
    for (int i = 0; i < 5; i++) { feed("G cs2 de_mirage"); feed(C_LIVE); feed(S_REAL); run(1000); }
    assert(active_tile() == TILE_WEATHER);
    feed("G none"); run(1000); assert(active_tile() == TILE_WEATHER && lv_obj_is_hidden(g));
    printf("auto-switch: a swipe away sticks\n");

    /* A bomb planted while elsewhere brings it into view; its end takes the panel back. */
    feed("G cs2 de_mirage"); run(1000); assert(active_tile() == TILE_GAMING);
    tile(TILE_CLOCK);
    feed("B planted 0 40000 150 1"); run(1000);
    assert(active_tile() == TILE_GAMING && bomb_shown());
    shot("z1_auto_switch_bomb");
    feed("B planted 120 40000 150 1"); run(100); assert(active_tile() == TILE_GAMING); /* a re-sync moves nothing */
    feed("B clear defused"); run(2800); assert(active_tile() == TILE_GAMING && bomb_shown());
    run(1200); assert(!bomb_shown() && active_tile() == TILE_CLOCK);
    feed("G none"); run(1000); assert(active_tile() == TILE_CLOCK && lv_obj_is_hidden(g)); /* gone while elsewhere */
    printf("auto-switch: bomb in and out ok\n");

    /* Dota (0.5.0-rc6): the client connecting slides there, as CS2; the match going in progress changes nothing then;
     * its end stays, the client's end returns. */
    tile(TILE_CONTROLS);
    feed("G dota"); feed("D{}"); run(1000);
    assert(active_tile() == TILE_GAMING && !lv_obj_is_hidden(g) && pages_shown() == 6);
    feed("D{\"st\":\"pick\",\"c\":0,\"p\":0}"); run(1000); assert(active_tile() == TILE_GAMING);
    feed("D{\"st\":\"pre\",\"c\":-60,\"p\":0}"); run(1000); assert(active_tile() == TILE_GAMING);
    feed_dota(0, ""); run(1000); assert(active_tile() == TILE_GAMING);
    feed_dota(1, ""); run(1000); assert(active_tile() == TILE_GAMING);
    feed("D{\"st\":\"post\",\"c\":2400,\"p\":0}"); run(1000); assert(active_tile() == TILE_GAMING);
    feed("D{}"); run(1000); assert(active_tile() == TILE_GAMING);
    feed("G none"); run(1000); assert(active_tile() == TILE_CONTROLS && lv_obj_is_hidden(g));
    /* Swiped away in the menu: it stays away until the match goes in progress, which slides there again. */
    feed("G dota"); feed("D{}"); run(1000); assert(active_tile() == TILE_GAMING);
    swipe(80, 400, 200); assert(active_tile() == TILE_WEATHER);
    feed("D{\"st\":\"pick\",\"c\":0,\"p\":0}"); run(1000); assert(active_tile() == TILE_WEATHER);
    feed_dota(0, ""); run(1000); assert(active_tile() == TILE_GAMING);
    feed("G none"); run(1000); assert(active_tile() == TILE_WEATHER && lv_obj_is_hidden(g));
    printf("auto-switch: Dota connect and match ok\n");

    /* Off: nothing slides in; the tab still comes and goes, and slides the owner out (to weather) when it goes. */
    tile(TILE_SETTINGS);
    toggle(GAMESW_CARD_Y, 120);
    assert(setting_get(SET_GAMESW) == 0);
    feed("G cs2 de_mirage"); run(1000); assert(active_tile() == TILE_SETTINGS && !lv_obj_is_hidden(g));
    feed("B planted 0 40000 150 1"); run(1000); assert(active_tile() == TILE_SETTINGS && bomb_shown());
    feed("B clear over"); run(4000);
    tile(TILE_GAMING);
    feed("G none"); run(1000); assert(active_tile() == TILE_WEATHER && lv_obj_is_hidden(g));
    tile(TILE_SETTINGS);
    toggle(GAMESW_CARD_Y, 120);
    assert(setting_get(SET_GAMESW) == 1);
    run(1600); assert(!strcmp(sim_nvs_str("gamesw"), "1"));
    printf("auto-switch: off ok\n");

    /* 500 cycles of a client coming (the tab appears, the panel slides there) and going (back, hidden): the heap is
     * where it was. */
    tile(TILE_STATS);
    feed("G cs2 de_mirage"); run(1000); feed("G none"); run(1000); /* one first: any lazy allocation happens here */
    long small0 = live_small, big0 = live_big;
    for (int i = 0; i < 500; i++) {
        feed("G cs2 de_mirage"); feed(C_LIVE); run(1000);
        assert(active_tile() == TILE_GAMING);
        feed("C{}"); feed("G none"); run(1000);
        assert(active_tile() == TILE_STATS && lv_obj_is_hidden(g));
    }
    printf("500 appear/hide cycles: heap %+ld bytes in blocks < 16 KB (internal RAM first), %+ld in larger ones\n",
           live_small - small0, live_big - big0);
    assert(labs(live_small - small0) <= 64 && live_big == big0);
    printf("game auto-switch ok\n");
}

/* The top bar's connection health (0.5.0-rc4, `N`) on the stats tile: absent (no N yet, as with an older host: the link
 * dot instead), fine, amber, red and offline, each rendered; the thresholds; malformed lines; the dot again while the
 * link is stale. Runs after every other test (from layout_sweep()): the panel keeps an N until it reboots. */
static lv_obj_t *tile_bar(void) /* the active tile's top bar (rc5: each tile's first child; time, then the slots) */
{
    return lv_obj_get_child(lv_tileview_get_tile_active(tv()), 0);
}

static lv_obj_t *bar_slots(int i) /* ui_bar.c's slots in build order: rates, pill, dot, ping, date, mic */
{
    return lv_obj_get_child(lv_obj_get_child(tile_bar(), 1), i);
}

/* rc5: every bar instance gets every update, but one on a tile off the screen must not invalidate anything (LVGL's
 * lv_inv_area, wrapped: Makefile COSTWRAP). On the stats tile all invalidation lies inside its own bar; on the clock
 * tile (no ping slot, every full bar off the screen) an N line invalidates nothing at all. */
static bool inv_log;
static int n_inv;
static lv_area_t inv_areas[64];
void __real_lv_inv_area(lv_display_t *disp, const lv_area_t *area_p);
void __wrap_lv_inv_area(lv_display_t *disp, const lv_area_t *area_p)
{
    if (inv_log && n_inv < 64) inv_areas[n_inv++] = area_p ? *area_p : (lv_area_t){0, 0, 479, 479};
    __real_lv_inv_area(disp, area_p);
}

static void bar_invalidation_test(void)
{
    tile(TILE_STATS); feed(S_REAL); run(300);
    lv_area_t bar;
    lv_obj_get_coords(tile_bar(), &bar);
    assert(bar.x1 == 0 && bar.y1 == 0 && bar.x2 == 479 && bar.y2 == 40 - 1); /* BAR_H */
    inv_log = true; n_inv = 0;
    feed("N 47 3"); feed("N 151 12");
    ui_mic_badge(true); ui_mic_badge(false);
    inv_log = false;
    int on_stats = n_inv;
    for (int i = 0; i < n_inv; i++) assert(lv_area_is_in(&inv_areas[i], &bar, 0));
    run(300);
    tile(TILE_CLOCK);
    inv_log = true; n_inv = 0;
    feed("N 52 0"); run(100);
    inv_log = false;
    printf("bar invalidation: stats tile %d areas, all inside its bar; clock tile %d after an N line\n", on_stats, n_inv);
    assert(on_stats > 0 && n_inv == 0);
}

static void ping_expect(const char *rtt, const char *loss, uint32_t color)
{
    lv_obj_t *ping = bar_slots(3), *r = lv_obj_get_child(ping, 0), *l = lv_obj_get_child(ping, 1);
    assert(!lv_obj_has_flag(ping, LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(bar_slots(2), LV_OBJ_FLAG_HIDDEN));
    assert(!strcmp(lv_label_get_text(r), rtt) && (lv_color_to_u32(lv_obj_get_style_text_color(r, 0)) & 0xffffff) == color);
    assert(lv_obj_has_flag(l, LV_OBJ_FLAG_HIDDEN) == (loss == NULL));
    if (loss) assert(!strcmp(lv_label_get_text(l), loss) && (lv_color_to_u32(lv_obj_get_style_text_color(l, 0)) & 0xffffff) == color);
}

static void ping_test(void)
{
    enum { WHITE = 0xffffff, AMBER = 0xffcc66, RED = 0xff6666 }; /* ui_priv.h: C_WHITE, T_WARM, T_HOT */
    static const struct { const char *line, *rtt, *loss; uint32_t color; } cases[] = {
        {"N 23 0", "23 ms", NULL, WHITE},         {"N 80 0", "80 ms", NULL, WHITE},
        {"N 81 0", "81 ms", NULL, AMBER},          {"N 150 0", "150 ms", NULL, AMBER},
        {"N 151 0", "151 ms", NULL, RED},         {"N 23 1", "23 ms", "1% loss", WHITE},
        {"N 23 2", "23 ms", "2% loss", AMBER},     {"N 23 9", "23 ms", "9% loss", AMBER},
        {"N 23 10", "23 ms", "10% loss", RED},    {"N 1234 0", "999 ms", NULL, RED},
        {"N off", "offline", NULL, RED},          {"N 0 100", "0 ms", "100% loss", RED},
    };
    tile(TILE_STATS); feed(S_REAL); run(300);
    assert(lv_obj_has_flag(bar_slots(3), LV_OBJ_FLAG_HIDDEN) && !lv_obj_has_flag(bar_slots(2), LV_OBJ_FLAG_HIDDEN));
    shot("w0_bar_ping_absent");
    bar_invalidation_test();
    tile(TILE_STATS); feed("N off"); feed(S_REAL); run(300);
    assert(lv_obj_has_flag(bar_slots(3), LV_OBJ_FLAG_HIDDEN) == false);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        feed(cases[i].line); run(100);
        ping_expect(cases[i].rtt, cases[i].loss, cases[i].color);
    }
    feed("N 23 0"); run(300); ping_expect("23 ms", NULL, WHITE); shot("w1_bar_ping_fine");
    feed("N 95 3"); run(300); ping_expect("95 ms", "3% loss", AMBER); shot("w2_bar_ping_amber");
    feed("N 180 13"); run(300); ping_expect("180 ms", "13% loss", RED); shot("w3_bar_ping_red");
    feed("N off"); run(300); ping_expect("offline", NULL, RED); shot("w4_bar_ping_offline");
    sim_tx_log[0] = 0;
    static const char *bad[] = {"N", "N 23", "N x 0", "N 23 101", "N -5 0", "N 23 -1", "N 23 0 7", "N offline", "N off 3"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) feed(bad[i]);
    run(100);
    assert(count("ERR net") == (int)(sizeof bad / sizeof bad[0]));
    ping_expect("offline", NULL, RED); /* unchanged */
    feed("N 23 0"); run(6000); /* no S: stale, the pill and the dimmed dot instead */
    assert(lv_obj_has_flag(bar_slots(3), LV_OBJ_FLAG_HIDDEN) && !lv_obj_has_flag(bar_slots(2), LV_OBJ_FLAG_HIDDEN));
    feed(S_REAL); run(300);
    ping_expect("23 ms", NULL, WHITE);
    printf("connection health ok\n");
}

#include "sweep.c"

/* Draw cost per frame (0.5.0-rc5), `SIM_DRAWCOST=1 ./sim2`: what LVGL's software renderer executes for one full frame
 * of each tile at rest and of each swipe between neighbours (25/50/75 %), with the same feed for every build. The
 * renderer's entry points are wrapped (Makefile: --wrap=lv_draw_sw_*), so each draw task is counted with the pixels
 * it covers inside its clip, and timed on the host; a layer that needs its own buffer (an ARGB8888 intermediate:
 * opacity, transforms) is counted when that buffer is allocated. Host times are relative only: the panel is PSRAM-bound,
 * but rounded-corner masks, arcs and layer blends cost CPU on both. Frames repeat COST_REPS times; numbers are per
 * frame. */
#include "src/draw/lv_draw_private.h"
#include "src/draw/sw/lv_draw_sw.h"
enum { K_FILL, K_FILL_R, K_BORDER_R, K_SHADOW, K_LABEL, K_LETTER, K_IMAGE, K_ARC, K_LAYER, K_MASK, K_TRI, K_N };
static const char *const k_name[K_N] = {"fill", "fill-round", "border-round", "shadow", "label", "letter",
                                        "image", "arc", "layer-blend", "mask", "triangle"};
static struct { long n, px; double us; } kc[K_N];
static long layer_allocs, layer_bytes;
static bool cost_on;
static double now_real_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3; }
static long masked_px; /* rounded fills and borders: the corner rows LVGL blends through a mask, over their full width */
static bool cost_list;  /* SIM_DRAWCOST=2: each rounded fill and border of a rest frame */
static void cost_add(int k, lv_draw_task_t *t, const lv_area_t *a, double us)
{
    lv_area_t c;
    kc[k].n++;
    kc[k].px += a != NULL && lv_area_intersect(&c, a, &t->clip_area) ? lv_area_get_size(&c) : 0;
    kc[k].us += us;
    if ((k == K_FILL_R || k == K_BORDER_R) && a != NULL && lv_area_intersect(&c, a, &t->clip_area)) {
        int32_t r = k == K_FILL_R ? ((lv_draw_fill_dsc_t *)t->draw_dsc)->radius : ((lv_draw_border_dsc_t *)t->draw_dsc)->radius;
        int32_t h = lv_area_get_height(a), w = lv_area_get_width(a);
        r = LV_MIN(r, LV_MIN(w, h) / 2);
        long rows = 0;
        for (int32_t y = c.y1; y <= c.y2; y++) rows += y < a->y1 + r || y > a->y2 - r;
        masked_px += rows * lv_area_get_width(&c);
        if (cost_list) {
            lv_obj_t *o = ((lv_draw_dsc_base_t *)t->draw_dsc)->obj;
            printf("    %s r=%d %dx%d at %d,%d masked %ld px (obj %p parent %dx%d)\n", k == K_FILL_R ? "fill  " : "border",
                   (int)r, (int)w, (int)h, (int)a->x1, (int)a->y1, rows * lv_area_get_width(&c), (void *)o,
                   o && lv_obj_get_parent(o) ? (int)lv_obj_get_width(lv_obj_get_parent(o)) : 0,
                   o && lv_obj_get_parent(o) ? (int)lv_obj_get_height(lv_obj_get_parent(o)) : 0);
        }
    }
}
#define COST_WRAP(fn, T, K)                                                                                      \
    void __real_##fn(lv_draw_task_t *t, T d, const lv_area_t *a);                                                \
    void __wrap_##fn(lv_draw_task_t *t, T d, const lv_area_t *a)                                                 \
    {                                                                                                            \
        if (!cost_on) { __real_##fn(t, d, a); return; }                                                          \
        double t0 = now_real_us();                                                                               \
        __real_##fn(t, d, a);                                                                                    \
        cost_add(K, t, a, now_real_us() - t0);                                                                   \
    }
COST_WRAP(lv_draw_sw_fill, lv_draw_fill_dsc_t *, d->radius > 0 ? K_FILL_R : K_FILL)
COST_WRAP(lv_draw_sw_border, const lv_draw_border_dsc_t *, K_BORDER_R) /* every border here is a rounded card's */
COST_WRAP(lv_draw_sw_box_shadow, const lv_draw_box_shadow_dsc_t *, K_SHADOW)
COST_WRAP(lv_draw_sw_label, const lv_draw_label_dsc_t *, K_LABEL)
COST_WRAP(lv_draw_sw_letter, const lv_draw_letter_dsc_t *, K_LETTER)
COST_WRAP(lv_draw_sw_image, const lv_draw_image_dsc_t *, K_IMAGE)
COST_WRAP(lv_draw_sw_arc, const lv_draw_arc_dsc_t *, K_ARC)
COST_WRAP(lv_draw_sw_layer, const lv_draw_image_dsc_t *, K_LAYER)
void __real_lv_draw_sw_mask_rect(lv_draw_task_t *t, const lv_draw_mask_rect_dsc_t *d);
void __wrap_lv_draw_sw_mask_rect(lv_draw_task_t *t, const lv_draw_mask_rect_dsc_t *d)
{
    double t0 = cost_on ? now_real_us() : 0;
    __real_lv_draw_sw_mask_rect(t, d);
    if (cost_on) cost_add(K_MASK, t, &t->area, now_real_us() - t0);
}
void __real_lv_draw_sw_triangle(lv_draw_task_t *t, const lv_draw_triangle_dsc_t *d);
void __wrap_lv_draw_sw_triangle(lv_draw_task_t *t, const lv_draw_triangle_dsc_t *d)
{
    double t0 = cost_on ? now_real_us() : 0;
    __real_lv_draw_sw_triangle(t, d);
    if (cost_on) cost_add(K_TRI, t, &t->area, now_real_us() - t0);
}
void *__real_lv_draw_layer_alloc_buf(lv_layer_t *layer);
void *__wrap_lv_draw_layer_alloc_buf(lv_layer_t *layer)
{
    bool fresh = layer->draw_buf == NULL;
    void *b = __real_lv_draw_layer_alloc_buf(layer);
    if (cost_on && fresh && layer->draw_buf != NULL) {
        layer_allocs++;
        layer_bytes += (long)layer->draw_buf->data_size;
    }
    return b;
}

#define COST_REPS 40
static void cost_frame(const char *what)
{
    memset(kc, 0, sizeof kc);
    layer_allocs = layer_bytes = masked_px = 0;
    if (cost_list && !strncmp(what, "rest", 4)) {
        printf("  %s:\n", what);
        cost_on = true;
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(NULL);
        memset(kc, 0, sizeof kc);
        masked_px = 0;
    }
    bool list = cost_list;
    cost_list = false;
    cost_on = true;
    double t0 = now_real_us();
    for (int i = 0; i < COST_REPS; i++) {
        lv_obj_invalidate(lv_screen_active()); /* a swipe redraws the whole screen every frame */
        lv_refr_now(NULL);
    }
    double total = (now_real_us() - t0) / COST_REPS;
    cost_on = false;
    cost_list = list;
    long tasks = 0;
    for (int k = 0; k < K_N; k++) tasks += kc[k].n;
    printf("cost %-30s tasks %3ld  rounded %2ld  masked-rows %6ld px  arcs %ld/%5ld px  layers %ld/%ld KB  host %6.1f us |",
           what, tasks / COST_REPS, (kc[K_FILL_R].n + kc[K_BORDER_R].n) / COST_REPS, masked_px / COST_REPS,
           kc[K_ARC].n / COST_REPS, kc[K_ARC].px / COST_REPS, layer_allocs / COST_REPS, layer_bytes / COST_REPS / 1024, total);
    for (int k = 0; k < K_N; k++)
        if (kc[k].n) printf(" %s %ld/%ldpx/%.1fus", k_name[k], kc[k].n / COST_REPS, kc[k].px / COST_REPS, kc[k].us / COST_REPS);
    printf("\n");
}

static void draw_cost(void)
{
    static const char *names[] = {"settings", "controls", "clock", "stats", "weather", "gaming"};
    char what[64];
    cost_list = !strcmp(getenv("SIM_DRAWCOST"), "2");
    for (int t = 0; t < TILE_COUNT; t++) {
        tile(t);
        snprintf(what, sizeof what, "rest %s", names[t]);
        cost_frame(what);
    }
    for (int t = 0; t + 1 < TILE_COUNT; t++)
        for (int q = 1; q <= 3; q++) {
            tile(t);
            lv_obj_scroll_to_x(tv(), t * 480 + 480 * q / 4, LV_ANIM_OFF);
            snprintf(what, sizeof what, "swipe %s>%s %d%%", names[t], names[t + 1], q * 25);
            cost_frame(what);
        }
    tile(TILE_STATS);
    lv_obj_scroll_to_x(tv(), TILE_STATS * 480, LV_ANIM_OFF);
}

int main(void)
{
    /* As app_main: backlight dark, then the stored brightness, before the UI builds the slider. */
    const char *seed = getenv("SIM_BRIGHT");
    if (seed) kv_set("bright", seed);
    bl_dark(); /* main.c: the pin low before the panel starts, LEDC after it */
    assert(sim_gpio38 == 0);
    bl_init();
    assert(!bl_timer_running()); /* nothing to fade yet */
    printf("backlight: LEDC %lu Hz, %d-bit\n", (unsigned long)ledc_get_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0), sim_ledc_bits);
    assert(sim_duty == 0 && sim_ledc_freq == 25000 && sim_ledc_bits == 10);
    settings_init();
    assert(seed || setting_get(SET_BRIGHT) == BRIGHT_DEFAULT); /* nothing stored: 50 % */
    lv_init();
    lv_tick_set_cb(tick_cb);
    lv_display_t *d = lv_display_create(480, 480);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(d, drawbuf, NULL, sizeof(drawbuf), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(d, flush);
    lv_display_set_theme(d, lv_theme_default_init(d, lv_color_hex(0xe8e8e8), lv_color_hex(0x888888), true, LV_FONT_DEFAULT));
    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, touch_read);
    long small0 = live_small, big0 = live_big;
    counting = true;
    ui_create();
    counting = false;
    link_start();
    counting = true;
    run(150); /* main.c: vTaskDelay(150) for the first frame, still dark */
    counting = false;
    printf("UI heap (ui_create + first frame, %d-bit host): allocated %zu blocks < 16 KB = %zu bytes, %zu >= 16 KB = %zu bytes;"
           " live after the first frame: %ld bytes in blocks < 16 KB (internal RAM first), %ld in larger ones (PSRAM)\n",
           (int)sizeof(void *) * 8, small_n, small_bytes, big_n, big_bytes, live_small - small0, live_big - big0);
    assert(sim_duty == 0);
    duty_n = 0;
    bl_set(setting_get(SET_BRIGHT), 300); /* main.c: fade in */
    run(500);
    printf("boot fade-in to %d %%: %d ms\n", setting_get(SET_BRIGHT), fade_ms(+1));
    at_level(setting_get(SET_BRIGHT));
    assert(!bl_timer_running()); /* steady: the fade timer is off */
    if (seed) {
        tile(TILE_SETTINGS);
        shot("n_settings_boot_stored");
        return 0;
    }
    if (getenv("SIM_DRAWCOST")) { /* the same feed for every build: see draw_cost() */
        feed("T1794573070");
        feed(S_REAL); feed(W_REAL);
        feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
        media_t cm = {.present = true, .playing = true, .pos = 482, .len = 640};
        strcpy(cm.title, "How SCP: Containment Breach Made So Much Out of So Little");
        strcpy(cm.artist, "Clixlux"); strcpy(cm.player, "firefox"); strcpy(cm.art, "871db7b8");
        ui_show_media(&cm);
        FILE *cf = fopen(ART, "rb"); static uint8_t cimg[96 * 96 * 2];
        if (cf) { fread(cimg, 1, sizeof cimg, cf); fclose(cf); ui_show_art("871db7b8", 96, 96, cimg); }
        feed("N 23 0");
        char dx[600];
        snprintf(dx, sizeof dx, "%s%s", D_MID, D_STATS);
        feed("G dota"); feed_dota(1421, dx);
        run(1500);
        feed(S_REAL); run(500);
        draw_cost();
        return 0;
    }
    threads_parse_test();
    printf("baud %d, first tx (READY) at %d\n", sim_baud, sim_first_tx_baud);
    assert(sim_baud == 460800 && sim_first_tx_baud == 460800);
    assert(!strncmp(sim_tx_log, "READY dash 0.5.0-sim heap int=", 30));
    run(200);
    assert(active_tile() == TILE_CLOCK); /* boots on the clock */
    shot("a0_clock_unsynced");
    assert(!strcmp(info_text(INFO_LINK), "no data since boot") && !strcmp(info_text(INFO_FW), "0.5.0-sim") &&
           !strcmp(info_text(INFO_RST), "POWERON"));
    tile(TILE_SETTINGS); shot("p0_settings_boot"); tile(TILE_CLOCK);
    feed("T1794573070");
    run(1000);
    shot("a_clock_nomedia");
    media_t m = {.present = true, .playing = true, .pos = 482, .len = 640};
    strcpy(m.title, "How SCP: Containment Breach Made So Much Out of So Little");
    strcpy(m.artist, "Clixlux"); strcpy(m.player, "firefox"); strcpy(m.art, "871db7b8");
    ui_show_media(&m); run(300);
    FILE *af = fopen(ART, "rb"); static uint8_t img[96 * 96 * 2]; if (af) { fread(img, 1, sizeof img, af); fclose(af); ui_show_art("871db7b8", 96, 96, img); }
    run(600);
    shot("b_clock_media");

    /* Controls before any X, weather before any W. */
    tile(TILE_CONTROLS); shot("f_controls_waiting");
    tap(240, 140); assert(!strstr(sim_tx_log, "CMD")); /* no X yet: taps do nothing */
    tile(TILE_WEATHER); shot("h_weather_waiting");

    /* Stats with the real sample (8 drives). */
    feed(S_REAL); tile(TILE_STATS); run(800); shot("c_stats_real");

    /* X: FiiO + mic live. */
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    tile(TILE_CONTROLS); shot("g_controls_fiio_live");
    tx = 240; ty = 140; tdown = true; run(100); shot("g1_controls_out_pressed"); tdown = false; run(50);
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}"); run(300);
    /* Tap the output card: CMD out + optimistic flip to Onboard. */
    tap(240, 140); printf("tap out -> %s", sim_tx_log); assert(strstr(sim_tx_log, "CMD out"));
    run(300); shot("g2_controls_after_out_tap");
    /* Tap the mic card: CMD mic + optimistic mute (badge appears). */
    tap(240, 350); printf("tap mic -> %s", sim_tx_log); assert(strstr(sim_tx_log, "CMD mic"));
    run(300); shot("g3_controls_after_mic_tap");

    /* X: Onboard + mic muted (the host's confirmation). */
    feed("X{\"out\":1,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":1,\"micname\":\"HyperX SoloCast\"}");
    run(300); shot("g4_controls_onboard_muted");
    tile(TILE_CLOCK); shot("b2_clock_media_badge");
    ui_show_media(&(media_t){0}); run(800); shot("b3_clock_nomedia_badge");
    ui_show_media(&m); run(800);
    tile(TILE_STATS); feed(S_REAL); run(800); shot("c2_stats_real_badge");
    feed(S_HOT); run(800); shot("d_stats_hot_badge");
    arc_gap_test("hot sample");
    feed(S_OLD); run(800); shot("d2_stats_old_host");
    threads_render_test();

    /* Edge cases of X. */
    feed("X{\"out\":null,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":null,\"micname\":\"HyperX SoloCast\"}");
    tile(TILE_CONTROLS); shot("g5_controls_other_nomic");
    feed("X{\"out\":2,\"outs\":[\"FiiO K5 Pro\",\"Onboard\",\"HDMI / DisplayPort 2 Output\",\"USB Speakers\",\"Fifth\"],\"icons\":[\"headphones\",\"speaker\",7],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    run(300); shot("g6_controls_many_outputs");
    feed("X{}"); run(300); shot("g7_controls_empty_x");
    mic_label_test();
    audio_renders();
    ram_renders();
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0,\"micname\":\"HyperX SoloCast\"}");
    run(300);

    /* Weather. */
    feed(W_REAL); tile(TILE_WEATHER); run(300); shot("i_weather_real");
    feed(W_PROTO); run(300); shot("i2_weather_protocol_example");
    feed(W_COLD_NIGHT); run(300); shot("j_weather_cold_snow_night");
    feed("W{\"t\":null,\"c\":null,\"hr\":[[14],[null,null,null,null],5],\"dy\":[[\"Fri\"],[],[\"Sat\",3,null,2,50]]}");
    run(300); shot("j2_weather_garbage");
    feed("W{\"t\":1e30,\"fl\":-1e300,\"h\":1e9,\"w\":-5e20,\"c\":1e12,\"d\":7,\"sr\":\"99:99\",\"ss\":123,"
         "\"hr\":[[1e10,1e30,-1e30,1e30],[25,5,3,100]],\"dy\":[[\"Mon\",3,1e30,-1e30,1e30],[\"VeryLongDayName\",3,5,9,50]]}");
    run(300); shot("j3_weather_huge_numbers");
    feed(W_REAL); run(300);

    /* Malformed lines must not crash. */
    feed("X"); feed("Xnot json"); feed("W[1,2,3]"); feed("W{\"hr\":{\"a\":1},\"dy\":\"x\"}"); feed("X{\"outs\":\"FiiO\",\"icons\":null,\"out\":1e300,\"mic\":2}");
    feed("S{\"gpu\":{\"pw\":\"x\",\"pcap\":0},\"net\":[1,2]}");
    run(200);

    /* Swipes: settings <- controls <- clock -> stats -> weather, no wrap (the gaming tab comes with a game). */
    feed(S_REAL); feed(W_REAL); tile(TILE_CLOCK);
    swipe(80, 400, 200); printf("after right swipe from clock: tile %d\n", active_tile()); assert(active_tile() == TILE_CONTROLS);
    swipe(80, 400, 200); assert(active_tile() == TILE_SETTINGS);
    swipe(80, 400, 200); assert(active_tile() == TILE_SETTINGS); /* no wrap */
    assert(setting_get(SET_HOME) == 0 && setting_get(SET_SLEEP) == 1); /* ... and that swipe, over a toggle card, was no tap */
    swipe(400, 80, 200); assert(active_tile() == TILE_CONTROLS);
    swipe(400, 80, 200); assert(active_tile() == TILE_CLOCK);
    swipe(400, 80, 200); assert(active_tile() == TILE_STATS);
    swipe(400, 80, 200); assert(active_tile() == TILE_WEATHER);
    swipe(400, 80, 200); assert(active_tile() == TILE_WEATHER); /* no game: no gaming tab to swipe to */
    swipe(80, 400, 200); assert(active_tile() == TILE_STATS);
    printf("swipes ok\n");
    art_cache_test(img);
    ui_show_media(&m); run(300);
    brightness_test();
    settings_test();
    dark_test();
    ready_again_test();
    bomb_test();
    gaming_test();
    auto_switch_test();
#if !NAV_SLIDE
    nav_test();
#endif

    /* Rough host-side cost per full redraw of each tile (relative only; the device is PSRAM-bound). */
    for (int t = 0; t < TILE_COUNT; t++) {
        tile(t);
        double t0 = now_real_ms();
        for (int i = 0; i < 400; i++) { lv_obj_invalidate(lv_screen_active()); lv_refr_now(NULL); }
        printf("tile %d: %.3f ms per full redraw (host)\n", t, (now_real_ms() - t0) / 400);
    }
#if NAV_SLIDE
    /* Mid-swipe frame stats -> weather. */
    tile(TILE_STATS); feed(S_REAL);
    frames = 0; frame_ms_sum = frame_ms_max = 0;
    tx = 400; ty = 240; tdown = true; run(30);
    for (int t = 0; t <= 120; t += 15) { tx = 400 - 160 * t / 120; run(15); }
    shot("k_midswipe_stats_weather");
    tdown = false; run(700);
    printf("swipe stats->weather: %d frames, avg %.2f ms, max %.2f ms (host)\n", frames, frames ? frame_ms_sum / frames : 0, frame_ms_max);
    tile(TILE_CONTROLS);
    frames = 0; frame_ms_sum = frame_ms_max = 0;
    tx = 400; ty = 240; tdown = true; run(30);
    for (int t = 0; t <= 120; t += 15) { tx = 400 - 160 * t / 120; run(15); }
    shot("k2_midswipe_controls_clock");
    tdown = false; run(700);
    printf("swipe controls->clock: %d frames, avg %.2f ms, max %.2f ms (host)\n", frames, frames ? frame_ms_sum / frames : 0, frame_ms_max);
#endif

    tile(TILE_STATS); feed(S_REAL); run(6000); shot("e_stats_stale");

    /* Clock tile redraw areas: only the colon each second, the minute digits at :00 (partial mode). */
    lv_display_set_render_mode(d, LV_DISPLAY_RENDER_MODE_PARTIAL);
    ui_show_media(&(media_t){0}); tile(TILE_CLOCK); run(1000);
    while ((base + now_ms / 1000) % 60 != 57) run(5);
    printf("clock redraws over 4 s across a minute change (media hidden):\n");
    log_flush = true; run(4000); log_flush = false;
    lv_display_set_render_mode(d, LV_DISPLAY_RENDER_MODE_FULL);
    int bad = layout_sweep();
    if (bad) {
        printf("layout sweep: %d failures\n", bad);
        return 1;
    }
    frame_stats_test();
    printf("done\n");
    return 0;
}
