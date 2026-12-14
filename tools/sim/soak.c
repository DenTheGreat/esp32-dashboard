/* Hours of the desk's real feed through the real UI and link.c, with the panel's internal RAM modelled, to see what
 * shrinks and fragments it over uptime. Built 32-bit (`make soak`), so pointers and structs are the ESP32-S3's size.
 *
 *   ./soak <internal_bytes> <hours> [swipe_s] [options]   internal free / largest free block / low-water every 15 min
 *   ./soak measure [options]                              how much internal RAM the UI and link take by READY
 * options, comma-separated:
 *   cjson     cJSON's allocations in PSRAM (cJSON_InitHooks with heap_caps_malloc(MALLOC_CAP_SPIRAM))
 *   uipsram   the UI built with the always-internal limit at 0 (heap_caps_malloc_extmem_enable(0) around
 *             ui_create, 16384 after), so its long-lived objects land in PSRAM and runtime allocations stay internal
 *   linkloss  the host goes silent for 12 s every 20 min (the stats tile goes stale: 40 % opacity layers)
 *   dota      a Dota 2 match on the gaming tab (0.5.0): `G dota`, then a D line every second (HP, mana, cooldowns,
 *             Roshan, death and the timers changing), `D{}` between matches for a minute every 40 min
 *
 * The model of ESP-IDF's malloc with CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=16384 (heap_caps_malloc_default):
 *   - a block under 16 KB goes to internal RAM if a free block there fits it, else to PSRAM (counted as a spill);
 *   - a block of 16 KB or more goes to PSRAM;
 *   - realloc of a block under 16 KB prefers internal, so a PSRAM block can move back in (heap_caps_realloc_default);
 *   - heap_caps_malloc(MALLOC_CAP_SPIRAM) always goes to PSRAM.
 * Internal RAM is one arena of <internal_bytes>: what the panel's heap holds for the UI and link after boot. Calibrated
 * on rc2: the UI's own footprint here (`./soak measure`) + the 42127 bytes the panel reported free at READY. Its
 * allocator is TLSF-like: 4-byte header, 4-byte alignment, 16-byte minimum block, best fit, immediate coalescing.
 * LVGL uses the C library's malloc (CONFIG_LV_USE_STDLIB_MALLOC=1), so all of LVGL goes through this model; the task
 * stacks, driver buffers and IRAM code are not in it (they are fixed after boot).
 * The feed, per simulated second: an S line (16 threads, 8 drives, varying rates); every 5 s an M position update;
 * every 3 min a new track with a new 96x96 cover sent as AB/AD/AE (12 covers for 8 cache slots); X every 10 min;
 * W every 15 min; T every hour; a swipe to a neighbouring tile every `swipe_s` seconds (default 45; 6 tiles since
 * 0.5.0). */
#include <assert.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lvgl.h"
#include "dash.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "nvs.h"

char sim_tx_log[4096];
int sim_baud, sim_first_tx_baud;
#include "link.c"
#include <zlib.h>

/* ---------- the internal RAM model ---------- */
static size_t LIMIT = 16384; /* heap_caps_malloc_extmem_enable() sets it at runtime on the panel */
void heap_caps_malloc_extmem_enable(size_t limit) { LIMIT = limit; }
#define ARENA_CAP (512 * 1024)
#define USED 1u
#define PREV_FREE 2u
#define SZ(h) ((h) & ~3u)
typedef struct fb {
    uint32_t hdr;
    struct fb *next, *prev;
} fb_t;
static uint8_t arena[ARENA_CAP] __attribute__((aligned(8)));
static uint32_t arena_size;
static fb_t *free_head;
static long free_bytes, low_water, spills, spill_bytes, big_spills;

static int in_arena(const void *p) { return (const uint8_t *)p >= arena && (const uint8_t *)p < arena + arena_size; }
static uint32_t *hdr_of(uint8_t *b) { return (uint32_t *)b; }
static void set_footer(uint8_t *b, uint32_t size) { *(uint32_t *)(b + size - 4) = size; }
static void list_add(fb_t *f) { f->prev = NULL; f->next = free_head; if (free_head) free_head->prev = f; free_head = f; }
static void list_del(fb_t *f)
{
    if (f->prev) f->prev->next = f->next; else free_head = f->next;
    if (f->next) f->next->prev = f->prev;
}

