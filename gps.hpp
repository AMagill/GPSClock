#pragma once
#include "pico/stdlib.h"
#include "hardware/uart.h"
#include "time.hpp"
#include <cstdint>
#include <array>
#include <span>
#include <string_view>

struct GpsLockPosition
{
	int32_t lat_e7;
	int32_t lon_e7;
	int32_t alt_mm;
};

void gps_init_io(uart_inst_t* uart, uint baud, uint rx_pin, uint tx_pin);
void gps_init_comms();
// Bridges the host UART to the GPS for u-center, and sends log output there as UBX-INF-DEBUG
void gps_init_host_port(uart_inst_t* host_uart);
void gps_init_time(Time_us utc_time, uint32_t accuracy_ns);
void gps_init_position(int32_t lat_e7, int32_t lon_e7, int32_t alt_cm, uint32_t accuracy_cm);
void gps_on_pps();
uint64_t gps_get_clock_offset_us();
uint32_t gps_get_time_accuracy_ns();
bool gps_take_new_lock_position(GpsLockPosition& position);
bool gps_has_fix();
void gps_send_ephemeris(std::span<const uint8_t> mga_gps_eph);
