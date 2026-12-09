#include "time.hpp"

Time_Parts time_split(Time_us time_us)
{
	using namespace std::chrono;
	
	Time_Parts time;
	
	auto date_days = floor<days>(time_us);
	year_month_day ymd{date_days};
	hh_mm_ss time_hms{floor<milliseconds>(time_us-date_days)};
	time.year        = static_cast<int>(ymd.year());
	time.month       = static_cast<unsigned int>(ymd.month());
	time.day         = static_cast<unsigned int>(ymd.day());
	time.hour        = time_hms.hours()      / 1h;
	time.minute      = time_hms.minutes()    / 1min;
	time.second      = time_hms.seconds()    / 1s;
	time.millisecond = time_hms.subseconds() / 1ms;
	
	return time;
}

// Check the DST rules against some known transitions
namespace
{
	using namespace std::chrono;

	constexpr Time_us utc(int y, unsigned mo, unsigned d, int h, int mi)
	{
		return sys_days{year{y} / mo / d} + hours{h} + minutes{mi};
	}

	constexpr TimeZone us_mountain = {-7 * 60, 60, {3, 2, 0, 0, 2 * 60}, {11, 1, 0, 0, 2 * 60}};
	static_assert(utc_offset(us_mountain, utc(2026,  1, 15, 12,  0)) == -7h);
	static_assert(utc_offset(us_mountain, utc(2026,  3,  8,  8, 59)) == -7h);
	static_assert(utc_offset(us_mountain, utc(2026,  3,  8,  9,  0)) == -6h);
	static_assert(utc_offset(us_mountain, utc(2026, 11,  1,  7, 59)) == -6h);
	static_assert(utc_offset(us_mountain, utc(2026, 11,  1,  8,  0)) == -7h);

	constexpr TimeZone central_europe = {60, 60, {3, 5, 0, 0, 2 * 60}, {10, 5, 0, 0, 3 * 60}};
	static_assert(utc_offset(central_europe, utc(2026,  3, 29,  0, 59)) == 1h);
	static_assert(utc_offset(central_europe, utc(2026,  3, 29,  1,  0)) == 2h);
	static_assert(utc_offset(central_europe, utc(2026, 10, 25,  0, 59)) == 2h);
	static_assert(utc_offset(central_europe, utc(2026, 10, 25,  1,  0)) == 1h);

	constexpr TimeZone sydney = {10 * 60, 60, {10, 1, 0, 0, 2 * 60}, {4, 1, 0, 0, 3 * 60}};
	static_assert(utc_offset(sydney, utc(2026,  1, 15,  0,  0)) == 11h);
	static_assert(utc_offset(sydney, utc(2026,  4,  4, 15, 59)) == 11h);
	static_assert(utc_offset(sydney, utc(2026,  4,  4, 16,  0)) == 10h);
	static_assert(utc_offset(sydney, utc(2026, 10,  3, 15, 59)) == 10h);
	static_assert(utc_offset(sydney, utc(2026, 10,  3, 16,  0)) == 11h);
	static_assert(utc_offset(sydney, utc(2026, 12, 31, 23,  0)) == 11h);

	static_assert(time_zone_valid(us_mountain) && time_zone_valid(central_europe) && time_zone_valid(sydney));
}
