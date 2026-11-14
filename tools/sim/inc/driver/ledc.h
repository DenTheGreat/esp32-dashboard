#pragma once
/* LEDC stub: records what backlight.c drives, so the sim can check the duty, the fades and 100 % = held high. */
#include <stdint.h>
#include "esp_err.h"
typedef enum { LEDC_LOW_SPEED_MODE } ledc_mode_t;
typedef enum { LEDC_TIMER_0 } ledc_timer_t;
typedef enum { LEDC_CHANNEL_0 } ledc_channel_t;
typedef enum { LEDC_TIMER_10_BIT = 10 } ledc_timer_bit_t;
typedef enum { LEDC_USE_APB_CLK = 1 } ledc_clk_cfg_t;
typedef struct { ledc_mode_t speed_mode; ledc_timer_bit_t duty_resolution; ledc_timer_t timer_num; uint32_t freq_hz; ledc_clk_cfg_t clk_cfg; } ledc_timer_config_t;
typedef struct { int gpio_num; ledc_mode_t speed_mode; ledc_channel_t channel; ledc_timer_t timer_sel; uint32_t duty; int hpoint; } ledc_channel_config_t;
extern int sim_duty, sim_held_high, sim_ledc_freq, sim_ledc_bits;
esp_err_t ledc_timer_config(const ledc_timer_config_t *c);
esp_err_t ledc_channel_config(const ledc_channel_config_t *c);
uint32_t ledc_get_freq(ledc_mode_t m, ledc_timer_t t);
esp_err_t ledc_set_duty(ledc_mode_t m, ledc_channel_t c, uint32_t duty);
esp_err_t ledc_update_duty(ledc_mode_t m, ledc_channel_t c);
esp_err_t ledc_stop(ledc_mode_t m, ledc_channel_t c, uint32_t idle_level);
