#pragma once
/* GPIO stub: backlight.c's bl_dark() drives GPIO38 low before LEDC takes it over. */
#include <stdint.h>
#include "esp_err.h"
typedef enum { GPIO_MODE_OUTPUT = 2 } gpio_mode_t;
typedef struct { uint64_t pin_bit_mask; gpio_mode_t mode; } gpio_config_t;
extern int sim_gpio38; /* -1 = never driven */
static inline esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
static inline esp_err_t gpio_set_level(int pin, uint32_t level) { if (pin == 38) sim_gpio38 = (int)level; return ESP_OK; }
