#include "stabiliser.h"

#include <math.h>

#include "units.h"

namespace Gimbal {

namespace {

constexpr float STOCK_TICK_HZ = 4000.0f;
constexpr float ANGLE_HZ = 500.0f;
constexpr float RAD_PER_COUNT = 0.001533981f;
constexpr float COUNTS_PER_RAD = 651.8986f;
constexpr float SHAPE_S = 0.002f;

// Roll, pitch, yaw. V per rad/s unless noted.
constexpr Loop_Gains STABILISE_ANGLE = {55.0f, 1.0e-4f, 0.0f, 100.0f, 45.0f};  // rad/s per rad
constexpr Loop_Gains STABILISE_RATE[AXIS_COUNT] = {
    {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}};
constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, 1.0f};  // rad/s per rad
constexpr Loop_Gains LEVEL_RATE[AXIS_COUNT] = {
    {1.3f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.5f, 0.05f, 0.5f, 2.0f, 2.0f}};
constexpr Loop_Gains CENTRE[AXIS_COUNT] = {  // V per rad, at 500 Hz
    {13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};

constexpr float FOLLOW_GAIN = 0.6f * 2.0e-5f;  // rad/s per squared count
constexpr float LIMIT_RECOVERY_VS = 10.0f;
constexpr float HELD_INTEGRAL_V = 0.5f;
constexpr uint32_t HEADING_SETTLE_MS = 200;
constexpr float STICK_FULL = 500.0f;
constexpr float STICK_DEAD = 1.0f;

// Advance a target at a stick rate, slowing linearly over the last 5 degrees of travel.
void move_at_rate(float &target, float stick, float low, float high)
{
    constexpr float EASE_RAD = 0.08726646f;
    constexpr float STEP = SHAPE_S * 0.0017453292f * 1.5f;
    if (stick > STICK_DEAD && target < high) {
        const float left = high - target;
        target += (stick - STICK_DEAD) * STEP * (left < EASE_RAD ? left / EASE_RAD : 1.0f);
    } else if (stick < -STICK_DEAD && target > low) {
        const float left = target - low;
        target += (stick + STICK_DEAD) * STEP * (left < EASE_RAD ? left / EASE_RAD : 1.0f);
    }
}

// Trapezoidal approach: 75 deg/s^2 up to 75 deg/s, then 7.5/s times the distance left.
void move_to_goal(float &target, float goal, float &speed, float rate_max_rads)
{
    constexpr float UNIT_RAD = 0.0017453292f;  // speed is in tenths of a degree per step
    speed = fminf(speed + 0.003f, 1.5f * (rate_max_rads / Stabiliser::RATE_MAX_RADS));
    const float distance = fabsf(target - goal);
    const float step = fminf(fminf(speed, fmaxf(distance * 8.594367f, 0.03f)) * UNIT_RAD, distance);
    if (distance <= step) {
        target = goal;
    } else {
        target += target < goal ? step : -step;
    }
}

// The angle equal to value up to whole turns that lies nearest to near.
float unwrapped(float value, float near)
{
    return near + wrap_turns(value - near);
}

float within(float value, float low, float high)
{
    return fminf(fmaxf(value, low), high);
}

}  // namespace

bool Stabiliser::init(const Stabiliser_Config &config)
{
    *this = Stabiliser{};
    const uint32_t hz = config.tick_hz;
    bool valid = hz == 1000 || hz == 2000 || hz == 4000 || hz == 8000;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        valid = valid && config.neutral_count[i] < Sensor_Guard::ENCODER_COUNTS &&
                config.joint_min_rad[i] < 0.0f && config.joint_max_rad[i] > 0.0f &&
                config.rate_max_rads[i] > 0.0f && config.rate_max_rads[i] <= RATE_MAX_RADS &&
                config.joint_min_rad[i] > -PI_F && config.joint_max_rad[i] < PI_F;
    }
    if (!valid || !imu_.configure(config.imu, static_cast<float>(hz))) {
        return false;
    }
    config_ = config;
    ticks_per_ms_ = static_cast<uint16_t>(hz / 1000U);
    ticks_per_angle_ = static_cast<uint16_t>(2U * ticks_per_ms_);
    restart();
    configured_ = true;
    return true;
}

void Stabiliser::restart()
{
    imu_.reset();
    estimator_.reset();
    estimator_.set_stock(config_.stock_heading);
    vehicle_.reset();
    guard_.configure(config_.tick_hz);
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        centre_lp_[i] = q_v_[i] = 0.0f;
    }
    mount_ = Mount::UNKNOWN;
    detect_mount_ = true;
    holding_ = pointed_ = heading_goal_ = false;
    target_roll_ = 0.0f;
    angle_active_ = angle_started_ = aided_ = previous_aided_ = false;
    tick_ = 0;
    enter(Stabiliser_State::OFF);
    angle_tick_ = 0;
}

