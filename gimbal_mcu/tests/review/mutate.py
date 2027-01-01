"""One plausible bug at a time against the author's core, profile and closed-loop tests.
python3 -m gimbal_mcu.tests.review.mutate [name ...]   Lists the mutations no test notices."""
from concurrent.futures import ThreadPoolExecutor
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from . import build

C, T, P, H, D = "core/controller.cpp", "core/trajectory.cpp", "core/profile.cpp", "hal/actuator_group.cpp", "axis_pid.c"
MUTATIONS = (
    ("age_boundary", C, "now_us - sample.time_us > profile_.sample_age_max_us", "now_us - sample.time_us >= profile_.sample_age_max_us"),
    ("early_boundary", C, "elapsed_us < profile_.period_min_us", "elapsed_us <= profile_.period_min_us"),
    ("early_ignored", C, "elapsed_us < profile_.period_min_us", "false"),
    ("deadline_boundary", C, "elapsed_us > profile_.period_max_us", "elapsed_us >= profile_.period_max_us"),
    ("elapsed_truncated", C, "const uint64_t elapsed_us = now_us - last_us_;", "const uint32_t elapsed_us = static_cast<uint32_t>(now_us - last_us_);"),
    ("equal_time_allowed", C, "now_us <= last_us_", "now_us < last_us_"),
    ("sample_reversal_ignored", C, "has_sample_ && sample.time_us < last_sample_us_", "false"),
    ("repeated_sample_refused", C, "has_sample_ && sample.time_us < last_sample_us_", "has_sample_ && sample.time_us <= last_sample_us_"),
    ("drive_fault_ignored", C, "sample.drive_fault_axes & present_axes_", "false"),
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
    ("update_keeps_sample_time", C, "    has_sample_ = false;\n    state_ = fault_bits_", "    state_ = fault_bits_"),
    ("update_while_active", C, "state_ == State::ACTIVE || state_ == State::BOOT ||", "state_ == State::BOOT ||"),
    ("update_drops_faults", C, "state_ = fault_bits_ ? State::FAULT : State::CHECKS;", "state_ = State::CHECKS;"),
    ("update_exit_to_ready", C, "fault_bits_ ? State::FAULT : State::CHECKS", "fault_bits_ ? State::FAULT : State::READY"),
    ("arm_request_survives_disarm", C, "    arm_source_ = Source::NONE;\n    if (state_ == State::ACTIVE)", "    if (state_ == State::ACTIVE)"),
    ("arm_request_survives_stop", C, "    arm_source_ = Source::NONE;\n    motion_expiry_us_", "    motion_expiry_us_"),
    ("arm_any_source", C, "state_ != State::READY || !motion_source(source)", "state_ != State::READY"),
    ("arm_while_active", C, "state_ != State::READY || !motion_source(source)", "(state_ != State::READY && state_ != State::ACTIVE) || !motion_source(source)"),
    ("expiry_survives_stop", C, "    motion_expiry_us_ = 0;\n", ""),
    ("modes_survive_stop", C, "        mode = Mode::HOLD;", "        (void)mode;"),
    ("lease_from_now", C, "lease_start_us_ = command.receipt_us;", "lease_start_us_ = last_us_;"),
    ("lease_boundary", C, "now_us - lease_start_us_ >= profile_.lease_us", "now_us - lease_start_us_ > profile_.lease_us"),
    ("motion_expiry_boundary", C, "now_us >= motion_expiry_us_", "now_us > motion_expiry_us_"),
    ("expired_boundary", C, "now_us >= command.expiry_us", "now_us > command.expiry_us"),
    ("lifetime_boundary", C, "command.expiry_us - command.receipt_us > profile_", "command.expiry_us - command.receipt_us >= profile_"),
    ("lifetime_wraps", C, "command.expiry_us <= command.receipt_us ||", ""),
    ("arm_receipt_not_set", C, "last_receipt_us_ = now_us;", ""),
    ("receipt_not_advanced", C, "    last_receipt_us_ = command.receipt_us;\n", ""),
    ("keep_alive_takes_over", C, "!command.takeover || command.mode == Mode::KEEP_ALIVE", "!command.takeover"),
    ("keep_alive_extends_motion", C, "    if (command.mode == Mode::KEEP_ALIVE) {\n        return;\n    }\n    motion_expiry_us_ = command.expiry_us;", "    motion_expiry_us_ = command.expiry_us;\n    if (command.mode == Mode::KEEP_ALIVE) {\n        return;\n    }"),
    ("takeover_not_seeded", C, "new_owner || mode != mode_[i]", "mode != mode_[i]"),
    ("expiry_keeps_mode", C, "                    mode_[i] = Mode::HOLD;\n", ""),
    ("expiry_keeps_speed", C, "trajectory.seed(sample.angle_rad[i], 0.0f);\n                    mode_", "trajectory.hold();\n                    mode_"),
    ("arm_seeds_measured_speed", C, "axis_[i].trajectory.seed(sample.angle_rad[i], 0.0f);\n        }\n    }\n    lease", "seed(i, sample);\n        }\n    }\n    lease"),
    ("absent_axes_accepted", C, "command.axes == 0 || (command.axes & ~present_axes_)", "command.axes == 0"),
    ("unselected_axes_keep_moving", C, "(command.axes & axis_bit(i)) ? command.mode : Mode::HOLD;", "(command.axes & axis_bit(i)) ? command.mode : mode_[i];"),
    ("earth_frame_as_joint", C, "command.frame != Frame::JOINT", "false"),
    ("rate_target_unchecked", C, "command.mode == Mode::RATE && !target_valid(command.rate_rads[i])", "false"),
    ("nominal_period_used", C, "seconds_from_us(static_cast<uint32_t>(now_us - previous_us))", "seconds_from_us(profile_.period_us)"),
    ("control_failure_ignored", C, "latch(fault_bit(Fault::CONTROL), now_us);", ""),
    ("recenter_to_zero", C, "move_to(profile_.axis[i].centre_rad)", "move_to(0.0f)"),
    ("counter_wraps", C, "if (counter != UINT32_MAX) {", "if (true) {"),
    ("init_keeps_old_state", C, "    *this = Controller{};\n    if (error", "    if (error"),
    ("yaw_takes_long_way", T, "continuous_ ? wrap_angle(target_ - setpoint_rad_)", "false ? 0.0f"),
    ("yaw_error_not_wrapped", T, "return continuous_ ? wrap_angle(error) : error;", "return error;"),
    ("yaw_setpoint_not_wrapped", T, "setpoint_rad_ = wrap_angle(setpoint_rad_);", ""),
    ("no_braking_at_travel", T, "    if (!continuous_) {\n        rate = clamp", "    if (false) {\n        rate = clamp"),
    ("no_stopping_distance", T, "return clamp(rate, 0.0f, distance_rad / dt_s);", "return distance_rad / dt_s;"),
    ("seed_speed_unlimited", T, "setpoint_rads_ = clamp(rate_rads, -rate_max_rads_, rate_max_rads_);", "setpoint_rads_ = rate_rads;"),
    ("seed_not_clamped", T, "wrap_angle(angle_rad) : clamp(angle_rad, min_rad_, max_rad_);\n    setpoint_rads_", "wrap_angle(angle_rad) : angle_rad;\n    setpoint_rads_"),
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
)


