"""Build and test the stabiliser, compare it with stock, and record evidence.

GIMBAL_JOBS sets how many processes run at once (default 4, to leave a shared machine usable).
The stock comparison and the instruction count need GIMBAL_A8_EVIDENCE (private evidence folder) and
GIMBAL_REPLAY_PYTHON (a Python with Unicorn). Without them the result is "blocked", never "pass".
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shutil
import sys

from gimbal_mcu.tests import build, stabiliser_margins
from gimbal_mcu.tests.compare_stock import EVIDENCE, SCENARIOS
from gimbal_mcu.tests.evidence import Blocked, run_task

MCU = build.MCU
CORE = ("kinematics", "imu", "estimator", "sensor_guard", "vehicle_aid", "stabiliser")
# Everything from ArduPilot's bytes to the motor voltage.
CHAIN = ("controller", "monitor", "pid_voltage", "profile", "trajectory", "pointing")
POINTING_CASES = ("hold-mavlink-upright", "hold-mavlink-inverted", "hold-siyi-upright", "hold-siyi-inverted",
                  "directions", "refusals", "losses", "reach", "lease", "speeds", "forces", "wiring", "inhibits")
VOLTAGE = "-DGIMBAL_ALGORITHM_PID_VOLTAGE"
CASES = ("kinematics", "rates", "imu", "estimator", "aiding", "modes", "follow", "still", "faults", "stuck", "limits")
REPLAY_PYTHON = Path(os.environ.get("GIMBAL_REPLAY_PYTHON", Path.home() / "gimble/.venv/bin/python"))
SANITIZER = {"env": {"PATH": "/usr/bin:/bin", "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "print_stacktrace=1"}}
# Control is a 4 kHz task that the 10 kHz motor tick interrupts. With up to 40 us in each motor tick
# it answers within 120 + 3 * 40 = 240 us of its 250 us. This limit includes flash wait states.
TICK_BUDGET_US = 120.0
REVIEW = ("defects", "regressions", "reversed", "loop", "longrun 0.05", "healthy_start",
          "estimator_cases", "pointing_cases", "status")
REVIEW_PROGRAMS = {program.split()[0] for program in REVIEW}
# Everything else in review/. A file in neither list fails the run.
REVIEW_OTHERS = {"abi.cpp", "stock_random.py", "stock_signs.py", "timing.py",  # run below
                 "build.sh", "rig.h", "own_plant.h",                          # used by the programs
                 "arm.sh",                                                    # builds an image for timing.py by hand
                 "mutate.py", "survivors.jsonl", "RESULTS.md"}                # mutation tool and its results
STOCK_RANDOM = ("gentle", "fast", "steep", "aided")  # the other kinds meet deliberate differences
# Declared plant range: joint acceleration per volt, rad/s^2 per V. SYNTHETIC, see sweep_stabiliser.cpp.
DECLARED = {"pitch": (50, 400), "roll": (20, 200), "yaw": (20, 200)}
ALLOWED_UNDEFINED = re.compile(r"(round|sin|cos|tan|asin|atan2|fmin|fmax|fabs|copysign|sqrt)f|mem(cpy|set|move)|__aeabi_(mem\w+|uldivmod|ul2f)|_ZNK?6Gimbal.*|axis_pid_\w+|sim_a8_\w+")

# name, file, old text, new text, scenario that must differ from stock, test case that must fail
MUTATIONS = (
    ("flipped sign", "stabiliser.cpp", "q_v_[i] = i == ROLL ? u : -u;", "q_v_[i] = u;", "tilts", "modes"),
    ("swapped axes", "kinematics.cpp", "joint_rads[PITCH] = camera_rads.x + trig.sin_roll * yaw_rads;\n    joint_rads[ROLL]",
     "joint_rads[ROLL] = camera_rads.x + trig.sin_roll * yaw_rads;\n    joint_rads[PITCH]", "tilts", "modes"),
    ("wrong gain", "stabiliser.cpp", "{2.0f, 0.1f, 2.8f, 4.5f, 5.0f}", "{2.2f, 0.1f, 2.8f, 4.5f, 5.0f}", "push", None),
    ("wrong derivative gain", "stabiliser.cpp", "{2.0f, 0.1f, 2.8f, 4.5f, 5.0f}", "{2.0f, 0.1f, 2.5f, 4.5f, 5.0f}", "push", None),
    ("swapped gyro map", "imu.cpp", "static_cast<float>(raw.gyro[0]), -static_cast<float>(raw.gyro[2])",
     "-static_cast<float>(raw.gyro[2]), static_cast<float>(raw.gyro[0])", "tilts", "modes"),
    ("wrong filter", "estimator.cpp", "2.0f * dt_s * dt_s", "3.0f * dt_s * dt_s", "tilts", None),
    ("missing roll guard", "kinematics.h", "MIN_COS_ROLL = 0.5f", "MIN_COS_ROLL = 0.0001f", None, "kinematics"),
    ("early validity", "estimator.h", "CONVERGE_MS = 200", "CONVERGE_MS = 1", None, "estimator"),
    ("no stuck IMU check", "sensor_guard.h", "IMU_FROZEN_MS = 50", "IMU_FROZEN_MS = 5000", None, "faults"),
    ("no encoder jump check", "sensor_guard.h", "JUMP_COUNTS = 64", "JUMP_COUNTS = 2048", None, "faults"),
    ("limit ignored by integral", "stock_pid.h", "external_limit < gains_.integral_limit ? external_limit : ", "", None, "limits"),
    ("horizon bits dropped by the adapter", "../protocols/adapter.h", "out.earth_axes = in.earth_axes;", "out.earth_axes = 0;", None, "directions"),
    ("earth target taken as joint target", "pointing.cpp", "return Command_Result::BAD_FRAME;", "return Command_Result::ACCEPTED;", None, "refusals"),
    ("heading accepted without a vehicle", "pointing.cpp", "return Command_Result::NO_HEADING;", "return Command_Result::ACCEPTED;", None, "refusals"),
    ("attitude not checked", "pointing.cpp", "return Command_Result::NO_ATTITUDE;", "return Command_Result::ACCEPTED;", None, "refusals"),
    ("heading sign", "pointing.cpp", "goal.yaw_rad = -side * command", "goal.yaw_rad = side * command", None, "directions"),
    ("no joint limits", "stabiliser.cpp", "return feedback_rad + (wanted < low ? low : high) - joint;", "return target_rad;", None, "reach"),
    ("lease lost by refusals", "controller.cpp", "output.command_result == pointing_->frame_result", "false", None, "losses"),
    ("expired rate goes on", "pointing.cpp", "now_us >= controller_.motion_expiry_us()", "false", None, "regressions expired-rate"),
    ("inverted heading report", "pointing.cpp", "inverted() ? stabilised_.heading_rad + PI_F", "inverted() ? stabilised_.heading_rad", None, "regressions heading-report"),
    ("no overload limit for the sum", "stabiliser.cpp", "roll + pitch + yaw > 10.0f", "false", None, "regressions overload"),
    ("no overload limit for one axis", "stabiliser.cpp", "yaw > 4.5f", "false", None, "regressions overload"),
    ("railed gyro used", "stabiliser.cpp", "input.imu_valid && !guard_.gyro_on_rail()", "input.imu_valid", None, "regressions railed-gyro"),
    ("rail does not end the gyro loops", "stabiliser.cpp", "if (guard_.gyro_railed() && !faults_)", "if (false)", None, "regressions attitude-loss"),
    ("braking taken for a reversed motor", "monitor.cpp", "STARTUP_OPPOSED_SLOWING = 0.05f", "STARTUP_OPPOSED_SLOWING = 0.5f", None, "healthy_start"),
    ("held joint taken for a dead encoder", "sensor_guard.cpp", "if (m.held_axes & axis_bit(i)) {", "if (false) {", None, "regressions held-encoder"),
    ("dead encoder taken for a held joint", "sensor_guard.cpp", "!(m.near_stop_axes & axis_bit(i)) &&", "!((m.near_stop_axes | m.held_axes) & axis_bit(i)) &&", None, "regressions held-encoder"),
    ("follow excuses a stuck count in a move", "sensor_guard.cpp", "fabsf(m.yaw_target_rad - f.yaw_target_rad) < 0.1f", "true", None, "regressions stuck-encoder"),
    ("stop lost behind another command", "pointing.cpp", "if (command.mode == Mode::HOLD && command.source", "if (false && command.source", None, "regressions stop-queue"),
    ("refused takeover renews the lease", "controller.cpp", "pointing_->frame_result && command.source == lease_source_", "pointing_->frame_result", None, "defects lease"),
    ("small opposed demand ignored before proof", "monitor.cpp", "load < STARTUP_OPPOSED_DEMAND || (small && proven_)", "small", None, "reversed"),
    ("refused clear disturbs flight", "pointing.cpp", "    if (!controller_.clear_fault()) {", "    stabiliser_.clear_faults();\n    if (!controller_.clear_fault()) {", None, "defects clear"),
    ("heading lost in a knock", "stabiliser.cpp", "returning_ = !config_.stock_heading;", "returning_ = false;", None, "regressions knock-heading"),
    ("heading aid trusts an old message", "vehicle_aid.cpp", "if (!current) {", "if (false) {", None, "pointing_cases"),
    ("sideways force taken for gravity", "estimator.cpp", "} else if (tilted || fabsf(over) > EXCESS) {", "} else if (false) {", None, "estimator_cases"),
    ("long turn forgets the horizon", "estimator.cpp", "coast_ms_ >= COAST_MAX_MS && !accelerating_ && !unsure_", "coast_ms_ >= COAST_MAX_MS", None, "estimator_cases"),
    ("start-up in acceleration is sure", "estimator.cpp", "const bool sure = stock_ ||", "const bool sure = true ||", None, "estimator_cases"),
    ("never sure on a scaled accelerometer", "estimator.cpp", "if (still_ms_ >= STILL_MS &&", "if (false &&", None, "estimator_cases"),
    ("any pause in flight is fatal", "controller.cpp", "profile_.timing == Timing_Rule::BENCH || elapsed_us", "true || elapsed_us", None, "pointing_cases"),
    ("bench allows a pause", "controller.cpp", "profile_.timing == Timing_Rule::BENCH || elapsed_us", "elapsed_us", None, "pointing_cases"),
    ("pauses never add up", "controller.cpp", "if (lost_us_ > FLIGHT_LOST_MAX_US) {", "if (false) {", None, "pointing_cases"),
    ("drives on right after a pause", "controller.cpp", "pause_left_us_ = FLIGHT_GOOD_US;", "pause_left_us_ = 0;", None, "pointing_cases"),
    ("free yaw with a dead encoder turns on", "stabiliser.cpp", "guard_.yaw_adrift() ? 0.0f", "false ? 0.0f", None, "regressions held-yaw-encoder"),
    ("heading counts turns", "stabiliser.cpp", "goal_heading_ = wrap_turns(goal.yaw_rad)", "goal_heading_ = goal.yaw_rad + 20.0f", None, "defects turns"),
)


def stabiliser(evidence):
    evidence.report.update(profile="synthetic plants, sim/gimbal_plant.h", algorithm="stabiliser, stock 0.4.9 gains")
    gxx = evidence.tool("g++")
    out = evidence.directory
    workers = ThreadPoolExecutor(int(os.environ.get("GIMBAL_JOBS", "4")))

    def link(name, flags, sources, mcu=MCU):
        target = out / name
        core = [mcu / "core" / f"{unit}.cpp" for unit in CORE]
        strict = [*build.CXX_FLAGS, *build.WARNINGS]
        objects = []
        for source in core:
            objects.append(out / f"{name}-{source.stem}.o")
            evidence.run([gxx, *strict, *flags, "-c", source, "-o", objects[-1]])
        tail = [mcu / path for path in ("sim/gimbal_plant.cpp", *sources)]
        evidence.run([gxx, "-std=gnu++17", "-Wall", "-Wextra", "-Werror", *flags, *objects, *tail, "-lm", "-o", target])
        return target

    def link_chain(name, flags, mcu, strict=True):
        """Links, controller, stabiliser and plant in one program."""
        place = out / f"{name}.d"
        place.mkdir()
        gcc = evidence.tool("gcc")
        objects = [place / "axis_pid.o"]
        evidence.run([gcc, "-std=c11", *flags, "-c", mcu / "axis_pid.c", "-o", objects[0]])
        checked = [mcu / "core" / f"{unit}.cpp" for unit in (*CORE, *CHAIN)] + [mcu / "boards/sim_a8_voltage/profile.cpp"]
        others = [*sorted((mcu / "protocols").glob("*.cpp")), mcu / "sim/gimbal_plant.cpp", mcu / "tests/test_pointing.cpp"]
        for source in [*checked, *others]:
            objects.append(place / f"{source.parent.name}-{source.stem}.o")
            warnings = [*build.CXX_FLAGS, *build.WARNINGS] if strict and source in checked else ["-std=gnu++17", "-Wall", "-Wextra"]
            evidence.run([gxx, *warnings, *flags, VOLTAGE, "-I", MCU.parent / "include", "-c", source, "-o", objects[-1]])
        evidence.run([gxx, *flags, *objects, "-lm", "-o", out / name])
        return out / name

    def link_review(name, mcu, target):
        evidence.run(["env", f"MCU={mcu}", "sh", MCU / "review/build.sh", mcu / f"review/{name}.cpp", target])
        return target

    def review(program):
        name, *options = program.split()
        return evidence.run([link_review(name, MCU, out / f"review-{name}"), *options], check=False)

    found = {path.name for path in (MCU / "review").iterdir() if path.is_file()}
    left_out = sorted(found - REVIEW_OTHERS - {f"{name}.cpp" for name in REVIEW_PROGRAMS})
    evidence.check("STAB-REVIEW", "every review program is run", not left_out, [], left_out)

    shared = ["-O2", "-fPIC", "-shared"]
    reviews = {program: workers.submit(review, program) for program in REVIEW}
    jobs = {mode: workers.submit(link, f"test-{mode}", flags, ["tests/test_stabiliser.cpp"])
            for mode, flags in build.HOST_MODES.items()}
    chain_jobs = {mode: workers.submit(link_chain, f"pointing-{mode}", flags, MCU) for mode, flags in build.HOST_MODES.items()}
    sweep_job = workers.submit(link, "sweep", ["-O2"], ["tests/sweep_stabiliser.cpp"])
    library_job = workers.submit(link, "stabiliser.so", shared, ["tests/stabiliser_abi.cpp"])

    def mutate(index, mutation):
        _, name, old, new, scenario, case = mutation
        copy = out / f"mutation-{index}"
        shutil.copytree(MCU, copy, ignore=shutil.ignore_patterns("__pycache__"))
        path = copy / "core" / name
        text = path.read_text()
        if text.count(old) != 1:
            raise RuntimeError(f"mutation text not found once: {mutation[0]}")
        path.write_text(text.replace(old, new))
        # Warnings are not the subject here, so the edited copy is built without them.
        everything = [copy / "core" / f"{unit}.cpp" for unit in CORE] + [copy / "sim/gimbal_plant.cpp"]
        built = {}
        if case and case.split()[0] in REVIEW_PROGRAMS:
            return {"test": link_review(case.split()[0], copy, copy / "test")}
        if case in POINTING_CASES:
            return {"test": link_chain(f"mutant-{index}", ["-O2"], copy, strict=False)}
        for kind, flags, source in (("library", shared, "stabiliser_abi.cpp"), ("test", ["-O2"], "test_stabiliser.cpp")):
            if (scenario if kind == "library" else case) is None:
                continue
            built[kind] = copy / kind
            evidence.run([gxx, "-std=gnu++17", *flags, *everything, copy / "tests" / source, "-lm", "-o", built[kind]])
        return built

    mutants = [workers.submit(mutate, i, m) for i, m in enumerate(MUTATIONS)]

    # Unit and closed-loop cases in both builds.
    runs = {(mode, case): workers.submit(lambda m, c: evidence.run([jobs[m].result(), c], check=False, **SANITIZER), mode, case)
            for mode in jobs for case in CASES}
    runs.update({(mode, case): workers.submit(lambda m, c: evidence.run([chain_jobs[m].result(), c], check=False, **SANITIZER), mode, case)
                 for mode in chain_jobs for case in POINTING_CASES})
    replay_ready = REPLAY_PYTHON.is_file() and (EVIDENCE / "claude-control/replay.py").is_file()

    def compare(library, scenario, *options):
        done = evidence.run([REPLAY_PYTHON, "-B", MCU / "tests/compare_stock.py", library, scenario, *options], check=False)
        lines = done.stdout.strip().splitlines()
        if done.returncode or not lines:
            raise RuntimeError(f"comparison {scenario} did not finish: {done.stderr[-400:]}")
        return json.loads(lines[-1])

    compared, mutant_runs = {}, {}
    arm_job = workers.submit(arm, evidence, replay_ready)
    if replay_ready:
        compared = {(s, o): workers.submit(compare, library_job.result(), s, *o) for s in SCENARIOS for o in ((), ("--inverted",))}
    for (mode, case), job in runs.items():
        done = job.result()
        found = evidence.collect(done.stdout, mode)
        evidence.check("STAB-BUILD", f"{mode}/{case} exit status with checks", done.returncode == 0 and found > 0, 0, done.returncode)

    for program, job in reviews.items():
        done = job.result()
        failed = [line for line in done.stdout.splitlines() if line.startswith("FAIL")]
        evidence.check("STAB-REVIEW", f"{program}: {done.stdout.count('pass ')} checks", done.returncode == 0 and "pass " in done.stdout and not failed,
                       [], failed or done.returncode)

    # Random plants in the declared range.
    sweep = sweep_job.result()
    parts = [workers.submit(evidence.run, [sweep, first, 10], check=False) for first in range(0, 120, 10)]
    plants = [json.loads(line) for part in parts for line in part.result().stdout.splitlines()]
    evidence.check("STAB-SWEEP", "synthetic plants in the declared range", len(plants) == 120 and all(p["pass"] for p in plants),
                   120, sum(p["pass"] for p in plants))
    chain = chain_jobs["optimized"].result()
    parts = [workers.submit(evidence.run, [chain, "sweep", first, 8], check=False) for first in range(0, 40, 8)]
    plants = [json.loads(line) for part in parts for line in part.result().stdout.splitlines()]
    evidence.check("STAB-SWEEP", "the whole chain on synthetic plants in the declared range",
                   len(plants) == 40 and all(p["pass"] for p in plants), 40, sum(p["pass"] for p in plants))
    for axis, (low, high) in DECLARED.items():
        for delay in (0, 1, 2):
            bottom, top = stabiliser_margins.window(axis, delay)
            evidence.check("STAB-MARGIN", f"{axis} linear loop, {delay} extra ticks of delay, 1.9 dB inside the stable window",
                           bottom * 1.244 < low and high * 1.244 < top, f"{low} to {high}", f"{bottom:.1f} to {top:.0f}")

    arm_job.result()

    for (name, *_, scenario, case), job in zip(MUTATIONS, mutants):
        if scenario and replay_ready:
            mutant_runs[name] = workers.submit(compare, job.result()["library"], scenario)
    for (name, *_, scenario, case), job in zip(MUTATIONS, mutants):
        built = job.result()
        if case:
            words = case.split()
            reviewed = words[0] in REVIEW_PROGRAMS
            done = evidence.run([built["test"], *(words[1:] if reviewed else words)], check=False)
            evidence.check("STAB-NEGATIVE", f"{name} fails the {case} tests", done.returncode == 1 and ("FAIL" if reviewed else '"fail"') in done.stdout, 1, done.returncode)
    for name, job in mutant_runs.items():
        evidence.check("STAB-NEGATIVE", f"{name} differs from stock", not job.result()["pass"])

    if not replay_ready:
        raise Blocked(f"stock comparison not run: needs {EVIDENCE} and {REPLAY_PYTHON}")
    for (scenario, options), job in compared.items():
        result = job.result()
        stored = ", stored integral only" if result["stored_integral_only"] else ""
        evidence.check("STAB-STOCK", f"{scenario} {result['mount']}, {result['ticks']} ticks{stored}", result["pass"],
                       observed={k: result[k] for k in ("worst", "over_tolerance", "state_mismatches", "twin_state_ticks", "first_over")}
                       if not result["pass"] else True)
    abi = out / "review-abi.so"
    evidence.run(["sh", MCU / "review/build.sh", MCU / "review/abi.cpp", abi, "-fPIC", "-shared", MCU / "drivers/commutation.cpp"])
    signs = evidence.run([REPLAY_PYTHON, "-B", MCU / "review/stock_signs.py", abi], check=False)
    evidence.check("STAB-STOCK", "commutation equals stock", signs.returncode == 0 and " vectors, 0 differ" in signs.stdout, 0, signs.returncode)
    randoms = {kind: workers.submit(evidence.run, [REPLAY_PYTHON, "-B", MCU / "review/stock_random.py", abi, kind, "1", "15"], check=False)
               for kind in STOCK_RANDOM}
    for kind, job in randoms.items():
        done = job.result()
        seen = json.loads(done.stdout.splitlines()[-1]) if done.returncode == 0 else {"stopped": "crashed", "worst": {}}
        worst = {key: seen["worst"].get(key, [99])[0] for key in ("att_deg", "q_less_int", "int_law", "target_deg")}
        evidence.check("STAB-STOCK", f"random {kind} flight", seen["stopped"] is None and worst["att_deg"] < 0.02 and
                       worst["q_less_int"] < 0.05 and worst["int_law"] < 1e-5 and worst["target_deg"] < 0.005, "as stock", worst)
    results = [job.result() for job in compared.values()]
    worst = {key: max(r["worst"][key][0] for r in results) for key in results[0]["worst"]}
    seen = sorted({int(s) for r in results for s in r["stock_states"]})
    evidence.check("STAB-STOCK", "states 0, 1, 2 and 4 all compared", seen == [0, 1, 2, 4], [0, 1, 2, 4], seen)
    (out / "stock.json").write_text(json.dumps(results, indent=1))
    print("worst difference from stock:", json.dumps(worst))


def arm(evidence, can_count):
    out = evidence.directory / "arm"
    out.mkdir()
    gxx = build.arm_tool(evidence, "g++")
    objects = []
    evidence.run([build.arm_tool(evidence, "gcc"), "-std=c11", *build.ARM_FLAGS, "-c", MCU / "axis_pid.c", "-o", out / "axis_pid.o"])
    objects.append(out / "axis_pid.o")
    for source in [*(MCU / "core" / f"{unit}.cpp" for unit in (*CORE, *CHAIN)), MCU / "boards/sim_a8_voltage/profile.cpp", MCU / "tests/stabiliser_fixture.cpp"]:
        objects.append(out / f"{source.parent.name}-{source.stem}.o")
        evidence.run([gxx, *build.CXX_FLAGS, *build.WARNINGS, *build.ARM_FLAGS, "-O2", VOLTAGE, "-c", source, "-o", objects[-1]])
    undefined = {line.split()[-1] for obj in objects[:-1]
                 for line in evidence.run([build.arm_tool(evidence, "nm"), "-u", obj]).stdout.splitlines()}
    extra = sorted(name for name in undefined if not ALLOWED_UNDEFINED.fullmatch(name))
    evidence.check("STAB-PORTABLE", "core needs only single precision maths and memory copies", not extra, [], extra)
    elf = out / "stabiliser.elf"
    evidence.run([gxx, *build.ARM_FLAGS, "-nostartfiles", "--specs=nosys.specs", "--specs=nano.specs", "-Wl,--gc-sections",
                  "-Wl,-n", "-T", MCU / "tests/link_fixture.ld", *objects, "-lm", "-o", elf])
    size = evidence.run([build.arm_tool(evidence, "size"), elf]).stdout.splitlines()[1].split()
    evidence.report["resources"].append({"flash_bytes": int(size[0]) + int(size[1]), "ram_bytes": int(size[1]) + int(size[2])})
    if can_count:
        done = evidence.run([REPLAY_PYTHON, "-B", MCU / "tests/count_instructions.py", elf, build.ARM + "objdump"])
        cost = json.loads(done.stdout)
        evidence.report["resources"].append(cost)
        done = evidence.run([REPLAY_PYTHON, "-B", MCU / "review/timing.py", elf, build.ARM + "objdump"])
        cost["worst_us_by_phase"] = {line.split(", ")[1].split(":")[0]: json.loads(line.split(": ")[1])
                                     for line in done.stdout.splitlines() if line.startswith("worst us by")}
        slowest = max(max(phases) for phases in cost["worst_us_by_phase"].values())
        evidence.check("STAB-TIME", "estimated worst tick at 144 MHz with flash wait states, us",
                       slowest <= TICK_BUDGET_US, TICK_BUDGET_US, slowest)
        print("cost:", json.dumps({**cost, "flash_bytes": int(size[0]) + int(size[1]), "ram_bytes": int(size[1]) + int(size[2])}))


if __name__ == "__main__":
    sys.exit(run_task("stabiliser", ("STAB-KINEMATICS", "STAB-RATES", "STAB-IMU", "STAB-ESTIMATOR", "STAB-AIDING",
                                     "STAB-MODES", "STAB-FALSE-TRIP", "STAB-FAULT", "STAB-LIMIT", "STAB-BUILD", "STAB-SWEEP",
                                     "STAB-MARGIN", "STAB-NEGATIVE", "STAB-PORTABLE", "STAB-STOCK", "STAB-TIME", "STAB-REVIEW", "POINT-RI-02", "POINT-FRAME",
                                     "POINT-REFUSE", "POINT-LOSS", "POINT-LIMIT"), stabiliser))
