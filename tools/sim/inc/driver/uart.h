#pragma once
#include <stdio.h>
#include <stddef.h>
#define UART_NUM_0 0
#define ESP_ERROR_CHECK(x) (void)(x)
extern char sim_tx_log[4096];
static inline int uart_driver_install(int port, int rx, int tx, int q, void *h, int f) { return 0; }
extern int sim_baud, sim_first_tx_baud;
static inline int uart_set_baudrate(int port, unsigned baud) { (void)port; sim_baud = (int)baud; return 0; }
static inline int uart_read_bytes(int port, void *buf, size_t n, int ticks) { return 0; }
static inline int uart_write_bytes(int port, const void *buf, size_t n)
{
    if (!sim_first_tx_baud) sim_first_tx_baud = sim_baud ? sim_baud : 115200;
    size_t at = 0; while (sim_tx_log[at]) at++;
    if (at + n < sizeof(sim_tx_log)) { for (size_t i = 0; i < n; i++) sim_tx_log[at + i] = ((const char *)buf)[i]; sim_tx_log[at + n] = 0; }
    printf("[tx] %.*s", (int)n, (const char *)buf);
    return (int)n;
}
