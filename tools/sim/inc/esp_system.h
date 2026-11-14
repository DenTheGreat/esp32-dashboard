#pragma once
/* esp_reset_reason() for link.c's rst= field: the IDF 5.5 enum, and a reason the sim sets (POWERON by default). */
typedef enum {
    ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT,
    ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_SDIO, ESP_RST_USB, ESP_RST_JTAG, ESP_RST_EFUSE,
    ESP_RST_PWR_GLITCH, ESP_RST_CPU_LOCKUP,
} esp_reset_reason_t;
static int sim_reset_reason = ESP_RST_POWERON;
static inline esp_reset_reason_t esp_reset_reason(void) { return (esp_reset_reason_t)sim_reset_reason; }
