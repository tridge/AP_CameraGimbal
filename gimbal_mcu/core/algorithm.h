// Compile-time choice of the one algorithm linked into a build.
#pragma once

#if defined(GIMBAL_ALGORITHM_PID_MIN) + defined(GIMBAL_ALGORITHM_SERVO_MIN) != 1
#error "Define exactly one of GIMBAL_ALGORITHM_PID_MIN or GIMBAL_ALGORITHM_SERVO_MIN"
#endif

#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "pid_min.h"
namespace Gimbal { using Selected_Algorithm = Pid_Min; }
#else
#include "servo_min.h"
namespace Gimbal { using Selected_Algorithm = Servo_Min; }
#endif
