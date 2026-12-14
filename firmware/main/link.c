/**
 * PC link over UART0 (the CH340), exactly as PROTOCOL.md describes:
 *   T<secs>   set local wall-clock time        -> OK time <secs>
 *   S<json>   stats snapshot (<= 1023 bytes)   -> no reply on success
 *   M<json>   now playing (<= 1023 bytes)      -> no reply on success
 *   X<json>   audio output + mic mute          -> no reply on success
 *   W<json>   weather (<= 1023 bytes)          -> no reply on success
 *   AB/AD/AE  cover art transfer (RGB565, base64, CRC-32) -> `ERR art` only on failure
 *   B planted <ms> <total_ms> <margin_ms> <0|1> / B clear <result>   the CS2 bomb countdown (ui_bomb.c, on the gaming
 *             tab since 0.5.0); `ERR bomb` if malformed
 *   G <game> [map]   the game the gaming tab shows: none / cs2 / dota (0.5.0); `ERR game` if unknown
 *   D<json>   Dota 2 for the gaming tab (<= 1023 bytes, 0.5.0) -> no reply on success
 *   C<json>   the CS2 match being played, for the gaming tab (0.5.0) -> no reply on success
 *   L<json>   the last matches, shown on the gaming tab while no game runs (0.5.0) -> no reply on success
 *   N <rtt_ms> <loss_pct> / N off   the PC's connection health, for the top bar (0.5.0-rc4); `ERR net` if malformed
 *   PWR off   the PC is shutting down: dark (ui_set_dark), with "Sleep with PC" on (0.4.0)
 *   PWR on    (and any other host line) the PC is on: wakes a dark panel
 * With "Sleep with PC" on, the panel also goes dark after DARK_AFTER_US without a host line (suspend, a crash, a host
 * that died before `PWR off`), counted from the later of that line and the switch turning on. READY keeps repeating
 * while dark, so a host that boots later finds the panel.
 * Lines it cannot parse get `ERR <what>`; lines with an unknown first character are ignored.
 * The UI sends `CMD <action>` through link_send(); this file sends `CMD art` itself (see art_check()).
 * UART0 runs at LINK_BAUD from link_start() on; the ROM bootloader and early boot logs are at 115200.
 * `READY dash <ver> heap ...` goes out once the reader listens, and again every READY_AGAIN_US while no line
 * has come from the host for that long (0.3.2): a host that opened the port without resetting the panel
 * still learns what is on the other end without writing first. The heap fields are diagnostics.
 * `HEAP ...` (the same fields plus uptime) goes out every HEAP_EVERY_US, so the host's journal shows the panel's
 * memory over uptime without anyone opening the port. Both carry `rst=<reason>` (0.4.0), esp_reset_reason() by
 * name, so a brownout or watchdog reboot shows in the journal. HEAP then ends in the swipe frame times of those
 * 5 minutes (0.5.0-rc5, ui_frame_stats()): `fr=<p50>/<p95>/<max>ms iv=<p50>/<p95>/<max>ms n=<frames>`.
 * cJSON allocates in PSRAM: each S/M/W/X parse is a burst of small blocks, which in internal RAM would compete with
 * LVGL's render scratch on the other core and fragment the heap.
 * The last ART_SLOTS covers are cached in PSRAM (allocated once at boot, LRU overwrite in place), so a
 * cover that comes back is shown at once, without a transfer.
 */
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "esp_lvgl_port.h"
#include "dash.h"

#define LINK_UART UART_NUM_0
#define LINK_BAUD 460800 /* since 0.3.0; the host's LINK_BAUD must match */
#define LINK_RX_BUF 16384 /* ~350 ms of link at ~46 KB/s: a cover burst survives the link task waiting on the LVGL lock */
#define LINE_LEN 1280     /* a letter + 1023 bytes of JSON, plus slack */

#define ART_MAX 128 /* the panel accepts cover art up to 128x128 */
#define ART_BYTES (ART_MAX * ART_MAX * 2)
#define ART_SLOTS 8
#define ART_WAIT_US (6 * 1000 * 1000LL)  /* M.art missing this long -> `CMD art` */
#define ART_ASK_US (10 * 1000 * 1000LL)  /* at most one `CMD art` per this */
#define ART_STALL_US (3 * 1000 * 1000LL) /* a transfer with no AB/AD line for this long has died */
#define READY_AGAIN_US (3 * 1000 * 1000LL) /* host silent this long -> say READY again, then every this */
#define HEAP_EVERY_US (5 * 60 * 1000 * 1000LL) /* a HEAP line this often */
#define DARK_AFTER_US (60 * 1000 * 1000LL)     /* "Sleep with PC": no host line this long -> dark */

