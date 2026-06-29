#include "ntp_client.hpp"
#include "gps.hpp"

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "hardware/sync.h"

#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"

#include <array>
#include <chrono>
#include <cstdio>

namespace
{
constexpr const char* kNtpServer = "pool.ntp.org";
constexpr uint16_t kNtpPort = 123;
constexpr uint32_t kNtpDelta = 2208988800u;  // Seconds between 1900 and 1970
constexpr uint32_t kWifiRetryMs = 15000;
constexpr uint32_t kNtpRetryMs = 10000;
constexpr uint32_t kNtpPollMs = 30 * 60 * 1000;
constexpr uint32_t kNtpRequestTimeoutMs = 5000;

bool sta_mode_enabled = false;
bool wifi_connected = false;
bool request_in_flight = false;
bool gps_seeded_for_outage = false;
int32_t aid_pos_lat_e7 = 0;
int32_t aid_pos_lon_e7 = 0;
int32_t aid_pos_alt_cm = 0;
uint8_t aid_pos_valid = 0;
absolute_time_t next_wifi_attempt;
absolute_time_t next_ntp_attempt;
absolute_time_t ntp_request_deadline;

uint64_t clock_offset_us = 0;
uint32_t time_accuracy_ns = 0xFFFFFFFF;

udp_pcb* ntp_pcb = nullptr;
ip_addr_t ntp_server_addr;

bool is_time_ready(absolute_time_t t)
{
    return absolute_time_diff_us(get_absolute_time(), t) <= 0;
}

void schedule_ntp_retry(uint32_t delay_ms)
{
    request_in_flight = false;
    next_ntp_attempt = delayed_by_ms(get_absolute_time(), delay_ms);
}

void disable_sta_mode()
{
    if (!sta_mode_enabled)
    {
        return;
    }

    cyw43_arch_disable_sta_mode();
    sta_mode_enabled = false;
    wifi_connected = false;
    request_in_flight = false;
}

void ntp_send_request()
{
    if (!ntp_pcb)
    {
        return;
    }

    std::array<uint8_t, 48> payload{};
    payload[0] = 0x1b;

    cyw43_arch_lwip_begin();
    pbuf* packet = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(payload.size()), PBUF_RAM);
    if (packet)
    {
        memcpy(packet->payload, payload.data(), payload.size());
        udp_sendto(ntp_pcb, packet, &ntp_server_addr, kNtpPort);
        pbuf_free(packet);
        request_in_flight = true;
        ntp_request_deadline = delayed_by_ms(get_absolute_time(), kNtpRequestTimeoutMs);
    }
    else
    {
        schedule_ntp_retry(kNtpRetryMs);
    }
    cyw43_arch_lwip_end();
}

void ntp_dns_found(const char* hostname, const ip_addr_t* ipaddr, void* arg)
{
    (void)hostname;
    (void)arg;

    if (!ipaddr)
    {
        schedule_ntp_retry(kNtpRetryMs);
        return;
    }

    ntp_server_addr = *ipaddr;
    ntp_send_request();
}

void ntp_recv(void* arg, udp_pcb* pcb, pbuf* p, const ip_addr_t* addr, u16_t port)
{
    (void)arg;
    (void)pcb;

    bool valid = false;
    if (p && ip_addr_cmp(addr, &ntp_server_addr) && port == kNtpPort && p->tot_len >= 48)
    {
        uint8_t mode = pbuf_get_at(p, 0) & 0x7;
        uint8_t stratum = pbuf_get_at(p, 1);
        if (mode == 0x4 && stratum != 0)
        {
            uint8_t sec_buf[8] = {0};
            pbuf_copy_partial(p, sec_buf, sizeof(sec_buf), 40);
            uint32_t seconds_since_1900 =
                (static_cast<uint32_t>(sec_buf[0]) << 24) |
                (static_cast<uint32_t>(sec_buf[1]) << 16) |
                (static_cast<uint32_t>(sec_buf[2]) <<  8) |
                 static_cast<uint32_t>(sec_buf[3]);
            uint32_t fractional_part =
                (static_cast<uint32_t>(sec_buf[4]) << 24) |
                (static_cast<uint32_t>(sec_buf[5]) << 16) |
                (static_cast<uint32_t>(sec_buf[6]) <<  8) |
                 static_cast<uint32_t>(sec_buf[7]);

            if (seconds_since_1900 > kNtpDelta)
            {
                uint32_t seconds_since_1970 = seconds_since_1900 - kNtpDelta;
                uint64_t now_us = to_us_since_boot(get_absolute_time());
                uint64_t ntp_subsec_us = static_cast<uint64_t>(fractional_part) / 4295u;
                uint64_t new_offset = 
                    static_cast<uint64_t>(seconds_since_1970) * 1'000'000ull + 
                    ntp_subsec_us -
                    now_us;

                Time_us ntp_time = Time_us(std::chrono::microseconds(
                    static_cast<uint64_t>(seconds_since_1970) * 1'000'000ull + ntp_subsec_us));

                uint32_t ints = save_and_disable_interrupts();
                clock_offset_us = new_offset;
                time_accuracy_ns = 50'000'000;  // Assume tens-of-ms class over Wi-Fi WAN.
                restore_interrupts(ints);

                if (!gps_seeded_for_outage)
                {
                    gps_init_time(ntp_time, time_accuracy_ns);
                    if (aid_pos_valid)
                    {
                        gps_init_position(aid_pos_lat_e7, aid_pos_lon_e7, aid_pos_alt_cm, 5'000);
                    }
                    gps_seeded_for_outage = true;
                }

                valid = true;
            }
        }
    }

    if (p)
    {
        pbuf_free(p);
    }

    if (valid)
    {
        printf("NTP sync successful\n");
        request_in_flight = false;
        next_ntp_attempt = delayed_by_ms(get_absolute_time(), kNtpPollMs);
        disable_sta_mode();
    }
    else
    {
        printf("NTP response invalid\n");
        schedule_ntp_retry(kNtpRetryMs);
    }
}
}

