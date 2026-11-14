#pragma once
#include "lvgl.h"
static inline int lvgl_port_lock(int t) { (void)t; return 1; }
static inline void lvgl_port_unlock(void) {}
