// Compile-time choice of the one algorithm linked into a build.
#pragma once

#if defined(GIMBAL_ALGORITHM_PID_MIN) + defined(GIMBAL_ALGORITHM_SERVO_MIN) + \
    defined(GIMBAL_ALGORITHM_PID_VOLTAGE) != 1
#error "Define exactly one of GIMBAL_ALGORITHM_PID_MIN, _SERVO_MIN or _PID_VOLTAGE"
#endif

#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "pid_min.h"
namespace Gimbal { using Selected_Algorithm = Pid_Min; }
#elif defined(GIMBAL_ALGORITHM_PID_VOLTAGE)
#include "pid_voltage.h"
namespace Gimbal { using Selected_Algorithm = Pid_Voltage; }
#else
#include "servo_min.h"
namespace Gimbal { using Selected_Algorithm = Servo_Min; }
#endif
