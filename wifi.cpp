#include "wifi.hpp"

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"

#include <cstdio>

namespace
{
constexpr uint32_t kWifiRetryMs = 15000;

uint8_t users = 0;
bool sta_mode_enabled = false;
bool wifi_connected = false;
absolute_time_t next_wifi_attempt;
}

bool wifi_acquire(const Config& config, WifiUser user)
{
    users |= user;

    if (!sta_mode_enabled)
    {
        cyw43_arch_enable_sta_mode();
        sta_mode_enabled = true;
        wifi_connected = false;
        next_wifi_attempt = get_absolute_time();
    }

    if (!wifi_connected && absolute_time_diff_us(get_absolute_time(), next_wifi_attempt) <= 0)
    {
        const uint32_t auth = (config.wifi_password[0] == '\0') ? CYW43_AUTH_OPEN : CYW43_AUTH_WPA2_AES_PSK;
        printf("Connecting Wi-Fi SSID '%s'...\n", config.wifi_ssid);
        int err = cyw43_arch_wifi_connect_timeout_ms(config.wifi_ssid, config.wifi_password, auth, 15000);
        if (err == 0)
        {
            printf("Wi-Fi connected\n");
            wifi_connected = true;
        }
        else
        {
            printf("Wi-Fi connect failed: %d\n", err);
            next_wifi_attempt = delayed_by_ms(get_absolute_time(), kWifiRetryMs);
        }
    }

    return wifi_connected;
}

void wifi_release(WifiUser user)
{
    users &= ~user;
    if (users != 0 || !sta_mode_enabled)
    {
        return;
    }

    cyw43_arch_disable_sta_mode();
    sta_mode_enabled = false;
    wifi_connected = false;
}