static void arena_init(uint32_t size)
{
    size &= ~3u;
    arena_size = size;
    uint8_t *b = arena;
    uint32_t fsz = size - 4; /* the last word is an end sentinel that looks used */
    *hdr_of(b) = fsz;
    set_footer(b, fsz);
    *hdr_of(arena + fsz) = 4 | USED | PREV_FREE;
    free_head = NULL;
    list_add((fb_t *)b);
    free_bytes = low_water = fsz;
}

static void *arena_alloc(size_t n)
{
    uint32_t need = (uint32_t)((n + 4 + 3) & ~(size_t)3);
    if (need < 16) need = 16;
    fb_t *best = NULL;
    for (fb_t *f = free_head; f; f = f->next) {
        uint32_t s = SZ(f->hdr);
        if (s >= need && (!best || s < SZ(best->hdr))) {
            best = f;
            if (s == need) break;
        }
    }
    if (!best) return NULL;
    uint8_t *b = (uint8_t *)best;
    uint32_t s = SZ(best->hdr), flags = best->hdr & PREV_FREE;
    list_del(best);
    if (s - need >= 16) { /* split: the rest stays free */
        uint8_t *r = b + need;
        *hdr_of(r) = s - need; /* its previous (b) is used now */
        set_footer(r, s - need);
        list_add((fb_t *)r);
        s = need;
    } else {
        *hdr_of(b + s) &= ~PREV_FREE;
    }
    *hdr_of(b) = s | USED | flags;
    free_bytes -= s;
    if (free_bytes < low_water) low_water = free_bytes;
    return b + 4;
}

static void arena_free(void *p)
{
    uint8_t *b = (uint8_t *)p - 4;
    uint32_t s = SZ(*hdr_of(b));
    int prev_free = *hdr_of(b) & PREV_FREE;
    free_bytes += s;
    uint8_t *nb = b + s;
    if (!(*hdr_of(nb) & USED)) {
        list_del((fb_t *)nb);
        s += SZ(*hdr_of(nb));
    }
    if (prev_free) {
        uint32_t ps = *(uint32_t *)(b - 4);
        b -= ps;
        list_del((fb_t *)b);
        s += ps;
    }
    *hdr_of(b) = s; /* the block before a free block is always used (immediate coalescing) */
    set_footer(b, s);
    list_add((fb_t *)b);
    *hdr_of(b + s) |= PREV_FREE;
}

static size_t arena_payload(void *p) { return SZ(*hdr_of((uint8_t *)p - 4)) - 4; }

static long largest_free(void)
{
    long m = 0;
    for (fb_t *f = free_head; f; f = f->next) if ((long)SZ(f->hdr) - 4 > m) m = SZ(f->hdr) - 4;
    return m;
}
size_t soak_internal_free(void) { return free_bytes; }
size_t soak_internal_largest(void) { return largest_free(); }
size_t soak_internal_min(void) { return low_water; }

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
void *__real_realloc(void *p, size_t n);
void __real_free(void *p);
static int modelling; /* off until main() sets up the arena (libc's own early allocations stay out) */