static volatile bool uart_ready;
static int64_t last_rx_us, last_ready_us, last_heap_us; /* last host line, READY, HEAP (link task) */
/* The host's last line for the settings tile (LVGL task): 32-bit, so the other core never reads half of it. */
static volatile uint32_t host_line_ms;
static volatile bool host_seen;
static bool dark, sleep_was_on; /* link task */
static int64_t sleep_on_us;     /* when "Sleep with PC" last turned on */
static dota_t *dota_rx;         /* the D line being parsed (PSRAM, link task); the UI keeps its own copy */
static matches_t *matches_rx;   /* the L line being parsed (PSRAM, link task) */
static cs2_t *cs2_rx;           /* the C line being parsed (PSRAM, link task) */

/* The cover art transfer in progress (AB ... AD ... AE). */
static struct {
    bool active;
    char id[9];
    int w, h;
    size_t need, got;
    int64_t last_us; /* last AB or AD line */
    uint8_t *buf;    /* ART_BYTES in PSRAM */
} art;

/* Cover cache: ART_SLOTS fixed slots of ART_BYTES in one PSRAM block, allocated once at boot and never
 * freed; the least recently used slot is overwritten. NULL px = no PSRAM, cache off.
 * Only the link task touches it, so it needs no lock. */
static struct {
    uint8_t *px;
    uint32_t clock;
    struct {
        char id[9];
        int w, h;
        uint32_t used; /* LRU stamp, 0 = empty */
    } slot[ART_SLOTS];
} cache;

static char art_want[9];      /* `art` of the latest M ("" = none, or no player) */
static char art_shown[9];     /* id of the cover on screen */
static int64_t art_want_since; /* when art_want started to be missing, 0 = it is not */
static int64_t art_asked;      /* last `CMD art` */

/* One whole line per uart_write_bytes() call, so lines from different tasks never interleave. */
void link_send(const char *fmt, ...)
{
    char buf[200];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, args);
    va_end(args);
    if (n < 0 || !uart_ready) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    uart_write_bytes(LINK_UART, buf, n);
}

static float num(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? (float)v->valuedouble : NAN;
}

/* Copies a JSON string, or "" for anything else, cutting on a UTF-8 character boundary if it does not fit. */
static void copy_str(const cJSON *v, char *out, size_t size)
{
    const char *s = cJSON_IsString(v) ? v->valuestring : "";
    size_t n = strlen(s);
    if (n >= size) {
        n = size - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    memcpy(out, s, n);
    out[n] = '\0';
}

static void str(const cJSON *obj, const char *key, char *out, size_t size)
{
    copy_str(cJSON_GetObjectItemCaseSensitive(obj, key), out, size);
}

static bool parse_stats(const char *json, size_t len, stats_t *s)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    const cJSON *cpu = cJSON_GetObjectItemCaseSensitive(root, "cpu");
    const cJSON *it;
    s->cpu_load = num(cpu, "load");
    s->cpu_temp = num(cpu, "temp");
    s->cpu_fan = num(cpu, "fan");
    s->cpu_th_n = 0;
    const cJSON *th = cJSON_GetObjectItemCaseSensitive(cpu, "th");
    if (cJSON_IsArray(th)) {
        cJSON_ArrayForEach(it, th) {
            if (s->cpu_th_n == CPU_TH_MAX) break;
            double v = cJSON_IsNumber(it) ? it->valuedouble : -1;
            s->cpu_th[s->cpu_th_n++] = v < 0 ? -1 : v > 100 ? 100 : (int8_t)lround(v);
        }
    }

    const cJSON *gpu = cJSON_GetObjectItemCaseSensitive(root, "gpu");
    s->gpu_load = num(gpu, "load");
    s->gpu_edge = num(gpu, "edge");
    s->gpu_hot = num(gpu, "hot");
    s->gpu_mem = num(gpu, "mem");
    s->gpu_fan = num(gpu, "fan");
    s->gpu_pw = num(gpu, "pw");
    s->gpu_pcap = num(gpu, "pcap");
    s->gpu_sclk = num(gpu, "sclk");
    s->gpu_mclk = num(gpu, "mclk");
    s->gpu_vram = num(gpu, "vram");
    s->gpu_vramt = num(gpu, "vramt");

    const cJSON *net = cJSON_GetObjectItemCaseSensitive(root, "net");
    s->net_rx = num(net, "rx");
    s->net_tx = num(net, "tx");

    const cJSON *ram = cJSON_GetObjectItemCaseSensitive(root, "ram");
    s->ram_used = num(ram, "used");
    s->ram_total = num(ram, "total");
    s->ram_pct = num(ram, "pct");
    s->ram_buf = num(ram, "buf");
    s->ram_shared = num(ram, "shr");
    s->ram_cache = num(ram, "cache");
    s->ram_cmp = num(ram, "cmp");
    s->swap_used = num(ram, "swap");
    s->swap_total = num(ram, "swapt");
    s->dimm_n = 0;
    const cJSON *dimm = cJSON_GetObjectItemCaseSensitive(ram, "dimm");
    if (cJSON_IsArray(dimm)) {
        cJSON_ArrayForEach(it, dimm) {
            if (s->dimm_n == DIMM_MAX) break;
            s->dimm[s->dimm_n++] = cJSON_IsNumber(it) ? (float)it->valuedouble : NAN;
        }
    }

    s->disk_n = 0;
    s->disk_total = 0;
    const cJSON *disks = cJSON_GetObjectItemCaseSensitive(root, "disk");
    if (cJSON_IsArray(disks)) {
        cJSON_ArrayForEach(it, disks) {
            if (!cJSON_IsObject(it)) continue;
            s->disk_total++;
            if (s->disk_n == DISK_MAX) continue;
            str(it, "n", s->disk[s->disk_n].name, sizeof(s->disk[0].name));
            if (s->disk[s->disk_n].name[0] == '\0') strcpy(s->disk[s->disk_n].name, "?");
            s->disk[s->disk_n].temp = num(it, "t");
            s->disk[s->disk_n].rd = num(it, "r");
            s->disk[s->disk_n].wr = num(it, "w");
            s->disk[s->disk_n].usb = num(it, "u") == 1.0f;
            s->disk_n++;
        }
    }
    cJSON_Delete(root);
    return true;
}

