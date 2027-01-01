#include "profile.h"

#include "../../core/units.h"

namespace Gimbal {

// Travel and speed follow include/apcam/target_a8.h. Everything else is invented.
// The closed-loop test fails if travel or speed drifts from that header.
// Invented protection thresholds, chosen for the gains below. At 25% demand (1.8 degrees of
// error) and 1 degree of travel against it, a probe decides who moves the joint.
// Degraded demand, held time and sustained load follow the stock 2 V of 5 V, 60 s stall and
// 174 s above 1.9 V.
#define SIM_A8_PROTECTION                                                                     \
    {                                                                                         \
        0.25f, radians_from_deg(1.0f), 0.5f,                                                  \
            radians_from_deg(1.5f), radians_from_deg(0.5f), 300000,                           \
            radians_from_deg(15.0f), 200000,                                                  \
            radians_from_deg(6.0f), 100000,                                                   \
            0.3f, radians_from_deg(1.0f), radians_from_deg(0.5f), 300000,                     \
            0.35f, 5000, 150000, 0.4f, radians_from_deg(3.0f), 200000, 60000000, 0.38f, 174000000     \
    }

#define SIM_A8_AXIS(min_deg, max_deg)                                                         \
    {                                                                                         \
        true, false, Drive_Kind::TORQUE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg),  \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(60.0f),  \
            20.0f, 6.0f, 0.020f, 0.0f, SIM_A8_PROTECTION                                          \
    }

const Profile sim_a8_profile = {
    "sim_a8", 2, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {SIM_A8_AXIS(-30.0f, 30.0f), SIM_A8_AXIS(-90.0f, 25.0f), SIM_A8_AXIS(-135.0f, 135.0f)},
};

// The offline tuner of gimbal_mcu/simulation.py selects these for the synthetic loads.
const Gain_Set sim_a8_gains = {
    Algorithm_Id::PID_MIN, 1, 1, Numeric_Format::FLOAT32, 1000,
    {{0.16f, 0.005f, 0.005f}, {0.16f, 0.005f, 0.009f}, {0.16f, 0.005f, 0.009f}},
};

}  // namespace Gimbal