void Stabiliser::clear_faults()
{
    if (configured_) {
        faults_ = 0;
        restart();
    }
}

void Stabiliser::enter(Stabiliser_State state)
{
    state_ = state;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        switch (state) {
        case Stabiliser_State::STABILISE:
            angle_[i].configure(STABILISE_ANGLE, ANGLE_HZ, ANGLE_HZ);
            rate_[i].configure(STABILISE_RATE[i], STOCK_TICK_HZ, static_cast<float>(config_.tick_hz));
            break;
        case Stabiliser_State::LEVEL:
            angle_[i].configure(LEVEL_ANGLE, ANGLE_HZ, ANGLE_HZ);
            rate_[i].configure(LEVEL_RATE[i], STOCK_TICK_HZ, static_cast<float>(config_.tick_hz));
            break;
        case Stabiliser_State::CENTRE:
            angle_[i].configure(CENTRE[i], ANGLE_HZ, ANGLE_HZ);
            rate_[i].reset();
            break;
        case Stabiliser_State::OFF:
            angle_[i].reset();
            rate_[i].reset();
            break;
        }
    }
    centre_start_ = true;
    state_ticks_ = stall_ticks_ = stop_ticks_ = overload_ticks_ = 0;
    overload_ = false;
    angle_tick_ = static_cast<uint16_t>(ticks_per_angle_ - 1U);  // run the slow loop in the next tick
}

bool Stabiliser::command_angle(float pitch_rad, float yaw_rad)
{
    if (!configured_ || !(fabsf(pitch_rad) < 100.0f) || !(fabsf(yaw_rad) < 100.0f)) {
        return false;
    }
    goal_pitch_ = within(pitch_rad, PITCH_MIN_RAD, PITCH_MAX_RAD);
    goal_yaw_ = clamp(yaw_rad, YAW_MAX_RAD);
    goal_roll_ = target_roll_;
    pointed_ = heading_goal_ = returning_ = false;
    angle_active_ = true;
    estimator_.boost();
    vehicle_.resync();
    return true;
}

bool Stabiliser::point(const Pointing_Goal &goal)
{
    constexpr float LARGE_RAD = 0.08726646f;
    const float wanted[AXIS_COUNT] = {goal.roll_rad, goal.pitch_rad, goal.yaw_rad};
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if (!configured_ || ((goal.axes & axis_bit(i)) && !__builtin_isfinite(wanted[i]))) {
            return false;
        }
    }
    const float roll = !(goal.axes & axis_bit(ROLL)) ? target_roll_ : within(goal.roll_rad, config_.joint_min_rad[ROLL], config_.joint_max_rad[ROLL]);
    const float pitch = !(goal.axes & axis_bit(PITCH)) ? target_pitch_ : within(goal.pitch_rad, PITCH_MIN_RAD, PITCH_MAX_RAD);
    // Stock trusts gravity more for a while after a command. Do so for real moves only, or
    // an autopilot that repeats its target would keep the estimator in that mode.
    if (fabsf(pitch - target_pitch_) > LARGE_RAD || fabsf(roll - target_roll_) > LARGE_RAD) {
        estimator_.boost();
    }
    goal_roll_ = roll;
    goal_pitch_ = pitch;
    if (!(goal.axes & axis_bit(YAW))) {
        if (!heading_goal_ && !returning_) {
            goal_yaw_ = target_yaw_;
        }
    } else if (goal.yaw_is_heading) {
        heading_goal_ = true;
        returning_ = false;
        goal_heading_ = wrap_turns(goal.yaw_rad);
    } else {
        heading_goal_ = returning_ = false;
        goal_yaw_ = within(goal.yaw_rad, config_.joint_min_rad[YAW], config_.joint_max_rad[YAW]);
    }
    stick_pitch_ = stick_yaw_ = 0.0f;
    pointed_ = angle_active_ = true;
    return true;
}

void Stabiliser::stop()
{
    stick_pitch_ = stick_yaw_ = 0.0f;
    slew_roll_ = slew_pitch_ = slew_yaw_ = 0.0f;
    angle_active_ = pointed_ = heading_goal_ = false;
}

