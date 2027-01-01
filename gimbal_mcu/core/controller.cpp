#include "controller.h"

#include "units.h"

namespace Gimbal {

namespace {

// Keeps wrap_angle() exact enough and inside int32 range.
constexpr float TARGET_LIMIT = 1000.0f;

bool motion_source(Source source)
{
    return source > Source::NONE && source <= Source::DIAGNOSTIC;
}

bool target_valid(float value)
{
    return value >= -TARGET_LIMIT && value <= TARGET_LIMIT;  // false for NaN
}

Fault highest_priority(uint32_t faults)
{
    for (uint8_t bit = 0; bit <= static_cast<uint8_t>(Fault::LAST); bit++) {
        if (faults & (uint32_t{1} << bit)) {
            return static_cast<Fault>(bit);
        }
    }
    return Fault::NONE;
}

}  // namespace

Config_Error Controller::init(const Profile &profile, const Gain_Set &gains)
{
    const Config_Error error = validate_config(profile, gains, Selected_Algorithm::descriptor);
    *this = Controller{};
    if (error != Config_Error::NONE) {
        return error;
    }
    profile_ = profile;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (profile.axis[i].present) {
            present_axes_ |= axis_bit(i);
            axis_[i].trajectory.configure(profile.axis[i]);
            axis_[i].algorithm.configure(profile.axis[i], gains.axis[i]);
            axis_[i].monitor.configure(profile.axis[i]);
        }
    }
    configured_ = true;
    return error;
}

bool Controller::arm(Source source)
{
    if (state_ != State::READY || stop_unseen_ || !motion_source(source)) {
        return false;
    }
    arm_source_ = source;
    return true;
}

void Controller::disarm()
{
    arm_source_ = Source::NONE;
    if (state_ == State::ACTIVE) {
        stop(State::READY, Stop_Reason::DISARMED);
        stop_unseen_ = true;
    }
}

bool Controller::clear_fault()
{
    if (!configured_ || state_ != State::FAULT) {
        return false;
    }
    fault_bits_ = 0;
    primary_fault_ = Fault::NONE;
    fault_time_us_ = 0;
    drive_fault_time_us_ = 0;
    lost_us_ = pause_left_us_ = 0;
    has_sample_ = false;  // the sensor clock may have restarted
    state_ = State::CHECKS;
    return true;
}

bool Controller::enter_update()
{
    if (!configured_ || state_ == State::ACTIVE || state_ == State::BOOT || state_ == State::UPDATE_PENDING) {
        return false;
    }
    stop(State::UPDATE_PENDING, Stop_Reason::UPDATE);
    return true;
}

bool Controller::leave_update()
{
    if (state_ != State::UPDATE_PENDING) {
        return false;
    }
    has_sample_ = false;
    state_ = State::CHECKS;
    if (fault_bits_) {
        state_ = State::FAULT;
        stop_reason_ = Stop_Reason::FAULT;
    }
    return true;
}

void Controller::stop(State next, Stop_Reason reason)
{
    for (Axis_State &axis : axis_) {
        axis.trajectory.clear();
        axis.algorithm.reset();
    }
    lease_source_ = Source::NONE;
    arm_source_ = Source::NONE;
    stop_reason_ = reason;
    state_ = next;
}

void Controller::latch(uint32_t faults, uint64_t now_us)
{
    if (!fault_bits_) {
        primary_fault_ = highest_priority(faults);
        fault_time_us_ = now_us;
    }
    fault_bits_ |= faults;
    if (state_ != State::FAULT && state_ != State::UPDATE_PENDING) {
        stop(State::FAULT, Stop_Reason::FAULT);
    }
}

uint32_t Controller::check_time(uint64_t now_us)
{
    if (now_us <= last_us_) {
        return fault_bit(Fault::TIME_REVERSED);
    }
    const uint64_t elapsed_us = now_us - last_us_;
    if (elapsed_us < profile_.period_min_us) {
        return fault_bit(Fault::TIME_EARLY);
    }
    const bool late = elapsed_us > profile_.period_max_us;
    if (late) {
        count_up(counters_.missed_deadlines);
        if (profile_.timing == Timing_Rule::BENCH || elapsed_us > FLIGHT_PAUSE_MAX_US) {
            return fault_bit(Fault::DEADLINE_MISSED);
        }
    }
    const uint32_t step_us = static_cast<uint32_t>(elapsed_us);
    lost_us_ = late ? lost_us_ + step_us : lost_us_ - (lost_us_ < step_us / 100U ? lost_us_ : step_us / 100U);
    if (lost_us_ > FLIGHT_LOST_MAX_US) {
        return fault_bit(Fault::DEADLINE_MISSED);
    }
    if (step_us > FLIGHT_LATE_MAX_US) {
        pause_left_us_ = FLIGHT_GOOD_US;
    } else {
        pause_left_us_ = late ? pause_left_us_ : pause_left_us_ - (pause_left_us_ < step_us ? pause_left_us_ : step_us);
    }
    return 0;
}

