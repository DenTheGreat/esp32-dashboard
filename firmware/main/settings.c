/**
 * The desk's stored settings, in NVS namespace "dash", one u8 key each (dash.h: setting_t):
 *   bright  backlight 5-100 % (perceptual, backlight.c), default 50
 *   gamesw  "Game auto-switch": to the gaming tab when a game starts, and back, default on (0.5.0)
 *   home    back to the clock after 1 min without touch, default off (0.4.0)
 *   sleep   dark while the PC is off ("Sleep with PC"), default on (0.4.0)
 * 0.4.0's `bomb` (the bomb overlay's switch) is retired since 0.5.0, when the bomb moved to the gaming tab: a stored
 * value stays in NVS, never read or written again (the card's place went to "Game auto-switch", a new key).
 * Written on change, debounced as in bedside/main/settings.c: each key is written once, SAVE_DEBOUNCE_MS after its
 * last change (a slider drag is one write). The write runs on the LVGL task (ui.c's tick), whose stack is in
 * internal RAM, as a flash write needs.
 */
#include <stdbool.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "dash.h"

#define NS "dash"
#define SAVE_DEBOUNCE_MS 1500

static const char *TAG = "dash";

static struct {
    const char *key;
    int min, max, value;
    bool dirty;
    int64_t dirty_since;
} set[SET_COUNT] = {
    [SET_BRIGHT] = {"bright", BRIGHT_MIN, BRIGHT_MAX, BRIGHT_DEFAULT},
    [SET_GAMESW] = {"gamesw", 0, 1, 1},
    [SET_HOME] = {"home", 0, 1, 0},
    [SET_SLEEP] = {"sleep", 0, 1, 1},
};

static int clamp(setting_t s, int v)
{
    return v < set[s].min ? set[s].min : v > set[s].max ? set[s].max : v;
}

void settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS reformatted (%s)", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable (%s), settings not stored", esp_err_to_name(err));
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return; /* first boot: nothing stored yet */
    for (int s = 0; s < SET_COUNT; s++) {
        uint8_t v;
        if (nvs_get_u8(h, set[s].key, &v) == ESP_OK) set[s].value = clamp(s, v);
    }
    nvs_close(h);
}

int setting_get(setting_t s)
{
    return set[s].value;
}

void setting_set(setting_t s, int v)
{
    set[s].value = clamp(s, v);
    set[s].dirty = true;
    set[s].dirty_since = esp_timer_get_time();
}

void settings_service(void)
{
    int64_t now = esp_timer_get_time();
    nvs_handle_t h;
    bool open = false;
    for (int s = 0; s < SET_COUNT; s++) {
        if (!set[s].dirty || now - set[s].dirty_since < SAVE_DEBOUNCE_MS * 1000LL) continue;
        set[s].dirty = false;
        esp_err_t err = open ? ESP_OK : nvs_open(NS, NVS_READWRITE, &h);
        open = open || err == ESP_OK;
        if (err == ESP_OK) err = nvs_set_u8(h, set[s].key, (uint8_t)set[s].value);
        if (err == ESP_OK) err = nvs_commit(h);
        if (err != ESP_OK) ESP_LOGW(TAG, "%s not saved (%s)", set[s].key, esp_err_to_name(err));
    }
    if (open) nvs_close(h);
}
