#pragma once
/* Host stub for the dash sim: link.c and backlight.c are compiled into the sim (single-threaded, so
 * critical sections are no-ops). */
#define pdMS_TO_TICKS(ms) (ms)
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
