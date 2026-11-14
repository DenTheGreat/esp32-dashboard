#pragma once
typedef void *TaskHandle_t;
static inline int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, int stack, void *arg, int prio, void *handle, int core)
{ (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)handle; (void)core; return 1; }
static inline TaskHandle_t xTaskGetHandle(const char *name) { (void)name; return NULL; }
static inline unsigned uxTaskGetStackHighWaterMark(TaskHandle_t t) { (void)t; return 0; }
