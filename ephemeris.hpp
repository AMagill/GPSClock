#pragma once

#include "config.hpp"

// Fetches GPS broadcast ephemerides from the IGS-IP NTRIP caster and loads them
// into the GPS receiver, so it can fix without decoding them off weak signals.
void ephemeris_tick(const Config& config);