static bool parse_media(const char *json, size_t len, media_t *m)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    memset(m, 0, sizeof(*m));
    m->present = root->child != NULL; /* M{} = no player */
    char st[12];
    str(root, "st", st, sizeof(st));
    m->playing = strcmp(st, "playing") == 0;
    str(root, "ti", m->title, sizeof(m->title));
    str(root, "ar", m->artist, sizeof(m->artist));
    str(root, "pl", m->player, sizeof(m->player));
    str(root, "art", m->art, sizeof(m->art));
    float pos = num(root, "pos"), dur = num(root, "len");
    m->pos = isnan(pos) || pos < 0 ? -1 : (int)pos;
    m->len = isnan(dur) || dur <= 0 ? -1 : (int)dur;
    cJSON_Delete(root);
    return true;
}

/* An integer field, or `fallback` when it is missing, null or not a number. */
static int num_int(const cJSON *v, int fallback)
{
    return cJSON_IsNumber(v) && v->valuedouble > -1e6 && v->valuedouble < 1e6 ? (int)v->valuedouble : fallback;
}

static float item_num(const cJSON *arr, int i)
{
    const cJSON *v = cJSON_GetArrayItem(arr, i);
    return cJSON_IsNumber(v) ? (float)v->valuedouble : NAN;
}

static bool parse_audio(const char *json, size_t len, audio_t *a)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    memset(a, 0, sizeof(*a));
    const cJSON *outs = cJSON_GetObjectItemCaseSensitive(root, "outs");
    const cJSON *icons = cJSON_GetObjectItemCaseSensitive(root, "icons");
    const cJSON *it;
    if (cJSON_IsArray(outs)) {
        cJSON_ArrayForEach(it, outs) {
            if (a->outs_n == OUT_MAX) break;
            copy_str(it, a->outs[a->outs_n].name, sizeof(a->outs[0].name));
            if (a->outs[a->outs_n].name[0] == '\0') strcpy(a->outs[a->outs_n].name, "?");
            const cJSON *icon = cJSON_IsArray(icons) ? cJSON_GetArrayItem(icons, a->outs_n) : NULL;
            const char *ic = cJSON_IsString(icon) ? icon->valuestring : "";
            a->outs[a->outs_n].icon = strcmp(ic, "speaker") == 0 ? OUT_SPEAKER : strcmp(ic, "hdmi") == 0 ? OUT_HDMI
                                      : strcmp(ic, "bluetooth") == 0 ? OUT_BLUETOOTH : OUT_HEADPHONES;
            a->outs_n++;
        }
    }
    a->out = num_int(cJSON_GetObjectItemCaseSensitive(root, "out"), -1);
    if (a->out < 0 || a->out >= a->outs_n) a->out = -1;
    int mic = num_int(cJSON_GetObjectItemCaseSensitive(root, "mic"), -1);
    a->mic = mic == 0 || mic == 1 ? mic : -1;
    str(root, "micname", a->mic_name, sizeof(a->mic_name));
    cJSON_Delete(root);
    return true;
}

/* Weather numbers outside +-1000 (°C, %, km/h, mm) are junk: treat them as unknown. */
static float sane(float v)
{
    return v >= -1000.0f && v <= 1000.0f ? v : NAN;
}

