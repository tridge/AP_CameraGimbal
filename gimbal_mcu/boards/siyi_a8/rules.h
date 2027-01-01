// SIYI_A8_FLIGHT_RULES selects the core's Timing_Rule, which goes into the profile, and everything
// here follows from that one setting. Bench is the default. A bench must stop
// for anything odd, because the drive is unproven and someone is next to it. In flight a
// limp camera is the worse outcome. Everything else is the same for both.
#pragma once

#include <stdint.h>

#include "core/profile.h"

#ifndef SIYI_A8_FLIGHT_RULES
#define SIYI_A8_FLIGHT_RULES 0
#endif

namespace Siyi_A8 {

constexpr Gimbal::Timing_Rule TIMING =
    SIYI_A8_FLIGHT_RULES ? Gimbal::Timing_Rule::FLIGHT : Gimbal::Timing_Rule::BENCH;

struct Rules {
    const char *name;
    uint32_t lost_frames_max;      // late or damaged, in a row. The last motor vector is held meanwhile
    uint32_t readings_max_age_us;  // without supply and current readings the motors stop
    uint32_t demand_max_us;        // motors go off when control has finished nothing for so long
    uint32_t control_stall_us;     // and the board resets, main loop included
    bool needs_request;            // a debugger must ask for every start, also after a reset
};

constexpr Rules BENCH_RULES = {"bench", 0, 200000, 1000, 2000, true};

// Motors start for whoever holds the link, so they also come back after a reset. A disarm
// lasts until somebody asks for motion again. Current is unguarded while readings are missing.
// The core rides through a pause of control up to FLIGHT_PAUSE_MAX_US and faults beyond it. The reset
// comes later than that, so that it sees the pause end.
constexpr Rules FLIGHT_RULES = {"flight", 1, UINT32_MAX, Gimbal::FLIGHT_LATE_MAX_US, Gimbal::FLIGHT_PAUSE_MAX_US + 20000, false};

constexpr Rules RULES = TIMING == Gimbal::Timing_Rule::FLIGHT ? FLIGHT_RULES : BENCH_RULES;

}  // namespace Siyi_A8
