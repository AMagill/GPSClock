#include "gps.hpp"
#include "hardware/uart.h"
#include "hardware/sync.h"
#include "pico/stdio_uart.h"
#include "pico/stdio/driver.h"
#include <charconv>
#include <chrono>
#include <cstring>
#include <span>
#include <algorithm>
#include <vector>

// Queue of whole frames going out a UART, fed to it by interrupt
class TxQueue
{
public:
	uart_inst_t* uart = nullptr;

	// All or nothing, so frames never interleave.  Safe from any context.
	bool try_push(std::span<const uint8_t> frame)
	{
		uint32_t ints = save_and_disable_interrupts();
		bool fits = frame.size() <= free();
		if (fits)
		{
			for (uint8_t b : frame)
			{
				buf[head] = b;
				head = (head + 1) & mask;
			}
			pump();
		}
		restore_interrupts(ints);
		return fits;
	}

	// Move queued bytes into the UART FIFO.  Call from the UART's IRQ, or with interrupts disabled.
	void pump()
	{
		while (tail != head && uart_is_writable(uart))
		{
			uart_putc_raw(uart, buf[tail]);
			tail = (tail + 1) & mask;
		}
		// The TX interrupt fires as the FIFO drains, so only ask for it while there's more to send
		uart_set_irqs_enabled(uart, true, tail != head);
	}

private:
	static constexpr uint size = 4096;  // Must be a power of two
	static constexpr uint mask = size - 1;
	std::array<uint8_t, size> buf;
	volatile uint head = 0;  // Next byte to write
	volatile uint tail = 0;  // Next byte to send

	uint free() const { return (tail - head - 1) & mask; }
};

// Picks whole UBX frames and NMEA sentences out of a byte stream
class Framer
{
public:
	// Returns the frame that b completes, if any.  Valid until the next call.
	std::span<uint8_t> feed(uint8_t b)
	{
		if (pos == 0 && b != 0xB5 && b != '$')
			return {};
		if (pos == 1 && buf[0] == 0xB5 && b != 0x62)
		{
			pos = 0;
			return {};
		}
		buf[pos++] = b;

		size_t frame_len = 0;
		if (buf[0] == '$')
		{
			if (b == '\n')
				frame_len = pos;
			else if (pos >= max_nmea)
				pos = 0;  // Not really NMEA
		}
		else if (pos >= 6)
		{
			size_t ubx_len = (buf[4] | (buf[5] << 8)) + 8;
			if (ubx_len > buf.size())
				pos = 0;  // Too big for us, or not really UBX
			else if (pos == ubx_len)
				frame_len = pos;
		}

		if (frame_len == 0)
			return {};
		pos = 0;
		return std::span(buf.data(), frame_len);
	}

private:
	static constexpr size_t max_nmea = 128;
	std::array<uint8_t, 1024> buf;
	size_t pos = 0;
};

static uart_inst_t* uart;
static uart_inst_t* host_uart = nullptr;
static TxQueue      gps_tx;   // To the GPS
static TxQueue      host_tx;  // To the host, e.g. u-center
static Framer       gps_rx;
static Framer       host_rx;
static uint64_t     clock_offset_us    = 0;           // UTC minus hardware time, or 0 if we've never had UTC
static uint64_t     last_pps_time_us   = 0;
static uint64_t     last_msg_time_us   = 0;           // Last UBX-NAV-TIMEUTC of any quality
static uint64_t     last_config_us     = 0;           // Last time we configured the receiver
static uint64_t     offset_set_us      = 0;           // When clock_offset_us was last set
static uint32_t     offset_accuracy_ns = 0xFFFFFFFF;  // Receiver's time accuracy then

// How fast our own clock's accuracy degrades once we stop taking the receiver's time.
// The Pico W's crystal is specified to 30 ppm; leave some margin.
static constexpr uint64_t drift_ppm = 50;

// How long without UBX-NAV-TIMEUTC before we assume the receiver lost its configuration
static constexpr uint64_t config_timeout_us = 5'000'000;

static std::pair<uint8_t, uint8_t> ubx_checksum(std::span<uint8_t> data)
{
	uint8_t ck_a = 0, ck_b = 0;
	for (uint8_t b : data)
	{
		ck_a += b;
		ck_b += ck_a;
	}
	return {ck_a, ck_b};
}

template <typename T>
T read_bytes(std::span<uint8_t>& data)
{
	T value;
	std::memcpy(&value, data.data(), sizeof(T));
	data = data.subspan(sizeof(T));
	return value;
}

template <typename T>
void skip_bytes(std::span<uint8_t>& data)
{
	data = data.subspan(sizeof(T));
}


