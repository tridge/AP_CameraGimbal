#pragma once

#include <stdint.h>

#include "../../core/types.h"

namespace Diagnostic {

// Synthetic upright, stationary roll/pitch/yaw. No physical pin mapping.
struct Board {
    static constexpr uint32_t parser_timeout_us = 3000;
    static constexpr uint32_t uart = 0x40001000;
    static constexpr uint32_t trace = 0x40004000;
};

// The only output driver in this image. It has no address to write and cannot be enabled.
class Inhibited_Drive {
public:
    static constexpr bool enable() { return false; }
    static constexpr Gimbal::Output apply(const Gimbal::Output &) { return {}; }
};

}  // namespace Diagnostic
