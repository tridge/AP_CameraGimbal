// A8 wire units and mounting signs, from include/apcam/target_a8.h.
#pragma once

#include "types.h"

namespace Gimbal {
namespace Protocol {

// 6B/06 and SDK 07. False outside -100..100. The measured stock response is used
// because the camera application inverts it, including the dead zone to +/-5.
bool rates_from_wire(int8_t yaw, int8_t pitch, Mounting mounting, float rate_rads[AXES]);

// SDK 0E tenths of degrees. False beyond half a turn or with unknown mounting.
bool angles_from_wire(int16_t yaw, int16_t pitch, Mounting mounting, float angle_rad[AXES]);

// SDK 0D: yaw, pitch, roll, then their rates, in tenths. False if mounting is unknown.
bool sdk_pose(const Status &status, uint8_t out[12]);

// 6B/50: yaw in 0..3599, pitch, roll.
bool private_pose(const Status &status, uint8_t out[6]);

}  // namespace Protocol
}  // namespace Gimbal
