// Delivers one controller output to all fitted drives, or inhibits them all.
#pragma once

#include "hal.h"

namespace Gimbal {

class Actuator_Group {
public:
    // Unfitted axes have a null ops pointer. Every drive that can be inhibited is, even if
    // this returns false because a table is incomplete or an inhibit failed.
    bool init(const Actuator (&drives)[AXIS_COUNT]);

    // Returns the axes that failed. Put them in the next Sample::drive_fault_axes, and
    // fault_time_us() in drive_fault_time_us.
    // Any failure, or a demand the drive cannot take, inhibits every fitted drive.
    uint8_t apply(const Output &output);

    // Earliest time a driver gave for a failure in the last apply(), 0 if none gave one.
    uint64_t fault_time_us() const { return fault_time_us_; }

    // Attempts every fitted drive even after a failure. Returns the axes that failed.
    uint8_t inhibit_all();

private:
    bool accepts(uint8_t axis, const Axis_Output &demand) const;

    Actuator drives_[AXIS_COUNT]{};
    uint64_t fault_time_us_{};
    uint8_t fitted_axes_{};
    uint8_t enabled_axes_{};
};

}  // namespace Gimbal
