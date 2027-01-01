#include "profile.h"

#include "../../core/units.h"

namespace Gimbal {

// All values are invented.
#define SIM_SERVO_AXIS(min_deg, max_deg)                                            \
    {                                                                               \
        true, false, Drive_Kind::POSITION, INPUT_ANGLE, radians_from_deg(min_deg),  \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f),                \
            radians_from_deg(90.0f), 20.0f, 0.0f, 0.0f, 0.0f,                       \
            {0.0f, 0.0f, 0.0f, radians_from_deg(3.0f), radians_from_deg(0.5f),      \
             500000, radians_from_deg(15.0f), 200000, 0.0f, 0, 0.0f, 0.0f, 0.0f, 0, \
             0.0f, 0, 0, 0.0f, radians_from_deg(5.0f), 200000, 60000000, 0.0f, 0}      \
    }

const Profile sim_two_axis_profile = {
    "sim_two_axis", 2, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {{}, SIM_SERVO_AXIS(-80.0f, 30.0f), SIM_SERVO_AXIS(-120.0f, 120.0f)},
};

const Gain_Set sim_two_axis_gains = {
    Algorithm_Id::SERVO_MIN, 1, 1, Numeric_Format::FLOAT32, 1000, {}};

}  // namespace Gimbal