uint32_t Controller::check_sample(uint64_t now_us, const Sample &sample)
{
    uint32_t faults = 0;
    if (sample.time_us > now_us) {
        faults |= fault_bit(Fault::SAMPLE_FUTURE);
    } else {
        if (now_us - sample.time_us > profile_.sample_age_max_us) {
            faults |= fault_bit(Fault::SAMPLE_STALE);
        }
        if (has_sample_ && sample.time_us < last_sample_us_) {
            faults |= fault_bit(Fault::SAMPLE_REVERSED);
        } else {
            last_sample_us_ = sample.time_us;
            has_sample_ = true;
        }
    }
    if ((sample.valid_axes & present_axes_) != present_axes_) {
        faults |= fault_bit(Fault::AXIS_INVALID);
    }
    if (sample.drive_fault_axes) {
        faults |= fault_bit(Fault::DRIVE);
    }
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Axis_Profile &axis = profile_.axis[i];
        if (!axis.present) {
            continue;
        }
        const float angle = sample.angle_rad[i];
        const float low = axis.continuous ? -PI_F : axis.min_rad;
        const float high = axis.continuous ? PI_F : axis.max_rad;
        if (!__builtin_isfinite(angle)) {
            faults |= fault_bit(Fault::NON_FINITE);
        } else if (angle < low - axis.travel_margin_rad || angle > high + axis.travel_margin_rad) {
            // A limp joint may hang outside its travel. Pointing brings it in slowly after arming.
            if (!pointing_ || (inside_axes_ & axis_bit(i))) {
                faults |= fault_bit(Fault::OUT_OF_TRAVEL);
            }
        } else if (state_ == State::ACTIVE) {
            inside_axes_ |= axis_bit(i);
        }
        if (axis.inputs & INPUT_RATE) {
            const float rate = sample.rate_rads[i];
            if (!__builtin_isfinite(rate)) {
                faults |= fault_bit(Fault::NON_FINITE);
            } else if (rate < -axis.overspeed_rads || rate > axis.overspeed_rads) {
                faults |= fault_bit(Fault::OVERSPEED);
            }
        }
    }
    return faults;
}

uint32_t Controller::check_motion(uint64_t now_us, const Sample &sample)
{
    uint32_t faults = 0;
    bool probe_started = false;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (present_axes_ & axis_bit(i)) {
            const float angle = sample.angle_rad[i];
            const bool was_probing = axis_[i].monitor.probing();
            faults |= axis_[i].monitor.check(now_us, sample.time_us, angle, sample.rate_rads[i],
                                             pointing_ ? pointing_->error_rad[i] : axis_[i].trajectory.error_rad(angle));
            probe_started = probe_started || (!was_probing && axis_[i].monitor.probing());
        }
    }
    for (uint8_t i = 0; i < AXIS_COUNT && probe_started; i++) {
        if (present_axes_ & axis_bit(i)) {
            axis_[i].monitor.join_probe(now_us, sample.angle_rad[i], sample.rate_rads[i]);
        }
    }
    return faults;
}

void Controller::activate(uint64_t now_us, const Sample &sample)
{
    const Source source = arm_source_;
    stop(State::ACTIVE, Stop_Reason::NONE);
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (present_axes_ & axis_bit(i)) {
            axis_[i].trajectory.seed(sample.angle_rad[i]);
            axis_[i].monitor.start(now_us, sample.time_us, sample.angle_rad[i]);
        }
    }
    lease_source_ = source;
    lease_start_us_ = now_us;
    stopped_ = false;
    inside_axes_ = 0;
    last_receipt_us_ = now_us;  // refuses anything received before this arm
}

