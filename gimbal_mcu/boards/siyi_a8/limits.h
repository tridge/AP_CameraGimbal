// Motor limits of stock firmware 0.4.9. SIYI knows this hardware, so none is exceeded and none is
// replaced by a guess. Each line names its entry in the evidence, motor-hardware/limits.json, and the
// stock address. The test stock-limits compares them, and allows one difference: SUSTAINED_SHARE.
#pragma once

#include <stdint.h>

#include "rules.h"

namespace Siyi_A8 {
namespace Stock {

constexpr float OUTPUT_MAX_V = 5.0f;            // state0_output_max 0x0800E4C8
constexpr float REDUCED_V = 2.0f;               // state1_output_max 0x0800E75C
constexpr float START_V = 2.0f;                 // state2_output_max 0x08010374
constexpr float RATE_DEMAND_MAX_RADS = 45.0f;   // state0_rate_demand_max 0x0800BFE0
constexpr uint32_t STALL_CHECKS = 240001;       // state1_stall_time 0x0800D298
constexpr float SUSTAINED_V = 1.9f;             // sustained_leak 0x0802EE30
constexpr uint32_t SUSTAINED_OFF_MS = 173971;   // sustained_off_at_2V 0x0802EE30
constexpr uint16_t CURRENT_CODE = 2823;         // current_trip_code 0x0802E504
constexpr uint32_t CURRENT_HITS = 10001;        // current_trip_hits 0x0802E504
constexpr uint32_t CURRENT_WINDOW = 30000;      // current_trip_window 0x0802E504

}  // namespace Stock

// Ours, for the first tests: on a bench sustained load ends after half of stock's time.
constexpr uint32_t SUSTAINED_SHARE = TIMING == Gimbal::Timing_Rule::BENCH ? 2 : 1;
constexpr uint32_t SUSTAINED_OFF_US = Stock::SUSTAINED_OFF_MS * 1000 / SUSTAINED_SHARE;
constexpr uint32_t STALL_US = Stock::STALL_CHECKS * 250;

}  // namespace Siyi_A8
