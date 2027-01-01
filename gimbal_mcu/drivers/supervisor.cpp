#include "supervisor.h"

namespace Gimbal {

void Supervisor::init(const Supervisor_Limits &limits, const Progress &start, uint64_t now_us)
{
    limits_ = limits;
    last_ = start;
    good_since_us_ = now_us;
    healthy_ = false;
}

Verdict Supervisor::check(const Progress &progress, uint64_t now_us)
{
    // Unsigned differences stay correct when a counter wraps.
    const bool good =
        progress.control_ticks - last_.control_ticks >= limits_.minimum_control_ticks &&
        progress.sensor_reads - last_.sensor_reads >= limits_.minimum_sensor_reads &&
        (progress.main_steps & limits_.all_main_steps) == limits_.all_main_steps;
    last_ = progress;
    if (!good) {
        good_since_us_ = now_us;
        return {false, false};
    }
    if (progress.disturbed) {
        good_since_us_ = now_us;
    }
    const bool became = !healthy_ && now_us - good_since_us_ >= limits_.healthy_us;
    healthy_ = healthy_ || became;
    return {true, became};
}

}  // namespace Gimbal
