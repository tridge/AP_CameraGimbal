// Per-axis check that the joint does what its drive was told, see Axis_Protection.
#pragma once

#include "profile.h"

namespace Gimbal {

class Axis_Monitor {
public:
    void configure(const Axis_Profile &axis);
    // Begin a new arm. Nothing from an earlier one is kept.
    void start(uint64_t now_us, uint64_t sample_us, float angle_rad);
    // Judge the newest sample against the demand applied since the previous tick.
    uint32_t check(uint64_t now_us, uint64_t sample_us, float angle_rad, float rate_rads, float error_rad);
    void applied(const Axis_Output &demand);

    // In the drive's unit, reduced until the start-up check passes.
    float demand_limit() const;
    bool proven() const { return proven_; }

private:
    bool opposed(float angle_rad, float rate_rads);
    bool stalled(uint64_t now_us, float angle_rad, float error_rad);
    bool mistracked(uint64_t now_us, float error_rad);
    bool mismatched(uint64_t sample_us, float angle_rad, float rate_rads);
    void prove(uint64_t now_us, float angle_rad, float error_rad);
    float change(float to_rad, float from_rad) const;

    Axis_Protection limits_{};
    float full_limit_{};
    float demand_{};         // signed, drive unit
    float opposed_from_rad_{};
    float opposed_speed_rads_{};
    float stall_from_rad_{};
    float previous_rad_{};
    float mismatch_rad_{};
    float prove_from_rad_{};
    uint64_t stall_since_us_{};
    uint64_t tracking_since_us_{};
    uint64_t mismatch_since_us_{};
    uint64_t previous_us_{};
    uint64_t hold_since_us_{};
    int8_t opposed_direction_{};
    int8_t prove_direction_{};
    bool has_rate_{};
    bool continuous_{};
    bool proven_{true};
};

}  // namespace Gimbal