Command_Result Controller::check_command(uint64_t now_us, const Command &command) const
{
    if (state_ != State::ACTIVE) {
        return Command_Result::NOT_ACTIVE;
    }
    if (!motion_source(command.source)) {
        return Command_Result::BAD_SOURCE;
    }
    if (command.receipt_us > now_us) {
        return Command_Result::FUTURE;
    }
    // Equal receipt times are allowed so a stop in the same microsecond is not lost.
    // Nothing else in that microsecond may then undo the stop.
    if (command.receipt_us < last_receipt_us_ ||
        (stopped_ && command.receipt_us == last_receipt_us_ && command.mode < Mode::KEEP_ALIVE &&
         command.mode != Mode::HOLD)) {
        return Command_Result::REPLAYED;
    }
    if (command.expiry_us <= command.receipt_us ||
        command.expiry_us - command.receipt_us > profile_.command_lifetime_max_us) {
        return Command_Result::BAD_LIFETIME;
    }
    if (now_us >= command.expiry_us) {
        return Command_Result::EXPIRED;
    }
    if (command.mode > Mode::KEEP_ALIVE) {
        return Command_Result::BAD_MODE;
    }
    if (command.source != lease_source_ && (!command.takeover || command.mode == Mode::KEEP_ALIVE)) {
        return Command_Result::LEASE_HELD;
    }
    if (command.mode == Mode::KEEP_ALIVE) {
        return Command_Result::ACCEPTED;
    }
    if (pointing_ ? pointing_->frame_result != Command_Result::ACCEPTED : command.earth_axes != 0) {
        return pointing_ ? pointing_->frame_result : Command_Result::BAD_FRAME;
    }
    if (command.axes == 0 || (command.axes & ~present_axes_)) {
        return Command_Result::BAD_AXES;
    }
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if ((command.axes & axis_bit(i)) &&
            ((command.mode == Mode::ANGLE && !target_valid(command.angle_rad[i])) ||
             (command.mode == Mode::RATE && !target_valid(command.rate_rads[i])))) {
            return Command_Result::BAD_TARGET;
        }
    }
    return Command_Result::ACCEPTED;
}

void Controller::accept(const Command &command)
{
    stopped_ = command.mode == Mode::HOLD || (stopped_ && command.receipt_us == last_receipt_us_);
    lease_source_ = command.source;
    lease_start_us_ = command.receipt_us;
    last_receipt_us_ = command.receipt_us;
    if (command.mode == Mode::KEEP_ALIVE) {
        return;
    }
    motion_expiry_us_ = command.expiry_us;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (!(present_axes_ & axis_bit(i))) {
            continue;
        }
        const Mode mode = (command.axes & axis_bit(i)) ? command.mode : Mode::HOLD;
        Trajectory &trajectory = axis_[i].trajectory;
        switch (mode) {
        case Mode::ANGLE:
            trajectory.move_to(command.angle_rad[i]);
            break;
        case Mode::RATE:
            trajectory.move_at(command.rate_rads[i]);
            break;
        case Mode::RECENTER:
            trajectory.move_to(profile_.axis[i].centre_rad);
            break;
        case Mode::HOLD:
        case Mode::KEEP_ALIVE:
            trajectory.hold();
            break;
        }
    }
}

bool Controller::control(const Sample &sample, float dt_s, Output &output)
{
    // Work on a private copy so a late axis failure cannot leave earlier axes enabled.
    Axis_Output demand[AXIS_COUNT];
    uint8_t saturated_axes = 0;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        demand[i] = Axis_Output{};
        if (!(present_axes_ & axis_bit(i))) {
            continue;
        }
        Axis_State &axis = axis_[i];
        bool yielding = false;
        if (!pointing_ && axis.monitor.degraded() != Degraded::NONE) {
            yielding = axis.trajectory.yield(sample.angle_rad[i], axis.monitor.limits().yield_error_rad, dt_s);
            axis.algorithm.reset();  // a long hold must not wind up the integrator
        }
        if (!yielding && !pointing_) {
            axis.trajectory.advance(dt_s);
        }
        bool saturated = false;
        if (pointing_) {
            const float limit = axis.monitor.demand_limit(), wanted = pointing_->voltage_v[i];
            if (profile_.axis[i].drive != Drive_Kind::VOLTAGE || !__builtin_isfinite(wanted)) {
                return false;
            }
            saturated = wanted > limit || wanted < -limit;
            demand[i].kind = Drive_Kind::VOLTAGE;
            demand[i].voltage_v = wanted > limit ? limit : wanted < -limit ? -limit : wanted;
        } else if (!axis.algorithm.step(axis.trajectory.setpoint_rad(),
                                 axis.trajectory.error_rad(sample.angle_rad[i]), sample.rate_rads[i],
                                 dt_s, axis.monitor.demand_limit(), demand[i], saturated)) {
            return false;
        }
        axis.monitor.shape(demand[i]);
        if (saturated) {
            saturated_axes |= axis_bit(i);
        }
    }
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (pausing()) {
            const Drive_Kind kind = demand[i].kind;
            demand[i] = Axis_Output{};
            demand[i].kind = kind;
            axis_[i].monitor.idle();
            axis_[i].algorithm.reset();
        }
        output.axis[i] = demand[i];
    }
    output.enabled_axes = pausing() ? uint8_t{0} : present_axes_;
    output.saturated_axes = saturated_axes;
    if (saturated_axes) {
        count_up(counters_.saturated_ticks);
    }
    return true;
}

