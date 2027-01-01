// Decides when the watchdog may be fed and when a boot counts as healthy. Portable.
#pragma once

#include <stdint.h>

namespace Gimbal {

struct Progress {
    uint32_t control_ticks;   // free-running counters
    uint32_t sensor_reads;
    uint32_t main_steps;      // one bit per main-loop service since the last check
    bool disturbed;           // running, but not well enough to call the boot healthy
};

struct Supervisor_Limits {
    uint32_t minimum_control_ticks;  // between two checks
    uint32_t minimum_sensor_reads;
    uint32_t all_main_steps;
    uint32_t healthy_us;             // unbroken progress needed
};

struct Verdict {
    bool feed;            // control, sensors and every main-loop service all advanced
    bool became_healthy;  // true once
};

class Supervisor {
public:
    void init(const Supervisor_Limits &limits, const Progress &start, uint64_t now_us);
    Verdict check(const Progress &progress, uint64_t now_us);
    bool healthy() const { return healthy_; }

private:
    Supervisor_Limits limits_;
    Progress last_;
    uint64_t good_since_us_;
    bool healthy_;
};

}  // namespace Gimbal
