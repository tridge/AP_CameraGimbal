#include "monitor.h"

#include "trajectory.h"
#include "units.h"

namespace Gimbal {

namespace {

// Low, because joining a probe is harmless to a healthy axis and ends by itself.
constexpr float JOIN_DEMAND = 0.05f;
constexpr float JOIN_SPEED_RADS = 0.1f;

constexpr uint8_t PUSHES_MAX = 3;
constexpr float STARTUP_OPPOSED_DEMAND = 0.03f;  // of the start-up limit

float magnitude(float value)
{
    return value < 0.0f ? -value : value;
}

}  // namespace

void Axis_Monitor::configure(const Axis_Profile &axis)
{
    *this = Axis_Monitor{};
    limits_ = axis.protection;
    full_limit_ = Gimbal::demand_limit(axis);
    low_rad_ = axis.min_rad + axis.travel_margin_rad;
    high_rad_ = axis.max_rad - axis.travel_margin_rad;
    rate_max_rads_ = axis.rate_max_rads;
    has_rate_ = (axis.inputs & INPUT_RATE) != 0;
    continuous_ = axis.continuous;
}

void Axis_Monitor::start(uint64_t now_us, uint64_t sample_us, float angle_rad)
{
    // Member by member: clearing the record through memset costs 8 us per axis in the arming tick.
    static_assert(sizeof(Axis_Monitor_State) == 144, "clear the added member here");
    smooth_demand_ = demand_ = opposed_from_rad_ = opposed_speed_rads_ = farthest_rad_ = probe_speed_rads_ = 0.0f;
    limit_test_rad_ = mismatch_rad_ = prove_from_rad_ = 0.0f;
    probe_since_us_ = recover_since_us_ = limit_test_us_ = held_us_ = sustained_us_ = 0;
    opposed_direction_ = prove_direction_ = 0;
    pushes_ = 0;
    degraded_ = Degraded::NONE;
    probing_ = probe_settled_ = fast_ = false;
    checked_us_ = stall_since_us_ = tracking_since_us_ = hold_since_us_ = now_us;
    mismatch_since_us_ = previous_us_ = sample_us;
    stall_from_rad_ = previous_rad_ = angle_rad;
    proven_ = limits_.startup_demand == 0.0f;
}

float Axis_Monitor::undegraded_limit() const
{
    return proven_ ? full_limit_ : full_limit_ * limits_.startup_demand;
}

float Axis_Monitor::demand_limit() const
{
    float limit = undegraded_limit();
    const float reduced = full_limit_ * limits_.degraded_demand;
    if (degraded_ != Degraded::NONE && !fast_ && reduced < limit) {
        limit = reduced;
    }
    return limit;
}

float Axis_Monitor::joint_demand(const Axis_Output &demand) const
{
    return demand.kind == Drive_Kind::TORQUE ? demand.torque_nm
         : demand.kind == Drive_Kind::VOLTAGE ? demand.voltage_v : 0.0f;
}

void Axis_Monitor::shape(Axis_Output &demand)
{
    demand_ = joint_demand(demand);
    if (probing_) {
        demand_ = -static_cast<float>(opposed_direction_) * undegraded_limit();
    } else if (limit_test_us_) {
        demand_ = -demand_;
    }
    if (demand.kind == Drive_Kind::TORQUE) {
        demand.torque_nm = demand_;
    } else if (demand.kind == Drive_Kind::VOLTAGE) {
        demand.voltage_v = demand_;
    }
}

float Axis_Monitor::change(float to_rad, float from_rad) const
{
    return continuous_ ? wrap_angle(to_rad - from_rad) : to_rad - from_rad;
}

// A working drive slows any joint that moves against it. Travel uses the angle sensor and
// speed only its magnitude, so a wrong sign on either sensor cannot hide the motion.
bool Axis_Monitor::opposed(uint64_t now_us, float angle_rad, float rate_rads)
{
    const float speed = magnitude(rate_rads);
    if (probing_) {
        return probe(now_us, angle_rad, speed);
    }
    // A reversed motor with a high gain runs away on a small demand that ripples through zero.
    // Until the wiring is proven, judge the smoothed demand, and a small one counts too.
    const float demand = proven_ ? demand_ : smooth_demand_;
    const float least = proven_ ? limits_.opposed_demand : STARTUP_OPPOSED_DEMAND;
    if (magnitude(demand) < least * undegraded_limit()) {
        opposed_direction_ = 0;
        return false;
    }
    const int8_t direction = demand > 0.0f ? 1 : -1;
    const float along = change(angle_rad, opposed_from_rad_) * static_cast<float>(direction);
    if (direction != opposed_direction_ || along > 0.0f ||
        speed < opposed_speed_rads_ * (1.0f - limits_.opposed_slowing)) {
        opposed_direction_ = direction;
        opposed_from_rad_ = angle_rad;
        opposed_speed_rads_ = speed;
        return false;
    }
    if (speed > opposed_speed_rads_) {
        opposed_speed_rads_ = speed;
    }
    // Once something is known to push this joint, interrupt the fight against it less often.
    if (-along > limits_.opposed_travel_rad * static_cast<float>(1U << pushes_)) {
        begin_probe(now_us, angle_rad);
    }
    return false;
}

void Axis_Monitor::begin_probe(uint64_t now_us, float angle_rad)
{
    probing_ = true;
    probe_settled_ = false;
    probe_since_us_ = now_us;
    farthest_rad_ = angle_rad;
}

void Axis_Monitor::join_probe(uint64_t now_us, float angle_rad, float rate_rads)
{
    if (probing_ || !has_rate_ || !effort() || magnitude(demand_) < JOIN_DEMAND * undegraded_limit() ||
        magnitude(rate_rads) < JOIN_SPEED_RADS || (rate_rads > 0.0f) == (demand_ > 0.0f)) {
        return;
    }
    opposed_direction_ = demand_ > 0.0f ? 1 : -1;
    begin_probe(now_us, angle_rad);
}

// Runs while the demand is turned around. True if the joint follows it the wrong way.
bool Axis_Monitor::probe(uint64_t now_us, float angle_rad, float speed_rads)
{
    const uint64_t elapsed_us = now_us - probe_since_us_;
    const float back = change(angle_rad, farthest_rad_) * static_cast<float>(opposed_direction_);
    if (back < 0.0f) {
        farthest_rad_ = angle_rad;
    } else if (back > 0.5f * limits_.stall_travel_rad) {
        return true;
    }
    if (elapsed_us >= limits_.probe_settle_us) {
        if (!probe_settled_ || speed_rads < probe_speed_rads_) {
            probe_settled_ = true;
            probe_speed_rads_ = speed_rads;
        }
        // Speed has no sign here, so it only counts while the joint still moves away.
        if (back <= 0.0f && speed_rads - probe_speed_rads_ >= limits_.probe_speed_rads) {
            // Proof of an outside force. Fight it, another turned demand would only help it.
            end_probe();
            pushes_ = PUSHES_MAX;
        } else if (elapsed_us >= limits_.probe_us) {
            end_probe();
        }
    }
    return false;
}

void Axis_Monitor::end_probe()
{
    probing_ = false;
    opposed_direction_ = 0;
    if (pushes_ < PUSHES_MAX) {
        pushes_++;
    }
}

// A reversed drive holds the joint on a stop, which looks just like a hand. Turning the
// demand around pushes a healthy joint onto the stop but pulls a reversed one off it.
bool Axis_Monitor::wrong_way_at_limit(uint64_t now_us, float angle_rad)
{
    if (!limit_test_us_) {
        return false;
    }
    const float inward = limit_test_rad_ < 0.5f * (low_rad_ + high_rad_) ? 1.0f : -1.0f;
    if (change(angle_rad, limit_test_rad_) * inward > limits_.stall_travel_rad) {
        return true;
    }
    if (now_us - limit_test_us_ >= limits_.probe_us) {
        limit_test_us_ = 0;
    }
    return false;
}

void Axis_Monitor::watch_hold(uint64_t now_us, float angle_rad, float error_rad)
{
    const float error = magnitude(error_rad);
    if (error <= limits_.stall_error_rad) {
        if (now_us - recover_since_us_ >= limits_.recover_us) {
            degraded_ = Degraded::NONE;
            pushes_ = 0;
        }
    } else {
        recover_since_us_ = now_us;
    }
    if (error <= limits_.tracking_error_rad) {
        tracking_since_us_ = now_us;
    } else if (now_us - tracking_since_us_ >= limits_.tracking_us && degraded_ == Degraded::NONE) {
        degraded_ = Degraded::TRACKING;
    }
    if (error <= limits_.stall_error_rad ||
        magnitude(change(angle_rad, stall_from_rad_)) > limits_.stall_travel_rad) {
        stall_from_rad_ = angle_rad;
        stall_since_us_ = now_us;
    } else if (now_us - stall_since_us_ >= limits_.stall_us && degraded_ != Degraded::HELD) {
        degraded_ = Degraded::HELD;
        const bool inward = error_rad > 0.0f ? angle_rad <= low_rad_ : angle_rad >= high_rad_;
        if (effort() && !continuous_ && inward) {
            limit_test_us_ = now_us;
            limit_test_rad_ = angle_rad;
        }
    }
}

// Counts hot time up and cool time down, so short gaps do not restart the clock.
uint32_t Axis_Monitor::heat(uint64_t elapsed_us)
{
    const auto run = [elapsed_us](uint64_t &total_us, bool hot) {
        total_us = hot ? total_us + elapsed_us : total_us > elapsed_us ? total_us - elapsed_us : 0;
        return total_us;
    };
    const float load = magnitude(demand_);
    const bool pressing = degraded_ != Degraded::NONE &&
                          (!effort() || load >= 0.99f * full_limit_ * limits_.degraded_demand);
    uint32_t faults = 0;
    if (run(held_us_, pressing) >= limits_.held_max_us) {
        faults |= fault_bit(degraded_ == Degraded::TRACKING ? Fault::TRACKING : Fault::STALLED);
    }
    if (effort() && run(sustained_us_, load >= limits_.sustained_demand * full_limit_) >= limits_.sustained_us) {
        faults |= fault_bit(Fault::OVERLOAD);
    }
    return faults;
}

// Works in sample time, so a repeated or late sample is not a disagreement.
bool Axis_Monitor::mismatched(uint64_t sample_us, float angle_rad, float rate_rads)
{
    const float dt_s = seconds_from_us(static_cast<uint32_t>(sample_us - previous_us_));
    mismatch_rad_ += rate_rads * dt_s - change(angle_rad, previous_rad_);
    previous_us_ = sample_us;
    previous_rad_ = angle_rad;
    if (magnitude(mismatch_rad_) > limits_.mismatch_rad) {
        return true;
    }
    if (sample_us - mismatch_since_us_ >= limits_.mismatch_us) {
        mismatch_since_us_ = sample_us;  // forget slow drift such as sensor bias
        mismatch_rad_ = 0.0f;
    }
    return false;
}

void Axis_Monitor::prove(uint64_t now_us, float angle_rad, float error_rad)
{
    if (magnitude(error_rad) > limits_.startup_hold_rad) {
        hold_since_us_ = now_us;
    } else if (now_us - hold_since_us_ >= limits_.startup_hold_us) {
        proven_ = true;
    }
    const bool driven = magnitude(demand_) >= limits_.opposed_demand * demand_limit();
    const int8_t direction = !driven ? int8_t{0} : demand_ > 0.0f ? int8_t{1} : int8_t{-1};
    if (direction != prove_direction_) {
        prove_direction_ = direction;
        prove_from_rad_ = angle_rad;
    } else if (direction &&
               change(angle_rad, prove_from_rad_) * static_cast<float>(direction) >= limits_.startup_travel_rad) {
        proven_ = true;
    }
}

uint32_t Axis_Monitor::check(uint64_t now_us, uint64_t sample_us, float angle_rad, float rate_rads, float error_rad)
{
    uint32_t faults = 0;
    // A force that wins must not throw the joint, so reduced demand may still brake fully.
    fast_ = has_rate_ && magnitude(rate_rads) > rate_max_rads_;
    const float elapsed_us = static_cast<float>(static_cast<uint32_t>(now_us - checked_us_));
    smooth_demand_ += (demand_ - smooth_demand_) * elapsed_us / (5000.0f + elapsed_us);
    if (has_rate_ && effort()) {
        const bool wrong_way = opposed(now_us, angle_rad, rate_rads) || wrong_way_at_limit(now_us, angle_rad);
        faults |= wrong_way ? fault_bit(Fault::OPPOSED) : 0U;
        faults |= mismatched(sample_us, angle_rad, rate_rads) ? fault_bit(Fault::SENSOR_MISMATCH) : 0U;
    }
    if (limits_.stall_us) {
        watch_hold(now_us, angle_rad, error_rad);
        faults |= heat(now_us - checked_us_);
    }
    checked_us_ = now_us;
    if (probing_ || limit_test_us_) {
        prove_direction_ = 0;  // a test demand says nothing about the wiring
    } else if (!proven_) {
        prove(now_us, angle_rad, error_rad);
    }
    return faults;
}

}  // namespace Gimbal
