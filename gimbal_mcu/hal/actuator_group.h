// Delivers one controller output to all fitted drives, or inhibits them all.
#pragma once

#include "hal.h"

namespace Gimbal {

class Actuator_Group {
public:
    // Unfitted axes have a null ops pointer. Returns false on an incomplete table.
    // Every fitted drive starts inhibited.
    bool init(const Actuator (&drives)[AXIS_COUNT]);

    // Returns the axes that failed. Put them in the next Sample::drive_fault_axes.
    // Any failure, or a demand the drive cannot take, inhibits every fitted drive.
    uint8_t apply(const Output &output);

    // Attempts every fitted drive even after a failure. Returns the axes that failed.
    uint8_t inhibit_all();

private:
    bool accepts(uint8_t axis, const Axis_Output &demand) const;

    Actuator drives_[AXIS_COUNT]{};
    uint8_t fitted_axes_{};
    uint8_t enabled_axes_{};
};

}  // namespace Gimbal
