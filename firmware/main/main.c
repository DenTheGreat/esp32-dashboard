/**
 * PC dashboard for the Guition ESP32-4848S040 (ESP32-S3, 480x480 ST7701S RGB panel, GT911 touch).
 * Panel bring-up is copied from spike-clock, which is proven on this board; see HARDWARE.md.
 * The serial protocol is in PROTOCOL.md and implemented in link.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_lcd_st7701.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "dash.h"

#define LCD_W 480
#define LCD_H 480
#define PIN_TOUCH_SDA 19
#define PIN_TOUCH_SCL 45

static const char *TAG = "dash";

static const st7701_lcd_init_cmd_t init_cmds[] = {
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x10}, 5, 0},
    {0xC0, (uint8_t[]){0x3B, 0x00}, 2, 0},
    {0xC1, (uint8_t[]){0x0D, 0x02}, 2, 0},
    {0xC2, (uint8_t[]){0x31, 0x05}, 2, 0},
    {0xCD, (uint8_t[]){0x00}, 1, 0},
    {0xB0, (uint8_t[]){0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18}, 16, 0},
    {0xB1, (uint8_t[]){0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x11}, 5, 0},
    {0xB0, (uint8_t[]){0x60}, 1, 0},
    {0xB1, (uint8_t[]){0x32}, 1, 0},
    {0xB2, (uint8_t[]){0x07}, 1, 0},
    {0xB3, (uint8_t[]){0x80}, 1, 0},
    {0xB5, (uint8_t[]){0x49}, 1, 0},
    {0xB7, (uint8_t[]){0x85}, 1, 0},
    {0xB8, (uint8_t[]){0x21}, 1, 0},
    {0xC1, (uint8_t[]){0x78}, 1, 0},
    {0xC2, (uint8_t[]){0x78}, 1, 0},
    {0xE0, (uint8_t[]){0x00, 0x1B, 0x02}, 3, 0},
    {0xE1, (uint8_t[]){0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44}, 11, 0},
    {0xE2, (uint8_t[]){0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00}, 12, 0},
    {0xE3, (uint8_t[]){0x00, 0x00, 0x11, 0x11}, 4, 0},
    {0xE4, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE5, (uint8_t[]){0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0}, 16, 0},
    {0xE6, (uint8_t[]){0x00, 0x00, 0x11, 0x11}, 4, 0},
    {0xE7, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE8, (uint8_t[]){0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0}, 16, 0},
    {0xEB, (uint8_t[]){0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40}, 7, 0},
    {0xEC, (uint8_t[]){0x3C, 0x00}, 2, 0},
    {0xED, (uint8_t[]){0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x13}, 5, 0},
    {0xE5, (uint8_t[]){0xE4}, 1, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x00}, 5, 0},
    /* COLMOD 18-bit (RGB666), as in the vendor's st7701_type1_init_operations. The stock dump never set
     * it; without it the panel stays in its 24-bit default and misreads the colour lines (purple greys). */
    {0x3A, (uint8_t[]){0x60}, 1, 0},
    {0x11, NULL, 0, 120},
    {0x29, NULL, 0, 0},
};

static esp_lcd_panel_handle_t panel_start(void)
{
    spi_line_config_t line_config = {
        .cs_io_type = IO_TYPE_GPIO,
        .cs_gpio_num = 39,
        .scl_io_type = IO_TYPE_GPIO,
        .scl_gpio_num = 48,
        .sda_io_type = IO_TYPE_GPIO,
        .sda_gpio_num = 47,
        .io_expander = NULL,
    };
    esp_lcd_panel_io_3wire_spi_config_t io_config = ST7701_PANEL_IO_3WIRE_SPI_CONFIG(line_config, 0);
    esp_lcd_panel_io_handle_t io;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_3wire_spi(&io_config, &io));

    esp_lcd_rgb_panel_config_t rgb_config = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = 16 * 1000 * 1000,
            .h_res = LCD_W,
            .v_res = LCD_H,
            .hsync_pulse_width = 10,
            .hsync_back_porch = 10,
            .hsync_front_porch = 20,
            .vsync_pulse_width = 10,
            .vsync_back_porch = 10,
            .vsync_front_porch = 10,
        },
        .data_width = 16,
        .bits_per_pixel = 16,
        /* Two PSRAM framebuffers: LVGL draws into the hidden one and esp_lvgl_port swaps
         * them only after the bounce buffer has finished reading the shown one (no tearing). */
        .num_fbs = 2,
        .bounce_buffer_size_px = LCD_W * 10,
        .dma_burst_size = 64,
        .hsync_gpio_num = 16,
        .vsync_gpio_num = 17,
        .de_gpio_num = 18,
        .pclk_gpio_num = 21,
        .disp_gpio_num = -1,
        /* B0..B4, G0..G5, R0..R4: the vendor demo's order (Arduino_ESP32RGBPanel in the vendor zip). */
        .data_gpio_nums = {4, 5, 6, 7, 15, 8, 20, 3, 46, 9, 10, 11, 12, 13, 14, 0},
        .flags.fb_in_psram = 1,
    };
    st7701_vendor_config_t vendor_config = {
        .init_cmds = init_cmds,
        .init_cmds_size = sizeof(init_cmds) / sizeof(init_cmds[0]),
        .rgb_config = &rgb_config,
        .flags = {
            .mirror_by_cmd = 1,
            .enable_io_multiplex = 0,
        },
    };
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_config,
    };
    esp_lcd_panel_handle_t panel;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7701(io, &panel_config, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    esp_lcd_panel_disp_on_off(panel, true);
    return panel;
}

