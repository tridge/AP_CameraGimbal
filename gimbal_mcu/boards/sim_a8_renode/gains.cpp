#include "gains.h"

namespace Gimbal {

// Frozen results of tune() in gimbal_mcu/simulation.py. The runner fails if they drift.
const Gain_Set sim_a8_renode_gains = {
    Algorithm_Id::PID_MIN, 1, 1, Numeric_Format::FLOAT32, 1000,
    {{0.16f, 0.005f, 0.005f}, {0.16f, 0.005f, 0.009f}, {0.16f, 0.005f, 0.009f}},
};

}  // namespace Gimbal