void Controller::publish(Output &output) const
{
    output.state = state_;
    output.fault_bits = fault_bits_;
    output.primary_fault = primary_fault_;
    output.fault_time_us = fault_time_us_;
    output.stop_reason = stop_reason_;
    output.drive_fault_time_us = drive_fault_time_us_;
    output.uncalibrated_axes = uncalibrated_axes_;
    output.lease_source = lease_source_;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        output.setpoint_rad[i] = pointing_ ? pointing_->setpoint_rad[i] : axis_[i].trajectory.setpoint_rad();
        output.setpoint_rads[i] = pointing_ ? 0.0f : axis_[i].trajectory.setpoint_rads();
        if (state_ == State::ACTIVE && (present_axes_ & axis_bit(i)) && !axis_[i].monitor.proven()) {
            output.unproven_axes |= axis_bit(i);
        }
        if (state_ == State::ACTIVE && (present_axes_ & axis_bit(i))) {
            output.degraded_reason[i] = axis_[i].monitor.degraded();
            output.probing = output.probing || axis_[i].monitor.probing();
            if (output.degraded_reason[i] != Degraded::NONE) {
                output.degraded_axes |= axis_bit(i);
            }
        }
    }
}

void Controller::step(uint64_t now_us, const Sample &input, const Command *request, Output &output,
                      const Pointing_Demand *pointing)
{
    output = Output{};
    pointing_ = pointing;
    // The caller may share these records with an interrupt or reuse them.
    const Sample sample = input;
    Command command;  // used only after a request has filled it
    if (request) {
        command = *request;
    }

    count_up(counters_.ticks);
    const uint64_t previous_us = last_us_;
    const uint32_t time_faults = state_ == State::BOOT || !configured_ ? 0U : check_time(now_us);
    last_us_ = now_us;
    uncalibrated_axes_ = static_cast<uint8_t>(present_axes_ & ~sample.calibrated_axes);
    if (sample.drive_fault_axes && configured_ && !(fault_bits_ & fault_bit(Fault::DRIVE))) {
        const bool known = sample.drive_fault_time_us && sample.drive_fault_time_us <= now_us;
        drive_fault_time_us_ = known ? sample.drive_fault_time_us : now_us;
    }

    if (!configured_) {
        latch(fault_bit(Fault::CONFIG), now_us);
    } else if (state_ == State::BOOT) {
        state_ = State::CHECKS;  // the first tick only establishes time
        if (sample.drive_fault_axes) {
            latch(fault_bit(Fault::DRIVE), now_us);
        }
    } else {
        uint32_t faults = time_faults | check_sample(now_us, sample);
        if (state_ == State::UPDATE_PENDING) {
            faults &= ~fault_bit(Fault::DEADLINE_MISSED);
        }
        if (uncalibrated_axes_ && (state_ == State::READY || state_ == State::ACTIVE)) {
            faults |= fault_bit(Fault::UNCALIBRATED);
        }
        if (!faults && state_ == State::ACTIVE) {
            faults = check_motion(now_us, sample);  // needs inputs already known good
        }
        if (faults) {
            latch(faults, now_us);
        } else if (state_ == State::CHECKS && !uncalibrated_axes_) {
            state_ = State::READY;
        } else if (state_ == State::READY && arm_source_ != Source::NONE) {
            activate(now_us, sample);
        } else if (state_ == State::ACTIVE && now_us - lease_start_us_ >= profile_.lease_us) {
            stop(State::READY, Stop_Reason::LEASE_EXPIRED);
        }
    }

    if (request) {
        output.command_result = check_command(now_us, command);
        if (output.command_result == Command_Result::ACCEPTED) {
            accept(command);
        } else {
            count_up(counters_.rejected_commands);
            if (pointing_ && output.command_result == pointing_->frame_result && command.source == lease_source_) {
                // The owner is there, only its target is refused. The same message may not start
                // motion later. A refused takeover changes nothing for the owner.
                lease_start_us_ = command.receipt_us;
                last_receipt_us_ = command.receipt_us;
                stopped_ = true;
            }
        }
    }

    if (state_ == State::ACTIVE) {
        if (now_us >= motion_expiry_us_) {
            // Freeze at once instead of ramping down: an expired rate must not integrate.
            for (uint8_t i = 0; i < AXIS_COUNT; i++) {
                axis_[i].trajectory.expire();
            }
        }
        const float dt_s = seconds_from_us(static_cast<uint32_t>(now_us - previous_us));
        if (!control(sample, dt_s, output)) {
            latch(fault_bit(Fault::CONTROL), now_us);
        }
    }
    publish(output);
    stop_unseen_ = false;
    pointing_ = nullptr;
}

}  // namespace Gimbal
