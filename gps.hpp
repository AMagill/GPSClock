#pragma once
#include "pico/stdlib.h"
#include "hardware/uart.h"
#include "time.hpp"
#include <cstdint>

void gps_init_io(uart_inst_t* uart, uint baud, uint rx_pin, uint tx_pin);
void gps_init_comms();
// Bridges the host UART to the GPS for u-center, and sends log output there as UBX-INF-DEBUG
void gps_init_host_port(uart_inst_t* host_uart);
void gps_on_pps();
uint64_t gps_get_clock_offset_us();
uint32_t gps_get_time_accuracy_ns();
// Call periodically from thread context
void gps_tick();
