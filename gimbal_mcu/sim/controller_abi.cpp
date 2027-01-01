// C interface that lets the Python simulation run the same controller as a board.
#include <new>

#include "../core/controller.h"

#if defined(GIMBAL_ALGORITHM_PID_VOLTAGE)
#include "../boards/sim_a8_voltage/profile.h"
#define BOARD(record) sim_a8_voltage_##record
#else
#include "../boards/sim_a8/profile.h"
#define BOARD(record) sim_a8_##record
#endif

using namespace Gimbal;

static const Profile &board_profile = BOARD(profile);
static const Gain_Set &board_gains = BOARD(gains);

extern "C" {

const char *gimbal_board() { return board_profile.name; }

void gimbal_default_gains(float gains[AXIS_COUNT][3])
{
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        gains[i][0] = board_gains.axis[i].kp;
        gains[i][1] = board_gains.axis[i].ki;
        gains[i][2] = board_gains.axis[i].kd;
    }
}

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
    Gain_Set set = board_gains;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        set.axis[i] = {gains[i][0], gains[i][1], gains[i][2]};
    }
    return static_cast<uint8_t>((new (storage) Controller)->init(board_profile, set));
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
    limits[0] = board_profile.axis[axis].min_rad;
    limits[1] = board_profile.axis[axis].max_rad;
    limits[2] = board_profile.axis[axis].rate_max_rads;
    *sample_age_max_us = board_profile.sample_age_max_us;
}

}