void ntp_client_init()
{
    next_wifi_attempt = get_absolute_time();
    next_ntp_attempt = get_absolute_time();
    ntp_request_deadline = delayed_by_ms(get_absolute_time(), kNtpRequestTimeoutMs);
    sta_mode_enabled = false;
    wifi_connected = false;
    request_in_flight = false;
    gps_seeded_for_outage = false;

    cyw43_arch_lwip_begin();
    ntp_pcb = udp_new_ip_type(IPADDR_TYPE_ANY);
    if (ntp_pcb)
    {
        udp_recv(ntp_pcb, ntp_recv, nullptr);
    }
    cyw43_arch_lwip_end();
}

void ntp_client_tick(const Config& config)
{
    uint32_t ints = save_and_disable_interrupts();
    aid_pos_lat_e7 = config.pos_lat_e7;
    aid_pos_lon_e7 = config.pos_lon_e7;
    aid_pos_alt_cm = config.pos_alt_cm;
    aid_pos_valid = config.pos_valid;
    restore_interrupts(ints);

    bool gps_has_time = gps_get_clock_offset_us() > 0;

    if (gps_has_time)
    {
        // GPS has valid UTC again. Stop using Wi-Fi/NTP until the next outage.
        gps_seeded_for_outage = false;
        disable_sta_mode();
        return;
    }

    if (config.wifi_ssid[0] == '\0')
    {
        disable_sta_mode();
        schedule_ntp_retry(kNtpRetryMs);
        return;
    }

    uint64_t ntp_offset_snapshot = 0;
    {
        uint32_t ints2 = save_and_disable_interrupts();
        ntp_offset_snapshot = clock_offset_us;
        restore_interrupts(ints2);
    }

    bool ntp_due = (ntp_offset_snapshot == 0) || is_time_ready(next_ntp_attempt);
    if (!ntp_due)
    {
        // Keep Wi-Fi down between NTP refreshes to minimize power and airtime.
        disable_sta_mode();
        return;
    }

    if (!sta_mode_enabled)
    {
        cyw43_arch_enable_sta_mode();
        sta_mode_enabled = true;
        next_wifi_attempt = get_absolute_time();
    }

    if (!wifi_connected && is_time_ready(next_wifi_attempt))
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
            return;
        }
    }

    if (!wifi_connected)
    {
        return;
    }

    if (request_in_flight)
    {
        if (is_time_ready(ntp_request_deadline))
        {
            printf("NTP request timed out\n");
            schedule_ntp_retry(kNtpRetryMs);
        }
        return;
    }

    if (!is_time_ready(next_ntp_attempt))
    {
        return;
    }

    err_t err = dns_gethostbyname(kNtpServer, &ntp_server_addr, ntp_dns_found, nullptr);
    if (err == ERR_OK)
    {
        ntp_send_request();
    }
    else if (err != ERR_INPROGRESS)
    {
        printf("NTP DNS request failed: %d\n", err);
        schedule_ntp_retry(kNtpRetryMs);
    }
}

uint64_t ntp_get_clock_offset_us()
{
    uint32_t ints = save_and_disable_interrupts();
    uint64_t value = clock_offset_us;
    restore_interrupts(ints);
    return value;
}

uint32_t ntp_get_time_accuracy_ns()
{
    uint32_t ints = save_and_disable_interrupts();
    uint32_t value = time_accuracy_ns;
    restore_interrupts(ints);
    return value;
}