void Stabiliser::step(const Stabiliser_Input &input, Stabiliser_Output &output)
{
    output = {};
    output.state = Stabiliser_State::OFF;
    if (!configured_) {
        output.faults = sensor_fault_bit(Sensor_Fault::TIMING);
        return;
    }
    const bool first = tick_ == 0;
    if (!first && (input.time_us <= last_us_ || input.time_us - last_us_ > pause_max_us())) {
        faults_ |= sensor_fault_bit(Sensor_Fault::TIMING);
    }
    last_us_ = input.time_us;
    tick_++;

    faults_ |= guard_.check_raw(input.imu_valid, input.imu, input.encoder, count_);
    vehicle_.receive(input.time_us, input.aircraft);
    // A word on its rail says nothing about the rate, so keep the one before it. If it lasts,
    // the gyro loops stop below.
    if (input.imu_valid && !guard_.gyro_on_rail()) {
        imu_.update(input.imu);
    }
    if (guard_.gyro_railed() && !faults_) {
        estimator_.reacquire();
        if (state_ == Stabiliser_State::STABILISE || state_ == Stabiliser_State::LEVEL) {
            lose_attitude();
        }
    }
    control(input);
    if (tick_ % ticks_per_ms_ == 0) {
        estimate(input);
        if (tick_ % ticks_from_ms(1000) == 0) {
            vehicle_.end_second();
        }
    } else if (tick_ % ticks_per_ms_ == ticks_per_ms_ - 1U) {
        // Away from the estimator and the controller. The attitude is this millisecond's.
        faults_ |= supervise(input);
    }

    if (faults_) {
        if (state_ != Stabiliser_State::OFF) {
            enter(Stabiliser_State::OFF);
        }
        for (float &q : q_v_) {
            q = 0.0f;
        }
    }
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        output.q_v[i] = q_v_[i];
        output.joint_rad[i] = joint_rad_[i];
    }
    output.state = state_;
    output.mount = mount_;
    output.attitude_status = estimator_.status();
    output.attitude_degraded = estimator_.degraded();
    output.attitude = attitude_;
    output.target_rad[ROLL] = target_roll_;
    output.target_rad[PITCH] = target_pitch_;
    output.target_rad[YAW] = target_yaw_;
    output.faults = faults_;
    output.aided = aided_;
    output.moving = angle_active_;
    output.heading_valid = aided_ && vehicle_.heading_ready(HEADING_SETTLE_MS);
    output.heading_rad = heading_;
    output.heading_held = heading_goal_ && state_ == Stabiliser_State::STABILISE;
    if (state_ == Stabiliser_State::STABILISE || state_ == Stabiliser_State::LEVEL) {
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            output.error_rad[i] = angle_[i].error();
        }
        output.limited_axes = limited_axes_;
    } else if (state_ == Stabiliser_State::CENTRE) {
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            output.error_rad[i] = angle_[i].error() * (i == ROLL ? -1.0f : 1.0f);
        }
    }
}

void Stabiliser::control(const Stabiliser_Input &input)
{
    update_limits(input);
    if ((tick_ - 1U) % ticks_per_ms_ == 0) {
        const float sign = mount_ == Mount::INVERTED ? -1.0f : 1.0f;
        constexpr float STICK_PER_RADS = STICK_FULL / RATE_MAX_RADS;
        if (mount_ == Mount::UNKNOWN) {
            stick_pitch_ = stick_yaw_ = 0.0f;
        } else {
            const float pitch = sign * clamp(input.rate_rads[PITCH], config_.rate_max_rads[PITCH]) * STICK_PER_RADS;
            const float yaw = sign * clamp(input.rate_rads[YAW], config_.rate_max_rads[YAW]) * STICK_PER_RADS;
            stick_pitch_ += 0.01f * (pitch - stick_pitch_);
            stick_yaw_ += 0.01f * (yaw - stick_yaw_);
        }
        half_rate_ = !half_rate_;
        if (!half_rate_) {
            shape_targets(input);
        }
        read_attitude();
        read_joints();
        const float yaw_step = wrap_pi(attitude_.yaw_rad - previous_yaw_);
        previous_yaw_ = attitude_.yaw_rad;
        camera_yaw_ += yaw_step;
        if (fabsf(camera_yaw_) > 400.0f) {
            camera_yaw_ = 0.0f;  // the sensor guard starts a new comparison, which costs it nothing
        }
        yaw_rate_ = yaw_step * 1000.0f;
    }

    switch (state_) {
    case Stabiliser_State::STABILISE:
        run_stabilise(input);
        break;
    case Stabiliser_State::LEVEL:
        run_level(input);
        break;
    case Stabiliser_State::CENTRE:
        run_centre(input);
        break;
    case Stabiliser_State::OFF:
        for (float &q : q_v_) {
            q = 0.0f;
        }
        if (++angle_tick_ >= ticks_per_angle_) {
            angle_tick_ = 0;
            if (input.enable && !faults_) {
                detect_mount_ = true;
                enter(Stabiliser_State::CENTRE);
            }
        }
        break;
    }
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        q_v_[i] = clamp(q_v_[i], limit_v_[i]);  // the slow loops may have run before the limit fell
    }
    if (!input.enable && state_ != Stabiliser_State::OFF) {
        enter(Stabiliser_State::OFF);
    }
}

