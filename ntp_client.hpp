#pragma once

#include "config.hpp"
#include <cstdint>

void ntp_client_init();
void ntp_client_tick(const Config& config);
uint64_t ntp_get_clock_offset_us();
uint32_t ntp_get_time_accuracy_ns();
