#pragma once

#include <stdint.h>

namespace Diagnostic {

// Synthetic upright, stationary roll/pitch/yaw. No physical pin mapping.
struct Board {
    static constexpr uint32_t required_axes = 7;
    static constexpr uint32_t allowed_axes = 0;
    static constexpr uint32_t period_us = 1000;
    static constexpr uint32_t max_interval_us = 1500;
    static constexpr uint32_t max_age_us = 2000;
    static constexpr uint32_t parser_timeout_us = 3000;
    static constexpr uint32_t clock = 0x40002000;
    static constexpr uint32_t sensor = 0x40003000;
    static constexpr uint32_t uart = 0x40001000;
    static constexpr uint32_t trace = 0x40004000;
};

static_assert(Board::allowed_axes == 0 && Board::required_axes == 7);
static_assert(Board::period_us <= Board::max_interval_us && Board::period_us <= Board::max_age_us);

struct Output {
    uint32_t enabled_axes;
    float torque_nm[3];
    uint32_t faults;
};

class Inhibited_Drive {
public:
    static constexpr bool enable() { return false; }
    static constexpr Output inhibit() { return {}; }
    static constexpr Output apply(const Output &) { return inhibit(); }
};

} // namespace Diagnostic
