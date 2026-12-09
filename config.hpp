#pragma once
#include <cstdint>

struct Config
{
	static const uint32_t magic = 0x9d2c51e6;  // Random
	// If you change this struct, you must also change the magic, and migrate the old one in config.cpp
	int32_t time_zone;
	uint8_t brightness;
};

void config_read_from_flash(Config& config);
void config_write_to_flash(const Config& config);