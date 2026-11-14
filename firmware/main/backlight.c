/**
 * Backlight on GPIO38 (the boost driver U5's enable, HARDWARE.md) through LEDC at 25 kHz, above hearing:
 * the stock 5 kHz makes U5 whine. 10-bit duty (80 MHz APB / 25 kHz = 3200 clocks per period, so up to
 * 11 bits would fit).
 *   - Levels are perceptual (0-100, CIE 1931 lightness -> luminance), so the low end of the slider is usable.
 *   - Changes fade monotonically: a 10 ms esp_timer steps the level from where it is to the target.
 *     That timer is the only writer of the LEDC registers, and it runs only while a fade is in progress
 *     (bl_set() starts it, the step that reaches the target stops it): no periodic ISR or critical
 *     section on core 0, where the RGB bounce-buffer ISR lives, while the level is steady (desk 0.3.3).
 *   - 100 % is the pin held high by the LEDC idle level (ledc_stop), so full brightness never emits PWM.
 * From bedside/main/backlight.c (same board; the owner tested 25 kHz there by ear and eye), plus the on-demand
 * timer and bl_dark(). BL_FREQ_HZ is the only place the frequency is set: try a new value on the bedside unit
 * before changing it here.
 */
#include <math.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "dash.h"

#define BL_GPIO 38
#define BL_FREQ_HZ 25000
#define BL_BITS LEDC_TIMER_10_BIT
#define BL_MAX (1 << 10)
#define BL_MODE LEDC_LOW_SPEED_MODE
#define BL_TIMER LEDC_TIMER_0
#define BL_CH LEDC_CHANNEL_0
#define STEP_US 10000

static const char *TAG = "dash";

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static float level = 0, from = 0, to = 0; /* perceptual 0..100 */
static int64_t t0, dur_us;
static int duty_now = -1;
static esp_timer_handle_t stepper;
static bool stepping; /* stepper is running (under `lock`) */

int bl_duty_for(float pct)
{
    if (pct <= 0) return 0;
    if (pct >= 100) return BL_MAX;
    float y = pct > 8 ? powf((pct + 16) / 116, 3) : pct / 903.3f;
    int d = (int)lroundf(y * BL_MAX);
    return d < 1 ? 1 : d;
}

static void apply(int duty)
{
    if (duty == duty_now) return;
    duty_now = duty;
    if (duty >= BL_MAX) {
        ledc_stop(BL_MODE, BL_CH, 1); /* idle level high: a solid 100 %, no PWM */
    } else {
        ledc_set_duty(BL_MODE, BL_CH, duty);
        ledc_update_duty(BL_MODE, BL_CH); /* also re-enables the output after ledc_stop() */
    }
}

static void step(void *arg)
{
    taskENTER_CRITICAL(&lock);
    int64_t t = esp_timer_get_time() - t0;
    if (t >= dur_us) {
        level = to;
    } else {
        float x = (float)t / (float)dur_us;
        level = from + (to - from) * x * x * (3 - 2 * x); /* smoothstep: monotonic, soft at both ends */
    }
    float now = level;
    if (level == to) {
        /* Faded in full: stop until the next bl_set(). Stopping a timer from its own callback is allowed;
         * doing it under `lock` means a bl_set() racing with this step either lands before (and this step
         * keeps going) or after (and restarts the timer). */
        stepping = false;
        esp_timer_stop(stepper);
    }
    taskEXIT_CRITICAL(&lock);
    apply(bl_duty_for(now));
}

/* Before the panel starts (as 0.3.1 did): the pin low as a plain GPIO, so the backlight stays dark until
 * bl_init() hands it to LEDC at duty 0 and the first frame fades it in. */
void bl_dark(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    gpio_set_level(BL_GPIO, 0);
}

void bl_init(void)
{
    ledc_timer_config_t timer = {
        .speed_mode = BL_MODE,
        .duty_resolution = BL_BITS,
        .timer_num = BL_TIMER,
        .freq_hz = BL_FREQ_HZ,
        .clk_cfg = LEDC_USE_APB_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));
    ledc_channel_config_t ch = {
        .gpio_num = BL_GPIO,
        .speed_mode = BL_MODE,
        .channel = BL_CH,
        .timer_sel = BL_TIMER,
        .duty = 0, /* dark until the first frame is drawn */
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch));
    duty_now = 0;
    ESP_LOGI(TAG, "backlight: LEDC %lu Hz, 10-bit, GPIO%d", (unsigned long)ledc_get_freq(BL_MODE, BL_TIMER), BL_GPIO);

    const esp_timer_create_args_t args = {.callback = step, .name = "backlight"};
    ESP_ERROR_CHECK(esp_timer_create(&args, &stepper)); /* started by bl_set() */
}

void bl_set(int pct, int fade_ms)
{
    float target = pct < 0 ? 0 : pct > 100 ? 100 : (float)pct;
    taskENTER_CRITICAL(&lock);
    if (target != to) {
        from = level;
        to = target;
        t0 = esp_timer_get_time();
        dur_us = fade_ms > 0 ? fade_ms * 1000LL : 1;
        if (!stepping) {
            stepping = true;
            esp_timer_start_periodic(stepper, STEP_US);
        }
    }
    taskEXIT_CRITICAL(&lock);
}
