// Joins the stabiliser to the controller, so that earth-fixed targets can be flown.
//
// The Controller arms, leases, limits and faults, once per millisecond. The Stabiliser
// supplies voltages on every tick. Pointing passes each accepted command on, and lets a
// voltage through only on axes the controller has enabled.
//
// Targets here are in the vehicle's sense: roll right, pitch up and yaw right are positive
// in either mounting. Per axis, as marked in Command::earth_axes:
//   roll, pitch  earth only. Joint targets are refused with BAD_FRAME, never reinterpreted.
//   yaw, joint   follows the vehicle, at an angle from its nose.
//   yaw, earth   an angle is a heading from north and needs a fresh vehicle heading, or it
//                is refused with NO_HEADING. A rate or hold locks the present heading, which
//                needs no reference. Without one the heading drifts with the gyro's bias.
// Motion commands are refused with NO_ATTITUDE until the attitude has converged and the
// joints are centred. Losing the attitude holds the joints, cancels the target, and refuses
// new ones until it is back. HOLD is never refused for lack of attitude.
#pragma once

#include "controller.h"
#include "stabiliser.h"

namespace Gimbal {

struct Pointing_Input {
    uint64_t time_us;
    Imu_Raw imu;
    bool imu_valid;
    Encoder_Raw encoder;
    Attitude aircraft;
    uint8_t calibrated_axes;       // as in Sample
    uint8_t drive_fault_axes;      // as in Sample. One tick is enough to stop everything.
    uint64_t drive_fault_time_us;
};

struct Pointing_Status {
    Stabiliser_State state;
    Mount mount;
    bool aligned;              // targets can be accepted
    bool horizon_degraded;     // roll and pitch may be off: long without trusted gravity
    float angle_rad[AXIS_COUNT];  // roll and pitch from the horizon, yaw from the vehicle
    float rate_rads[AXIS_COUNT];  // of the joints
    Yaw_Mode yaw_mode;
    bool heading_valid;        // heading_rad is known
    float heading_rad;         // of the camera, from north, clockwise
    bool heading_held;         // a heading target is being corrected to the vehicle's heading
    uint8_t limited_axes;      // waiting at a joint limit for a target out of reach
    uint32_t sensor_faults;    // sensor_fault_bit() values
};

class Pointing {
public:
    // Joint limits come from the profile, whose drives must take a voltage.
    bool init(const Profile &profile, const Gain_Set &gains, Stabiliser_Config config);

    bool arm(Source source) { return controller_.arm(source); }
    void disarm() { controller_.disarm(); }
    bool clear_fault();

    // Every stabiliser tick. Between the controller's ticks a command waits, and
    // command_result is NONE. Joint angles and voltages in output use the signs of an
    // upright gimbal, since joint limits belong to the mechanism.
    void step(const Pointing_Input &input, const Command *command, Output &output);

    // The motor drive's q voltage, positive towards lower encoder counts.
    static float q_voltage(uint8_t axis, float voltage_v) { return axis == PITCH ? -voltage_v : voltage_v; }

    // Refreshed with the controller, once per millisecond.
    const Pointing_Status &status() const { return status_; }
    const Controller &controller() const { return controller_; }
    const Stabiliser &stabiliser() const { return stabiliser_; }

private:
    bool inverted() const { return stabilised_.mount == Mount::INVERTED; }
    Command_Result frame_result(const Command &command) const;
    void apply(const Command &command);
    void end_rates();
    void queue(const Command &command);
    void supervise(uint64_t now_us, Output &output);
    void measure(uint64_t now_us);
    void report(const Output &output);

    Controller controller_{};
    Stabiliser stabiliser_{};
    Stabiliser_Input input_{};
    Stabiliser_Output stabilised_{};
    Pointing_Status status_{};
    Command pending_{}, stop_{};
    Output held_{};
    uint64_t last_us_{};
    float last_joint_rad_[AXIS_COUNT]{};
    float joint_rads_[AXIS_COUNT]{};
    uint32_t tick_{}, ticks_per_ms_{1};
    uint64_t drive_fault_time_us_{};
    uint8_t drive_fault_axes_{}, uncalibrated_axes_{};  // seen since the controller last ran
    bool has_pending_{}, has_stop_{}, moving_{};
};

}  // namespace Gimbal
