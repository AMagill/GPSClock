#include "ephemeris.hpp"
#include "gps.hpp"
#include "ntp_client.hpp"
#include "wifi.hpp"

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"

#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"

#include <array>
#include <bitset>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

// Defines NTRIP_USER and NTRIP_PASSWORD for your IGS-IP account.  Not committed.
#if __has_include("ntrip_credentials.h")
#include "ntrip_credentials.h"
#endif
#ifndef NTRIP_USER
#define NTRIP_USER ""
#define NTRIP_PASSWORD ""
#endif

namespace
{
constexpr const char* kCaster = "products.igs-ip.net";
constexpr uint16_t kCasterPort = 2101;
constexpr const char* kMountpoint = "BCEP01BKG0";  // GPS broadcast ephemerides as RTCM 1019
constexpr uint32_t kRefreshMs = 2 * 60 * 60 * 1000;  // Ephemerides are issued every 2 h, and good for ~4 h
constexpr uint32_t kRetryMs = 5 * 60 * 1000;
constexpr uint32_t kFetchMs = 20000;  // The caster repeats every satellite every few seconds
constexpr size_t kNumSvs = 32;
constexpr size_t kMgaEphSize = 68;

enum class State { Idle, Fetching };

State state = State::Idle;
volatile bool stream_ended = false;
absolute_time_t next_fetch;  // Zero, so the first fetch is due right away
absolute_time_t fetch_deadline;

ip_addr_t caster_addr;
tcp_pcb* pcb = nullptr;

std::array<char, 64> status_line;
size_t status_pos = 0;
bool status_done = false;

std::array<uint8_t, 1029> rtcm_buf;  // Largest possible RTCM 3 frame
size_t rtcm_pos = 0;

std::array<std::array<uint8_t, kMgaEphSize>, kNumSvs> ephemerides;
std::bitset<kNumSvs> have_ephemeris;

bool is_time_ready(absolute_time_t t)
{
    return absolute_time_diff_us(get_absolute_time(), t) <= 0;
}

uint32_t crc24q(std::span<const uint8_t> data)
{
    uint32_t crc = 0;
    for (uint8_t b : data)
    {
        crc ^= static_cast<uint32_t>(b) << 16;
        for (int i = 0; i < 8; i++)
        {
            crc <<= 1;
            if (crc & 0x1000000)
                crc ^= 0x1864CFB;
        }
    }
    return crc & 0xFFFFFF;
}

class BitReader
{
public:
    explicit BitReader(std::span<const uint8_t> data) : data(data) {}

    uint32_t u(int bits)
    {
        uint32_t value = 0;
        for (int i = 0; i < bits; i++, pos++)
            value = (value << 1) | ((data[pos / 8] >> (7 - pos % 8)) & 1);
        return value;
    }

