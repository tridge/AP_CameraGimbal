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
        true, false, Drive_Kind::VOLTAGE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg),  \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(60.0f),  \
            20.0f, 6.0f, 0.0f, 5.0f, SIM_A8_PROTECTION                                          \
    }

const Profile sim_a8_voltage_profile = {
    "sim_a8_voltage", 1, true, 1000, 500, 1500, 5000, 5000000, 5000000,
    {SIM_A8_AXIS(-30.0f, 30.0f), SIM_A8_AXIS(-90.0f, 25.0f), SIM_A8_AXIS(-135.0f, 135.0f)},
};

// Volts per rad, per rad s and per rad/s, for the invented motor in sim/plant.py.
// The stock A8 drive accepts a signed q voltage of at most 5.0 V.
const Gain_Set sim_a8_voltage_gains = {
    Algorithm_Id::PID_VOLTAGE, 1, 2, Numeric_Format::FLOAT32, 1000,
    {{40.0f, 1.25f, 1.1f}, {40.0f, 1.25f, 2.0f}, {40.0f, 1.25f, 2.0f}},
};

}  // namespace Gimbal
