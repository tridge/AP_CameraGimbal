// Links the controller for size and stack measurement only. This image has no drivers,
// is never executed and is never flashed.
#include "../core/controller.h"

#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "../boards/sim_a8/profile.h"
#define BOARD_PROFILE sim_a8_profile
#define BOARD_GAINS sim_a8_gains
#elif defined(GIMBAL_ALGORITHM_PID_VOLTAGE)
#include "../boards/sim_a8_voltage/profile.h"
#define BOARD_PROFILE sim_a8_voltage_profile
#define BOARD_GAINS sim_a8_voltage_gains
#else
#include "../boards/sim_two_axis/profile.h"
#define BOARD_PROFILE sim_two_axis_profile
#define BOARD_GAINS sim_two_axis_gains
#endif

static Gimbal::Controller controller;
static Gimbal::Sample sample;
static Gimbal::Command command;
static Gimbal::Output output;
static volatile uint32_t ticks_us = 1;

extern "C" {
extern uint32_t _stack_top;

void Reset_Handler()
{
    controller.init(Gimbal::BOARD_PROFILE, Gimbal::BOARD_GAINS);
    for (;;) {
        ticks_us = ticks_us + 1000;
        controller.step(ticks_us, sample, &command, output);
        controller.arm(Gimbal::Source::DIAGNOSTIC);
        controller.clear_fault();
    }
}

__attribute__((section(".vectors"), used)) const void *const vectors[] = {
    &_stack_top, reinterpret_cast<const void *>(Reset_Handler)};
}
