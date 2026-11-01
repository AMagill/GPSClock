#pragma once

#include "config.hpp"
#include <cstdint>

// Wi-Fi stays up while any user holds it, and powers down when the last one releases.
enum WifiUser : uint8_t
{
    WIFI_USER_NTP       = 1 << 0,
    WIFI_USER_EPHEMERIS = 1 << 1,
};

// Brings up Wi-Fi if needed (blocks while connecting).  Returns true once connected.
bool wifi_acquire(const Config& config, WifiUser user);
void wifi_release(WifiUser user);