// A lower limit applies at once. A higher one is approached slowly so that an axis freed
// from an outside force does not receive a step.
void Stabiliser::update_limits(const Stabiliser_Input &input)
{
    const float rise = LIMIT_RECOVERY_VS / static_cast<float>(config_.tick_hz);
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const float wanted = input.voltage_limit_v[i] > 0.0f ? fminf(input.voltage_limit_v[i], 5.0f) : 0.0f;
        limit_v_[i] = tick_ == 1 ? wanted : fminf(wanted, limit_v_[i] + rise);
    }
}

void Stabiliser::hold_heading(float joint_yaw_rad)
{
    target_yaw_ = joint_yaw_rad;
    heading_offset_ = wrap_pi(heading_ - joint_yaw_rad);
}

void Stabiliser::shape_targets(const Stabiliser_Input &input)
{
    const Yaw_Mode mode = input.yaw_mode;
    if (!angle_active_) {
        move_at_rate(target_pitch_, stick_pitch_, PITCH_MIN_RAD, PITCH_MAX_RAD);
        if (mode == Yaw_Mode::LOCK && state_ == Stabiliser_State::STABILISE) {
            // The limits belong to the joint, which turns under a locked heading.
            const float turn = target_yaw_ - yaw_feedback_, joint = joint_rad_[YAW];
            move_at_rate(target_yaw_, stick_yaw_, target_yaw_ - (joint + turn - config_.joint_min_rad[YAW]),
                         target_yaw_ + (config_.joint_max_rad[YAW] - joint - turn));
            turn_back();
        } else {
            move_at_rate(target_yaw_, stick_yaw_, -YAW_MAX_RAD, YAW_MAX_RAD);
            target_yaw_ = clamp(target_yaw_, YAW_MAX_RAD);
        }
        target_roll_ = within(target_roll_ + clamp(input.rate_rads[ROLL], config_.rate_max_rads[ROLL]) * SHAPE_S,
                              config_.joint_min_rad[ROLL], config_.joint_max_rad[ROLL]);
    } else if (pointed_) {
        slew_to_point(mode);
    } else {
        slew_angles(mode);
    }
    target_trig_ = {sinf(target_pitch_), cosf(target_pitch_), sinf(target_roll_), cosf(target_roll_)};
    angle_started_ = angle_active_;
}

void Stabiliser::slew_angles(Yaw_Mode mode)
{
    if (!angle_started_ && mode == Yaw_Mode::LOCK) {
        // A joint target replaces the held heading, so start from the present joint angle.
        hold_heading(joint_counts_[YAW] * RAD_PER_COUNT);
        yaw_reference_ = target_yaw_;
    }
    if (target_pitch_ == goal_pitch_ && target_yaw_ == goal_yaw_) {
        slew_pitch_ = slew_yaw_ = 0.0f;
        angle_active_ = false;
        return;
    }
    move_to_goal(target_pitch_, goal_pitch_, slew_pitch_, config_.rate_max_rads[PITCH]);
    target_pitch_ = within(target_pitch_, PITCH_MIN_RAD, PITCH_MAX_RAD);
    move_to_goal(target_yaw_, goal_yaw_, slew_yaw_, config_.rate_max_rads[YAW]);
    target_yaw_ = clamp(target_yaw_, YAW_MAX_RAD);
}

void Stabiliser::hold()
{
    stop();
    if (state_ != Stabiliser_State::STABILISE) {
        return;
    }
    if (limited_axes_ & axis_bit(ROLL)) {
        target_roll_ = reachable(ROLL, target_roll_, attitude_.roll_rad);
    }
    if (limited_axes_ & axis_bit(PITCH)) {
        target_pitch_ = within(reachable(PITCH, target_pitch_, attitude_.pitch_rad), PITCH_MIN_RAD, PITCH_MAX_RAD);
    }
    if (limited_axes_ & axis_bit(YAW)) {
        target_yaw_ = reachable(YAW, target_yaw_, yaw_feedback_);
        returning_ = false;
    }
}

