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
    uint32_t motors, motors_check;  // MOTORS_ALLOWED or MOTORS_LATCHED, and its complement
};

extern Retained retained;

// A DISARM holds until the power is cycled. Resets and the loader leave this record alone. Anything
// but a whole record of permission counts as a DISARM, except at a cold start, where only a whole
// record of a DISARM does: memory that lost its power holds random words.
constexpr uint32_t MOTORS_ALLOWED = 0x3A7C51E6, MOTORS_LATCHED = 0xC5D2094B;

inline bool motors_latched()
{
    const volatile Retained &r = retained;
    return r.motors != MOTORS_ALLOWED || r.motors_check != ~MOTORS_ALLOWED;
}

inline void motors_record(uint32_t value)
{
    volatile Retained &r = retained;
    r.motors = value;  // a reset between the two leaves a DISARM
    r.motors_check = ~value;
}

inline void motors_latch_start()
{
    const bool whole = retained.motors == MOTORS_LATCHED && retained.motors_check == ~MOTORS_LATCHED;
    motors_record(whole || (retained.warm_boot != 0 && motors_latched()) ? MOTORS_LATCHED : MOTORS_ALLOWED);
}

}  // namespace Siyi_A8
