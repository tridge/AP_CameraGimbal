// RAM that survives a reset without power loss. Never initialized by startup.
// The loader was seen to change no RAM above 0x200026BF.
#pragma once

#include <stdint.h>

namespace Siyi_A8 {

// Hardware exceptions are recorded by their exception number. Software causes follow.
enum Fault_Cause : uint32_t {
    CAUSE_CONTROL_STALL = 0x1001,
    CAUSE_MAIN_STALL = 0x1002,
    CAUSE_SENSOR_STALL = 0x1003,
    CAUSE_STACK_OVERFLOW = 0x1004,
};

struct Fault_Record {
    uint32_t cause, pc, lr, psr, sp, exc_return;
    uint32_t cfsr, hfsr, mmfar, bfar;
    uint32_t uptime_ticks;
    uint32_t check;  // XOR of the words above and FAULT_CHECK
};

constexpr uint32_t ENDED_BY_FAULT = 0x0FA17ED5;
constexpr uint32_t FAULT_CHECK = 0x4641554C;

struct Retained {
    uint32_t cookie, cookie_check;
    uint32_t ending;         // ENDED_BY_FAULT once the fault path has run
    uint32_t guard_status;
    uint32_t warm_boot;      // set by the guard: the fields below kept their contents
    uint32_t reset_flags;    // hint only: no cause bits probably means a watchdog reset
    uint32_t fault_count;
    Fault_Record fault;
    uint32_t boot_seed;      // see boot_id()
};

extern Retained retained;

}  // namespace Siyi_A8
