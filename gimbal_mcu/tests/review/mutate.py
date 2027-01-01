"""One plausible bug at a time against the author's core, profile and closed-loop tests.
python3 -m gimbal_mcu.tests.review.mutate [name ...] [part/parts]   Lists the mutations no test
notices. GIMBAL_JOBS sets how many run at once."""
from concurrent.futures import ThreadPoolExecutor
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from . import build

C, T, P, H, D, M, V = "core/controller.cpp", "core/trajectory.cpp", "core/profile.cpp", "hal/actuator_group.cpp", "axis_pid.c", "core/monitor.cpp", "core/pid_voltage.cpp"
MUTATIONS = (
    ("age_boundary", C, "now_us - sample.time_us > profile_.sample_age_max_us", "now_us - sample.time_us >= profile_.sample_age_max_us"),
    ("early_boundary", C, "elapsed_us < profile_.period_min_us", "elapsed_us <= profile_.period_min_us"),
    ("early_ignored", C, "elapsed_us < profile_.period_min_us", "false"),
    ("deadline_boundary", C, "elapsed_us > profile_.period_max_us", "elapsed_us >= profile_.period_max_us"),
    ("elapsed_truncated", C, "const uint64_t elapsed_us = now_us - last_us_;", "const uint32_t elapsed_us = static_cast<uint32_t>(now_us - last_us_);"),
    ("equal_time_allowed", C, "now_us <= last_us_", "now_us < last_us_"),
    ("sample_reversal_ignored", C, "has_sample_ && sample.time_us < last_sample_us_", "false"),
    ("repeated_sample_refused", C, "has_sample_ && sample.time_us < last_sample_us_", "has_sample_ && sample.time_us <= last_sample_us_"),
    ("infinite_angle_is_travel", C, "if (!__builtin_isfinite(angle))", "if (angle != angle)"),
    ("rate_nan_ignored", C, "if (!__builtin_isfinite(rate))", "if (false)"),
    ("negative_overspeed_ignored", C, "rate < -axis.overspeed_rads || rate > axis.overspeed_rads", "rate > axis.overspeed_rads"),
    ("low_travel_ignored", C, "angle < low - axis.travel_margin_rad || ", ""),
    ("margin_ignored", C, "angle > high + axis.travel_margin_rad", "angle > high"),
    ("continuous_bounds_zero", C, "axis.continuous ? PI_F : axis.max_rad", "axis.max_rad"),
    ("primary_overwritten", C, "if (!fault_bits_) {", "if (true) {"),
    ("faults_replaced", C, "fault_bits_ |= faults;", "fault_bits_ = faults;"),
    ("clear_from_rejected_profile", C, "!configured_ || state_ != State::FAULT", "state_ != State::FAULT"),
    ("clear_to_ready", C, "has_sample_ = false;  // the sensor clock may have restarted\n    state_ = State::CHECKS;", "has_sample_ = false;\n    state_ = State::READY;"),
    ("clear_keeps_sample_time", C, "    has_sample_ = false;  // the sensor clock may have restarted\n", ""),
    ("update_while_active", C, "state_ == State::ACTIVE || state_ == State::BOOT ||", "state_ == State::BOOT ||"),
    ("arm_request_survives_disarm", C, "    arm_source_ = Source::NONE;\n    if (state_ == State::ACTIVE)", "    if (state_ == State::ACTIVE)"),
    ("arm_request_survives_stop", C, "    arm_source_ = Source::NONE;\n    stop_reason_", "    stop_reason_"),
    ("lease_from_now", C, "lease_source_ = command.source;\n    lease_start_us_ = command.receipt_us;", "lease_source_ = command.source;\n    lease_start_us_ = last_us_;"),
    ("lease_boundary", C, "now_us - lease_start_us_ >= profile_.lease_us", "now_us - lease_start_us_ > profile_.lease_us"),
    ("motion_expiry_boundary", C, "now_us >= motion_expiry_us_", "now_us > motion_expiry_us_"),
    ("expired_boundary", C, "now_us >= command.expiry_us", "now_us > command.expiry_us"),
    ("lifetime_boundary", C, "command.expiry_us - command.receipt_us > profile_", "command.expiry_us - command.receipt_us >= profile_"),
    ("lifetime_wraps", C, "command.expiry_us <= command.receipt_us ||", ""),
    ("arm_receipt_not_set", C, "last_receipt_us_ = now_us;", ""),
    ("receipt_not_advanced", C, "    last_receipt_us_ = command.receipt_us;\n    if (command.mode", "    if (command.mode"),
    ("keep_alive_takes_over", C, "!command.takeover || command.mode == Mode::KEEP_ALIVE", "!command.takeover"),
    ("keep_alive_extends_motion", C, "    if (command.mode == Mode::KEEP_ALIVE) {\n        return;\n    }\n    motion_expiry_us_ = command.expiry_us;", "    motion_expiry_us_ = command.expiry_us;\n    if (command.mode == Mode::KEEP_ALIVE) {\n        return;\n    }"),
    ("absent_axes_accepted", C, "command.axes == 0 || (command.axes & ~present_axes_)", "command.axes == 0"),
    ("unselected_axes_keep_moving", C, "(command.axes & axis_bit(i)) ? command.mode : Mode::HOLD;", "(command.axes & axis_bit(i)) ? command.mode : mode_[i];"),
    ("earth_frame_as_joint", C, "command.earth_axes != 0", "false"),
    ("rate_target_unchecked", C, "command.mode == Mode::RATE && !target_valid(command.rate_rads[i])", "false"),
    ("nominal_period_used", C, "seconds_from_us(static_cast<uint32_t>(now_us - previous_us))", "seconds_from_us(profile_.period_us)"),
    ("control_failure_ignored", C, "latch(fault_bit(Fault::CONTROL), now_us);", ""),
    ("recenter_to_zero", C, "move_to(profile_.axis[i].centre_rad)", "move_to(0.0f)"),
    ("counter_wraps", "core/types.h", "if (counter != UINT32_MAX) {", "if (true) {"),
    ("init_keeps_old_state", C, "    *this = Controller{};\n    if (error", "    if (error"),
    ("yaw_takes_long_way", T, "continuous_ ? wrap_angle(goal - setpoint_rad_)", "false ? 0.0f"),
    ("yaw_error_not_wrapped", T, "return continuous_ ? wrap_angle(error) : error;", "return error;"),
    ("yaw_setpoint_not_wrapped", T, "setpoint_rad_ = wrap_angle(setpoint_rad_);", ""),
    ("no_braking_at_travel", T, "    if (!continuous_) {\n        rate = clamp", "    if (false) {\n        rate = clamp"),
    ("no_stopping_distance", T, "return clamp(rate, 0.0f, distance_rad / dt_s);", "return distance_rad / dt_s;"),
    ("speed_kept_at_stop", T, "        setpoint_rads_ = 0.0f;\n    }\n}", "    }\n}"),
    ("servo_range_unchecked", "core/servo_min.cpp", "!(setpoint_rad >= min_rad_ && setpoint_rad <= max_rad_)", "false"),
    ("negative_saturation_missed", "core/pid_min.cpp", " || torque_nm <= -pid_.torque_limit", ""),
    ("negative_windup", D, "demand < -limit && increment < 0.0f", "false"),
    ("positive_windup", D, "demand > limit && increment > 0.0f", "false"),
    ("infinite_limits_accepted", P, "__builtin_isfinite(value) && value > 0.0f", "value > 0.0f"),
    ("overspeed_below_rate", P, " && axis.overspeed_rads >= axis.rate_max_rads", ""),
    ("centre_unchecked", P, " &&\n           within(axis.centre_rad, axis.min_rad, axis.max_rad)", ""),
    ("lease_shorter_than_motion", P, " || profile.lease_us < profile.command_lifetime_max_us", ""),
    ("gain_period_unchecked", P, " ||\n        gains.period_us != profile.period_us", ""),
    ("negative_gain_accepted", P, "gain < 0.0f || ", ""),
    ("group_ignores_drive_fault", H, "(fitted_axes_ & bit) && drives_[i].ops->fault(drives_[i].context, fault_us) != Status::OK", "false"),
    ("group_enables_before_demand", H, "status = drive.ops->apply(drive.context, output.axis[i]);\n            if (status == Status::OK && !(enabled_axes_ & bit)) {\n                status = drive.ops->enable(drive.context);\n            }", "status = (enabled_axes_ & bit) ? Status::OK : drive.ops->enable(drive.context);\n            if (status == Status::OK) {\n                status = drive.ops->apply(drive.context, output.axis[i]);\n            }"),
    ("group_forgets_inhibit", H, "    enabled_axes_ = 0;\n", ""),
    ("group_stops_at_first_failure", H, "            failed |= axis_bit(i);\n        }\n    }\n    enabled_axes_", "            failed |= axis_bit(i);\n            break;\n        }\n    }\n    enabled_axes_"),
    ("group_low_limit_unchecked", H, "value >= limits.demand_min && ", ""),
    ("drive_fault_ignored", C, "    if (sample.drive_fault_axes) {\n        faults", "    if (false) {\n        faults"),
    ("spare_drive_ignored", C, "    if (sample.drive_fault_axes) {\n        faults", "    if (sample.drive_fault_axes & present_axes_) {\n        faults"),
    ("boot_drive_fault_ignored", C, "        if (sample.drive_fault_axes) {\n            latch", "        if (false) {\n            latch"),
    ("drive_time_unchecked", C, "sample.drive_fault_time_us && sample.drive_fault_time_us <= now_us", "true"),
    ("drive_time_replaced", C, " && !(fault_bits_ & fault_bit(Fault::DRIVE))) {", ") {"),
    ("drive_time_survives_clear", C, "    drive_fault_time_us_ = 0;\n", ""),
    ("uncalibrated_arms", C, "state_ == State::CHECKS && !uncalibrated_axes_", "state_ == State::CHECKS"),
    ("calibration_loss_ignored", C, "uncalibrated_axes_ && (state_ == State::READY || state_ == State::ACTIVE)", "false"),
    ("calibration_loss_ready_only", C, "uncalibrated_axes_ && (state_ == State::READY || state_ == State::ACTIVE)", "uncalibrated_axes_ && state_ == State::READY"),
    ("update_keeps_sample_time", C, "    has_sample_ = false;\n    state_ = State::CHECKS;\n    if", "    state_ = State::CHECKS;\n    if"),
    ("update_drops_faults", C, "    if (fault_bits_) {\n        state_ = State::FAULT;", "    if (false) {\n        state_ = State::FAULT;"),
    ("update_exit_to_ready", C, "    state_ = State::CHECKS;\n    if (fault_bits_)", "    state_ = State::READY;\n    if (fault_bits_)"),
    ("update_keeps_reason", C, "        stop_reason_ = Stop_Reason::FAULT;\n", ""),
    ("update_without_profile", C, "!configured_ || state_ == State::ACTIVE", "state_ == State::ACTIVE"),
    ("update_pause_faults", C, "faults &= ~fault_bit(Fault::DEADLINE_MISSED);", ""),
    ("update_left_by_fault", C, " && state_ != State::UPDATE_PENDING) {\n        stop(", ") {\n        stop("),
    ("disarm_unseen", C, "        stop_unseen_ = true;\n", ""),
    ("never_rearms", C, "    stop_unseen_ = false;\n", ""),
    ("arm_any_source", C, " || !motion_source(source)) {\n        return false;", ") {\n        return false;"),
    ("arm_while_active", C, "state_ != State::READY || stop_unseen_", "(state_ != State::READY && state_ != State::ACTIVE) || stop_unseen_"),
    ("stop_undone_in_same_microsecond", C, "stopped_ && command.receipt_us == last_receipt_us_ && command.mode <", "false && command.mode <"),
    ("stop_blocks_keep_alive", C, "command.mode < Mode::KEEP_ALIVE &&\n         ", ""),
    ("stop_blocks_stop", C, " &&\n         command.mode != Mode::HOLD", ""),
    ("stop_blocks_forever", C, "(stopped_ && command.receipt_us == last_receipt_us_);", "stopped_;"),
    ("stop_survives_arm", C, "    stopped_ = false;\n", ""),
    ("expiry_ramps_down", T, "        if (!returning_) {\n            setpoint_rads_ = 0.0f;\n        }\n", ""),
    ("expiry_stops_a_return", T, "        if (!returning_) {\n            setpoint_rads_ = 0.0f;", "        returning_ = false;\n        {\n            setpoint_rads_ = 0.0f;"),
    ("seed_not_clamped", T, "    clear();\n    setpoint_rad_ = continuous_ ? wrap_angle(angle_rad) : clamp(angle_rad, min_rad_, max_rad_);\n}", "    clear();\n    setpoint_rad_ = continuous_ ? wrap_angle(angle_rad) : angle_rad;\n}"),
    ("new_motion_keeps_return", T, "        motion_ = motion;\n        returning_ = false;", "        motion_ = motion;"),
    ("repeat_forgets_return", T, "    if (motion_ != motion) {", "    {"),
    ("yield_jumps", T, "clamp(excess, -step, step)", "excess"),
    ("yield_leaves_travel", T, "wrap_angle(next) : clamp(next, min_rad_, max_rad_);\n    setpoint_rads_", "wrap_angle(next) : next;\n    setpoint_rads_"),
    ("yield_moves_home", T, "    if (!returning_) {\n        returning_ = true;", "    {\n        returning_ = true;"),
    ("yield_keeps_speed", T, "max_rad_);\n    setpoint_rads_ = 0.0f;\n    return true;", "max_rad_);\n    return true;"),
    ("no_return", T, "motion_ == Motion::ANGLE || returning_", "motion_ == Motion::ANGLE"),
    ("rounding_lost", T, " + residual_rad_;", ";"),
    ("residual_survives_arm", T, "    residual_rad_ = 0.0f;\n}", "}"),
    ("continuous_servo", P, "axis.drive == Drive_Kind::POSITION) {\n            return false;", "false) {\n            return false;"),
    ("incomplete_group_left_on", H, "        if (drive.ops->inhibit) {", "        if (false) {"),
    ("group_ignores_failed_inhibit", H, "drive.ops->inhibit(drive.context) == Status::OK && usable", "(drive.ops->inhibit(drive.context), usable)"),
    ("group_inhibits_until_failure", H, "drive.ops->inhibit(drive.context) == Status::OK && usable", "usable && drive.ops->inhibit(drive.context) == Status::OK"),
    ("group_fault_time_lost", H, "                fault_time_us_ = fault_us;", ""),
    ("group_fault_time_latest", H, "fault_us < fault_time_us_", "fault_us > fault_time_us_"),
    ("group_fault_time_kept", H, "    fault_time_us_ = 0;\n", ""),
    ("voltage_windup_kept", V, "    pid_.integral_torque = 0.0f;", ""),
    ("voltage_limit_ignored", V, "    pid_.torque_limit = demand_limit;", "    (void)demand_limit;"),
    ("voltage_failure_ignored", V, "        return false;", "        return true;"),
    ("voltage_as_torque", V, "{Drive_Kind::VOLTAGE, 0.0f, 0.0f, 0.0f, voltage_v}", "{Drive_Kind::TORQUE, voltage_v, 0.0f, 0.0f, 0.0f}"),
    ("voltage_wrong_field", V, "0.0f, 0.0f, 0.0f, voltage_v}", "voltage_v, 0.0f, 0.0f, 0.0f}"),
    ("voltage_sign", V, "0.0f, voltage_v}", "0.0f, -voltage_v}"),
    ("voltage_positive_saturation_missed", V, "voltage_v >= pid_.torque_limit || ", ""),
    ("voltage_negative_saturation_missed", V, " || voltage_v <= -pid_.torque_limit", ""),
    ("voltage_rate_ignored", V, "error_rad, rate_rads, dt_s, &", "error_rad, 0.0f, dt_s, &"),
    ("voltage_integral_gain", V, "{gains.kp, gains.ki, gains.kd,", "{gains.kp, 0.0f, gains.kd,"),
    ("monitor_keeps_last_arm", M, "    probing_ = probe_settled_ = fast_ = false;\n    checked", "    probe_settled_ = fast_ = false;\n    checked"),
    ("stall_clock_from_zero", M, "stall_since_us_ = tracking", "tracking", "    proven_ = limits_.startup_demand == 0.0f;", "    stall_since_us_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("tracking_clock_from_zero", M, "tracking_since_us_ = hold", "hold", "    proven_ = limits_.startup_demand == 0.0f;", "    tracking_since_us_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("hold_clock_from_zero", M, "tracking_since_us_ = hold_since_us_ = now_us", "tracking_since_us_ = now_us", "    proven_ = limits_.startup_demand == 0.0f;", "    hold_since_us_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("heat_clock_from_zero", M, "checked_us_ = stall", "stall", "    proven_ = limits_.startup_demand == 0.0f;", "    checked_us_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("mismatch_clock_from_zero", M, "mismatch_since_us_ = previous_us_ = sample_us", "previous_us_ = sample_us", "    proven_ = limits_.startup_demand == 0.0f;", "    mismatch_since_us_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("mismatch_sample_from_zero", M, "mismatch_since_us_ = previous_us_ = sample_us", "mismatch_since_us_ = sample_us", "    proven_ = limits_.startup_demand == 0.0f;", "    previous_us_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("stall_angle_from_zero", M, "stall_from_rad_ = previous_rad_ = angle_rad", "previous_rad_ = angle_rad", "    proven_ = limits_.startup_demand == 0.0f;", "    stall_from_rad_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("mismatch_angle_from_zero", M, "stall_from_rad_ = previous_rad_ = angle_rad", "stall_from_rad_ = angle_rad", "    proven_ = limits_.startup_demand == 0.0f;", "    previous_rad_ = 0;\n    proven_ = limits_.startup_demand == 0.0f;"),
    ("probe_not_reversed", M, "demand_ = -static_cast<float>(opposed_direction_)", "demand_ = static_cast<float>(opposed_direction_)"),
    ("probe_at_full_when_unproven", M, "(opposed_direction_) * undegraded_limit()", "(opposed_direction_) * full_limit_"),
    ("probe_at_reduced_limit", M, "(opposed_direction_) * undegraded_limit()", "(opposed_direction_) * demand_limit()"),
    ("limit_test_not_reversed", M, "        demand_ = -demand_;", ""),
    ("voltage_probe_not_sent", M, "        demand.voltage_v = demand_;", ""),
    ("torque_probe_not_sent", M, "        demand.torque_nm = demand_;", ""),
    ("monitor_wrap", M, "continuous_ ? wrap_angle(to_rad - from_rad) : to_rad - from_rad", "to_rad - from_rad"),
    ("opposed_small_demand", M, "load < STARTUP_OPPOSED_DEMAND || (small && proven_)", "false"),
    ("opposed_ignores_direction", M, "direction != opposed_direction_ || along", "along"),
    ("opposed_ignores_return", M, " || along > 0.0f ||", " ||"),
    ("opposed_ignores_braking", M, "along > 0.0f ||\n        speed < opposed_speed_rads_ * (1.0f - slowing)", "along > 0.0f"),
    ("opposed_peak_not_kept", M, "    if (speed > opposed_speed_rads_) {\n        opposed_speed_rads_ = speed;\n    }\n", ""),
    ("push_backoff_missing", M, " * static_cast<float>(1U << pushes_)", ""),
    ("push_backoff_unbounded", M, "pushes_ < PUSHES_MAX", "pushes_ < 31"),
    ("join_off", M, "    if (probing_ || !has_rate_ ||", "    if (true || !has_rate_ ||"),
    ("join_restarts", M, "    if (probing_ || !has_rate_ ||", "    if (!has_rate_ ||"),
    ("join_any_motion", M, " || (rate_rads > 0.0f) == (demand_ > 0.0f)", ""),
    ("join_slow", M, "magnitude(rate_rads) < JOIN_SPEED_RADS", "false"),
    ("join_weak", M, "magnitude(demand_) < JOIN_DEMAND * undegraded_limit()", "false"),
    ("probe_farthest_fixed", M, "        farthest_rad_ = angle_rad;\n    } else if", "    } else if"),
    ("probe_no_settle", M, "elapsed_us >= limits_.probe_settle_us", "true"),
    ("probe_speed_not_lowest", M, " || speed_rads < probe_speed_rads_", ""),
    ("probe_speed_while_returning", M, "back <= 0.0f && speed_rads", "speed_rads"),
    ("probe_ignores_speed", M, "if (back <= 0.0f && speed_rads - probe_speed_rads_ >= limits_.probe_speed_rads) {", "if (false) {"),
    ("probe_endless", M, "} else if (elapsed_us >= limits_.probe_us) {\n            end_probe", "} else if (false) {\n            end_probe"),
    ("stop_test_wrong_side", M, "(low_rad_ + high_rad_) ? 1.0f : -1.0f", "(low_rad_ + high_rad_) ? -1.0f : 1.0f"),
    ("stop_test_ignored", M, "* inward > limits_.stall_travel_rad", "* inward > 1.0e9f"),
    ("stop_test_endless", M, "now_us - limit_test_us_ >= limits_.probe_us", "false"),
    ("recovers_at_once", M, "now_us - recover_since_us_ >= limits_.recover_us", "true"),
    ("recovery_clock_kept", M, "        recover_since_us_ = now_us;", ""),
    ("recovery_keeps_pushes", M, "            degraded_ = Degraded::NONE;\n            pushes_ = 0;", "            degraded_ = Degraded::NONE;"),
    ("tracking_ignored", M, "degraded_ = Degraded::TRACKING;", ""),
    ("tracking_clock_kept", M, "    if (error <= limits_.tracking_error_rad) {\n        tracking_since_us_ = now_us;", "    if (error <= limits_.tracking_error_rad) {"),
    ("tracking_hides_held", M, "degraded_ != Degraded::HELD", "degraded_ == Degraded::NONE"),
    ("held_while_moving", M, "error <= limits_.stall_error_rad ||\n        magnitude(change(angle_rad, stall_from_rad_)) > limits_.stall_travel_rad", "error <= limits_.stall_error_rad"),
    ("held_without_error", M, "error <= limits_.stall_error_rad ||\n        magnitude", "magnitude"),
    ("stop_test_anywhere", M, "error_rad > 0.0f ? angle_rad <= low_rad_ : angle_rad >= high_rad_", "true"),
    ("heat_never_cools", M, "total_us > elapsed_us ? total_us - elapsed_us : 0", "total_us"),
    ("heat_cools_at_once", M, "total_us > elapsed_us ? total_us - elapsed_us : 0", "0"),
    ("heat_counts_light_load", M, "load >= 0.99f * full_limit_ * limits_.degraded_demand", "true"),
    ("heat_counts_healthy", M, "degraded_ != Degraded::NONE &&\n                          (", "("),
    ("held_cause_swapped", M, "degraded_ == Degraded::TRACKING ? Fault::TRACKING : Fault::STALLED", "degraded_ == Degraded::TRACKING ? Fault::STALLED : Fault::TRACKING"),
    ("mismatch_angle_ignored", M, "rate_rads * dt_s - change(angle_rad, previous_rad_)", "rate_rads * dt_s"),
    ("mismatch_rate_ignored", M, "rate_rads * dt_s - change(angle_rad, previous_rad_)", "change(angle_rad, previous_rad_)"),
    ("mismatch_never_forgets", M, "sample_us - mismatch_since_us_ >= limits_.mismatch_us", "false"),
    ("proven_by_any_pose", M, "magnitude(error_rad) > limits_.startup_hold_rad", "false"),
    ("proven_by_time_lost", M, "now_us - hold_since_us_ >= limits_.startup_hold_us", "false"),
    ("proven_by_motion_lost", M, ">= limits_.startup_travel_rad", ">= 1.0e9f"),
    ("proven_by_opposed_motion", M, "change(angle_rad, prove_from_rad_) * static_cast<float>(direction)", "magnitude(change(angle_rad, prove_from_rad_))"),
    ("proven_by_weak_demand", M, "const bool driven = magnitude(demand_) >= limits_.opposed_demand * demand_limit();", "const bool driven = demand_ != 0.0f;"),
    ("proven_by_test", M, "probing_ || limit_test_us_) {\n        prove_direction_ = 0;  // a test demand says nothing about the wiring", "false) {"),
)

# No input makes these matter beyond one tick or one rounding step.
EQUIVALENT = {
    "heat_clock_from_zero": "no demand exists and no axis is degraded at the first check, so neither clock can run",
    "mismatch_clock_from_zero": "only ends the first window at the first check, before anything has added up",
    "stall_angle_from_zero": "the first check replaces it, or the clock starts one tick later",
    "residual_survives_arm": "at most half a float step, and the first tick at rest clears it",
    "seed_not_clamped": "advance() clamps in the same tick, before anything is published",
    "speed_kept_at_stop": "a reported speed for one tick, after the setpoint was clamped to the limit",
}


# Where the stabiliser and the controller meet. test_pointing must notice each of these.
PT, ST, SG, AD = "core/pointing.cpp", "core/stabiliser.cpp", "core/sensor_guard.cpp", "protocols/adapter.h"
POINTING = (
    ("refusal_lets_lease_end", "core/controller.cpp", "if (pointing_ && output.command_result == pointing_->frame_result && command.source == lease_source_)", "if (false)"),
    ("refused_message_renews_for_ever", "core/controller.cpp", "                lease_start_us_ = command.receipt_us;\n                last_receipt", "                lease_start_us_ = now_us;\n                last_receipt"),
    ("refused_takeover_renews_lease", "core/controller.cpp", "pointing_->frame_result && command.source == lease_source_", "pointing_->frame_result"),
    ("refused_takeover_takes_lease", "core/controller.cpp", "if (pointing_ && output.command_result == pointing_->frame_result && command.source == lease_source_) {", "if (pointing_ && output.command_result == pointing_->frame_result) {\n                lease_source_ = command.source;"),
    ("refusal_ends_own_motion", "core/controller.cpp", "                stopped_ = true;\n            }", "                stopped_ = true;\n                motion_expiry_us_ = command.receipt_us;\n            }"),
    ("refused_message_starts_later", C, "                stopped_ = true;\n", ""),
    ("monitor_sees_joint_trajectory", C, "pointing_ ? pointing_->error_rad[i] : ", ""),
    ("drive_fault_dropped", PT, "sample.drive_fault_axes = drive_fault_axes_;", "sample.drive_fault_axes = 0;"),
    ("short_drive_fault_missed", PT, "drive_fault_axes_ |= input", "drive_fault_axes_ = input"),
    ("drive_fault_waits", PT, "stabilised_.faults || drive_fault_axes_ ||", "stabilised_.faults ||"),
    ("drive_fault_time_lost", PT, "sample.drive_fault_time_us = drive_fault_time_us_;", "sample.drive_fault_time_us = 0;"),
    ("short_calibration_loss_missed", PT, "uncalibrated_axes_ |= static_cast<uint8_t>(", "uncalibrated_axes_ = static_cast<uint8_t>("),
    ("calibration_loss_waits", PT, "drive_fault_axes_ || uncalibrated_axes_ ||", "drive_fault_axes_ ||"),
    ("disarm_waits", PT, " ||\n                         controller_.state() != State::ACTIVE;", ";"),
    ("probe_overwritten", PT, "!supervised && !controller_.testing(i)", "!supervised"),
    ("stop_replaced_by_refused", "core/pointing.cpp", "has_stop_ ? &stop_ : has_pending_ ? &pending_ : nullptr", "has_pending_ ? &pending_ : has_stop_ ? &stop_ : nullptr"),
    ("motion_never_expires", PT, "now_us >= controller_.motion_expiry_us()", "false"),
    ("profile_speed_ignored", PT, "        config.rate_max_rads[i] = fminf(axis.rate_max_rads, config.rate_max_rads[i]);\n", ""),
    ("held_axes_not_told", PT, "input_.held_axes = output.degraded_axes;", ""),
    ("reduced_limit_ignored", PT, "            const float limit = controller_.demand_limit(i);\n            held_.axis[i].voltage_v = clamp(q_voltage(i, stabilised_.q_v[i]), limit);",
     "            held_.axis[i].voltage_v = q_voltage(i, stabilised_.q_v[i]);", "input_.voltage_limit_v[i] = active ? controller_.demand_limit(i) : 0.0f;", "input_.voltage_limit_v[i] = active ? 5.0f : 0.0f;"),
    ("error_sign", PT, "demand.error_rad[i] = joint_sign(i) *", "demand.error_rad[i] ="),
    ("pitch_rate_unlimited", ST, "clamp(input.rate_rads[PITCH], config_.rate_max_rads[PITCH])", "input.rate_rads[PITCH]"),
    ("yaw_rate_unlimited", ST, "clamp(input.rate_rads[YAW], config_.rate_max_rads[YAW])", "input.rate_rads[YAW]"),
    ("roll_rate_unlimited", ST, "clamp(input.rate_rads[ROLL], config_.rate_max_rads[ROLL])", "input.rate_rads[ROLL]"),
    ("slew_at_stock_speed", ST, "1.5f * (rate_max_rads / Stabiliser::RATE_MAX_RADS)", "1.5f"),
    ("slew_starts_at_full_speed", ST, "fminf(speed + 0.003f, ", "fmaxf(speed + 0.003f, "),
    ("centre_too_fast", ST, "fminf(centre_rads_, config_.rate_max_rads[i])", "(1.5f * config_.rate_max_rads[i])"),
    ("centre_starts_at_full_speed", ST, "fminf(centre_rads_ + ACCEL_RADSS * SHAPE_S, RATE_MAX_RADS)", "RATE_MAX_RADS"),
    ("held_axis_winds_up", ST, "rate_[i].bound_integral(HELD_INTEGRAL_V);", ""),
    ("attitude_loss_keeps_target", "core/stabiliser.cpp", "    holding_ = true;\n    returning_ = false;\n    stop();", "    holding_ = true;\n    returning_ = false;"),
    ("attitude_loss_recentres", "core/stabiliser.cpp", "    holding_ = true;\n    returning_ = false;\n    stop();", "    returning_ = false;\n    stop();"),
    ("held_joint_called_stuck", "core/sensor_guard.cpp", "if (m.held_axes & axis_bit(i)) {", "if (false) {"),
    ("refusal_not_reported", AD, "            refusal_ = output.command_result;\n", ""),
    ("refusal_reported_for_ever", AD, " || now_us - refused_us_ >= REFUSAL_US", ""),
    ("calibration_not_reported", AD, "out.fault_bits = output.fault_bits;", "out.fault_bits = output.fault_bits & 0x3ffff;"),
)
POINTING_CASES = ("inhibits", "lease", "refusals", "forces", "wiring", "speeds", "losses", "directions", "reach")


def check_pointing(copy, work):
    program = build.build("test_pointing", [copy / "tests/test_pointing.cpp", copy / "sim/gimbal_plant.cpp", *sorted((copy / "protocols").glob("*.cpp"))],
                          "pid_voltage", ["-O2", "-I", build.MCU.parent / "include"], copy, work, quiet=True,
                          core=(*build.CONTROLLER, *build.STABILISER))
    if not program:
        return "compiler"
    for case in POINTING_CASES:
        if subprocess.run([program, case], capture_output=True, timeout=600).returncode:
            return f"test_pointing {case}"
    return None


def check(mutation, root):
    """Returns the name of the test that noticed, or None."""
    name, file, *edits = mutation
    copy = root / name / "gimbal_mcu"
    shutil.copytree(build.MCU, copy, ignore=shutil.ignore_patterns("__pycache__", "renode"))
    target = copy / file
    text = target.read_text()
    for old, new in zip(edits[::2], edits[1::2]):
        if text.count(old) != 1:
            raise RuntimeError(f"mutation {name} matches {text.count(old)} times")
        text = text.replace(old, new)
    target.write_text(text)
    if mutation in POINTING or name == "none_pointing":
        return check_pointing(copy, root / name)
    traces = []
    for test, algorithm in (("test_core", "pid_min"), *(("test_profiles", algorithm) for algorithm in build.BOARD)):
        program = build.build(test, [copy / f"tests/{test}.cpp"], algorithm, ["-O2"], copy, root / name, quiet=True)
        if not program:
            return "compiler"
        done = subprocess.run([program], capture_output=True, text=True, timeout=120)
        if done.returncode:
            return f"{test} {algorithm}"
        if test == "test_profiles":
            traces.append([line for line in done.stdout.splitlines() if line.startswith('{"decision"')])
    if any(trace != traces[0] for trace in traces):
        return "decision trace"
    for algorithm, module in (("pid_min", "test_closed_loop"), ("pid_min", "test_protection"), ("pid_voltage", "test_protection")):
        library = build.build("controller", [copy / "sim/controller_abi.cpp"], algorithm, ["-O2", "-fPIC", "-shared"],
                              copy, root / name, quiet=True)
        env = {**os.environ, "GIMBAL_CONTROLLER_LIB": str(library), "GIMBAL_EVIDENCE_DIR": str(root / name)}
        done = subprocess.run([sys.executable, "-B", "-m", f"gimbal_mcu.tests.{module}"], cwd=build.MCU.parent,
                              env=env, capture_output=True, text=True, timeout=900)
        if done.returncode:
            return f"{module} {algorithm}"
    return None


def main():
    names = [argument for argument in sys.argv[1:] if "/" not in argument]
    part, parts = next((map(int, argument.split("/")) for argument in sys.argv[1:] if "/" in argument), (0, 1))
    chosen = [m for m in (*MUTATIONS, *POINTING) if not names or m[0] in names][part::parts]
    untouched = ("namespace Gimbal {", "namespace Gimbal {")
    chosen[:0] = [("none", C, *untouched), ("none_pointing", C, *untouched)]
    with tempfile.TemporaryDirectory() as directory, ThreadPoolExecutor(build.JOBS) as pool:
        results = list(pool.map(lambda m: check(m, Path(directory)), chosen))
    if results[0] or results[1]:
        sys.exit(f"the unmodified tree fails: {results[:2]}")
    for (name, file, *_), caught in zip(chosen[2:], results[2:]):
        result = "caught" if caught else "equal" if name in EQUIVALENT else "MISSED"
        print(f"{result:8}{name:36}{file:28}{caught or EQUIVALENT.get(name, '')}")
    missed = sum(not caught and name not in EQUIVALENT for (name, *_), caught in zip(chosen[2:], results[2:]))
    print(f"{len(chosen) - 2} mutations, {missed} missed")
    return missed != 0


if __name__ == "__main__":
    sys.exit(main())