/* Returns NULL if the GT911 does not answer; the dashboard still runs, just without swiping.
 * The GT911 has no reset line here and is polled every 15 ms, so an ESP reset can land in the
 * middle of a transfer and leave it holding SDA low: clear the bus and retry. INT is not wired
 * either, so also try the GT911's other address in case it latched that one at power-up. */
static esp_lcd_touch_handle_t touch_start(void)
{
    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_TOUCH_SDA,
        .scl_io_num = PIN_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &bus));

    esp_lcd_touch_config_t touch_config = {
        .x_max = LCD_W,
        .y_max = LCD_H,
        .rst_gpio_num = -1,
        .int_gpio_num = -1,
    };
    static const uint8_t addrs[] = {ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS, ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP};
    for (int attempt = 0; attempt < 3; attempt++) {
        for (int a = 0; a < 2; a++) {
            esp_lcd_panel_io_i2c_config_t io_config = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
            io_config.dev_addr = addrs[a];
            io_config.scl_speed_hz = 400 * 1000;
            esp_lcd_panel_io_handle_t io;
            ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(bus, &io_config, &io));
            esp_lcd_touch_handle_t touch = NULL;
            if (esp_lcd_touch_new_i2c_gt911(io, &touch_config, &touch) == ESP_OK) return touch;
            esp_lcd_panel_io_del(io);
        }
        i2c_master_bus_reset(bus);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "GT911 not found, touch disabled");
    return NULL;
}

static void set_time_from_build(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    struct tm tm = {0};
    sscanf(__DATE__, "%3s %d %d", mon, &tm.tm_mday, &tm.tm_year);
    sscanf(__TIME__, "%d:%d:%d", &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
    tm.tm_mon = (int)((strstr(months, mon) - months) / 3);
    tm.tm_year -= 1900;
    struct timeval tv = {.tv_sec = mktime(&tm)};
    settimeofday(&tv, NULL);
}

void app_main(void)
{
    set_time_from_build();
    bl_dark(); /* as 0.3.1: the pin low before the panel starts */
    /* Created on core 0, so the RGB bounce-buffer ISR runs there; LVGL renders on core 1. */
    esp_lcd_panel_handle_t panel = panel_start();
    esp_lcd_touch_handle_t touch = touch_start();
    /* After the panel and touch, as in 0.3.1 (0.3.2 ran these first and showed scanout artifacts; cause not
     * isolated). Still dark: LEDC takes the pin over at duty 0. */
    bl_init();       /* LEDC at 25 kHz (backlight.c) */
    settings_init(); /* the stored settings, before the UI builds the settings tile */

    lvgl_port_cfg_t port_config = ESP_LVGL_PORT_INIT_CONFIG();
    port_config.task_affinity = 1;
    /* 8 KB overflowed on the bedside unit (same port, same LVGL: lv_color_over32 while rendering a swipe); 0.3.3
     * ran 16 KB and the desk measured at most 7.6 KB used after an hour of use. This task also runs the debounced
     * NVS write of the brightness, so the stack stays in internal RAM (the default caps). */
    port_config.task_stack = 12288;
    ESP_ERROR_CHECK(lvgl_port_init(&port_config));

    const lvgl_port_display_cfg_t disp_config = {
        .panel_handle = panel,
        .buffer_size = LCD_W * LCD_H,
        .double_buffer = true,
        .hres = LCD_W,
        .vres = LCD_H,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .direct_mode = 1,
        },
    };
    const lvgl_port_display_rgb_cfg_t rgb_config = {
        .flags = {
            .bb_mode = 1,
            .avoid_tearing = 1,
        },
    };
    lv_display_t *disp = lvgl_port_add_disp_rgb(&disp_config, &rgb_config);
    if (disp == NULL) {
        ESP_LOGE(TAG, "LVGL display init failed");
        abort();
    }
    if (touch != NULL) {
        const lvgl_port_touch_cfg_t touch_config = {
            .disp = disp,
            .handle = touch,
        };
        if (lvgl_port_add_touch(&touch_config) == NULL) {
            ESP_LOGW(TAG, "LVGL touch init failed");
        }
    }

    lvgl_port_lock(0);
    /* The UI's long-lived objects and styles (~90 KB) go to PSRAM: malloc puts anything under
     * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL in internal RAM first, and the desk ran out of headroom there for LVGL's
     * render scratch, the bounce buffers' neighbours and the stacks (0.3.2/0.3.3 artifacts). Only this build window
     * prefers PSRAM; afterwards runtime allocations (render scratch, label text, animations) are internal-first
     * again. Nothing else allocates meanwhile: the LVGL task waits for this lock and the link has not started. */
    heap_caps_malloc_extmem_enable(0);
    /* Neutral theme colours, so no LVGL default (blue/purple) can leak into a widget. */
    lv_display_set_theme(disp, lv_theme_default_init(disp, lv_color_hex(0xe8e8e8), lv_color_hex(0x888888), true,
                                                     LV_FONT_DEFAULT));
    ui_create();
    heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
    lvgl_port_unlock();

    link_start();
    vTaskDelay(pdMS_TO_TICKS(150)); /* let LVGL draw the first frame before the light comes on */
    bl_set(setting_get(SET_BRIGHT), 300);
}