static void *model_malloc(size_t n)
{
    if (modelling && n < LIMIT) {
        void *p = arena_alloc(n);
        if (p) return p;
        spills++;
        spill_bytes += n;
        if (n >= 4096) big_spills++;
    }
    return __real_malloc(n);
}
void *__wrap_malloc(size_t n) { return model_malloc(n ? n : 1); }
void *__wrap_calloc(size_t n, size_t s)
{
    void *p = model_malloc(n * s ? n * s : 1);
    if (p) memset(p, 0, n * s);
    return p;
}
void __wrap_free(void *p)
{
    if (!p) return;
    if (in_arena(p)) arena_free(p); else __real_free(p);
}
void *__wrap_realloc(void *p, size_t n)
{
    if (!p) return __wrap_malloc(n);
    if (!n) { __wrap_free(p); return NULL; }
    if (in_arena(p)) {
        size_t have = arena_payload(p);
        if (n <= have) return p; /* TLSF would split off a big enough tail; small effect, kept simple */
        void *q = model_malloc(n);
        if (!q) return NULL;
        memcpy(q, p, have);
        arena_free(p);
        return q;
    }
    if (modelling && n < LIMIT) { /* a small PSRAM block moves into internal RAM if it can */
        void *q = arena_alloc(n);
        if (q) {
            size_t have = malloc_usable_size(p);
            memcpy(q, p, have < n ? have : n);
            __real_free(p);
            return q;
        }
    }
    return __real_realloc(p, n);
}
void *soak_heap_caps_malloc(size_t n, unsigned caps) { return caps == MALLOC_CAP_SPIRAM ? __real_malloc(n) : model_malloc(n); }

/* ---------- ESP-IDF stubs (as tools/sim/sim2.c) ---------- */
static uint32_t now_ms;
static time_t base = 1794573070;
time_t time(time_t *t) { time_t v = base + now_ms / 1000; if (t) *t = v; return v; }
int64_t esp_timer_get_time(void) { return (int64_t)now_ms * 1000; }
struct sim_timer { esp_timer_cb_t cb; void *arg; uint64_t period_ms, next_ms; };
static struct sim_timer timers[4];
static int n_timers;
esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out)
{ timers[n_timers] = (struct sim_timer){a->callback, a->arg, 0, 0}; *out = &timers[n_timers++]; return ESP_OK; }
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t us) { t->period_ms = us / 1000; t->next_ms = now_ms + t->period_ms; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t t) { t->period_ms = 0; return ESP_OK; }
int sim_gpio38 = -1;
int sim_nvs_commits;
const char *sim_nvs_str(const char *k) { (void)k; return NULL; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h) { *h = 1; return ESP_OK; }
void nvs_close(nvs_handle_t h) {}
esp_err_t nvs_commit(nvs_handle_t h) { return ESP_OK; }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *v) { return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v) { return ESP_OK; }
int sim_duty, sim_held_high, sim_ledc_freq, sim_ledc_bits = 10;
esp_err_t ledc_timer_config(const ledc_timer_config_t *c) { return ESP_OK; }
esp_err_t ledc_channel_config(const ledc_channel_config_t *c) { return ESP_OK; }
uint32_t ledc_get_freq(ledc_mode_t m, ledc_timer_t t) { return 25000; }
esp_err_t ledc_set_duty(ledc_mode_t m, ledc_channel_t c, uint32_t d) { return ESP_OK; }
esp_err_t ledc_update_duty(ledc_mode_t m, ledc_channel_t c) { return ESP_OK; }
esp_err_t ledc_stop(ledc_mode_t m, ledc_channel_t c, uint32_t idle) { return ESP_OK; }

/* ---------- display, touch, time ---------- */
static uint16_t fb[480 * 480];
static uint8_t drawbuf[480 * 480 * 2] __attribute__((aligned(64)));
static uint32_t tick_cb(void) { return now_ms; }
static int tx, ty, tdown;
static void touch_read(lv_indev_t *i, lv_indev_data_t *d) { d->point.x = tx; d->point.y = ty; d->state = tdown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED; }
static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    int w = lv_area_get_width(a);
    for (int y = a->y1; y <= a->y2; y++) memcpy(&fb[y * 480 + a->x1], px + ((y - a->y1) * w) * 2, w * 2);
    lv_display_flush_ready(d);
}
static void run(int ms)
{
    for (int i = 0; i < ms; i += 5) {
        now_ms += 5;
        for (int k = 0; k < n_timers; k++)
            while (timers[k].period_ms && timers[k].next_ms <= now_ms) { timers[k].cb(timers[k].arg); timers[k].next_ms += timers[k].period_ms; }
        art_check();
#ifdef READY_AGAIN_US
        ready_check();
#endif
#ifdef HEAP_EVERY_US
        heap_check();
#endif
#ifdef DARK_AFTER_US
        dark_check();
#endif
        lv_timer_handler();
    }
}
static lv_obj_t *tv(void) { return lv_obj_get_child(lv_screen_active(), 0); }
static int active_tile(void) { return lv_obj_get_index(lv_tileview_get_tile_active(tv())); }
static void swipe(int dir) /* +1: to the right-hand tile */
{
    int x0 = dir > 0 ? 400 : 80, x1 = dir > 0 ? 80 : 400;
    tx = x0; ty = 240; tdown = 1; run(30);
    for (int t = 0; t <= 200; t += 15) { tx = x0 + (x1 - x0) * t / 200; run(15); }
    tdown = 0; run(700);
}

