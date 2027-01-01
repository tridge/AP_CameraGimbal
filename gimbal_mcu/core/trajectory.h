// Per-axis setpoint generator bounded in travel, speed and acceleration.
#pragma once

#include "profile.h"

namespace Gimbal {

// Shortest equivalent angle in [-pi, pi]. Callers bound the magnitude to 1000 rad first.
float wrap_angle(float angle_rad);

class Trajectory {
public:
    void configure(const Axis_Profile &axis);
    void clear();
    // Start at rest from the measured pose. Only for arming: while a drive is enabled, every
    // change continues from the present setpoint, so no demand outruns rate_max_rads.
    void seed(float angle_rad);
    void hold();
    void move_to(float angle_rad);
    void move_at(float rate_rads);
    void advance(float dt_s);
    // Keep the setpoint near a joint that something else is moving. Once it lets go, the
    // setpoint returns to where it was, or to its target, within the normal limits. True
    // if this replaces advance() for the tick.
    bool yield(float measured_rad, float max_error_rad, float dt_s);
    // Stop a motion at once. A yielding axis still returns to the pose it was holding.
    void expire();

    float setpoint_rad() const { return setpoint_rad_; }
    float setpoint_rads() const { return setpoint_rads_; }
    float error_rad(float measured_rad) const;

private:
    enum class Motion : uint8_t { HOLD, ANGLE, RATE };

    void begin(Motion motion);

    float min_rad_{};
    float max_rad_{};
    float rate_max_rads_{};
    float accel_max_radss_{};
    float setpoint_rad_{};
    float setpoint_rads_{};
    float target_{};  // rad or rad/s, chosen by motion_
    float residual_rad_{};  // what rounding kept out of setpoint_rad_
    float return_rad_{};  // pose to go back to while returning_
    bool continuous_{};
    bool returning_{};
    Motion motion_{Motion::HOLD};
};

}  // namespace Gimbal
