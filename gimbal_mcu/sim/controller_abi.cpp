// C interface that lets the Python simulation run the same controller as a board.
#include <new>

#include "../boards/sim_a8/profile.h"
#include "../core/controller.h"

using namespace Gimbal;

extern "C" {

// Sizes of the records mirrored in sim/controller.py, which refuses a mismatch.
void gimbal_sizes(size_t sizes[4])
{
    sizes[0] = sizeof(Controller);
    sizes[1] = sizeof(Sample);
    sizes[2] = sizeof(Command);
    sizes[3] = sizeof(Output);
}

// Storage belongs to the caller and must be aligned to 16 bytes.
uint8_t gimbal_init(void *storage, const float gains[AXIS_COUNT][3])
{
    Gain_Set set = sim_a8_gains;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        set.axis[i] = {gains[i][0], gains[i][1], gains[i][2]};
    }
    return static_cast<uint8_t>((new (storage) Controller)->init(sim_a8_profile, set));
}

bool gimbal_arm(Controller *controller, uint8_t source)
{
    return controller->arm(static_cast<Source>(source));
}

void gimbal_disarm(Controller *controller) { controller->disarm(); }

bool gimbal_clear_fault(Controller *controller) { return controller->clear_fault(); }

void gimbal_step(Controller *controller, uint64_t now_us, const Sample *sample, const Command *command, Output *output)
{
    controller->step(now_us, *sample, command, *output);
}

// min, max, speed (rad and rad/s), then the sample age limit in us.
void gimbal_limits(uint8_t axis, float limits[3], uint32_t *sample_age_max_us)
{
    limits[0] = sim_a8_profile.axis[axis].min_rad;
    limits[1] = sim_a8_profile.axis[axis].max_rad;
    limits[2] = sim_a8_profile.axis[axis].rate_max_rads;
    *sample_age_max_us = sim_a8_profile.sample_age_max_us;
}

}
