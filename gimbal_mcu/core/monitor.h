// Per-axis check that the joint does what its drive was told, see Axis_Protection.
//
// A joint that moves against its demand is either driven the wrong way by us or pushed by
// something else. Only changing the demand tells them apart, so a suspicion starts a probe.
#pragma once

#include "profile.h"

namespace Gimbal {

// Everything that a new arm forgets.
struct Axis_Monitor_State {
    float demand_{};         // signed, drive unit
    float opposed_from_rad_{};
    float opposed_speed_rads_{};
    float farthest_rad_{};
    float probe_speed_rads_{};
    float stall_from_rad_{};
    float limit_test_rad_{};
    float previous_rad_{};
    float mismatch_rad_{};
    float prove_from_rad_{};
    uint64_t checked_us_{};
    uint64_t probe_since_us_{};
    uint64_t stall_since_us_{};
    uint64_t tracking_since_us_{};
    uint64_t recover_since_us_{};
    uint64_t limit_test_us_{};
    uint64_t mismatch_since_us_{};
    uint64_t previous_us_{};
    uint64_t hold_since_us_{};
    uint64_t held_us_{};
    uint64_t sustained_us_{};
    int8_t opposed_direction_{};
    int8_t prove_direction_{};
    uint8_t pushes_{};       // probes that found an outside force since the last recovery
    Degraded degraded_{Degraded::NONE};
    bool probing_{};
    bool probe_settled_{};
    bool fast_{};
    bool proven_{true};
};

class Axis_Monitor : private Axis_Monitor_State {
public:
    void configure(const Axis_Profile &axis);
    // Begin a new arm. Nothing from an earlier one is kept.
    void start(uint64_t now_us, uint64_t sample_us, float angle_rad);
    // Judge the newest sample against the demand applied since the previous tick.
    uint32_t check(uint64_t now_us, uint64_t sample_us, float angle_rad, float rate_rads, float error_rad);
    // In the drive's unit, reduced while unproven or degraded.
    float demand_limit() const;
    // Turn a control demand into the one to apply. A test replaces it with its own.
    void shape(Axis_Output &demand);
    bool probing() const { return probing_; }
    bool testing() const { return probing_ || limit_test_us_; }
    // The drive is off for now, so the last demand moved nothing.
    void idle() { demand_ = 0.0f; probing_ = false; }
    // Another axis starts a probe. Take part if this joint moves against its demand too, as
    // it does when two motors are swapped and each joint answers to the other's demand.
    void join_probe(uint64_t now_us, float angle_rad, float rate_rads);

    bool proven() const { return proven_; }
    Degraded degraded() const { return degraded_; }
    const Axis_Protection &limits() const { return limits_; }

private:
    float joint_demand(const Axis_Output &demand) const;
    bool effort() const { return full_limit_ > 0.0f; }
    float undegraded_limit() const;
    bool opposed(uint64_t now_us, float angle_rad, float rate_rads);
    bool probe(uint64_t now_us, float angle_rad, float speed_rads);
    void begin_probe(uint64_t now_us, float angle_rad);
    void end_probe();
    bool wrong_way_at_limit(uint64_t now_us, float angle_rad);
    void watch_hold(uint64_t now_us, float angle_rad, float error_rad);
    uint32_t heat(uint64_t elapsed_us);
    bool mismatched(uint64_t sample_us, float angle_rad, float rate_rads);
    void prove(uint64_t now_us, float angle_rad, float error_rad);
    float change(float to_rad, float from_rad) const;

    Axis_Protection limits_{};
    float full_limit_{};
    float rate_max_rads_{};
    float low_rad_{};        // at or beyond these the joint may rest on a stop
    float high_rad_{};
    bool has_rate_{};
    bool continuous_{};
};

}  // namespace Gimbal