// The turn that puts the camera on goal_heading_, as a target in the frame of target_yaw_.
float Stabiliser::heading_goal() const
{
    constexpr float TURN = 2.0f * PI_F;
    const float joint = joint_counts_[YAW] * RAD_PER_COUNT;
    const float low = config_.joint_min_rad[YAW], high = config_.joint_max_rad[YAW];
    float wanted = joint + wrap_pi(goal_heading_ - heading_);
    const float other = wanted > 0.0f ? wanted - TURN : wanted + TURN;
    const bool reached = wanted >= low && wanted <= high, other_reached = other >= low && other <= high;
    // Behind the limits on both sides, wait on the side where the joint already is.
    if (!reached && (other_reached || (wanted > 0.0f) != (joint > 0.0f))) {
        wanted = other;
    }
    // Only whole turns come from the noisy measurement.
    const float goal = goal_heading_ - heading_offset_;
    return goal + TURN * roundf((yaw_feedback_ + wanted - joint - goal) / TURN);
}

// After a knock that LEVEL had to catch, go back to the heading that was locked.
void Stabiliser::turn_back()
{
    if (returning_ && fabsf(stick_yaw_) <= STICK_DEAD) {
        move_to_goal(target_yaw_, goal_yaw_, slew_yaw_, config_.rate_max_rads[YAW]);
        returning_ = target_yaw_ != goal_yaw_;
    } else {
        returning_ = false;
    }
}

void Stabiliser::slew_to_point(Yaw_Mode mode)
{
    if (state_ != Stabiliser_State::STABILISE) {
        return;  // LEVEL aims yaw at a joint angle
    }
    if (heading_goal_) {
        if (mode != Yaw_Mode::LOCK || previous_mode_ != Yaw_Mode::LOCK) {
            return;  // starts once the yaw loop holds a heading
        }
        if (previous_aided_) {  // the yaw loop is on the vehicle's heading
            goal_yaw_ = heading_goal();
        }
    }
    move_to_goal(target_roll_, goal_roll_, slew_roll_, config_.rate_max_rads[ROLL]);
    move_to_goal(target_pitch_, goal_pitch_, slew_pitch_, config_.rate_max_rads[PITCH]);
    move_to_goal(target_yaw_, goal_yaw_, slew_yaw_, config_.rate_max_rads[YAW]);
    if (target_roll_ == goal_roll_ && target_pitch_ == goal_pitch_ && target_yaw_ == goal_yaw_) {
        slew_roll_ = slew_pitch_ = slew_yaw_ = 0.0f;
        angle_active_ = false;
    }
}

// Limits the turn asked of a joint to its travel. Within travel the target is unchanged, so
// the camera waits at the limit and leaves it without a step.
float Stabiliser::reachable(uint8_t axis, float target_rad, float feedback_rad)
{
    const float joint = joint_rad_[axis], low = config_.joint_min_rad[axis], high = config_.joint_max_rad[axis];
    const float wanted = joint + target_rad - feedback_rad;
    if (wanted >= low && wanted <= high) {
        limited_axes_ = static_cast<uint8_t>(limited_axes_ & ~axis_bit(axis));
        return target_rad;
    }
    limited_axes_ |= axis_bit(axis);
    return feedback_rad + (wanted < low ? low : high) - joint;
}

void Stabiliser::lose_attitude()
{
    enter(Stabiliser_State::CENTRE);
    holding_ = true;
    returning_ = false;
    stop();
}

void Stabiliser::read_attitude()
{
    attitude_ = estimator_.attitude();
    heading_ = vehicle_.yaw_rad();
    if (mount_ == Mount::INVERTED) {
        attitude_.pitch_rad += attitude_.pitch_rad <= 0.0f ? PI_F : -PI_F;
        attitude_.roll_rad = -attitude_.roll_rad;
        attitude_.yaw_rad = -attitude_.yaw_rad;
        heading_ = -heading_;
    }
    camera_trig_ = {sinf(attitude_.pitch_rad), cosf(attitude_.pitch_rad), sinf(target_roll_), cosf(target_roll_)};
}

void Stabiliser::read_joints()
{
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        int32_t moved = count_[i] - config_.neutral_count[i];
        if (moved < 0) {
            moved += Sensor_Guard::ENCODER_COUNTS;
        }
        if (moved >= Sensor_Guard::ENCODER_COUNTS / 2) {
            moved -= Sensor_Guard::ENCODER_COUNTS;
        }
        joint_counts_[i] = static_cast<float>(moved);
        joint_rad_[i] = joint_counts_[i] * (i == ROLL ? -RAD_PER_COUNT : RAD_PER_COUNT);
    }
    trig_ = joint_trig(joint_rad_);
}