/* ---------- the feed ---------- */
static uint32_t rng = 12345;
static int rnd(int n) { rng = rng * 1103515245u + 12345u; return (int)((rng >> 8) % (uint32_t)n); }
static void feed(const char *line)
{
    static char buf[LINE_LEN];
    size_t n = strlen(line);
    assert(n < sizeof(buf));
    memcpy(buf, line, n + 1);
    handle_line(buf, n);
}
static double rate(void) /* mostly idle, sometimes busy: label lengths change */
{
    int r = rnd(100);
    return r < 60 ? 0 : r < 80 ? rnd(1000) : r < 95 ? rnd(900000) : (double)rnd(2000) * 1048576.0;
}
static void feed_s(void)
{
    char s[1100];
    int o = snprintf(s, sizeof s, "S{\"cpu\":{\"load\":%d,\"temp\":%d,\"fan\":%d,\"th\":[", rnd(100), 40 + rnd(45), rnd(101));
    for (int i = 0; i < 16; i++) o += snprintf(s + o, sizeof s - o, "%s%d", i ? "," : "", rnd(101));
    o += snprintf(s + o, sizeof s - o,
                  "]},\"gpu\":{\"load\":%d,\"edge\":%d,\"hot\":%d,\"mem\":%d,\"fan\":%d,\"pw\":%d,\"pcap\":360,\"sclk\":%d,"
                  "\"mclk\":%d,\"vram\":%.1f,\"vramt\":16},\"ram\":{\"used\":%.1f,\"total\":31,\"pct\":%d,\"dimm\":[%d,%d]},"
                  "\"net\":{\"rx\":%.0f,\"tx\":%.0f},\"disk\":[",
                  rnd(101), 35 + rnd(40), 40 + rnd(50), 40 + rnd(50), rnd(101), 20 + rnd(330), rnd(3200), 96 + rnd(1200),
                  rnd(160) / 10.0, 5 + rnd(250) / 10.0, rnd(100), 35 + rnd(15), 35 + rnd(15), rate(), rate());
    static const char *names[8] = {"n0", "n1", "n2", "sda", "sdb", "sdc", "sdd", "sde"};
    for (int i = 0; i < 8; i++) {
        char t[8];
        if (i < 3) snprintf(t, sizeof t, "%d", 35 + rnd(30)); else strcpy(t, "null");
        o += snprintf(s + o, sizeof s - o, "%s{\"n\":\"%s\",\"t\":%s,\"r\":%.0f,\"w\":%.0f%s}", i ? "," : "", names[i], t,
                      rate(), rate(), i >= 5 ? ",\"u\":1" : "");
    }
    snprintf(s + o, sizeof s - o, "]}");
    feed(s);
}
static const char *TITLES[12] = {"Intro", "How SCP: Containment Breach Made So Much Out of So Little", "Nights",
                                  "Teardrop", "A much longer title, with a subtitle (Remastered 2011) - Live at Wembley",
                                  "Blue", "Hyperballad", "Windowlicker", "Jóga", "Ágætis byrjun", "Svefn-g-englar",
                                  "Roygbiv"};