static bool parse_weather(const char *json, size_t len, weather_t *w)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    memset(w, 0, sizeof(*w));
    w->t = sane(num(root, "t"));
    w->fl = sane(num(root, "fl"));
    w->h = sane(num(root, "h"));
    w->w = sane(num(root, "w"));
    w->p = sane(num(root, "p"));
    w->code = num_int(cJSON_GetObjectItemCaseSensitive(root, "c"), -1);
    w->day = num_int(cJSON_GetObjectItemCaseSensitive(root, "d"), 1) != 0;
    str(root, "sr", w->sr, sizeof(w->sr));
    str(root, "ss", w->ss, sizeof(w->ss));
    str(root, "at", w->at, sizeof(w->at));
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "hr"), *it;
    if (cJSON_IsArray(arr)) {
        cJSON_ArrayForEach(it, arr) {
            if (w->hr_n == WX_HOURS) break;
            if (!cJSON_IsArray(it)) continue;
            w->hr[w->hr_n].hour = num_int(cJSON_GetArrayItem(it, 0), -1);
            w->hr[w->hr_n].t = sane(item_num(it, 1));
            w->hr[w->hr_n].code = num_int(cJSON_GetArrayItem(it, 2), -1);
            w->hr[w->hr_n].rain = sane(item_num(it, 3));
            w->hr_n++;
        }
    }
    arr = cJSON_GetObjectItemCaseSensitive(root, "dy");
    if (cJSON_IsArray(arr)) {
        cJSON_ArrayForEach(it, arr) {
            if (w->dy_n == WX_DAYS) break;
            if (!cJSON_IsArray(it)) continue;
            copy_str(cJSON_GetArrayItem(it, 0), w->dy[w->dy_n].wd, sizeof(w->dy[0].wd));
            w->dy[w->dy_n].code = num_int(cJSON_GetArrayItem(it, 1), -1);
            w->dy[w->dy_n].max = sane(item_num(it, 2));
            w->dy[w->dy_n].min = sane(item_num(it, 3));
            w->dy[w->dy_n].rain = sane(item_num(it, 4));
            w->dy_n++;
        }
    }
    cJSON_Delete(root);
    return true;
}

/* A number of a D line, or DOTA_NA. */
static int dnum(const cJSON *v)
{
    return num_int(v, DOTA_NA);
}

static int dpair(const cJSON *obj, const char *key, int *a, int *b)
{
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(obj, key);
    *a = dnum(cJSON_GetArrayItem(arr, 0));
    *b = dnum(cJSON_GetArrayItem(arr, 1));
    return cJSON_IsArray(arr);
}

/* D<json>: PROTOCOL.md "The Dota 2 view". Anything missing or of the wrong type is DOTA_NA or "". */
static bool parse_dota(const char *json, size_t len, dota_t *d)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    memset(d, 0, sizeof(*d));
    d->match = root->child != NULL; /* D{} = not in a match */
    str(root, "st", d->state, sizeof(d->state));
    d->clock = dnum(cJSON_GetObjectItemCaseSensitive(root, "c"));
    if (d->clock == DOTA_NA) d->match = false; /* nothing to count from */
    d->paused = num_int(cJSON_GetObjectItemCaseSensitive(root, "p"), 0) == 1;
    dpair(root, "dn", &d->day, &d->day_switch);
    if (d->day_switch == DOTA_NA) d->day = DOTA_NA;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "t"), *it;
    if (!cJSON_IsArray(arr)) arr = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (d->timers_n == DOTA_TIMERS) break;
        copy_str(cJSON_GetArrayItem(it, 0), d->timer[d->timers_n].label, DOTA_LABEL);
        d->timer[d->timers_n++].at = dnum(cJSON_GetArrayItem(it, 1)); /* null: none left, the slot stays */
    }
    arr = cJSON_GetObjectItemCaseSensitive(root, "ro");
    d->rosh = num_int(cJSON_GetArrayItem(arr, 0), ROSH_UNKNOWN);
    d->rosh_a = dnum(cJSON_GetArrayItem(arr, 1));
    d->rosh_b = dnum(cJSON_GetArrayItem(arr, 2));
    if (d->rosh < ROSH_UNKNOWN || d->rosh > ROSH_UP) d->rosh = ROSH_UNKNOWN;
    if ((d->rosh == ROSH_GAME || d->rosh == ROSH_EVENT || d->rosh == ROSH_TAP) &&
        (d->rosh_a == DOTA_NA || d->rosh_b == DOTA_NA))
        d->rosh = ROSH_UNKNOWN;
    d->aegis = dnum(cJSON_GetObjectItemCaseSensitive(root, "ae"));
    arr = cJSON_GetObjectItemCaseSensitive(root, "k");
    d->kills = dnum(cJSON_GetArrayItem(arr, 0));
    d->deaths = dnum(cJSON_GetArrayItem(arr, 1));
    d->assists = dnum(cJSON_GetArrayItem(arr, 2));
    if (d->deaths == DOTA_NA || d->assists == DOTA_NA) d->kills = DOTA_NA;
    dpair(root, "g", &d->gpm, &d->xpm);
    if (d->xpm == DOTA_NA) d->gpm = DOTA_NA;
    d->nw = dnum(cJSON_GetObjectItemCaseSensitive(root, "nw"));
    cJSON_Delete(root);
    return true;
}