    int32_t s(int bits)
    {
        uint32_t value = u(bits);
        if (bits < 32 && (value & (1u << (bits - 1))))
            value |= ~0u << bits;  // Sign extend
        return static_cast<int32_t>(value);
    }

private:
    std::span<const uint8_t> data;
    size_t pos = 0;
};

template <typename T>
void put(uint8_t*& out, T value)
{
    std::memcpy(out, &value, sizeof(T));
    out += sizeof(T);
}

// RTCM 1019 and UBX-MGA-GPS-EPH both carry the raw LNAV subframe fields with the
// same scale factors, so this is just a reshuffle.
void handle_rtcm_1019(std::span<const uint8_t> msg)
{
    BitReader r(msg);
    r.u(12);                        // Message number
    uint32_t sv_id    = r.u(6);
    r.u(10);                        // Week.  The receiver infers it from its own time.
    uint8_t  ura      = r.u(4);
    r.u(2);                         // Codes on L2
    int16_t  idot     = r.s(14);
    r.u(8);                         // IODE.  Matches the low 8 bits of IODC.
    uint16_t toc      = r.u(16);
    int8_t   af2      = r.s(8);
    int16_t  af1      = r.s(16);
    int32_t  af0      = r.s(22);
    uint16_t iodc     = r.u(10);
    int16_t  crs      = r.s(16);
    int16_t  delta_n  = r.s(16);
    int32_t  m0       = r.s(32);
    int16_t  cuc      = r.s(16);
    uint32_t e        = r.u(32);
    int16_t  cus      = r.s(16);
    uint32_t sqrt_a   = r.u(32);
    uint16_t toe      = r.u(16);
    int16_t  cic      = r.s(16);
    int32_t  omega0   = r.s(32);
    int16_t  cis      = r.s(16);
    int32_t  i0       = r.s(32);
    int16_t  crc      = r.s(16);
    int32_t  omega    = r.s(32);
    int32_t  omegadot = r.s(24);
    int8_t   tgd      = r.s(8);
    uint8_t  health   = r.u(6);
    r.u(1);                         // L2 P data flag
    uint8_t  fit      = r.u(1);

    if (sv_id < 1 || sv_id > kNumSvs)
        return;

    uint8_t* out = ephemerides[sv_id - 1].data();
    put<uint8_t>(out, 0x01);        // Type
    put<uint8_t>(out, 0x00);        // Version
    put<uint8_t>(out, sv_id);
    put<uint8_t>(out, 0x00);        // Reserved
    put<uint8_t>(out, fit);
    put<uint8_t>(out, ura);
    put<uint8_t>(out, health);
    put<int8_t>(out, tgd);
    put<uint16_t>(out, iodc);
    put<uint16_t>(out, toc);
    put<uint8_t>(out, 0x00);        // Reserved
    put<int8_t>(out, af2);
    put<int16_t>(out, af1);
    put<int32_t>(out, af0);
    put<int16_t>(out, crs);
    put<int16_t>(out, delta_n);
    put<int32_t>(out, m0);
    put<int16_t>(out, cuc);
    put<int16_t>(out, cus);
    put<uint32_t>(out, e);
    put<uint32_t>(out, sqrt_a);
    put<uint16_t>(out, toe);
    put<int16_t>(out, cic);
    put<int32_t>(out, omega0);
    put<int16_t>(out, cis);
    put<int16_t>(out, crc);
    put<int32_t>(out, i0);
    put<int32_t>(out, omega);
    put<int32_t>(out, omegadot);
    put<int16_t>(out, idot);
    put<uint16_t>(out, 0x0000);     // Reserved
    have_ephemeris.set(sv_id - 1);
}

void rtcm_feed(uint8_t b)
{
    // Frame: 0xD3, 6 reserved zero bits, 10 bit length, payload, CRC-24Q
    if (rtcm_pos == 0 && b != 0xD3)
        return;
    rtcm_buf[rtcm_pos++] = b;
    if (rtcm_pos == 2 && (b & 0xFC))
    {
        rtcm_pos = 0;
        return;
    }
    if (rtcm_pos < 3)
        return;

    size_t len = ((rtcm_buf[1] & 0x03) << 8) | rtcm_buf[2];
    if (rtcm_pos < len + 6)
        return;
    rtcm_pos = 0;

    uint32_t crc = (rtcm_buf[len + 3] << 16) | (rtcm_buf[len + 4] << 8) | rtcm_buf[len + 5];
    if (crc != crc24q(std::span(rtcm_buf.data(), len + 3)))
        return;

    auto msg = std::span<const uint8_t>(rtcm_buf.data() + 3, len);
    if (len == 61 && BitReader(msg).u(12) == 1019)
        handle_rtcm_1019(msg);
}

std::string_view base64(std::string_view in, std::span<char> out)
{
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 0;
    for (size_t i = 0; i < in.size() && n + 4 <= out.size(); i += 3)
    {
        uint32_t chunk = static_cast<uint8_t>(in[i]) << 16;
        if (i + 1 < in.size()) chunk |= static_cast<uint8_t>(in[i + 1]) << 8;
        if (i + 2 < in.size()) chunk |= static_cast<uint8_t>(in[i + 2]);
        out[n++] = kAlphabet[(chunk >> 18) & 0x3F];
        out[n++] = kAlphabet[(chunk >> 12) & 0x3F];
        out[n++] = (i + 1 < in.size()) ? kAlphabet[(chunk >> 6) & 0x3F] : '=';
        out[n++] = (i + 2 < in.size()) ? kAlphabet[chunk & 0x3F] : '=';
    }
    return std::string_view(out.data(), n);
}

// lwIP callbacks.  These run in the background IRQ.

void on_tcp_error(void* arg, err_t err)
{
    (void)arg;
    printf("NTRIP connection error: %d\n", err);
    pcb = nullptr;  // Already freed by lwIP
    stream_ended = true;
}

err_t on_tcp_received(void* arg, tcp_pcb* tpcb, pbuf* p, err_t err)
{
    (void)arg;
    (void)err;

    if (!p)
    {
        stream_ended = true;  // Caster closed the connection
        return ERR_OK;
    }

    for (pbuf* q = p; q; q = q->next)
    {
        auto data = std::span(static_cast<const uint8_t*>(q->payload), q->len);
        for (uint8_t b : data)
        {
            if (status_done)
            {
                rtcm_feed(b);
            }
            else if (b == '\n')
            {
                // NTRIP 1 replies "ICY 200 OK".  Anything else is a failure, e.g. "HTTP/1.1 401 Unauthorized".
                status_done = true;
                std::string_view status(status_line.data(), status_pos);
                if (status.find(" 200 ") == std::string_view::npos)
                {
                    printf("NTRIP request failed: %.*s\n", static_cast<int>(status.size()), status.data());
                    stream_ended = true;
                }
            }
            else if (b != '\r' && status_pos < status_line.size())
            {
                status_line[status_pos++] = b;
            }
        }
    }

    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

err_t on_tcp_connected(void* arg, tcp_pcb* tpcb, err_t err)
{
    (void)arg;
    (void)err;

    std::array<char, 128> auth_buf;
    std::array<char, 128> credentials_buf;
    int credentials_len = snprintf(credentials_buf.data(), credentials_buf.size(), "%s:%s", NTRIP_USER, NTRIP_PASSWORD);
    std::string_view auth = base64(std::string_view(credentials_buf.data(), credentials_len), auth_buf);

    std::array<char, 256> request;
    int len = snprintf(request.data(), request.size(),
        "GET /%s HTTP/1.0\r\n"
        "User-Agent: NTRIP GPSClock/0.1\r\n"
        "Authorization: Basic %.*s\r\n"
        "\r\n",
        kMountpoint, static_cast<int>(auth.size()), auth.data());

    err_t write_err = tcp_write(tpcb, request.data(), len, TCP_WRITE_FLAG_COPY);
    if (write_err == ERR_OK)
        write_err = tcp_output(tpcb);
    if (write_err != ERR_OK)
    {
        printf("NTRIP request send failed: %d\n", write_err);
        stream_ended = true;
    }
    return ERR_OK;
}

// Call with the lwIP lock held
void connect_to_caster()
{
    pcb = tcp_new_ip_type(IP_GET_TYPE(&caster_addr));
    if (!pcb)
    {
        stream_ended = true;
        return;
    }

    tcp_recv(pcb, on_tcp_received);
    tcp_err(pcb, on_tcp_error);
    err_t err = tcp_connect(pcb, &caster_addr, kCasterPort, on_tcp_connected);
    if (err != ERR_OK)
    {
        printf("NTRIP connect failed: %d\n", err);
        tcp_abort(pcb);  // Calls on_tcp_error
    }
}

void on_dns_found(const char* hostname, const ip_addr_t* ipaddr, void* arg)
{
    (void)hostname;
    (void)arg;

    if (state != State::Fetching || pcb || stream_ended)
        return;  // Stale lookup

    if (!ipaddr)
    {
        printf("NTRIP DNS lookup failed\n");
        stream_ended = true;
        return;
    }

    caster_addr = *ipaddr;
    connect_to_caster();
}

void start_fetch()
{
    printf("Fetching GPS ephemerides\n");
    state = State::Fetching;
    fetch_deadline = delayed_by_ms(get_absolute_time(), kFetchMs);
    stream_ended = false;
    status_pos = 0;
    status_done = false;
    rtcm_pos = 0;
    have_ephemeris.reset();

    cyw43_arch_lwip_begin();
    err_t err = dns_gethostbyname(kCaster, &caster_addr, on_dns_found, nullptr);
    if (err == ERR_OK)
    {
        connect_to_caster();
    }
    else if (err != ERR_INPROGRESS)
    {
        printf("NTRIP DNS request failed: %d\n", err);
        stream_ended = true;
    }
    cyw43_arch_lwip_end();
}

void finish_fetch()
{
    cyw43_arch_lwip_begin();
    if (pcb)
    {
        tcp_arg(pcb, nullptr);
        tcp_recv(pcb, nullptr);
        tcp_err(pcb, nullptr);
        if (tcp_close(pcb) != ERR_OK)
            tcp_abort(pcb);
        pcb = nullptr;
    }
    cyw43_arch_lwip_end();

    state = State::Idle;
    wifi_release(WIFI_USER_EPHEMERIS);

    // The receiver needs to know roughly what time it is to place ephemerides in the right week.
    // NTP seeds it with that, if GPS doesn't already have it.
    bool gps_knows_time = gps_get_clock_offset_us() > 0 || ntp_get_clock_offset_us() > 0;
    if (have_ephemeris.none() || !gps_knows_time)
    {
        printf("GPS ephemeris fetch failed (%u satellites)\n", static_cast<unsigned>(have_ephemeris.count()));
        next_fetch = delayed_by_ms(get_absolute_time(), kRetryMs);
        return;
    }

    for (size_t i = 0; i < kNumSvs; i++)
    {
        if (have_ephemeris.test(i))
            gps_send_ephemeris(ephemerides[i]);
    }
    printf("Sent GPS ephemerides for %u satellites\n", static_cast<unsigned>(have_ephemeris.count()));
    next_fetch = delayed_by_ms(get_absolute_time(), kRefreshMs);
}
}

void ephemeris_tick(const Config& config)
{
    if (state == State::Fetching)
    {
        if (stream_ended || is_time_ready(fetch_deadline))
            finish_fetch();
        return;
    }

    // Only bother while GPS can't get a fix on its own
    if (NTRIP_USER[0] == '\0' || config.wifi_ssid[0] == '\0' || gps_has_fix() || !is_time_ready(next_fetch))
    {
        wifi_release(WIFI_USER_EPHEMERIS);
        return;
    }

    if (wifi_acquire(config, WIFI_USER_EPHEMERIS))
        start_fetch();
}
