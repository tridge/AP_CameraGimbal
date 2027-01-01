// Portable gimbal controller. This is the public core API.
//
// The caller owns each instance and calls every method from one context, or provides
// its own exclusion. Parsing, storage, logging and blocking work stay outside step().
#pragma once

#include "algorithm.h"
#include "monitor.h"
#include "profile.h"
#include "trajectory.h"
#include "types.h"

namespace Gimbal {

class Controller {
public:
    // Erases all state and copies both records. Until this succeeds every step is
    // inhibited with Fault::CONFIG, which clear_fault() cannot remove.
    Config_Error init(const Profile &profile, const Gain_Set &gains);

    // Request arming in the next step, which must still be healthy. The request is
    // never kept for later. The source owns the lease from that tick. Refused between a
    // disarm and the next step, so that every drive sees an inhibited output first.
    bool arm(Source source);

    // Drop setpoints, integrators, lease and any arm request now. The previously
    // published output stays with the driver until the next step or a driver inhibit.
    void disarm();

    // Return from FAULT to CHECKS. Arming is then a separate request.
    bool clear_fault();

    // Refused while ACTIVE or without an accepted profile. Faults are still recorded, except
    // late ticks, because flash writes may pause them. Leaving then returns to FAULT.
    bool enter_update();
    bool leave_update();

    // Advance one tick. A null command means no new request. Output is always written
    // and begins inhibited. Any failure on a present axis inhibits all axes this tick.
    // With a pointing demand, its voltages replace the joint algorithm's and its verdict
    // decides on earth targets. Without one every earth target is refused.
    void step(uint64_t now_us, const Sample &sample, const Command *command, Output &output,
              const Pointing_Demand *pointing = nullptr);
    float demand_limit(uint8_t axis) const { return axis_[axis].monitor.demand_limit(); }
    // The axis monitor is trying the motor. Its own demand must then reach the drive unchanged.
    bool pausing() const { return pause_left_us_ != 0; }  // drives are off after a late tick in flight
    bool testing(uint8_t axis) const { return axis_[axis].monitor.testing(); }
    uint64_t motion_expiry_us() const { return motion_expiry_us_; }

    State state() const { return state_; }
    const Counters &counters() const { return counters_; }
    static const Algorithm_Descriptor &algorithm() { return Selected_Algorithm::descriptor; }

private:
    struct Axis_State {
        Trajectory trajectory;
        Selected_Algorithm algorithm;
        Axis_Monitor monitor;
    };

    uint32_t check_time(uint64_t now_us);
    uint32_t check_motion(uint64_t now_us, const Sample &sample);
    uint32_t check_sample(uint64_t now_us, const Sample &sample);
    void latch(uint32_t faults, uint64_t now_us);
    void stop(State next, Stop_Reason reason);
    void activate(uint64_t now_us, const Sample &sample);
    Command_Result check_command(uint64_t now_us, const Command &command) const;
    void accept(const Command &command);
    bool control(const Sample &sample, float dt_s, Output &output);
    void publish(Output &output) const;

    Profile profile_{};
    Axis_State axis_[AXIS_COUNT]{};
    Counters counters_{};
    uint64_t last_us_{};
    uint64_t last_sample_us_{};
    uint64_t lease_start_us_{};
    uint64_t last_receipt_us_{};
    uint64_t motion_expiry_us_{};
    uint64_t fault_time_us_{};
    uint64_t drive_fault_time_us_{};
    uint32_t fault_bits_{};
    State state_{State::BOOT};
    Fault primary_fault_{Fault::NONE};
    Stop_Reason stop_reason_{Stop_Reason::NONE};
    uint32_t lost_us_{};     // flight rule: time lost to pauses, drained slowly
    uint32_t pause_left_us_{};  // flight rule: good time still needed before driving again
    uint8_t inside_axes_{};  // have been within their travel since arming
    Source lease_source_{Source::NONE};
    Source arm_source_{Source::NONE};
    const Pointing_Demand *pointing_{};  // only during step()
    uint8_t present_axes_{};
    uint8_t uncalibrated_axes_{};
    bool stop_unseen_{};  // disarmed, but no inhibited output published yet
    bool stopped_{};      // the newest receipt time carried a stop or a refused target
    bool configured_{};
    bool has_sample_{};
};

}  // namespace Gimbal