void Stabiliser::yaw_reference(Yaw_Mode mode, float &feedback)
{
    const float joint = joint_counts_[YAW] * RAD_PER_COUNT;
    const float offset = joint_counts_[YAW] - target_yaw_ * COUNTS_PER_RAD;
    follow_lp_ = 0.75f * follow_lp_ + 0.25f * offset;
    const float gain = mode == Yaw_Mode::FOLLOW ? FOLLOW_GAIN : 0.0f;
    yaw_reference_ += (yaw_rate_ + gain * follow_lp_ * fabsf(follow_lp_)) * SHAPE_S;
    feedback = yaw_reference_;

    if (mode == Yaw_Mode::FOLLOW) {
        if (previous_mode_ != Yaw_Mode::FOLLOW) {
            target_yaw_ = yaw_reference_ = feedback = joint;
            follow_lp_ = 0.0f;
        }
        previous_mode_ = mode;
        return;
    }

    if (previous_mode_ != Yaw_Mode::LOCK) {
        angle_[YAW].reset();
        hold_heading(joint);
        follow_lp_ = 0.0f;
        feedback = target_yaw_;
    }
    previous_mode_ = mode;
    // Stock uses the vehicle heading at once and swings the camera while its filter catches up.
    const bool aided = aided_ && vehicle_.heading_ready(config_.stock_heading ? 0U : HEADING_SETTLE_MS);
    if (aided != previous_aided_) {
        previous_aided_ = aided;
        if (config_.stock_heading) {
            hold_heading(joint);  // locks whatever the joint shows now
            feedback = target_yaw_;
        }
        heading_offset_ = wrap_pi(heading_ - feedback);  // the other reference takes over where this one is
    } else if (aided) {
        feedback = target_yaw_ + unwrapped(heading_ - heading_offset_ - target_yaw_, feedback - target_yaw_);
    }
    // Turns add up while the vehicle circles under a heading goal. Keep the numbers small.
    constexpr float TURN = 2.0f * PI_F;
    if (fabsf(feedback) > 2.0f * TURN) {
        const float excess = copysignf(TURN, feedback);
        feedback -= excess;
        target_yaw_ -= excess;
        goal_yaw_ -= excess;
    }
    yaw_reference_ = feedback;
}

void Stabiliser::angle_loops(Yaw_Mode mode)
{
    angle_[PITCH].step(reachable(PITCH, target_pitch_, attitude_.pitch_rad), attitude_.pitch_rad);
    angle_[ROLL].step(reachable(ROLL, target_roll_, attitude_.roll_rad), attitude_.roll_rad);
    yaw_reference(mode, yaw_feedback_);
    angle_[YAW].step(reachable(YAW, target_yaw_, yaw_feedback_), yaw_feedback_);
}

void Stabiliser::level_loops(Yaw_Mode mode)
{
    angle_[PITCH].step(reachable(PITCH, target_pitch_, attitude_.pitch_rad), attitude_.pitch_rad);
    angle_[ROLL].step(reachable(ROLL, target_roll_, attitude_.roll_rad), attitude_.roll_rad);
    yaw_reference_ = 0.55f * yaw_reference_ + 0.45f * joint_counts_[YAW] * RAD_PER_COUNT;
    // Stock turns to the opposite direction here if a locked camera looks more than 90 degrees
    // to a side, so that one knock points it the wrong way.
    angle_[YAW].step(clamp(target_yaw_, YAW_MAX_RAD), yaw_reference_);
    turn_left_ = mode == Yaw_Mode::LOCK ? turn_left_ - yaw_rate_ * SHAPE_S : 0.0f;
}

void Stabiliser::centre_loops()
{
    // Stock always aims at neutral, which throws a joint that starts or is released far away.
    // Here the aim stays within reach of the joint and moves no faster than the camera slews.
    constexpr float REACH_RAD = 0.08726646f;
    constexpr float ACCEL_RADSS = 2.6179939f;  // 150 deg/s^2, or the joint overshoots the speed
    centre_rads_ = centre_start_ || holding_ ? 0.0f : fminf(centre_rads_ + ACCEL_RADSS * SHAPE_S, RATE_MAX_RADS);
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const float joint = joint_counts_[i] * RAD_PER_COUNT;
        if (centre_start_) {
            centre_aim_[i] = holding_ || fabsf(joint) > REACH_RAD ? joint : 0.0f;
            centre_lp_[i] = holding_ || fabsf(joint) > REACH_RAD ? joint : centre_lp_[i];
        }
        if (!holding_) {
            centre_aim_[i] -= clamp(centre_aim_[i], fminf(centre_rads_, config_.rate_max_rads[i]) * SHAPE_S);
        }
        centre_aim_[i] = within(centre_aim_[i], joint - REACH_RAD, joint + REACH_RAD);
        centre_lp_[i] = 0.85f * centre_lp_[i] + 0.15f * joint;
        q_v_[i] = -angle_[i].step(centre_aim_[i], centre_lp_[i], limit_v_[i]);
    }
    centre_start_ = false;
}

