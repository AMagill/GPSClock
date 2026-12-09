#pragma once
#include <chrono>
#include <cmath>
#include <cstdint>

using Time_us = std::chrono::time_point<std::chrono::system_clock, std::chrono::microseconds>;

struct Time_Parts
{
	int year;
	int month;
	int day;
	int hour;
	int minute;
	int second;
	int millisecond;
};

Time_Parts time_split(Time_us time_us);

// A daylight saving transition, like Mm.w.d/time in a POSIX TZ string
struct DstRule
{
	uint8_t month;     // 1-12
	uint8_t week;      // 1-4 for that occurrence of the weekday in the month, 5 for the last
	uint8_t weekday;   // 0 = Sunday
	uint8_t reserved;
	int16_t minute;    // Local time of day, in the time being switched from
};

// Sent over BLE as is, so keep the layout fixed
struct TimeZone
{
	int16_t std_offset_min;  // Standard time minus UTC
	int16_t dst_offset_min;  // Added during daylight saving time.  0 for none.
	DstRule dst_start;       // Given in standard time
	DstRule dst_end;         // Given in daylight saving time
};
static_assert(sizeof(TimeZone) == 16);

constexpr bool time_zone_valid(const TimeZone& tz)
{
	auto rule_valid = [](const DstRule& r) {
		return r.month >= 1 && r.month <= 12 && r.week >= 1 && r.week <= 5 && r.weekday <= 6
			&& r.minute >= -167 * 60 && r.minute <= 167 * 60;  // POSIX's limit
	};
	return tz.std_offset_min >= -18 * 60 && tz.std_offset_min <= 18 * 60
		&& tz.dst_offset_min >= -3 * 60 && tz.dst_offset_min <= 3 * 60
		&& rule_valid(tz.dst_start) && rule_valid(tz.dst_end);
}

constexpr std::chrono::sys_days dst_rule_date(int y, const DstRule& rule)
{
	using namespace std::chrono;
	year_month ym = year{y} / month{rule.month};
	weekday wd{rule.weekday};
	if (rule.week >= 5)
		return sys_days{ym / wd[last]};
	return sys_days{ym / wd[rule.week]};
}

// Local time minus UTC, at the given UTC time
constexpr std::chrono::minutes utc_offset(const TimeZone& tz, Time_us utc)
{
	using namespace std::chrono;
	minutes std_offset{tz.std_offset_min};
	if (tz.dst_offset_min == 0)
		return std_offset;
	minutes dst_offset = std_offset + minutes{tz.dst_offset_min};

	// Transitions are never near New Year, so any reasonable idea of the year will do
	int y = static_cast<int>(year_month_day{floor<days>(utc + std_offset)}.year());
	auto start = dst_rule_date(y, tz.dst_start) + minutes{tz.dst_start.minute} - std_offset;
	auto end   = dst_rule_date(y, tz.dst_end)   + minutes{tz.dst_end.minute}   - dst_offset;

	// In the southern hemisphere, DST spans New Year
	bool dst = start < end ? (utc >= start && utc < end) : (utc >= start || utc < end);
	return dst ? dst_offset : std_offset;
}