static const char *ARTISTS[4] = {"Clixlux", "Massive Attack", "Björk", "Boards of Canada"};
static int track, pos;
static void send_art(int k)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static uint8_t px[96 * 96 * 2];
    for (int i = 0; i < (int)sizeof px; i++) px[i] = (uint8_t)(i * 7 + k * 31);
    char id[9], line[1100];
    snprintf(id, sizeof id, "c0ffee%02x", k);
    snprintf(line, sizeof line, "AB%s 96 96 %d", id, (int)sizeof px);
    feed(line);
    for (int at = 0; at < (int)sizeof px; at += 750) {
        int len = (int)sizeof px - at < 750 ? (int)sizeof px - at : 750, o = 2;
        line[0] = 'A'; line[1] = 'D';
        for (int i = 0; i < len; i += 3) {
            unsigned v = px[at + i] << 16 | (i + 1 < len ? px[at + i + 1] : 0) << 8 | (i + 2 < len ? px[at + i + 2] : 0);
            line[o++] = b64[v >> 18 & 63]; line[o++] = b64[v >> 12 & 63];
            line[o++] = i + 1 < len ? b64[v >> 6 & 63] : '=';
            line[o++] = i + 2 < len ? b64[v & 63] : '=';
        }
        line[o] = 0;
        feed(line);
        if (at % 7500 == 0) run(5); /* the host spreads a cover over a tick or two */
    }
    snprintf(line, sizeof line, "AE%s %08lx", id, crc32(0, px, sizeof px));
    feed(line);
}
static void feed_m(void)
{
    char s[600];
    snprintf(s, sizeof s, "M{\"st\":\"playing\",\"ti\":\"%s\",\"ar\":\"%s\",\"pos\":%d,\"len\":%d,\"pl\":\"spotify\",\"art\":\"c0ffee%02x\"}",
             TITLES[track % 12], ARTISTS[track % 4], pos, 180 + track % 7 * 20, track % 12);
    feed(s);
}
static const char *W_LINE =
    "W{\"t\":%d,\"fl\":%d,\"c\":%d,\"d\":1,\"h\":%d,\"w\":%d,\"p\":0.%d,\"sr\":\"06:53\",\"ss\":\"15:46\","
    "\"hr\":[[16,4,3,0],[20,4,51,0],[0,4,3,2],[4,4,3,2],[8,3,3,0],[12,5,3,0]],"
    "\"dy\":[[\"Fri\",51,5,3,89],[\"Sat\",3,5,3,2],[\"Sun\",3,6,0,0],[\"Mon\",51,9,1,26],[\"Tue\",53,10,3,30]],\"at\":\"13:16\"}";

static void feed_d(long s) /* one D line of a match 40 min long, as host/dota.py sends them */
{
    if (s % 2400 >= 2340) { feed("D{}"); return; } /* between matches */
    char d[1100];
    int c = (int)(s % 2400) - 60, dead = rnd(20) == 0, cd = rnd(4) == 0;
    snprintf(d, sizeof d,
             "D{\"st\":\"%s\",\"c\":%d,\"p\":0,\"dn\":[%d,%d],\"t\":[[\"Power\",%d],[\"Bounty\",%d],[\"Wisdom\",%d],[\"Lotus\",%d],"
             "[\"Stack\",%d],[\"Neutral T%d\",%d],[\"Tormentor\",1200]],\"ro\":[%d,%d,%d],\"ae\":%d,\"hn\":\"Anti-Mage\",\"lv\":%d,"
             "\"hp\":[%d,2100],\"mp\":[%d,900],%s\"bb\":[%s,1450,%d],\"ab\":[[\"Mana Break\",4,null],[\"Blink\",4,%d],"
             "[\"Counterspell\",4,null],[\"Counterspell Al\",0,null],[\"Mana Overload\",1,null,%d],[\"Mana Void\",3,%d]],"
             "\"it\":[[\"Treads\",null],[\"Battle Fury\",null],[\"BKB\",%d],[\"Manta\",null],[\"Wand\",null,%d],null,"
             "[\"Mysterious Hat\",null],[\"TP\",%d,1]],\"k\":[%d,%d,%d],\"lh\":[%d,%d],\"g\":[%d,%d],\"nw\":%d}",
             c < 0 ? "pre" : "game", c, c / 300 % 2 == 0, (c / 300 + 1) * 300, 360 + c / 120 * 120, c / 180 * 180 + 180,
             c / 420 * 420 + 420, c / 180 * 180 + 180, c / 60 * 60 + 53, 1 + c / 600, (c / 600 + 1) * 600, 1 + rnd(5),
             c - 100, c + 560, c + rnd(300), 1 + c / 100, dead ? 0 : rnd(2101), rnd(901), dead ? "\"rsp\":9999," : "",
             cd ? "9999" : "null", rnd(2) * 300, cd ? c + rnd(15) : 0, rnd(3), cd ? c + rnd(120) : 0, cd ? c + rnd(80) : 0,
             rnd(21), cd ? c + rnd(90) : 0, c / 200, c / 400, c / 150, c / 2, c / 40, 300 + c / 10, 400 + c / 8, 600 + c * 8);
    feed(d);
}

