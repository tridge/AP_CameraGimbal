// Where a bench and a flight need opposite reactions. Bench is the default. A bench must stop
// for anything odd, because the drive is unproven and someone is next to it. In flight a
// limp camera is the worse outcome. Everything else is the same for both.
#pragma once

#include <stdint.h>

#ifndef SIYI_A8_FLIGHT_RULES
#define SIYI_A8_FLIGHT_RULES 0
#endif

namespace Siyi_A8 {

struct Rules {
    const char *name;
    uint32_t lost_frames_max;      // late or damaged, in a row. The last motor vector is held meanwhile
    uint32_t readings_max_age_us;  // without supply and current readings the motors stop
    bool needs_request;            // a debugger must ask for every start, also after a reset
};

constexpr Rules BENCH_RULES = {"bench", 0, 200000, true};

// Motors start for whoever holds the link, so they also come back after a reset. A disarm
// lasts until somebody asks for motion again. Current is unguarded while readings are missing.
constexpr Rules FLIGHT_RULES = {"flight", 1, UINT32_MAX, false};

constexpr Rules RULES = SIYI_A8_FLIGHT_RULES ? FLIGHT_RULES : BENCH_RULES;

}  // namespace Siyi_A8
