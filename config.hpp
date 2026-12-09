#pragma once
#include <cstdint>
#include "time.hpp"

struct Config
{
	static const uint32_t magic = 0x6e1b84d3;  // Random
	// If you change this struct, you must also change the magic!
	TimeZone time_zone;
	uint8_t brightness;
};

void config_read_from_flash(Config& config);
void config_write_to_flash(const Config& config);