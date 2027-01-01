// The simulated board of the algorithm under test.
#pragma once

#include "../../core/controller.h"
#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "../../boards/sim_a8/profile.h"
#define REVIEW_BOARD(record) Gimbal::sim_a8_##record
#elif defined(GIMBAL_ALGORITHM_PID_VOLTAGE)
#include "../../boards/sim_a8_voltage/profile.h"
#define REVIEW_BOARD(record) Gimbal::sim_a8_voltage_##record
#else
#include "../../boards/sim_two_axis/profile.h"
#define REVIEW_BOARD(record) Gimbal::sim_two_axis_##record
#endif

// Valid but never triggered, for random samples that no real joint could produce.
constexpr Gimbal::Axis_Protection LENIENT = {
    1.0f, 1.0e9f, 1.0f, 1.0e9f, 1.0e9f, 1000000000, 2.0e9f, 1000000000, 1.0e30f, 1000000000, 0.0f, 0.0f, 0.0f, 0,
    1.0f, 1000000, 2000000, 1.0f, 2.0e9f, 1000000000, 2000000000, 1.0f, 2000000000};
