#pragma once
#include <stdio.h>
#include "esp_err.h"
#define ESP_LOGE(tag, fmt, ...) printf("[log] E %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) printf("[log] W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) printf("[log] I %s: " fmt "\n", tag, ##__VA_ARGS__)
