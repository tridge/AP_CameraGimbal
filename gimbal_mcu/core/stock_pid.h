// Control loop with the stock form and per-sample gains.
//
//   e = setpoint - feedback,  I = limit(I + ki e),  u = limit(I + kp e + kd (e - e_previous))
#pragma once

#include "kinematics.h"

namespace Gimbal {

struct Loop_Gains {
    float kp;
    float ki;  // per sample at the stock rate
    float kd;  // per sample at the stock rate
    float integral_limit;
    float output_limit;
};

class Stock_Pid {
public:
    // Converts per-sample gains so that the continuous-time behaviour is unchanged.
    void configure(const Loop_Gains &gains, float stock_hz, float loop_hz)
    {
        gains_ = gains;
        gains_.ki *= stock_hz / loop_hz;
        gains_.kd *= loop_hz / stock_hz;
        reset();
    }

    void reset() { error_ = integral_ = output_ = 0.0f; }

    // A lower external limit also bounds the integral, so nothing is stored up behind it.
    float step(float setpoint, float feedback, float external_limit = 1.0e9f)
    {
        const float previous = error_;
        const float integral_limit = external_limit < gains_.integral_limit ? external_limit : gains_.integral_limit;
        const float output_limit = external_limit < gains_.output_limit ? external_limit : gains_.output_limit;
        error_ = setpoint - feedback;
        integral_ = clamp(integral_ + gains_.ki * error_, integral_limit);
        output_ = clamp(integral_ + gains_.kp * error_ + gains_.kd * (error_ - previous), output_limit);
        return output_;
    }

    void bound_integral(float limit) { integral_ = clamp(integral_, limit); }

    float error() const { return error_; }
    float integral() const { return integral_; }
    float output() const { return output_; }

private:
    Loop_Gains gains_{};
    float error_{}, integral_{}, output_{};
};

}  // namespace Gimbal