static void handle_ubx(std::span<uint8_t> msg)
{
	if (msg.size() < 6)  // Shortest possible message with zero payload
		return;
	
	// First validate the checksum
	auto [ck_a, ck_b] = ubx_checksum(msg.subspan(0, msg.size()-2));
	if (ck_a != msg[msg.size()-2] || ck_b != msg[msg.size()-1])
		return;
	
	// We'll consume the message as we go
	msg = msg.subspan(0, msg.size()-2);

	uint64_t hw_time_us = to_us_since_boot(get_absolute_time());

	uint8_t cls = read_bytes<uint8_t>(msg);
	uint8_t id  = read_bytes<uint8_t>(msg);
	skip_bytes<uint16_t>(msg);  // Length

	// Now handle messages we're interested in.
	if (cls == 0x01 && id == 0x21 && msg.size() == 20)  // UBX-NAV-TIMEUTC
	{
		skip_bytes<uint32_t>(msg);  // iTOW
		uint32_t t_acc = read_bytes<uint32_t>(msg);
		int32_t  nano  = read_bytes<int32_t>(msg);
		uint16_t dy    = read_bytes<uint16_t>(msg);
		uint8_t  dm    = read_bytes<uint8_t>(msg);
		uint8_t  dd    = read_bytes<uint8_t>(msg);
		uint8_t  th    = read_bytes<uint8_t>(msg);
		uint8_t  tm    = read_bytes<uint8_t>(msg);
		uint8_t  ts    = read_bytes<uint8_t>(msg);
		uint8_t  valid = read_bytes<uint8_t>(msg);

		last_msg_time_us = hw_time_us;

		// Keep our own time unless the receiver's is valid and at least as good.
		// This rides out brief losses of fix without flapping the display resolution.
		if (!(valid & 0x04) || t_acc > gps_get_time_accuracy_ns())
			return;

		// Assemble the time
		using namespace std::chrono;
		Time_us utc_time  = sys_days{year{dy} / month{dm} / day{dd}} + hours{th} + minutes{tm} + seconds{ts};
		uint64_t old_offset = clock_offset_us;
		offset_set_us       = hw_time_us;
		offset_accuracy_ns  = t_acc;

		// Check how long it's been since the last PPS pulse
		if (hw_time_us - last_pps_time_us < 1'000'000)
		{	// Less than a second since last PPS.  We're going to ignore the
			// milliseconds in the message, and align the second to the PPS.
			clock_offset_us = utc_time.time_since_epoch().count() - last_pps_time_us;
		}
		else
		{	// More than a second since last PPS.  We'll use the message time.
			utc_time += microseconds(nano / 1000);
			clock_offset_us = utc_time.time_since_epoch().count() - hw_time_us;
		}

		printf("%+d\n", static_cast<int>(clock_offset_us - old_offset));
	}
}

static void gps_uart_isr()
{
	while (uart_is_readable(uart))
	{
		auto frame = gps_rx.feed(uart_getc(uart));
		if (frame.empty())
			continue;
		if (frame[0] == 0xB5)
			handle_ubx(frame.subspan(2));
		if (host_uart)
			host_tx.try_push(frame);  // Dropped if the host is backed up
	}
	gps_tx.pump();
}

static void host_uart_isr()
{
	while (uart_is_readable(host_uart))
	{
		auto frame = host_rx.feed(uart_getc(host_uart));
		if (!frame.empty())
			gps_tx.try_push(frame);  // Dropped if the host outruns the GPS
	}
	host_tx.pump();
}

// Frames a UBX message into out, which needs room for 8 bytes more than the payload
static std::span<uint8_t> ubx_frame(uint8_t cls, uint8_t id, std::span<const uint8_t> payload, std::span<uint8_t> out)
{
	out[0] = 0xB5;
	out[1] = 0x62;
	out[2] = cls;
	out[3] = id;
	uint16_t len = payload.size();
	out[4] = len & 0xFF;
	out[5] = len >> 8;
	std::copy(payload.begin(), payload.end(), out.begin() + 6);

	auto [ck_a, ck_b] = ubx_checksum(out.subspan(2, 4 + payload.size()));
	out[6 + payload.size()] = ck_a;
	out[7 + payload.size()] = ck_b;
	return out.subspan(0, 8 + payload.size());
}

static void gps_send_ubx(uint8_t cls, uint8_t id, std::span<const uint8_t> payload)
{
	std::vector<uint8_t> buf(8 + payload.size());
	auto frame = ubx_frame(cls, id, payload, buf);

	// Only called from thread context, so it's OK to wait for the UART IRQ to drain the queue
	while (!gps_tx.try_push(frame))
		tight_loop_contents();
}

// stdio driver that wraps each line of log output in UBX-INF-DEBUG, so it can share the port with GPS traffic
static void host_out_chars(const char* buf, int len)
{
	static std::array<uint8_t, 120> line;
	static size_t line_len = 0;
	static std::array<uint8_t, line.size() + 8> frame_buf;

	uint32_t ints = save_and_disable_interrupts();
	for (int i = 0; i < len; i++)
	{
		if (buf[i] != '\n' && buf[i] != '\r')
			line[line_len++] = buf[i];
		if ((buf[i] == '\n' || line_len == line.size()) && line_len > 0)
		{
			host_tx.try_push(ubx_frame(0x04, 0x04, std::span(line.data(), line_len), frame_buf));
			line_len = 0;
		}
	}
	restore_interrupts(ints);
}

