#include "board_profile.h"

#include "core/units.h"
#include "rules.h"

namespace Siyi_A8 {

using namespace Gimbal;

// Where each value comes from is listed in README.md, "Where the limits and gains come from".
// From stock: pitch and yaw travel [angle.limits_normal], 75 deg/s and 75 deg/s2 [angle_command],
// the 5 V drive limit [max_vector], roll travel just inside the stop that stock assumes, and the
// gains below. Everything in A8_PROTECTION and the overspeed limit is invented, hence synthetic.
// The bench rules take the lowest value of each that still lets a healthy gimbal work in the
// simulation: nobody is hurt by a motor that gives up too early on a bench.
#if SIYI_A8_FLIGHT_RULES
constexpr float OVERSPEED_RADS = 6.0f, REDUCED = 0.35f, FIRST_DEMAND = 0.3f;
constexpr uint32_t HELD_US = 60000000, STRAINED_US = 174000000;
#else
constexpr float OVERSPEED_RADS = 2.7f, REDUCED = 0.2f, FIRST_DEMAND = 0.2f;  // 1 V
constexpr uint32_t HELD_US = 5000000, STRAINED_US = 10000000;
#endif

#define A8_PROTECTION                                                                          \
    {                                                                                          \
        0.25f, radians_from_deg(1.0f), 0.5f,                                                   \
            radians_from_deg(1.5f), radians_from_deg(0.5f), 300000,                            \
            radians_from_deg(15.0f), 200000,                                                   \
            radians_from_deg(6.0f), 100000,                                                    \
            FIRST_DEMAND, radians_from_deg(1.0f), radians_from_deg(0.5f), 300000,              \
            0.35f, 5000, 150000, REDUCED, radians_from_deg(3.0f), 200000, HELD_US, 0.38f, STRAINED_US \
    }

#define A8_AXIS(min_deg, max_deg)                                                              \
    {                                                                                          \
        true, false, Drive_Kind::VOLTAGE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg), \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(75.0f),  \
            radians_from_deg(75.0f), OVERSPEED_RADS, 0.0f, 5.0f, A8_PROTECTION                           \
    }

const Profile board_profile = {
    "siyi_a8", 2, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {A8_AXIS(-23.7f, 23.7f), A8_AXIS(-90.0f, 25.0f), A8_AXIS(-135.0f, 135.0f)},
};

// Stock's own joint angle loop, core/stabiliser.cpp CENTRE: V per rad, and V per rad/s after its
// 500 Hz step. Its integral is left out, because its 1 V clamp has no place here. Only the
// controller's trial of a suspicious motor uses these. The stabiliser has all of stock's gains.
const Gain_Set board_gains = {
    Algorithm_Id::PID_VOLTAGE, 1, 2, Numeric_Format::FLOAT32, 1000,
    {{13.0f, 0.0f, 0.7f}, {11.0f, 0.0f, 0.5f}, {15.0f, 0.0f, 0.9f}},
};

}  // namespace Siyi_A8
