#include "pointing.h"

#include <math.h>

#include "units.h"

namespace Gimbal {

namespace {

// Stabiliser joint signs to the controller's: both right-handed about the vehicle's axes
// for an upright gimbal, except that the stabiliser counts yaw to the left.
constexpr float joint_sign(uint8_t axis)
{
    return axis == YAW ? -1.0f : 1.0f;
}

}  // namespace

bool Pointing::init(const Profile &profile, const Gain_Set &gains, Stabiliser_Config config)
{
    *this = Pointing{};
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Axis_Profile &axis = profile.axis[i];
        if (!axis.present || axis.continuous || axis.drive != Drive_Kind::VOLTAGE) {
            return false;
        }
        config.rate_max_rads[i] = fminf(axis.rate_max_rads, config.rate_max_rads[i]);
        config.joint_min_rad[i] = i == YAW ? -axis.max_rad : axis.min_rad;
        config.joint_max_rad[i] = i == YAW ? -axis.min_rad : axis.max_rad;
    }
    config.timing = profile.timing;
    if (controller_.init(profile, gains) != Config_Error::NONE || !stabiliser_.init(config)) {
        return false;
    }
    ticks_per_ms_ = config.tick_hz / 1000U;
    input_.yaw_mode = Yaw_Mode::FOLLOW;
    return true;
}

bool Pointing::clear_fault()
{
    if (!controller_.clear_fault()) {
        return false;  // and a gimbal in flight is not disturbed
    }
    stabiliser_.clear_faults();
    return true;
}

Command_Result Pointing::frame_result(const Command &command) const
{
    if (command.mode != Mode::ANGLE && command.mode != Mode::RATE) {
        return Command_Result::ACCEPTED;  // a stop needs no reference, and a recentre ends at the joints' zero
    }
    constexpr uint8_t LEVEL_AXES = axis_bit(ROLL) | axis_bit(PITCH);
    if ((command.axes & ~command.earth_axes & LEVEL_AXES) || (command.earth_axes & ~command.axes)) {
        return Command_Result::BAD_FRAME;
    }
    if (!status_.aligned) {
        return Command_Result::NO_ATTITUDE;
    }
    if (command.mode == Mode::ANGLE && (command.earth_axes & axis_bit(YAW)) && !stabilised_.heading_valid) {
        return Command_Result::NO_HEADING;
    }
    return Command_Result::ACCEPTED;
}

void Pointing::apply(const Command &command)
{
    if (command.mode == Mode::KEEP_ALIVE) {
        return;
    }
    const bool yaw = (command.axes & axis_bit(YAW)) != 0;
    const bool lock = (command.earth_axes & axis_bit(YAW)) != 0;
    const float side = inverted() ? -1.0f : 1.0f;
    if (yaw) {
        input_.yaw_mode = lock && command.mode != Mode::RECENTER ? Yaw_Mode::LOCK : Yaw_Mode::FOLLOW;
    }
    if (command.mode != Mode::RATE) {
        end_rates();
    }
    switch (command.mode) {
    case Mode::ANGLE:
    case Mode::RECENTER: {
        const bool centre = command.mode == Mode::RECENTER;
        Pointing_Goal goal{};
        goal.axes = command.axes;
        if (!centre) {
            goal.roll_rad = command.angle_rad[ROLL];
            goal.pitch_rad = side * command.angle_rad[PITCH];
            goal.yaw_rad = -side * command.angle_rad[YAW];
            goal.yaw_is_heading = lock && yaw;
            if (goal.yaw_is_heading && inverted()) {
                goal.yaw_rad -= PI_F;  // an inverted gimbal's axes start facing the other way
            }
        }
        stabiliser_.point(goal);
        break;
    }
    case Mode::RATE:
        if (stabiliser_.pointed()) {
            stabiliser_.stop();
        }
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            input_.rate_rads[i] = (command.axes & axis_bit(i)) ? joint_sign(i) * command.rate_rads[i] : 0.0f;
        }
        break;
    case Mode::HOLD:
    case Mode::KEEP_ALIVE:
        // A repeated stop keeps the pose of the first one, also if the joint limits have
        // since carried the camera away from it.
        if (moving_) {
            stabiliser_.hold();
        }
        break;
    }
    moving_ = command.mode != Mode::HOLD;
}

void Pointing::end_rates()
{
    for (float &rate : input_.rate_rads) {
        rate = 0.0f;
    }
}

// Joint speed from the encoders. The gyro cannot tell it from the vehicle's own turning.
void Pointing::measure(uint64_t now_us)
{
    constexpr float FILTER_S = 0.01f;
    const float dt_s = now_us > last_us_ ? static_cast<float>(static_cast<uint32_t>(now_us - last_us_)) * 1.0e-6f : 0.0f;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const float turned = stabilised_.joint_rad[i] - last_joint_rad_[i];
        if (last_us_ && dt_s > 0.0f) {
            joint_rads_[i] += (turned / dt_s - joint_rads_[i]) * dt_s / (FILTER_S + dt_s);
        }
        last_joint_rad_[i] = stabilised_.joint_rad[i];
    }
    last_us_ = now_us;
}

