// Sanitized check that the diagnostic profile is usable, so RN-07 is not vacuous:
// an armed controller does demand torque, and only Inhibited_Drive removes it.
#include "../../boards/siyi_a8_diag/board.h"
#include "../../boards/siyi_a8_diag/profile.h"
#include "../../core/controller.h"

#include <assert.h>

int main()
{
    Gimbal::Controller controller;
    assert(controller.init(Diagnostic::profile, Diagnostic::gains) == Gimbal::Config_Error::NONE);
    Gimbal::Output output;
    for (uint64_t now_us = 1000; now_us <= 4000; now_us += 1000) {
        Gimbal::Sample sample{};
        sample.time_us = now_us;
        sample.valid_axes = sample.calibrated_axes = Gimbal::ALL_AXES;
        sample.angle_rad[1] = now_us == 4000 ? 0.1f : 0.0f;
        if (now_us == 3000) {
            assert(controller.arm(Gimbal::Source::DIAGNOSTIC));
        }
        controller.step(now_us, sample, nullptr, output);
    }
    assert(output.enabled_axes == Gimbal::ALL_AXES && output.axis[1].torque_nm < 0.0f);
    const Gimbal::Output applied = Diagnostic::Inhibited_Drive::apply(output);
    assert(!Diagnostic::Inhibited_Drive::enable() && !applied.enabled_axes);
    for (const Gimbal::Axis_Output &axis : applied.axis) {
        assert(axis.kind == Gimbal::Drive_Kind::NONE && axis.torque_nm == 0.0f);
    }
}
