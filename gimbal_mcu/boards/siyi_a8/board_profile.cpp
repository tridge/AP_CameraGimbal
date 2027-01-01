#include "board_profile.h"

#include "core/units.h"

namespace Siyi_A8 {

using namespace Gimbal;

// From stock: pitch and yaw travel [angle.limits_normal], 75 deg/s and 75 deg/s2
// [angle_command], the 5 V drive limit [max_vector], and roll travel just inside the stop
// that stock assumes. The protection thresholds, overspeed and gains are those of
// boards/sim_a8_voltage. They fit an invented motor and are NOT measured on an A8, hence
// synthetic. The gains only matter while the axis monitor tries a motor.
#define A8_PROTECTION                                                                          \
    {                                                                                          \
        0.25f, radians_from_deg(1.0f), 0.5f,                                                   \
            radians_from_deg(1.5f), radians_from_deg(0.5f), 300000,                            \
            radians_from_deg(15.0f), 200000,                                                   \
            radians_from_deg(6.0f), 100000,                                                    \
            0.3f, radians_from_deg(1.0f), radians_from_deg(0.5f), 300000,                      \
            0.35f, 5000, 150000, 0.4f, radians_from_deg(3.0f), 200000, 60000000, 0.38f, 174000000 \
    }

#define A8_AXIS(min_deg, max_deg)                                                              \
    {                                                                                          \
        true, false, Drive_Kind::VOLTAGE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg), \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(75.0f),  \
            radians_from_deg(75.0f), 6.0f, 0.0f, 5.0f, A8_PROTECTION                           \
    }

const Profile board_profile = {
    "siyi_a8", 2, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {A8_AXIS(-23.7f, 23.7f), A8_AXIS(-90.0f, 25.0f), A8_AXIS(-135.0f, 135.0f)},
};

const Gain_Set board_gains = {
    Algorithm_Id::PID_VOLTAGE, 1, 2, Numeric_Format::FLOAT32, 1000,
    {{40.0f, 1.25f, 1.1f}, {40.0f, 1.25f, 2.0f}, {40.0f, 1.25f, 2.0f}},
};

}  // namespace Siyi_A8
