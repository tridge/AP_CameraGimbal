// Voltage-mode commutation for a three-phase gimbal motor: raw encoder count and signed
// voltage demand in, three timer compares out. Matches stock 0.4.9 count for count
// [commutation] [electrical_angle] [voltage_scale] [max_vector].
#pragma once

#include <stdint.h>

namespace Gimbal {

struct Phase_Compares {
    uint16_t a, b, c;
};

// encoder is 12 bits. demand_v is on the stock 9 V scale and is limited to 5.04 V here.
Phase_Compares commutate(uint16_t encoder, float demand_v);

}  // namespace Gimbal