void Pointing::supervise(uint64_t now_us, Output &output)
{
    // LEVEL turns slowly on purpose, so a large error there is not poor tracking.
    constexpr float GENTLE_RAD = 0.17453293f;
    Sample sample;  // every member of both records is set below
    sample.time_us = now_us;
    sample.valid_axes = stabilised_.faults ? uint8_t{0} : ALL_AXES;
    sample.aircraft = input_.aircraft;
    sample.calibrated_axes = static_cast<uint8_t>(ALL_AXES & ~uncalibrated_axes_);
    sample.drive_fault_axes = drive_fault_axes_;
    sample.drive_fault_time_us = drive_fault_time_us_;
    drive_fault_axes_ = uncalibrated_axes_ = 0;
    Pointing_Demand demand;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        sample.angle_rad[i] = joint_sign(i) * stabilised_.joint_rad[i];
        sample.rate_rads[i] = joint_sign(i) * joint_rads_[i];
        demand.error_rad[i] = joint_sign(i) * clamp(stabilised_.error_rad[i], GENTLE_RAD);
        demand.setpoint_rad[i] = sample.angle_rad[i] + demand.error_rad[i];
        demand.voltage_v[i] = q_voltage(i, stabilised_.q_v[i]);
    }
    const Command *command = has_stop_ ? &stop_ : has_pending_ ? &pending_ : nullptr;
    (has_stop_ ? has_stop_ : has_pending_) = false;
    demand.frame_result = command ? frame_result(*command) : Command_Result::NONE;
    controller_.step(now_us, sample, command, output, &demand);
    if (output.command_result == Command_Result::ACCEPTED) {
        apply(*command);
    }
    const bool active = output.state == State::ACTIVE;
    if (moving_ && (!active || now_us >= controller_.motion_expiry_us())) {
        moving_ = false;
        end_rates();
        stabiliser_.hold();
    }
    if (stabilised_.state == Stabiliser_State::CENTRE) {
        end_rates();  // the attitude was lost, which cancels the motion
    }
    if (!active) {
        input_.yaw_mode = Yaw_Mode::FOLLOW;
    }
    input_.enable = active;
    input_.held_axes = output.degraded_axes;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        input_.voltage_limit_v[i] = active && !controller_.pausing() ? controller_.demand_limit(i) : 0.0f;
    }
}

void Pointing::report(const Output &output)
{
    const float side = inverted() ? -1.0f : 1.0f;
    const bool known = stabilised_.attitude_status == Attitude_Status::VALID ||
                       stabilised_.attitude_status == Attitude_Status::COASTING;
    status_.state = stabilised_.state;
    status_.mount = stabilised_.mount;
    status_.aligned = output.state == State::ACTIVE && known && stabilised_.mount != Mount::UNKNOWN &&
                      (stabilised_.state == Stabiliser_State::STABILISE || stabilised_.state == Stabiliser_State::LEVEL);
    status_.horizon_degraded = known && stabilised_.attitude_degraded;
    status_.angle_rad[ROLL] = stabilised_.attitude.roll_rad;
    status_.angle_rad[PITCH] = side * stabilised_.attitude.pitch_rad;
    status_.angle_rad[YAW] = -side * stabilised_.joint_rad[YAW];
    status_.rate_rads[ROLL] = joint_rads_[ROLL];
    status_.rate_rads[PITCH] = side * joint_rads_[PITCH];
    status_.rate_rads[YAW] = -side * joint_rads_[YAW];
    status_.yaw_mode = input_.yaw_mode;
    status_.heading_valid = stabilised_.heading_valid;
    status_.heading_rad = wrap_pi(inverted() ? stabilised_.heading_rad + PI_F : -stabilised_.heading_rad);
    status_.heading_held = stabilised_.heading_held;
    status_.limited_axes = stabilised_.limited_axes;
    status_.sensor_faults = stabilised_.faults;
}

// The controller takes one command each millisecond. The owner's stop has a place of its own
// and goes first. Another sender's stop is not replaced by what follows it either.
void Pointing::queue(const Command &command)
{
    if (command.mode == Mode::HOLD && command.source == held_.lease_source) {
        stop_ = command;
        has_stop_ = true;
        if (has_pending_ && pending_.source == command.source) {
            has_pending_ = false;  // the stop is newer
        }
    } else if (!has_pending_ || pending_.mode != Mode::HOLD || command.mode == Mode::HOLD) {
        pending_ = command;
        has_pending_ = true;
    }
}

void Pointing::step(const Pointing_Input &input, const Command *command, Output &output)
{
    input_.time_us = input.time_us;
    input_.imu = input.imu;
    input_.imu_valid = input.imu_valid;
    input_.encoder = input.encoder;
    input_.aircraft = input.aircraft;
    tick_++;
    stabiliser_.step(input_, stabilised_);
    if (input.drive_fault_axes && !drive_fault_axes_) {
        const bool known = input.drive_fault_time_us && input.drive_fault_time_us <= input.time_us;
        drive_fault_time_us_ = known ? input.drive_fault_time_us : input.time_us;
    }
    drive_fault_axes_ |= input.drive_fault_axes;
    uncalibrated_axes_ |= static_cast<uint8_t>(ALL_AXES & ~input.calibrated_axes);
    if (command) {
        queue(*command);
    }
    held_.command_result = Command_Result::NONE;
    // Half a millisecond from the estimator, to spread the work over the ticks.
    const bool supervised = tick_ % ticks_per_ms_ == ticks_per_ms_ / 2U;
    if (supervised) {
        supervise(input.time_us, held_);
    } else if (tick_ % ticks_per_ms_ == ticks_per_ms_ / 2U - 1U) {
        measure(input.time_us);
        report(held_);
    }
    // Do not wait for the controller's next turn to stop.
    const bool inhibit = stabilised_.faults || drive_fault_axes_ || uncalibrated_axes_ ||
                         controller_.state() != State::ACTIVE;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (inhibit || !(held_.enabled_axes & axis_bit(i))) {
            held_.axis[i] = Axis_Output{};
        } else if (!supervised && !controller_.testing(i)) {  // the controller has just set its own
            const float limit = controller_.demand_limit(i);
            held_.axis[i].voltage_v = clamp(q_voltage(i, stabilised_.q_v[i]), limit);
        }
    }
    if (inhibit) {
        held_.enabled_axes = 0;
    }
    output = held_;
}

}  // namespace Gimbal
