#include "board_profile.h"

#include "core/units.h"
#include "limits.h"
#include "rules.h"

namespace Siyi_A8 {

using namespace Gimbal;

// Where each value comes from is listed in README.md, "Where the limits and gains come from". Voltages,
// times under load and the highest speed are stock's, limits.h. Travel: pitch and yaw
// [angle.limits_normal], roll just inside the stop that stock assumes. 75 deg/s and 75 deg/s2
// [angle_command]. What is left in A8_PROTECTION finds a motor that is wired the wrong way, a joint
// that is held and sensors that contradict each other. Stock has nothing like it, so it is ours.
using namespace Stock;
constexpr float REDUCED = REDUCED_V / OUTPUT_MAX_V, FIRST_DEMAND = START_V / OUTPUT_MAX_V;

#define A8_PROTECTION                                                                          \
    {                                                                                          \
        0.25f, radians_from_deg(1.0f), 0.5f,                                                   \
            radians_from_deg(1.5f), radians_from_deg(0.5f), 300000,                            \
            radians_from_deg(15.0f), 200000,                                                   \
            radians_from_deg(6.0f), 100000,                                                    \
            FIRST_DEMAND, radians_from_deg(1.0f), radians_from_deg(0.5f), 300000,              \
            0.35f, 5000, 150000, REDUCED, radians_from_deg(3.0f), 200000, STALL_US, SUSTAINED_V / OUTPUT_MAX_V, SUSTAINED_OFF_US \
    }

#define A8_AXIS(min_deg, max_deg)                                                              \
    {                                                                                          \
        true, false, Drive_Kind::VOLTAGE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg), \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(75.0f),  \
            radians_from_deg(75.0f), RATE_DEMAND_MAX_RADS, 0.0f, OUTPUT_MAX_V, A8_PROTECTION \
    }

const Profile board_profile = {
    "siyi_a8", 2, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {A8_AXIS(-23.7f, 23.7f), A8_AXIS(-90.0f, 25.0f), A8_AXIS(-135.0f, 135.0f)},
    TIMING,
};

// Stock's own joint angle loop, core/stabiliser.cpp CENTRE: V per rad, and V per rad/s after its
// 500 Hz step. Its integral is left out, because its 1 V clamp has no place here. Only the
// controller's trial of a suspicious motor uses these. The stabiliser has all of stock's gains.
const Gain_Set board_gains = {
    Algorithm_Id::PID_VOLTAGE, 1, 2, Numeric_Format::FLOAT32, 1000,
    {{13.0f, 0.0f, 0.7f}, {11.0f, 0.0f, 0.5f}, {15.0f, 0.0f, 0.9f}},
};

}  // namespace Siyi_A8
