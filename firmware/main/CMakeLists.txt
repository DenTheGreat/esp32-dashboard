file(GLOB FONT_SRCS "fonts/*.c")
idf_component_register(SRCS "main.c" "link.c" "backlight.c" "settings.c" "ui.c" "ui_bar.c" "ui_settings.c" "ui_controls.c" "ui_clock.c" "ui_stats.c" "ui_weather.c" "ui_bomb.c" "ui_gaming.c" ${FONT_SRCS}
                       INCLUDE_DIRS ".")