static void *soak_psram_malloc(size_t n) { return __real_malloc(n); }
static void soak_psram_free(void *p) { __wrap_free(p); }
static void report(const char *when)
{
    printf("%-9s internal free %6ld  largest %6ld  low-water %6ld  | spills to PSRAM: %ld blocks (%ld >= 4 KB), %ld bytes\n",
           when, free_bytes, largest_free(), low_water, spills, big_spills, spill_bytes);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int measure = argc > 1 && !strcmp(argv[1], "measure");
    const char *opts = measure ? (argc > 2 ? argv[2] : "") : (argc > 4 ? argv[4] : "");
    int opt_cjson = strstr(opts, "cjson") != NULL, opt_uipsram = strstr(opts, "uipsram") != NULL;
    int opt_linkloss = strstr(opts, "linkloss") != NULL, opt_dota = strstr(opts, "dota") != NULL;
    long internal = measure ? 400000 : argc > 1 ? atol(argv[1]) : 136467;
    double hours = argc > 2 ? atof(argv[2]) : 2;
    int swipe_s = argc > 3 ? atoi(argv[3]) : 45;
    arena_init((uint32_t)internal);
    modelling = 1;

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
    if (opt_uipsram) heap_caps_malloc_extmem_enable(0);
    ui_create();
    if (opt_uipsram) heap_caps_malloc_extmem_enable(16384);
    link_start();
    if (opt_cjson) cJSON_InitHooks(&(cJSON_Hooks){.malloc_fn = soak_psram_malloc, .free_fn = soak_psram_free});
    run(200);
    if (measure) {
        printf("UI %ld\n", (long)(arena_size - 4) - free_bytes);
        return 0;
    }
    low_water = free_bytes;
    report("READY");
    feed("T1794573070");
    feed("X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0}");
    char w[700];
    snprintf(w, sizeof w, W_LINE, 4, -1, 3, 82, 21, 0);
    feed(w);
    feed_m();
    send_art(0);
    if (opt_dota) feed("G dota");
    long total = (long)(hours * 3600);
    for (long s = 1; s <= total; s++) {
        if (!(opt_linkloss && s % 1200 < 12)) feed_s(); /* link loss: no S for 12 s */
        if (s % 5 == 0) { pos += 5; feed_m(); }
        if (opt_dota) feed_d(s);
        if (s % 180 == 0) { track++; pos = 0; feed_m(); send_art(track % 12); }
        if (s % 600 == 0) feed(rnd(2) ? "X{\"out\":1,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":1}"
                                        : "X{\"out\":0,\"outs\":[\"FiiO K5 Pro\",\"Onboard\"],\"icons\":[\"headphones\",\"speaker\"],\"mic\":0}");
        if (s % 900 == 0) { snprintf(w, sizeof w, W_LINE, rnd(20) - 5, rnd(20) - 10, rnd(4), 50 + rnd(50), rnd(40), rnd(10)); feed(w); }
        if (s % 3600 == 0) feed("T1794576670");
        if (swipe_s > 0 && s % swipe_s == 0) {
            int t = active_tile();
            swipe(t == 0 ? 1 : t == 5 ? -1 : rnd(2) ? 1 : -1); /* 6 tiles since 0.5.0 */
        }
        run(1000);
        if (s % 900 == 0) {
            char when[16];
            snprintf(when, sizeof when, "%ldh%02ld", s / 3600, s % 3600 / 60);
            report(when);
        }
    }
    return 0;
}