def check(mutation, root):
    """Returns the name of the test that noticed, or None."""
    name, file, old, new = mutation
    copy = root / name / "gimbal_mcu"
    shutil.copytree(build.MCU, copy, ignore=shutil.ignore_patterns("__pycache__", "renode"))
    target = copy / file
    text = target.read_text()
    if text.count(old) != 1:
        raise RuntimeError(f"mutation {name} matches {text.count(old)} times")
    target.write_text(text.replace(old, new))
    traces = []
    for test, algorithm in (("test_core", "pid_min"), ("test_profiles", "pid_min"), ("test_profiles", "servo_min")):
        program = build.build(test, [copy / f"tests/{test}.cpp"], algorithm, ["-O2"], copy, root / name, quiet=True)
        if not program:
            return "compiler"
        done = subprocess.run([program], capture_output=True, text=True, timeout=120)
        if done.returncode:
            return f"{test} {algorithm}"
        if test == "test_profiles":
            traces.append([line for line in done.stdout.splitlines() if line.startswith('{"decision"')])
    if traces[0] != traces[1]:
        return "decision trace"
    library = build.build("controller", [copy / "sim/controller_abi.cpp"], "pid_min", ["-O2", "-fPIC", "-shared"], copy,
                          root / name, quiet=True)
    env = {**os.environ, "GIMBAL_CONTROLLER_LIB": str(library), "GIMBAL_EVIDENCE_DIR": str(root / name)}
    done = subprocess.run([sys.executable, "-B", "-m", "gimbal_mcu.tests.test_closed_loop"], cwd=build.MCU.parent,
                          env=env, capture_output=True, text=True, timeout=300)
    return "closed loop" if done.returncode else None


def main():
    chosen = [m for m in (("none", C, "namespace Gimbal {", "namespace Gimbal {"), *MUTATIONS)
              if len(sys.argv) < 2 or m[0] in (*sys.argv[1:], "none")]
    with tempfile.TemporaryDirectory() as directory, ThreadPoolExecutor(8) as pool:
        results = list(pool.map(lambda m: check(m, Path(directory)), chosen))
    if results[0]:
        sys.exit(f"the unmodified tree fails: {results[0]}")
    for (name, file, *_), caught in zip(chosen[1:], results[1:]):
        print(f"{'caught' if caught else 'MISSED':8}{name:32}{file:28}{caught or ''}")
    missed = results[1:].count(None)
    print(f"{len(chosen) - 1} mutations, {missed} missed")
    return missed != 0


if __name__ == "__main__":
    sys.exit(main())