/* C<json>: PROTOCOL.md "The CS2 view". */
static bool parse_cs2(const char *json, size_t len, cs2_t *c)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    memset(c, 0, sizeof(*c));
    c->match = root->child != NULL; /* C{} = no match being played */
    str(root, "map", c->map, sizeof(c->map));
    str(root, "mo", c->mode, sizeof(c->mode));
    str(root, "ph", c->phase, sizeof(c->phase));
    dpair(root, "sc", &c->ct, &c->t);
    if (c->t == DOTA_NA) c->ct = DOTA_NA;
    char side[4];
    str(root, "side", side, sizeof(side));
    c->side = !strcmp(side, "CT") ? 0 : !strcmp(side, "T") ? 1 : -1;
    dpair(root, "lb", &c->lb_ct, &c->lb_t);
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(root, "k");
    c->k = dnum(cJSON_GetArrayItem(k, 0));
    c->d = dnum(cJSON_GetArrayItem(k, 1));
    c->a = dnum(cJSON_GetArrayItem(k, 2));
    if (c->d == DOTA_NA || c->a == DOTA_NA) c->k = DOTA_NA;
    c->mvp = dnum(cJSON_GetObjectItemCaseSensitive(root, "mvp"));
    c->pts = dnum(cJSON_GetObjectItemCaseSensitive(root, "pts"));
    c->hs = dnum(cJSON_GetObjectItemCaseSensitive(root, "hs"));
    const cJSON *ser = cJSON_GetObjectItemCaseSensitive(root, "ser");
    c->ser_ct = dnum(cJSON_GetArrayItem(ser, 0));
    c->ser_t = dnum(cJSON_GetArrayItem(ser, 1));
    c->ser_to = dnum(cJSON_GetArrayItem(ser, 2));
    if (c->ser_t == DOTA_NA || c->ser_to == DOTA_NA) c->ser_ct = DOTA_NA;
    c->len = dnum(cJSON_GetObjectItemCaseSensitive(root, "t"));
    cJSON_Delete(root);
    return true;
}

/* L{"m":[...]}: PROTOCOL.md "The last matches". */
static bool parse_matches(const char *json, size_t len, matches_t *ms)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    memset(ms, 0, sizeof(*ms));
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "m"), *it;
    if (!cJSON_IsArray(arr)) arr = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (ms->n == MATCHES_MAX) break;
        if (!cJSON_IsObject(it)) continue;
        typeof(ms->m[0]) *m = &ms->m[ms->n++];
        char g[8];
        str(it, "g", g, sizeof(g));
        m->dota = strcmp(g, "dota") == 0;
        str(it, "n", m->name, sizeof(m->name));
        str(it, "mo", m->mode, sizeof(m->mode));
        str(it, "r", m->result, sizeof(m->result));
        str(it, "at", m->at, sizeof(m->at));
        m->dur = dnum(cJSON_GetObjectItemCaseSensitive(it, "d"));
        const cJSON *k = cJSON_GetObjectItemCaseSensitive(it, "k");
        m->k = dnum(cJSON_GetArrayItem(k, 0));
        m->d = dnum(cJSON_GetArrayItem(k, 1));
        m->a = dnum(cJSON_GetArrayItem(k, 2));
        if (m->d == DOTA_NA || m->a == DOTA_NA) m->k = DOTA_NA;
        dpair(it, "x", &m->gpm, &m->xpm);
        if (m->xpm == DOTA_NA) m->gpm = DOTA_NA;
        dpair(it, "lh", &m->lh, &m->dn);
        if (m->dn == DOTA_NA) m->lh = DOTA_NA;
        dpair(it, "sc", &m->sc1, &m->sc2);
        if (m->sc2 == DOTA_NA) m->sc1 = DOTA_NA;
        m->nw = dnum(cJSON_GetObjectItemCaseSensitive(it, "nw"));
        m->hd = dnum(cJSON_GetObjectItemCaseSensitive(it, "hd"));
        m->hh = dnum(cJSON_GetObjectItemCaseSensitive(it, "hh"));
        m->mvp = dnum(cJSON_GetObjectItemCaseSensitive(it, "mvp"));
        m->hs = dnum(cJSON_GetObjectItemCaseSensitive(it, "hs"));
        m->pts = dnum(cJSON_GetObjectItemCaseSensitive(it, "pts"));
    }
    cJSON_Delete(root);
    return true;
}

