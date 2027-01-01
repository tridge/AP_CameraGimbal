// Reset, memory setup and tick source shared by the two Renode-only images.
#pragma once

#include <stdint.h>

#include "../../core/profile.h"

namespace Renode {

constexpr uint32_t CLOCK = 0x40002000;   // virtual time in us
constexpr uint32_t SENSOR = 0x40003000;  // age_us, valid axes, cold boot ID
constexpr uint32_t PERIOD_US = 1000;

// Lets the runner match an ELF to the selected machine before loading it.
struct Identity {
    char magic[8];
    uint32_t protocol;
    char profile[20];
    char algorithm[16];
};

struct Tick {
    uint32_t number;  // 1 for the first interrupt after reset
    uint64_t now_us;  // the first tick is one period after reset
};

// Sleep until the next timer interrupt.
Tick next_tick();

// Each image provides this. Memory is initialized and the timer is running.
[[noreturn]] void image_main(uint32_t epoch, bool startup);

}  // namespace Renode

extern "C" const Renode::Identity image_identity;
