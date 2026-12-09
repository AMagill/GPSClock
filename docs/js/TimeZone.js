// Time zone and daylight saving rules, as in struct TimeZone in the firmware's time.hpp.
// A rule is like Mm.w.d/time in a POSIX TZ string: the week'th weekday of the month (week 5 is the last one),
// at a local time of day in minutes.  The start rule is in standard time, the end rule in daylight saving time.
const TimeZoneRules = (() => {
	const SIZE = 16;

	function parse(dataView) {
		const rule = (o) => ({
			month:   dataView.getUint8(o),
			week:    dataView.getUint8(o + 1),
			weekday: dataView.getUint8(o + 2),
			minute:  dataView.getInt16(o + 4, true),
		});
		return {
			stdOffsetMin: dataView.getInt16(0, true),
			dstOffsetMin: dataView.getInt16(2, true),
			start: rule(4),
			end:   rule(10),
		};
	}

	function pack(tz) {
		const buf = new ArrayBuffer(SIZE);
		const dv = new DataView(buf);
		const rule = (o, r) => {
			dv.setUint8(o,     r.month);
			dv.setUint8(o + 1, r.week);
			dv.setUint8(o + 2, r.weekday);
			dv.setInt16(o + 4, r.minute, true);
		};
		dv.setInt16(0, tz.stdOffsetMin, true);
		dv.setInt16(2, tz.dstOffsetMin, true);
		rule(4,  tz.start);
		rule(10, tz.end);
		return buf;
	}

	const sunday = (month, week, minute) => ({month, week, weekday: 0, minute});

	// Each gives the DST part of the rules, given the standard offset
	const presets = {
		us: ()    => ({dstOffsetMin: 60, start: sunday(3, 2, 120),      end: sunday(11, 1, 120)}),
		eu: (std) => ({dstOffsetMin: 60, start: sunday(3, 5, 60 + std), end: sunday(10, 5, 120 + std)}),  // 01:00 UTC
		au: ()    => ({dstOffsetMin: 60, start: sunday(10, 1, 120),     end: sunday(4, 1, 180)}),
		nz: ()    => ({dstOffsetMin: 60, start: sunday(9, 5, 120),      end: sunday(4, 1, 180)}),
	};

	function applyPreset(name, stdOffsetMin) {
		return {stdOffsetMin, ...presets[name](stdOffsetMin)};
	}

	function sameRule(a, b) {
		return a.month === b.month && a.week === b.week && a.weekday === b.weekday && a.minute === b.minute;
	}

	// The preset these rules match: 'none', a preset name, or 'custom'
	function matchPreset(tz) {
		if (tz.dstOffsetMin === 0) {
			return 'none';
		}
		for (const name in presets) {
			const p = applyPreset(name, tz.stdOffsetMin);
			if (p.dstOffsetMin === tz.dstOffsetMin && sameRule(p.start, tz.start) && sameRule(p.end, tz.end)) {
				return name;
			}
		}
		return 'custom';
	}

	function valid(tz) {
		const ruleValid = (r) => r.month >= 1 && r.month <= 12 && r.week >= 1 && r.week <= 5
			&& r.weekday >= 0 && r.weekday <= 6 && Math.abs(r.minute) <= 167 * 60;
		return Math.abs(tz.stdOffsetMin) <= 18 * 60 && Math.abs(tz.dstOffsetMin) <= 3 * 60
			&& ruleValid(tz.start) && ruleValid(tz.end);
	}

	// Local time minus UTC, in minutes, according to this computer
	const offsetAt = (ms) => -new Date(ms).getTimezoneOffset();

	// This computer's offset changes during the given year: [{utc, from, to}]
	function findTransitions(year) {
		const DAY = 86400000, MINUTE = 60000;
		const end = Date.UTC(year + 1, 0, 1);
		const found = [];
		let prev = offsetAt(Date.UTC(year, 0, 1));
		for (let t = Date.UTC(year, 0, 1) + DAY; t <= end; t += DAY) {
			const offset = offsetAt(t);
			if (offset === prev) {
				continue;
			}
			// Narrow it down to the minute
			let lo = t - DAY, hi = t;
			while (hi - lo > MINUTE) {
				const mid = lo + Math.floor((hi - lo) / 2 / MINUTE) * MINUTE;
				if (offsetAt(mid) === prev) {
					lo = mid;
				} else {
					hi = mid;
				}
			}
			found.push({utc: hi, from: prev, to: offset});
			prev = offset;
		}
		return found;
	}

	// Describes a transition as a rule, in the local time it switches from.
	// daysBack describes it as that many days earlier, at a time past 24:00.
	function describe(transition, daysBack) {
		const local = new Date(transition.utc + transition.from * 60000 - daysBack * 86400000);
		const year = local.getUTCFullYear(), month = local.getUTCMonth() + 1, day = local.getUTCDate();
		const daysInMonth = new Date(Date.UTC(year, month, 0)).getUTCDate();
		return {
			month,
			weekday: local.getUTCDay(),
			minute:  local.getUTCHours() * 60 + local.getUTCMinutes() + daysBack * 1440,
			nth:     Math.ceil(day / 7),
			isLast:  day + 7 > daysInMonth,
		};
	}

	// Describes the same transition from several years as one rule, or null if they don't fit one
	function ruleFor(transitions, daysBack = 0) {
		const d = transitions.map((t) => describe(t, daysBack));
		const {month, weekday, minute, nth} = d[0];
		if (!d.every((x) => x.month === month && x.weekday === weekday && x.minute === minute)) {
			return null;
		}
		if (d.every((x) => x.isLast)) {
			return {month, week: 5, weekday, minute};
		}
		if (nth <= 4 && d.every((x) => x.nth === nth)) {
			return {month, week: nth, weekday, minute};
		}
		return null;
	}

	// Works out this computer's time zone rules from when its clock changes over the next few years
	function detect() {
		const thisYear = new Date().getFullYear();
		const years = [0, 1, 2, 3, 4, 5].map((i) => findTransitions(thisYear + i));

		if (years.every((t) => t.length === 0)) {
			return {stdOffsetMin: offsetAt(Date.now()), dstOffsetMin: 0,
				start: sunday(3, 2, 120), end: sunday(11, 1, 120)};  // Rules unused
		}
		if (!years.every((t) => t.length === 2)) {
			throw new Error("this computer's time zone doesn't change twice every year");
		}

		const std = Math.min(years[0][0].from, years[0][0].to);
		const dst = Math.max(years[0][0].from, years[0][0].to);
		const starts = years.map((t) => t.find((x) => x.from === std && x.to === dst));
		const ends   = years.map((t) => t.find((x) => x.from === dst && x.to === std));
		if (starts.includes(undefined) || ends.includes(undefined)) {
			throw new Error("this computer's time zone offsets change from year to year");
		}

		// Some places switch at midnight at the end of a day, like Chile's Saturday 24:00
		const start = ruleFor(starts) || ruleFor(starts, 1);
		const end   = ruleFor(ends)   || ruleFor(ends, 1);
		if (!start || !end) {
			throw new Error("this computer's daylight saving dates don't fit a weekday-of-month rule");
		}
		return {stdOffsetMin: std, dstOffsetMin: dst - std, start, end};
	}

	return {SIZE, parse, pack, applyPreset, matchPreset, valid, detect};
})();
