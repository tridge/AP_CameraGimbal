#include "profile.h"

#include "../../core/units.h"

namespace Gimbal {

// Travel and speed follow include/apcam/target_a8.h. Everything else is invented.
// The closed-loop test fails if travel or speed drifts from that header.
#define SIM_A8_AXIS(min_deg, max_deg)                                                       \
    {                                                                                       \
        true, false, Drive_Kind::TORQUE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg), \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(60.0f), \
            20.0f, 20.0f, 0.020f                                                            \
    }

const Profile sim_a8_profile = {
    "sim_a8", 1, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {SIM_A8_AXIS(-30.0f, 30.0f), SIM_A8_AXIS(-90.0f, 25.0f), SIM_A8_AXIS(-135.0f, 135.0f)},
};

// The baseline of gimbal_mcu/simulation.py. The offline tuner proposes replacements.
const Gain_Set sim_a8_gains = {
    Algorithm_Id::PID_MIN, 1, 1, Numeric_Format::FLOAT32, 1000,
    {{0.035f, 0.004f, 0.005f}, {0.035f, 0.004f, 0.005f}, {0.035f, 0.004f, 0.005f}},
};

}  // namespace Gimbal