void Stabiliser::rate_loops(const Camera_Trig &trig, uint8_t held_axes)
{
    // Its encoder may have failed while something held it. The gyro can still stop it.
    const float yaw = guard_.yaw_adrift() ? 0.0f : angle_[YAW].output();
    const Vector3 wanted = camera_rates(trig, angle_[ROLL].output(), angle_[PITCH].output(), yaw);
    float setpoint[AXIS_COUNT], measured[AXIS_COUNT];
    joint_rates(trig_, wanted, setpoint);
    roll_guarded_ = !joint_rates(trig_, imu_.gyro_rads(), measured);
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const float u = rate_[i].step(setpoint[i], measured[i], limit_v_[i]);
        q_v_[i] = i == ROLL ? u : -u;
        if (held_axes & axis_bit(i)) {
            rate_[i].bound_integral(HELD_INTEGRAL_V);  // or the axis is thrown when it is let go
        }
    }
}

bool Stabiliser::overloaded()
{
    const float roll = fabsf(q_v_[ROLL]), pitch = fabsf(q_v_[PITCH]), yaw = fabsf(q_v_[YAW]);
    if (roll > 4.5f || pitch > 4.5f || yaw > 4.5f || roll + pitch + yaw > 10.0f) {
        if (++overload_ticks_ >= ticks_from_ms(250)) {
            overload_ticks_ = 0;
            overload_ = true;
        }
    } else {
        overload_ticks_ = 0;
    }
    return overload_;
}

void Stabiliser::run_stabilise(const Stabiliser_Input &input)
{
    if (++angle_tick_ >= ticks_per_angle_) {
        angle_tick_ = 0;
        angle_loops(input.yaw_mode);
    }
    rate_loops(target_trig_, input.held_axes);

    const bool overload = overloaded();
    if (!estimator_.valid()) {
        lose_attitude();
    } else if (overload || fabsf(angle_[PITCH].error()) > 0.1308997f || fabsf(angle_[ROLL].error()) > 0.1308997f ||
               fabsf(angle_[YAW].error()) > 0.13962634f) {
        enter(Stabiliser_State::LEVEL);
        yaw_reference_ = joint_counts_[YAW] * RAD_PER_COUNT;
        if (input.yaw_mode == Yaw_Mode::LOCK) {
            turn_left_ = (returning_ ? goal_yaw_ : target_yaw_) - yaw_feedback_;
            target_yaw_ = yaw_reference_;
            returning_ = !config_.stock_heading;
        }
    }
}

void Stabiliser::run_level(const Stabiliser_Input &input)
{
    if (++angle_tick_ >= ticks_per_angle_) {
        angle_tick_ = 0;
        level_loops(input.yaw_mode);
    }
    rate_loops(camera_trig_, input.held_axes);

    if (state_ticks_ < ticks_from_ms(250)) {
        state_ticks_++;
    }
    const bool settled = fabsf(angle_[PITCH].error()) < 0.008726646f && fabsf(angle_[ROLL].error()) < 0.008726646f &&
                         fabsf(angle_[YAW].error()) < 0.02617994f && state_ticks_ >= ticks_from_ms(250);
    stop_ticks_ = at_stop() ? stop_ticks_ + 1U : 0U;
    if (!estimator_.valid()) {
        lose_attitude();
    } else if (settled) {
        enter(Stabiliser_State::STABILISE);
        yaw_reference_ = target_yaw_;
        yaw_feedback_ = target_yaw_;
        heading_offset_ = wrap_pi(heading_ - target_yaw_);
        returning_ = returning_ && input.yaw_mode == Yaw_Mode::LOCK;
        if (returning_) {
            goal_yaw_ = target_yaw_ + turn_left_;
        }
        angle_active_ = angle_active_ || pointed_;  // finish a move that was interrupted
    } else if (++stall_ticks_ > ticks_from_ms(60000) || stop_ticks_ >= ticks_from_ms(10000)) {
        enter(Stabiliser_State::CENTRE);
    }
}

void Stabiliser::run_centre(const Stabiliser_Input &)
{
    holding_ = holding_ && !estimator_.valid();
    if (++angle_tick_ >= ticks_per_angle_) {
        angle_tick_ = 0;
        centre_loops();
    }
    const bool centred = fabsf(joint_counts_[ROLL]) < 50.0f && fabsf(joint_counts_[PITCH]) < 50.0f &&
                         fabsf(joint_counts_[YAW]) < 50.0f;
    if (!centred) {
        state_ticks_ = 0;
        return;
    }
    if (state_ticks_ < ticks_from_ms(500)) {
        state_ticks_++;
    }
    if (state_ticks_ < ticks_from_ms(500) || !estimator_.valid()) {
        return;
    }
    if (detect_mount_) {
        const Mount found = detect_mount();
        if (found == Mount::UNKNOWN) {
            return;  // neither upright nor inverted: stay centred
        }
        mount_ = found;
        detect_mount_ = false;
    }
    enter(Stabiliser_State::LEVEL);
    estimator_.boost();
    vehicle_.resync();
    target_pitch_ = target_roll_ = 0.0f;
    target_trig_ = {0.0f, 1.0f, 0.0f, 1.0f};
    target_yaw_ = yaw_reference_ = joint_counts_[YAW] * RAD_PER_COUNT;
    returning_ = false;
}

