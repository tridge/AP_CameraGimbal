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
    // never kept for later. The source owns the lease from that tick.
    bool arm(Source source);

    // Drop setpoints, integrators, lease and any arm request now. The previously
    // published output stays with the driver until the next step or a driver inhibit.
    void disarm();

    // Return from FAULT to CHECKS. Arming is then a separate request.
    bool clear_fault();

    // Refused while ACTIVE. Leaving returns to FAULT if faults are still latched.
    bool enter_update();
    bool leave_update();

    // Advance one tick. A null command means no new request. Output is always written
    // and begins inhibited. Any failure on a present axis inhibits all axes this tick.
    // With a pointing demand, its voltages replace the joint algorithm's and its verdict
    // decides on earth targets. Without one every earth target is refused.
    void step(uint64_t now_us, const Sample &sample, const Command *command, Output &output,
              const Pointing_Demand *pointing = nullptr);
    float demand_limit(uint8_t axis) const { return axis_[axis].monitor.demand_limit(); }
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
    void accept(const Command &command, const Sample &sample);
    void seed(uint8_t axis, const Sample &sample);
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
    uint32_t fault_bits_{};
    State state_{State::BOOT};
    Fault primary_fault_{Fault::NONE};
    Stop_Reason stop_reason_{Stop_Reason::NONE};
    Source lease_source_{Source::NONE};
    Source arm_source_{Source::NONE};
    Mode mode_[AXIS_COUNT]{};
    const Pointing_Demand *pointing_{};  // only during step()
    uint8_t present_axes_{};
    bool configured_{};
    bool has_sample_{};
};

}  // namespace Gimbal
