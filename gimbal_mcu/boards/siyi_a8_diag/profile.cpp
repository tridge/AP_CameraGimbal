#include "profile.h"

#include "../../core/units.h"

namespace Diagnostic {

using namespace Gimbal;

// Synthetic. Travel follows include/apcam/target_a8.h. The 2000 us sample limit and
// 1500 us interval are the timing section of sim/renode/platform.json.
#define DIAG_AXIS(min_deg, max_deg)                                                              \
    {                                                                                            \
        true, false, Drive_Kind::TORQUE, INPUT_ANGLE | INPUT_RATE, radians_from_deg(min_deg),    \
            radians_from_deg(max_deg), 0.0f, radians_from_deg(3.0f), radians_from_deg(60.0f),    \
            20.0f, 20.0f, 0.020f                                                                 \
    }

const Profile profile = {
    "siyi_a8_diag", 1, true, 1000, 500, 1500, 2000, 5000000, 5000000,
    {DIAG_AXIS(-30.0f, 30.0f), DIAG_AXIS(-90.0f, 25.0f), DIAG_AXIS(-135.0f, 135.0f)},
};

const Gain_Set gains = {
    Algorithm_Id::PID_MIN, 1, 1, Numeric_Format::FLOAT32, 1000,
    {{0.035f, 0.004f, 0.005f}, {0.035f, 0.004f, 0.005f}, {0.035f, 0.004f, 0.005f}},
};

}  // namespace Diagnostic
