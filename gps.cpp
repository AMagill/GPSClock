#include "gps.hpp"
#include "hardware/uart.h"
#include "hardware/sync.h"
#include "pico/stdio_uart.h"
#include "pico/stdio/driver.h"
#include <charconv>
#include <chrono>
#include <cstring>
#include <span>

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
static uint64_t     clock_offset_us    = 0;
static uint64_t     last_pps_time_us   = 0;
static uint64_t     last_msg_time_us   = 0;
static int          last_correction_us = 0;
static uint32_t     time_accuracy         = 0xFFFFFFFF;
static bool         gps_has_lock = false;
static bool         new_lock_position_available = false;
static GpsLockPosition lock_position = {0, 0, 0};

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
		time_accuracy  = read_bytes<uint32_t>(msg);
		int32_t  nano  = read_bytes<int32_t>(msg);
		uint16_t dy    = read_bytes<uint16_t>(msg);
		uint8_t  dm    = read_bytes<uint8_t>(msg);
		uint8_t  dd    = read_bytes<uint8_t>(msg);
		uint8_t  th    = read_bytes<uint8_t>(msg);
		uint8_t  tm    = read_bytes<uint8_t>(msg);
		uint8_t  ts    = read_bytes<uint8_t>(msg);
		uint8_t  valid = read_bytes<uint8_t>(msg);

		if (!(valid & 0x04))
		{	// Invalid UTC time
			clock_offset_us = 0;
			return;
		}

		// Assemble the time
		using namespace std::chrono;
		Time_us utc_time  = sys_days{year{dy} / month{dm} / day{dd}} + hours{th} + minutes{tm} + seconds{ts};
		uint64_t old_offset = clock_offset_us;
		last_msg_time_us    = hw_time_us;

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

		last_correction_us = clock_offset_us - old_offset;
		printf("%+d\n", last_correction_us);
	}
	else if (cls == 0x01 && id == 0x07 && msg.size() >= 40)  // UBX-NAV-PVT
	{
		skip_bytes<uint32_t>(msg);  // iTOW
		skip_bytes<uint16_t>(msg);  // year
		skip_bytes<uint8_t>(msg);   // month
		skip_bytes<uint8_t>(msg);   // day
		skip_bytes<uint8_t>(msg);   // hour
		skip_bytes<uint8_t>(msg);   // min
		skip_bytes<uint8_t>(msg);   // sec
		skip_bytes<uint8_t>(msg);   // valid
		skip_bytes<uint32_t>(msg);  // tAcc
		skip_bytes<int32_t>(msg);   // nano
		uint8_t fix_type = read_bytes<uint8_t>(msg);
		uint8_t flags = read_bytes<uint8_t>(msg);
		skip_bytes<uint8_t>(msg);   // flags2
		skip_bytes<uint8_t>(msg);   // numSV
		int32_t lon = read_bytes<int32_t>(msg);
		int32_t lat = read_bytes<int32_t>(msg);
		skip_bytes<int32_t>(msg);   // height above ellipsoid
		int32_t hmsl = read_bytes<int32_t>(msg);

		bool fix_ok = (fix_type >= 3) && (flags & 0x01);
		if (fix_ok)
		{
			if (!gps_has_lock)
			{
				lock_position.lat_e7 = lat;
				lock_position.lon_e7 = lon;
				lock_position.alt_mm = hmsl;
				new_lock_position_available = true;
			}
			gps_has_lock = true;
		}
		else
		{
			gps_has_lock = false;
		}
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

	// This may be called from the lwIP background IRQ, which the UART IRQ outranks, so it's OK to wait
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

static void gps_send_ubx(uint8_t cls, uint8_t id, std::initializer_list<uint8_t> payload)
{
	gps_send_ubx(cls, id, std::span<const uint8_t>(payload.begin(), payload.size()));
}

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

void gps_init_comms()
{
	gps_send_ubx(0x06, 0x01, {0xF0, 0x00, 0x00});  // UBX-CFG-MSG: GGA off
	gps_send_ubx(0x06, 0x01, {0xF0, 0x01, 0x00});  // UBX-CFG-MSG: GLL off
	gps_send_ubx(0x06, 0x01, {0xF0, 0x02, 0x00});  // UBX-CFG-MSG: GSA off
	gps_send_ubx(0x06, 0x01, {0xF0, 0x03, 0x00});  // UBX-CFG-MSG: GSV off
	gps_send_ubx(0x06, 0x01, {0xF0, 0x04, 0x00});  // UBX-CFG-MSG: RMC off
	gps_send_ubx(0x06, 0x01, {0xF0, 0x05, 0x00});  // UBX-CFG-MSG: VTG off
	gps_send_ubx(0x06, 0x01, {0x01, 0x21, 0x01});  // UBX-CFG-MSG: UBX-NAV-TIMEUTC 1Hz
	gps_send_ubx(0x06, 0x01, {0x01, 0x07, 0x01});  // UBX-CFG-MSG: UBX-NAV-PVT 1Hz
#if 0
	gps_send_ubx(0x06, 0x01, {0x01, 0x35, 0x01});  // UBX-CFG-MSG: UBX-NAV-SAT 1Hz  (Debug satellite info)
	gps_send_ubx(0x06, 0x01, {0x01, 0x43, 0x01});  // UBX-CFG-MSG: UBX-NAV-SIG 1Hz  (Debug satellite signal)
#endif
	gps_send_ubx(0x06, 0x31, {                     // UBX-CFG-TP5:
			0x00,        // TIMEPULSE                 0
			0x01,        // Message version           1 
			0x00, 0x00,  // Reserved
			0x00, 0x00,  // Antenna cable delay       0 ns
			0x00, 0x00,  // RF group delay            0 ns
			 1, 0, 0, 0, // Frequency                 1 Hz
			 1, 0, 0, 0, // Locked frequency          1 Hz
			10, 0, 0, 0, // Pulse length             10 us
			10, 0, 0, 0, // Locked pulse length      10 us
			 0, 0, 0, 0, // User configurable delay   0 ns
			             // Flags:  (Bits 0-7)
			 1<<0 |      //   Active
			 1<<1 |      //   Locked to GPS time
			 1<<3 |      //   Frequency units Hz
			 1<<4 |      //   Time units us
			 1<<5 |      //   Align to top of second
			 1<<6,       //   Rising edge
			             // Flags:  (Bits 8-15)
			 1<<3,       //   Can lose sync
			 0, 0,       // Flags;  (Bits 16-31 unused)
	});
}

uint64_t gps_get_clock_offset_us()
{
	return clock_offset_us;
}

uint32_t gps_get_time_accuracy_ns()
{
	return time_accuracy;
}

void gps_on_pps()
{
	last_pps_time_us = to_us_since_boot(get_absolute_time());
}

void gps_init_time(Time_us utc_time, uint32_t accuracy_ns)
{
	using namespace std::chrono;
	Time_Parts utc_parts = time_split(utc_time);
	uint64_t epoch_us = utc_time.time_since_epoch().count();
	uint32_t subsec_us = static_cast<uint32_t>(epoch_us % 1'000'000ull);
	uint32_t subsec_ns = subsec_us * 1000u;

	uint16_t acc_sec = static_cast<uint16_t>(accuracy_ns / 1'000'000'000u);
	uint32_t acc_ns = accuracy_ns % 1'000'000'000u;

	std::array<uint8_t, 24> payload = {
		0x10,  // Type: UBX-MGA-INI-TIME_UTC
		0x00,  // Version
		0x00,  // Don't use reference pulse
		18,    // Leap seconds since 1980
		static_cast<uint8_t>(utc_parts.year & 0xFF),
		static_cast<uint8_t>((utc_parts.year >> 8) & 0xFF),
		static_cast<uint8_t>(utc_parts.month),
		static_cast<uint8_t>(utc_parts.day),
		static_cast<uint8_t>(utc_parts.hour),
		static_cast<uint8_t>(utc_parts.minute),
		static_cast<uint8_t>(utc_parts.second),
		0x00,  // bitfield0
		static_cast<uint8_t>(subsec_ns & 0xFF),
		static_cast<uint8_t>((subsec_ns >> 8) & 0xFF),
		static_cast<uint8_t>((subsec_ns >> 16) & 0xFF),
		static_cast<uint8_t>((subsec_ns >> 24) & 0xFF),
		static_cast<uint8_t>(acc_sec & 0xFF),
		static_cast<uint8_t>((acc_sec >> 8) & 0xFF),
		0x00, 0x00,  // Reserved
		static_cast<uint8_t>(acc_ns & 0xFF),
		static_cast<uint8_t>((acc_ns >> 8) & 0xFF),
		static_cast<uint8_t>((acc_ns >> 16) & 0xFF),
		static_cast<uint8_t>((acc_ns >> 24) & 0xFF),
	};

	gps_send_ubx(0x13, 0x40, payload);
}

void gps_init_position(int32_t lat_e7, int32_t lon_e7, int32_t alt_cm, uint32_t accuracy_cm)
{
	std::array<uint8_t, 20> payload = {
		0x01,  // Type: UBX-MGA-INI-POS_LLH
		0x00,  // Version
		0x00, 0x00,  // Reserved
		static_cast<uint8_t>(lat_e7 & 0xFF),
		static_cast<uint8_t>((lat_e7 >> 8) & 0xFF),
		static_cast<uint8_t>((lat_e7 >> 16) & 0xFF),
		static_cast<uint8_t>((lat_e7 >> 24) & 0xFF),
		static_cast<uint8_t>(lon_e7 & 0xFF),
		static_cast<uint8_t>((lon_e7 >> 8) & 0xFF),
		static_cast<uint8_t>((lon_e7 >> 16) & 0xFF),
		static_cast<uint8_t>((lon_e7 >> 24) & 0xFF),
		static_cast<uint8_t>(alt_cm & 0xFF),
		static_cast<uint8_t>((alt_cm >> 8) & 0xFF),
		static_cast<uint8_t>((alt_cm >> 16) & 0xFF),
		static_cast<uint8_t>((alt_cm >> 24) & 0xFF),
		static_cast<uint8_t>(accuracy_cm & 0xFF),
		static_cast<uint8_t>((accuracy_cm >> 8) & 0xFF),
		static_cast<uint8_t>((accuracy_cm >> 16) & 0xFF),
		static_cast<uint8_t>((accuracy_cm >> 24) & 0xFF),
	};

	gps_send_ubx(0x13, 0x40, payload);
}

bool gps_take_new_lock_position(GpsLockPosition& position)
{
	if (!new_lock_position_available)
		return false;

	position = lock_position;
	new_lock_position_available = false;
	return true;
}

bool gps_has_fix()
{
	return gps_has_lock;
}

void gps_send_ephemeris(std::span<const uint8_t> mga_gps_eph)
{
	gps_send_ubx(0x13, 0x00, mga_gps_eph);  // UBX-MGA-GPS-EPH
}