static bool is_art_id(const char *s)
{
    if (strlen(s) != 8) return false;
    for (int i = 0; i < 8; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static void art_fail(void)
{
    art.active = false;
    link_send("ERR art");
}

static int cache_find(const char *id)
{
    if (cache.px == NULL || id[0] == '\0') return -1;
    for (int i = 0; i < ART_SLOTS; i++) {
        if (cache.slot[i].used && strcmp(cache.slot[i].id, id) == 0) return i;
    }
    return -1;
}

/* Stores a verified cover (w, h <= ART_MAX, checked at AB) in its own slot, or overwrites the LRU one. */
static void cache_put(const char *id, int w, int h, const uint8_t *px)
{
    if (cache.px == NULL) return;
    int at = cache_find(id);
    for (int i = 0; at < 0 && i < ART_SLOTS; i++) {
        if (cache.slot[i].used == 0) at = i;
    }
    if (at < 0) {
        at = 0;
        for (int i = 1; i < ART_SLOTS; i++) {
            if (cache.slot[i].used < cache.slot[at].used) at = i;
        }
    }
    memcpy(cache.px + (size_t)at * ART_BYTES, px, (size_t)w * h * 2);
    strcpy(cache.slot[at].id, id);
    cache.slot[at].w = w;
    cache.slot[at].h = h;
    cache.slot[at].used = ++cache.clock;
}

/* Hands the cover to the UI, which drops it unless it is the current M.art. Call with the LVGL lock held. */
static void art_show(const char *id, int w, int h, const uint8_t *px)
{
    if (ui_show_art(id, w, h, px)) strcpy(art_shown, id);
}

/* After an M: show its cover straight from the cache when it is there. Call with the LVGL lock held. */
static void art_wanted(const media_t *m)
{
    strcpy(art_want, m->present ? m->art : "");
    int i = cache_find(art_want);
    if (i < 0) return;
    cache.slot[i].used = ++cache.clock;
    art_show(cache.slot[i].id, cache.slot[i].w, cache.slot[i].h, cache.px + (size_t)i * ART_BYTES);
}

/* PROTOCOL.md: ask for the current cover again (`CMD art`) when M.art has been missing for > 6 s and it is
 * neither cached nor arriving right now, at most once per 10 s. Runs in the link task. */
static void art_check(void)
{
    int64_t now = esp_timer_get_time();
    if (art_want[0] == '\0' || strcmp(art_want, art_shown) == 0 || cache_find(art_want) >= 0) {
        art_want_since = 0;
        return;
    }
    if (art_want_since == 0) art_want_since = now;
    bool arriving = art.active && strcmp(art.id, art_want) == 0 && now - art.last_us < ART_STALL_US;
    if (arriving || now - art_want_since <= ART_WAIT_US) return;
    if (art_asked != 0 && now - art_asked < ART_ASK_US) return;
    link_send("CMD art");
    art_asked = now;
}

/* AB<id> <w> <h> <nbytes> / AD<base64> / AE<id> <crc32-hex>, see PROTOCOL.md "Cover art transfer". */
static void handle_art(char *line, size_t len)
{
    char id[16];
    if (line[1] == 'B') {
        int w, h;
        long n;
        if (sscanf(line + 2, "%15s %d %d %ld", id, &w, &h, &n) != 4 || !is_art_id(id) || w < 1 || h < 1 ||
            w > ART_MAX || h > ART_MAX || n != (long)w * h * 2 || art.buf == NULL) {
            art_fail();
            return;
        }
        strcpy(art.id, id);
        art.w = w;
        art.h = h;
        art.need = (size_t)n;
        art.got = 0;
        art.active = true;
        art.last_us = esp_timer_get_time();
    } else if (line[1] == 'D') {
        if (!art.active) return; /* e.g. the panel booted in the middle of a transfer */
        size_t out = 0;
        if (mbedtls_base64_decode(art.buf + art.got, art.need - art.got, &out, (const unsigned char *)line + 2,
                                  len - 2) != 0) {
            art_fail();
            return;
        }
        art.got += out;
        art.last_us = esp_timer_get_time();
    } else if (line[1] == 'E') {
        if (!art.active) return;
        art.active = false;
        unsigned int crc;
        if (sscanf(line + 2, "%15s %x", id, &crc) != 2 || strcmp(id, art.id) != 0 || art.got != art.need ||
            esp_rom_crc32_le(0, art.buf, art.got) != crc) {
            link_send("ERR art");
            return;
        }
        cache_put(art.id, art.w, art.h, art.buf);
        lvgl_port_lock(0);
        art_show(art.id, art.w, art.h, art.buf);
        lvgl_port_unlock();
    }
}

static void set_dark(bool on)
{
    if (on == dark) return;
    dark = on;
    lvgl_port_lock(0);
    ui_set_dark(on);
    lvgl_port_unlock();
}

/* The failsafe: no host line for DARK_AFTER_US, nor since "Sleep with PC" was switched on. Runs in the link task. */
static void dark_check(void)
{
    int64_t now = esp_timer_get_time();
    bool on = setting_get(SET_SLEEP);
    if (on && !sleep_was_on) sleep_on_us = now;
    sleep_was_on = on;
    if (on && !dark && now - last_rx_us >= DARK_AFTER_US && now - sleep_on_us >= DARK_AFTER_US) set_dark(true);
}

/* Parses a whole decimal integer; false on empty input, junk or overflow. */
static bool parse_int(const char *text, long long *out)
{
    char *end;
    errno = 0;
    long long v = strtoll(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE) return false;
    *out = v;
    return true;
}

static void handle_line(char *line, size_t len)
{
    while (len > 0 && isspace((unsigned char)line[len - 1])) line[--len] = '\0';
    if (len == 0) return;
    last_rx_us = esp_timer_get_time();
    host_line_ms = (uint32_t)(last_rx_us / 1000);
    host_seen = true;
    if (strcmp(line, "PWR off") == 0) { /* the PC is shutting down */
        if (setting_get(SET_SLEEP)) set_dark(true);
        return;
    }
    set_dark(false); /* any other line (`PWR on` included): the PC is on */
    long long v;
    switch (line[0]) {
    case 'T': {
        if (!parse_int(line + 1, &v) || v <= 0) {
            link_send("ERR time");
            break;
        }
        struct timeval tv = {.tv_sec = (time_t)v};
        settimeofday(&tv, NULL);
        lvgl_port_lock(0);
        ui_set_synced();
        lvgl_port_unlock();
        link_send("OK time %lld", v);
        break;
    }
    case 'S': {
        static stats_t stats;
        if (!parse_stats(line + 1, len - 1, &stats)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_stats(&stats);
        lvgl_port_unlock();
        break;
    }
    case 'M': {
        static media_t media;
        if (!parse_media(line + 1, len - 1, &media)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_media(&media);
        art_wanted(&media);
        lvgl_port_unlock();
        break;
    }
    case 'X': {
        static audio_t audio;
        if (!parse_audio(line + 1, len - 1, &audio)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_audio(&audio);
        lvgl_port_unlock();
        break;
    }
    case 'W': {
        static weather_t weather;
        if (!parse_weather(line + 1, len - 1, &weather)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_weather(&weather);
        lvgl_port_unlock();
        break;
    }
    case 'A':
        handle_art(line, len);
        break;
    case 'G': { /* `G none` / `G cs2 [map]` / `G dota`: the game on the gaming tab */
        char what[8] = "", map[32] = "";
        int n = sscanf(line + 1, " %7s %31s", what, map);
        int g = !strcmp(what, "none") ? GAME_NONE : !strcmp(what, "cs2") ? GAME_CS2 : !strcmp(what, "dota") ? GAME_DOTA : -1;
        if (n < 1 || g < 0) {
            link_send("ERR game");
            break;
        }
        lvgl_port_lock(0);
        ui_show_game((game_t)g, map);
        lvgl_port_unlock();
        break;
    }
    case 'L': {
        if (matches_rx == NULL) break;
        if (!parse_matches(line + 1, len - 1, matches_rx)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_matches(matches_rx);
        lvgl_port_unlock();
        break;
    }
    case 'C': {
        if (cs2_rx == NULL) break;
        if (!parse_cs2(line + 1, len - 1, cs2_rx)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_cs2(cs2_rx);
        lvgl_port_unlock();
        break;
    }
    case 'D': {
        if (dota_rx == NULL) break;
        if (!parse_dota(line + 1, len - 1, dota_rx)) {
            link_send("ERR json");
            break;
        }
        lvgl_port_lock(0);
        ui_show_dota(dota_rx);
        lvgl_port_unlock();
        break;
    }
    case 'N': { /* `N <rtt_ms> <loss_pct>` / `N off`: the connection health on the top bar */
        int rtt = -1, loss = 100;
        char junk;
        if (strcmp(line, "N off") != 0 &&
            (sscanf(line + 1, " %d %d %c", &rtt, &loss, &junk) != 2 || rtt < 0 || loss < 0 || loss > 100)) {
            link_send("ERR net");
            break;
        }
        lvgl_port_lock(0);
        ui_show_net(rtt > 999 ? 999 : rtt, loss); /* the host's probes time out at 1 s */
        lvgl_port_unlock();
        break;
    }
    case 'B': { /* `B planted <ms> <total_ms> <margin_ms> <measured>` / `B clear <result>` (the CS2 bomb timer) */
        char what[12] = "", result[12] = "";
        long ms = 0, total = 0, margin = 0, measured = 0;
        if (sscanf(line + 1, " %11s %ld %ld %ld %ld", what, &ms, &total, &margin, &measured) == 5 &&
            strcmp(what, "planted") == 0 && ms >= 0 && ms <= 600000 && total >= 1000 && total <= 120000 && margin >= 0 &&
            margin <= 10000 && (measured == 0 || measured == 1)) {
            lvgl_port_lock(0);
            ui_bomb_planted((int)ms, (int)total, (int)margin, measured == 1);
            lvgl_port_unlock();
        } else if (sscanf(line + 1, " %11s %11s", what, result) == 2 && strcmp(what, "clear") == 0) {
            lvgl_port_lock(0);
            ui_bomb_clear(result);
            lvgl_port_unlock();
        } else {
            link_send("ERR bomb");
        }
        break;
    }
    default:
        break;
    }
}

int link_host_age_s(void)
{
    if (!host_seen) return -1;
    return (int)(((uint32_t)(esp_timer_get_time() / 1000) - host_line_ms) / 1000);
}

const char *link_reset_reason(void)
{
    static const char *const names[] = {
        [ESP_RST_UNKNOWN] = "UNKNOWN",     [ESP_RST_POWERON] = "POWERON",      [ESP_RST_EXT] = "EXT",
        [ESP_RST_SW] = "SW",               [ESP_RST_PANIC] = "PANIC",          [ESP_RST_INT_WDT] = "INT_WDT",
        [ESP_RST_TASK_WDT] = "TASK_WDT",   [ESP_RST_WDT] = "WDT",              [ESP_RST_DEEPSLEEP] = "DEEPSLEEP",
        [ESP_RST_BROWNOUT] = "BROWNOUT",   [ESP_RST_SDIO] = "SDIO",            [ESP_RST_USB] = "USB",
        [ESP_RST_JTAG] = "JTAG",           [ESP_RST_EFUSE] = "EFUSE",          [ESP_RST_PWR_GLITCH] = "PWR_GLITCH",
        [ESP_RST_CPU_LOCKUP] = "CPU_LOCKUP",
    };
    unsigned r = (unsigned)esp_reset_reason();
    return r < sizeof(names) / sizeof(names[0]) && names[r] != NULL ? names[r] : "UNKNOWN";
}

/* Internal RAM free and largest block, its low point since boot, PSRAM free, LVGL stack never used. */
#define HEAP_FMT "int=%u/%u min=%u psram=%u lvgl_stack_free=%u"
#define HEAP_ARGS(lvgl)                                                                                          \
    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), \
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), \
        (lvgl) != NULL ? (unsigned)uxTaskGetStackHighWaterMark(lvgl) : 0u

/* Internal RAM: free/largest block now, and the lowest it has been since boot; PSRAM free; the LVGL task's
 * stack headroom (bytes never used so far). */
static void announce(void)
{
    TaskHandle_t lvgl = xTaskGetHandle("taskLVGL");
    link_send("READY dash %s heap " HEAP_FMT " rst=%s", esp_app_get_description()->version, HEAP_ARGS(lvgl),
              link_reset_reason());
    last_ready_us = esp_timer_get_time();
}

static void heap_check(void)
{
    int64_t now = esp_timer_get_time();
    if (now - last_heap_us < HEAP_EVERY_US) return;
    last_heap_us = now;
    TaskHandle_t lvgl = xTaskGetHandle("taskLVGL");
    char frames[64];
    lvgl_port_lock(0); /* the LVGL task writes the stats while it renders */
    ui_frame_stats(frames, sizeof(frames));
    lvgl_port_unlock();
    link_send("HEAP " HEAP_FMT " up=%lldmin rst=%s %s", HEAP_ARGS(lvgl), (long long)(now / 60000000), link_reset_reason(),
              frames);
}

static void *psram_malloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
}

/* READY again while the host is silent (see the top of this file). */
static void ready_check(void)
{
    int64_t now = esp_timer_get_time();
    if (now - last_rx_us >= READY_AGAIN_US && now - last_ready_us >= READY_AGAIN_US) announce();
}

static void link_task(void *arg)
{
    static char line[LINE_LEN];
    size_t len = 0;
    bool overflow = false;
    uint8_t chunk[256];
    for (;;) {
        int n = uart_read_bytes(LINK_UART, chunk, sizeof(chunk), pdMS_TO_TICKS(20));
        for (int i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '\n' || c == '\r') {
                if (overflow) {
                    if (line[0] == 'S' || line[0] == 'M' || line[0] == 'X' || line[0] == 'W' || line[0] == 'D' ||
                        line[0] == 'L' || line[0] == 'C')
                        link_send("ERR long");
                } else if (len > 0) {
                    line[len] = '\0';
                    handle_line(line, len);
                }
                len = 0;
                overflow = false;
            } else if (len < LINE_LEN - 1) {
                line[len++] = c;
            } else {
                overflow = true;
            }
        }
        art_check();
        ready_check();
        heap_check();
        dark_check();
    }
}

void link_start(void)
{
    cJSON_InitHooks(&(cJSON_Hooks){.malloc_fn = psram_malloc, .free_fn = free}); /* see the top of this file */
    /* Fixed PSRAM blocks for the whole uptime; if one is missing, art (or just its cache) is off. */
    art.buf = heap_caps_malloc(ART_BYTES, MALLOC_CAP_SPIRAM);
    cache.px = heap_caps_malloc((size_t)ART_SLOTS * ART_BYTES, MALLOC_CAP_SPIRAM);
    dota_rx = heap_caps_malloc(sizeof(dota_t), MALLOC_CAP_SPIRAM); /* NULL: D lines are ignored */
    matches_rx = heap_caps_malloc(sizeof(matches_t), MALLOC_CAP_SPIRAM); /* NULL: L lines are ignored */
    cs2_rx = heap_caps_malloc(sizeof(cs2_t), MALLOC_CAP_SPIRAM);         /* NULL: C lines are ignored */
    ESP_ERROR_CHECK(uart_driver_install(LINK_UART, LINK_RX_BUF, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_baudrate(LINK_UART, LINK_BAUD)); /* boot logs so far went out at 115200 */
    uart_vfs_dev_use_driver(LINK_UART);
    uart_ready = true;
    last_rx_us = last_heap_us = esp_timer_get_time(); /* READY again / HEAP come their interval after this */
    xTaskCreatePinnedToCore(link_task, "link", 6144, NULL, 5, NULL, 0);
    announce();
}
