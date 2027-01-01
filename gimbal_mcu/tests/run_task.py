"""Build, test and record evidence for one plan task."""
import json
import os
from pathlib import Path
import re
import shutil
import sys
import unittest

from gimbal_mcu.boards.check_resources import ResourceError, assess, memory_use, worst_stack
from gimbal_mcu.tests import build, test_evidence
from gimbal_mcu.tests.evidence import ROOT, Blocked, run_task

MCU = ROOT / "gimbal_mcu"
SANITIZER = {"env": {"PATH": "/usr/bin:/bin", "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "print_stacktrace=1"}}

# Each edit breaks one safety rule. The core tests must notice every one.
MUTATIONS = (
    ("arm_without_request", "controller.cpp", "state_ == State::READY && arm_source_ != Source::NONE", "state_ == State::READY"),
    ("stale_accepted", "controller.cpp", "now_us - sample.time_us > profile_.sample_age_max_us", "false"),
    ("future_accepted", "controller.cpp", "sample.time_us > now_us", "false"),
    ("deadline_ignored", "controller.cpp", "elapsed_us > profile_.period_max_us", "false"),
    ("time_reversal_ignored", "controller.cpp", "now_us <= last_us_", "false"),
    ("one_axis_validity", "controller.cpp", "(sample.valid_axes & present_axes_) != present_axes_", "!(sample.valid_axes & present_axes_)"),
    ("fault_self_clears", "controller.cpp", "state_ == State::CHECKS && !uncalibrated_axes_) {", "state_ == State::CHECKS || state_ == State::FAULT) {"),
    ("rate_never_expires", "controller.cpp", "now_us >= motion_expiry_us_", "false"),
    ("lease_never_expires", "controller.cpp", "now_us - lease_start_us_ >= profile_.lease_us", "false"),
    ("takeover_without_flag", "controller.cpp", "available = command.takeover ||", "available = true ||"),
    ("old_command_accepted", "controller.cpp", "command.receipt_us < last_receipt_us_", "false"),
    ("yield_jumps", "trajectory.cpp", "clamp(excess, -step, step)", "clamp(excess, -1.0e6f * step, 1.0e6f * step)"),
    ("expiry_ramps_down", "trajectory.cpp", "        if (!returning_) {\n            setpoint_rads_ = 0.0f;\n        }\n", ""),
    ("unused_drive_ignored", "controller.cpp", "    if (sample.drive_fault_axes) {\n        faults", "    if (sample.drive_fault_axes & present_axes_) {\n        faults"),
    ("uncalibrated_arms", "controller.cpp", "state_ == State::CHECKS && !uncalibrated_axes_", "state_ == State::CHECKS"),
    ("integrator_kept", "pid_min.cpp", "pid_.integral_torque = 0.0f;", ""),
    ("acceleration_unlimited", "trajectory.cpp", "const float step_rads = accel_max_radss_ * dt_s;", "const float step_rads = 1.0e9f;"),
    ("runaway_called_a_push", "monitor.cpp", "back > 0.5f * limits_.stall_travel_rad", "false"),
    ("push_called_a_runaway", "monitor.cpp", "        begin_probe(now_us, angle_rad);\n    }\n    return false;", "        return true;\n    }\n    return false;"),
    ("reduced_demand_cannot_brake", "monitor.cpp", "fast_ = has_rate_ && magnitude(rate_rads) > rate_max_rads_", "fast_ = false"),
    ("reversed_on_a_stop_ignored", "monitor.cpp", "effort() && !continuous_ && inward", "false && inward"),
    ("hold_not_reduced", "monitor.cpp", "degraded_ != Degraded::NONE && !fast_ && reduced < limit", "false"),
    ("hold_never_recovers", "monitor.cpp", "            degraded_ = Degraded::NONE;", ""),
    ("setpoint_kept_during_hold", "controller.cpp", "            yielding = axis.trajectory.yield(sample.angle_rad[i], axis.monitor.limits().yield_error_rad, dt_s);\n", ""),
    ("held_forever", "monitor.cpp", "run(held_us_, pressing) >= limits_.held_max_us", "run(held_us_, pressing) == UINT64_MAX"),
    ("load_forever", "monitor.cpp", "limits_.sustained_demand * full_limit_) >= limits_.sustained_us", "limits_.sustained_demand * full_limit_) == UINT64_MAX"),
    ("mismatch_ignored", "monitor.cpp", "magnitude(mismatch_rad_) > limits_.mismatch_rad", "false"),
    ("startup_unlimited", "monitor.cpp", "proven_ ? full_limit_ : full_limit_ * limits_.startup_demand", "full_limit_"),
    ("startup_kept_between_arms", "monitor.cpp", "    proven_ = limits_.startup_demand == 0.0f;\n", "    proven_ = proven_ && hold_since_us_;\n"),
    ("shared_state", "controller.cpp", "        Axis_State &axis = axis_[i];", "        static Axis_State shared[AXIS_COUNT]; static bool once; if (!once) { once = true; for (uint8_t n = 0; n < AXIS_COUNT; n++) { shared[n] = axis_[n]; } }\n        Axis_State &axis = shared[i];"),
)

# Everything a freestanding core may leave undefined for the board or compiler runtime.
ALLOWED_UNDEFINED = re.compile(r"axis_pid_step|mem(cpy|set|move|cmp)|__aeabi_(mem\w+|uldivmod)|_ZN6Gimbal.*|_ZNK6Gimbal.*")


def python_tests(evidence, requirement, module):
    result = unittest.TestResult()
    suite = unittest.defaultTestLoader.loadTestsFromModule(module)
    names = [test.id().split(".", 2)[-1] for group in suite for test in group]
    suite.run(result)
    problems = {test.id().split(".", 2)[-1]: text for test, text in result.failures + result.errors + result.skipped}
    if result.testsRun != len(names) or not names:
        raise RuntimeError("Python tests were not all run")
    for name in names:
        evidence.check(requirement, name, name not in problems, observed=problems.get(name))


def core(evidence):
    evidence.report.update(profile="bench (synthetic, in tests/test_core.cpp)", algorithm="pid_min version 1")
    sources = [MCU / "hal/actuator_group.cpp", MCU / "tests/test_core.cpp"]
    for mode in build.HOST_MODES:
        program = build.host_program(evidence, "core", sources, "pid_min", mode)
        first = evidence.run([program], check=False, **SANITIZER)
        evidence.collect(first.stdout, mode)
        evidence.check("CORE-BUILD", f"{mode} exit status", first.returncode == 0, 0, first.returncode)
        again = evidence.run([program], check=False, **SANITIZER)
        evidence.check("CORE-REPLAY", f"{mode} output repeats exactly", bool(first.stdout) and first.stdout == again.stdout)

    objects = []
    for algorithm in build.BOARD:
        objects += build.compile_objects(
            evidence, build.core_sources(algorithm) + [MCU / "hal/actuator_group.cpp"], algorithm,
            evidence.directory / "objects" / f"arm-{algorithm}", build.arm_tool(evidence, "gcc"),
            build.arm_tool(evidence, "g++"), build.ARM_FLAGS)
    undefined = set()
    for line in evidence.run([build.arm_tool(evidence, "nm"), "-u", *objects]).stdout.splitlines():
        if line.strip().startswith("U "):
            undefined.add(line.split()[1])
    foreign = sorted(name for name in undefined if not ALLOWED_UNDEFINED.fullmatch(name))
    evidence.check("CORE-PORTABLE", "no heap, library, exception or double-precision symbols", not foreign, [], foreign)
    includes = set()
    for path in [*(MCU / "core").iterdir(), *(MCU / "hal").iterdir()]:
        includes |= set(re.findall(r"#include <([^>]+)>", path.read_text()))
    evidence.check("CORE-PORTABLE", "only freestanding C headers", includes <= {"math.h", "stdint.h", "stddef.h"},
                   ["math.h", "stddef.h", "stdint.h"], sorted(includes))

    for name, file, old, new in MUTATIONS:
        copy = evidence.directory / "mutants" / name
        shutil.copytree(MCU, copy, ignore=shutil.ignore_patterns("__pycache__", "renode"), dirs_exist_ok=True)
        target = copy / "core" / file
        text = target.read_text()
        if text.count(old) != 1:
            raise RuntimeError(f"mutation {name} no longer applies")
        target.write_text(text.replace(old, new))
        mutant = build.host_program(evidence, f"mutant-{name}", [
            copy / "hal/actuator_group.cpp", copy / "tests/test_core.cpp"], "pid_min", "optimized", mcu=copy)
        done = evidence.run([mutant], check=False)
        failed = done.stdout.count('"status":"fail"')
        evidence.check("CORE-NEGATIVE", f"{name} is detected", done.returncode == 1 and failed > 0,
                       "at least 1 failed check", failed)
        shutil.rmtree(copy)
        mutant.unlink()
    python_tests(evidence, "CORE-EVIDENCE", test_evidence)


def map_objects(link_map):
    """Objects that contribute bytes to the image according to the linker map."""
    text = link_map.read_text().split("Linker script and memory map", 1)[1]
    return {match[2] for match in re.finditer(r"0x[0-9a-f]+\s+0x([0-9a-f]+) \S*/(\w+)\.o\b", text) if int(match[1], 16)}


def profiles(evidence):
    evidence.report.update(profile=sorted(build.BOARD.values()), algorithm=["pid_min version 1", "servo_min version 1", "pid_voltage version 1"])
    decisions, selections = {}, []
    for algorithm, board in build.BOARD.items():
        for mode in build.HOST_MODES:
            program = build.host_program(evidence, board, [MCU / "tests/test_profiles.cpp"], algorithm, mode)
            done = evidence.run([program], check=False, **SANITIZER)
            evidence.collect(done.stdout, f"{board}/{mode}")
            evidence.check("PROFILE-BUILD", f"{board} {mode} exit status", done.returncode == 0, 0, done.returncode)
            decisions[board, mode] = [line for line in done.stdout.splitlines() if line.startswith('{"decision"')]
        rejected = [json.loads(line) for line in done.stdout.splitlines() if line.startswith('{"configuration"')]
        selections.append({"board": board, "algorithm": algorithm, "gain_schema": 2 if algorithm == "pid_voltage" else 1, "numeric_format": "float32",
                           "period_us": 1000, "excluded": sorted(set(build.BOARD) - {algorithm}),
                           "configurations": rejected})
    path = evidence.directory / "configurations.json"
    path.write_text(json.dumps(selections, indent=1) + "\n")
    reference = decisions["sim_a8", "optimized"]
    evidence.check("PROFILE-DECISIONS", "all boards and builds decide identically", len(reference) == 400 and all(
        trace == reference for trace in decisions.values()), 400, len(reference), artifacts=[path])

    for algorithm, board_name in build.BOARD.items():
        elf, link_map, graphs = build.arm_image(evidence, algorithm)
        loaded = map_objects(link_map)
        symbols = evidence.run([build.arm_tool(evidence, "nm"), "-C", elf]).stdout
        excluded = {f"core_{other}" for other in build.BOARD if other != algorithm} | ({"gimbal_mcu_axis_pid"} if algorithm == "servo_min" else set())
        evidence.check("PROFILE-MAP", f"{board_name} includes {algorithm}", f"core_{algorithm}" in loaded,
                       f"core_{algorithm}", sorted(loaded), artifacts=[link_map])
        evidence.check("PROFILE-MAP", f"{board_name} excludes {sorted(excluded)}", not excluded & loaded,
                       [], sorted(excluded & loaded), artifacts=[link_map])
        classes = {"pid_min": "Pid_Min", "servo_min": "Servo_Min", "pid_voltage": "Pid_Voltage"}
        foreign = [name for other, name in classes.items() if other != algorithm and name in symbols]
        evidence.check("PROFILE-MAP", f"{board_name} has no symbols of other algorithms", not foreign, [], foreign)

        board = json.loads((MCU / "boards" / board_name / "resources.json").read_text())
        used = memory_use(build.arm_tool(evidence, "readelf"), elf, board)
        stack = worst_stack(graphs, "Reset_Handler", board["external_stack_bytes"])
        rows = assess(board, used, stack, None)
        for row in rows:
            row["board"] = board_name
            if row["name"] == "maximum_tick":
                row["note"] = "no target measurement exists; host time does not qualify"
            else:
                row["measured_from"] = "linked Cortex-M4F fixture and compiler call graph"
                evidence.check("PROFILE-BUDGET", f"{board_name} {row['name']}", row["status"] == "pass",
                               row["limit"], row["used"])
        evidence.report["resources"] += rows

        # Set each limit to the measured use, then one unit below it.
        def verdict(name, change, tick_us=600):
            exact = json.loads(json.dumps(board))
            exact["flash"]["length"] = exact["flash"]["reserved"] + used["flash"]
            exact["ram"]["length"] = exact["ram"]["reserved"] + used["ram"] + stack + exact["stack"]["interrupt_reserve"]
            exact["stack"]["thread_limit"] = stack
            section, key = {"flash": ("flash", "length"), "ram": ("ram", "length"),
                            "thread_stack": ("stack", "thread_limit"), "maximum_tick": ("timing", "period_us")}[name]
            exact[section][key] += change
            return next(row["status"] for row in assess(exact, used, stack, tick_us) if row["name"] == name)
        for name in ("flash", "ram", "thread_stack", "maximum_tick"):
            evidence.check("PROFILE-LIMIT", f"{board_name} {name} at the limit", verdict(name, 0) == "pass")
            evidence.check("PROFILE-LIMIT", f"{board_name} {name} one over", verdict(name, -1) == "fail")

    # Negative control: the map check must see an algorithm that does not belong.
    _, dirty_map, _ = build.arm_image(evidence, "servo_min", [MCU / "axis_pid.c"], "-contaminated")
    evidence.check("PROFILE-NEGATIVE", "extra algorithm is visible in the map",
                   "gimbal_mcu_axis_pid" in map_objects(dirty_map))
    try:
        memory_use(build.arm_tool(evidence, "readelf"), elf, {"flash": {"origin": 0, "length": 1}, "ram": {"origin": 0, "length": 1}})
        refused = False
    except ResourceError:
        refused = True
    evidence.check("PROFILE-NEGATIVE", "image outside the board's memory is refused", refused)


def closed_loop(evidence):
    evidence.report.update(profile=["sim_a8 (synthetic)", "sim_a8_voltage (synthetic)"],
                           algorithm=["pid_min version 1", "pid_voltage version 1"], seed=[17, 18, 19])
    if not (ROOT / "build/gimbal_mcu/axis_pid.so").is_file():
        raise Blocked("build/gimbal_mcu/axis_pid.so is missing, run the make target")
    runs = [(mode, "pid_min", "test_closed_loop") for mode in build.HOST_MODES]
    runs += [(mode, algorithm, "test_protection") for algorithm in ("pid_min", "pid_voltage") for mode in build.HOST_MODES]
    for mode, algorithm, module in runs:
        label = mode if module == "test_closed_loop" else f"protection/{build.BOARD[algorithm]}/{mode}"
        library = build.host_program(evidence, f"controller-{algorithm}", [MCU / "sim/controller_abi.cpp"],
                                     algorithm, mode, shared=True)
        artifacts = evidence.directory / mode
        artifacts.mkdir(exist_ok=True)
        env = {**os.environ, "GIMBAL_CONTROLLER_LIB": str(library), "GIMBAL_EVIDENCE_DIR": str(artifacts)}
        if mode == "sanitized":
            # Python itself is not instrumented, so load the runtime first and ignore its leaks.
            runtime = evidence.run([evidence.tool("gcc"), "-print-file-name=libasan.so"]).stdout.strip()
            if not Path(runtime).is_file():
                raise Blocked("the address sanitizer runtime is missing")
            env.update(LD_PRELOAD=runtime, ASAN_OPTIONS="detect_leaks=0")
        done = evidence.run([sys.executable, "-B", "-m", f"gimbal_mcu.tests.{module}"], check=False, env=env)
        evidence.collect(done.stdout, label)
        evidence.check("LOOP-BUILD", f"{label} exit status", done.returncode == 0, 0, done.returncode,
                       artifacts=sorted(artifacts.iterdir()))
        ran = re.search(r"^Ran (\d+) tests?", done.stderr, re.M)
        evidence.check("LOOP-BUILD", f"{label} tests ran without skips", bool(ran) and int(ran[1]) > 0
                       and "skipped" not in done.stderr, "more than 0", ran and int(ran[1]))
    traces = [[json.loads(line)["observed"] for line in
               (evidence.directory / mode / "stale-input-1.ndjson").read_text().splitlines()[1:]]
              for mode in build.HOST_MODES]
    same = [all(a[key] == b[key] for key in ("enabled_axes", "state", "fault_bits", "command_result", "stop_reason"))
            for a, b in zip(*traces)]
    evidence.check("LOOP-REPLAY", "sanitized and optimised builds decide alike",
                   bool(same) and all(same) and len(traces[0]) == len(traces[1]))


TASKS = {
    "closed-loop": (closed_loop, ("LOOP-POSE", "LOOP-LIMIT", "LOOP-RATE", "LOOP-DROPPED-STOP", "LOOP-RECENTER",
                                  "LOOP-FAULT", "LOOP-DISARM", "LOOP-REPLAY", "LOOP-NEGATIVE", "LOOP-PLANT",
                                  "LOOP-SENSOR", "LOOP-BUILD", "GUARD-REVERSED", "GUARD-NORMAL", "GUARD-FORCE")),
    "core": (core, ("CORE-UNITS", "CORE-ARM", "CORE-SAMPLE", "CORE-TIME", "CORE-FAULT", "CORE-LEASE", "CORE-COMMAND",
                    "CORE-PID", "CORE-TRAJECTORY", "CORE-UPDATE", "CORE-PROTECTION", "CORE-REPLAY", "CORE-DRIVE", "CORE-BUILD",
                    "CORE-PORTABLE", "CORE-NEGATIVE", "CORE-EVIDENCE")),
    "profiles": (profiles, ("PROFILE-DESCRIPTOR", "PROFILE-REJECT", "PROFILE-OUTPUT", "PROFILE-DECISIONS",
                            "PROFILE-BUILD", "PROFILE-MAP", "PROFILE-BUDGET", "PROFILE-LIMIT", "PROFILE-NEGATIVE")),
}

if __name__ == "__main__":
    if len(sys.argv) != 2 or sys.argv[1] not in TASKS:
        sys.exit(f"usage: run_task.py {{{'|'.join(TASKS)}}}")
    run, requirements = TASKS[sys.argv[1]]
    sys.exit(run_task(sys.argv[1], requirements, run))
