#pragma once
#include <cstdint>

struct Config
{
	static const uint32_t magic = 0x4b7a3e19;  // Random
	// If you change this struct, you must also change the magic!
	int32_t time_zone;
	uint8_t brightness;
	char wifi_ssid[33];
	char wifi_password[65];
	int32_t pos_lat_e7;
	int32_t pos_lon_e7;
	int32_t pos_alt_cm;
	uint8_t pos_valid;
};

void config_read_from_flash(Config& config);
void config_write_to_flash(const Config& config);