static stdio_driver_t host_stdio = { .out_chars = host_out_chars };

void gps_init_io(uart_inst_t* uart, uint baud, uint rx_pin, uint tx_pin)
{
	// Set up the GPS UART
	::uart = uart;
	gps_tx.uart = uart;
	uart_init(uart, baud);
	gpio_set_function(rx_pin, GPIO_FUNC_UART);
	gpio_set_function(tx_pin, GPIO_FUNC_UART);
	uart_set_hw_flow(uart, false, false);  // No CTS, no RTS
	uart_set_format(uart, 8, 1, UART_PARITY_NONE);
	
	uint gps_uart_irq = UART_IRQ_NUM(uart);
	irq_set_exclusive_handler(gps_uart_irq, gps_uart_isr);
	irq_set_enabled(gps_uart_irq, true);
	uart_set_irq_enables(uart, true, false);
}

void gps_init_host_port(uart_inst_t* host_uart)
{
	host_tx.uart = host_uart;  // Before host_uart, which enables forwarding
	::host_uart = host_uart;
	stdio_set_driver_enabled(&stdio_uart, false);
	stdio_set_driver_enabled(&host_stdio, true);

	uint host_uart_irq = UART_IRQ_NUM(host_uart);
	irq_set_exclusive_handler(host_uart_irq, host_uart_isr);
	irq_set_enabled(host_uart_irq, true);
	uart_set_irqs_enabled(host_uart, true, false);
}

// Builds a UBX-CFG-VALSET message
class ValSet
{
public:
	ValSet& set(uint32_t key, uint64_t value)
	{
		static constexpr uint8_t sizes[8] = {0, 1, 1, 2, 4, 8, 0, 0};  // From the key's size field
		for (int i = 0; i < 4; i++)
			payload.push_back(key >> (8 * i));
		for (int i = 0; i < sizes[(key >> 28) & 7]; i++)
			payload.push_back(value >> (8 * i));
		return *this;
	}

	void send() { gps_send_ubx(0x06, 0x8a, payload); }

private:
	std::vector<uint8_t> payload = {
		0x00,        // Version
		0x01 | 0x02, // Layers: RAM, and battery-backed RAM in case the receiver resets on its own
		0x00, 0x00,  // Reserved
	};
};

void gps_init_comms()
{
	last_config_us = to_us_since_boot(get_absolute_time());
	ValSet()
		.set(0x10740002, 0)          // CFG-UART1OUTPROT-NMEA: Off
		.set(0x2091005c, 1)          // CFG-MSGOUT-UBX_NAV_TIMEUTC_UART1: Every epoch
		.set(0x10230001, 1)          // CFG-ANA-USE_ANA: AssistNow Autonomous on
		.set(0x10050007, 1)          // CFG-TP-TP1_ENA: Time pulse on
		.set(0x20050023, 0)          // CFG-TP-PULSE_DEF: Period
		.set(0x40050002, 1'000'000)  // CFG-TP-PERIOD_TP1: 1 s
		.set(0x20050030, 1)          // CFG-TP-PULSE_LENGTH_DEF: Length
		.set(0x40050004, 10)         // CFG-TP-LEN_TP1: 10 us
		.set(0x10050009, 0)          // CFG-TP-USE_LOCKED_TP1: Same pulse whether locked or not
		.set(0x10050008, 1)          // CFG-TP-SYNC_GNSS_TP1: Sync to GNSS time
		.set(0x2005000c, 0)          // CFG-TP-TIMEGRID_TP1: UTC
		.set(0x1005000a, 1)          // CFG-TP-ALIGN_TO_TOW_TP1: Top of second
		.set(0x1005000b, 1)          // CFG-TP-POL_TP1: Rising edge
		.send();
}

uint64_t gps_get_clock_offset_us()
{
	return clock_offset_us;
}

uint32_t gps_get_time_accuracy_ns()
{
	if (clock_offset_us == 0)
		return 0xFFFFFFFF;
	uint64_t elapsed_us = to_us_since_boot(get_absolute_time()) - offset_set_us;
	uint64_t accuracy_ns = offset_accuracy_ns + elapsed_us * drift_ppm / 1000;
	return std::min<uint64_t>(accuracy_ns, 0xFFFFFFFF);
}

void gps_tick()
{
	// The receiver forgets its configuration if it resets on its own, so watch for that
	uint64_t now_us = to_us_since_boot(get_absolute_time());
	if (now_us - last_msg_time_us > config_timeout_us && now_us - last_config_us > config_timeout_us)
	{
		printf("No UBX-NAV-TIMEUTC from GPS, configuring it\n");
		gps_init_comms();
	}
}

void gps_on_pps()
{
	last_pps_time_us = to_us_since_boot(get_absolute_time());
}