Mount Stabiliser::detect_mount() const
{
    const Vector3 &a = level_accel_g_;
    const float length = norm(a);
    if (!(length > 0.5f)) {
        return Mount::UNKNOWN;
    }
    const float roll_deg = deg_from_radians(asinf(clamp(-a.x / length, 1.0f)));
    const float pitch_deg = deg_from_radians(atan2f(a.y, a.z));
    if (fabsf(roll_deg) >= 25.0f) {
        return Mount::UNKNOWN;
    }
    return fabsf(pitch_deg) < 30.0f ? Mount::UPRIGHT : (fabsf(pitch_deg) > 150.0f ? Mount::INVERTED : Mount::UNKNOWN);
}

bool Stabiliser::at_stop() const
{
    return fabsf(joint_counts_[ROLL]) >= 290.0f || joint_counts_[PITCH] >= 495.0f ||
           joint_counts_[PITCH] <= -1490.0f || fabsf(joint_counts_[YAW]) >= 1890.0f;
}

void Stabiliser::estimate(const Stabiliser_Input &input)
{
    const bool first = last_estimate_us_ == 0;
    const uint64_t elapsed_us = input.time_us - last_estimate_us_;
    float dt_s = first || elapsed_us > pause_max_us() ? 0.0f : static_cast<float>(elapsed_us) * 1.0e-6f;
    last_estimate_us_ = input.time_us;
    aided_ = mount_ != Mount::UNKNOWN && vehicle_.fresh(input.time_us);
    if (!aided_ && heading_goal_) {
        heading_goal_ = false;  // keep the present heading on the gyro
        goal_yaw_ = target_yaw_;
    }
    const bool current = config_.stock_heading || vehicle_.current(input.time_us);
    for (float left = dt_s; left > 0.01f; left -= 0.01f) {  // a pause in flight
        estimator_.update(imu_.accel_g(), imu_.gyro_rads(), 0.01f, nullptr);
        dt_s -= 0.01f;
    }
    estimator_.update(imu_.accel_g(), imu_.gyro_rads(), dt_s, aided_ && current ? &vehicle_.gravity() : nullptr);
    level_accel_g_ = imu_.accel_g();
    vehicle_.project(trig_, mount_ == Mount::INVERTED);
    vehicle_.update_yaw(aided_, current, estimator_.attitude().yaw_rad, dt_s);
    imu_.refresh_offset();
}

uint32_t Stabiliser::supervise(const Stabiliser_Input &input)
{
    Sensor_Guard::Motion motion{};
    motion.camera_rad[ROLL] = attitude_.roll_rad;
    motion.camera_rad[PITCH] = attitude_.pitch_rad;
    motion.camera_rad[YAW] = camera_yaw_;
    joint_rates(trig_, imu_.gyro_rads(), motion.joint_rads);
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        motion.q_v[i] = q_v_[i];
        motion.count[i] = count_[i];
    }
    constexpr float NEAR = 20.0f;  // counts short of where stock assumes the stops
    if (fabsf(joint_counts_[ROLL]) >= 290.0f - NEAR) {
        motion.near_stop_axes |= axis_bit(ROLL);
    }
    if (joint_counts_[PITCH] >= 495.0f - NEAR || joint_counts_[PITCH] <= -1490.0f + NEAR) {
        motion.near_stop_axes |= axis_bit(PITCH);
    }
    if (fabsf(joint_counts_[YAW]) >= 1890.0f - NEAR) {
        motion.near_stop_axes |= axis_bit(YAW);
    }
    motion.stabilising = state_ == Stabiliser_State::STABILISE || state_ == Stabiliser_State::LEVEL;
    motion.centring = state_ == Stabiliser_State::CENTRE;
    motion.held_axes = input.held_axes;
    motion.yaw_held = state_ == Stabiliser_State::LEVEL;
    motion.following = input.yaw_mode == Yaw_Mode::FOLLOW;
    motion.yaw_target_rad = target_yaw_;
    motion.roll_guarded = roll_guarded_;
    motion.aided = aided_;
    motion.aid_gravity = vehicle_.gravity();
    motion.mean_accel_g = estimator_.mean_accel_g();
    return guard_.check_motion(motion);
}

}  // namespace Gimbal
