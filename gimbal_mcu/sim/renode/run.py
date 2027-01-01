"""Offline Renode gates, task 6 or 7. Run from the repository root via tools/dev.mk."""
from concurrent.futures import ThreadPoolExecutor
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys
import traceback
import xml.etree.ElementTree as ET

from memory import PLANT, PROFILE, STACK_MARGIN, inspect_elf

HERE = Path(__file__).resolve().parent
MCU = HERE.parents[1]
ROOT = MCU.parent
BUILD = ROOT / "build/gimbal_mcu"
ARM = os.environ.get("GIMBAL_ARM_PREFIX", "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-")
BOARDS = MCU / "boards"
BOOT = BOARDS / "renode_cortex_m"
CORE = [MCU / "core/controller.cpp", MCU / "core/profile.cpp", MCU / "core/trajectory.cpp",
        MCU / "core/monitor.cpp", MCU / "core/pid_min.cpp", MCU / "axis_pid.c"]
CPP = ["-std=gnu++17", "-fno-exceptions", "-fno-rtti", "-fno-math-errno", "-DGIMBAL_ALGORITHM_PID_MIN"]
DIAG = [BOARDS / "siyi_a8_diag" / name for name in ("main.cpp", "uart.cpp", "profile.cpp")]
SIM = [BOARDS / "sim_a8_renode/main.cpp", BOARDS / "sim_a8/profile.cpp"]
TASKS = {
    6: dict(target="gimbal-mcu-renode-test", suite="diagnostics.robot", image="diag", sources=DIAG, machine=PROFILE,
            first=1, timeout=255, cases=[
                ("cold_and_warm_boot", "two cold boots and one warm reset over scribbled RAM, clean epochs"),
                ("thousand_interrupts", "1000 consecutive ticks and SysTick exceptions after startup"),
                ("every_uart_split", "one exact fixed pose response at completion, every split"),
                ("uart_recovery", "one CRC, timeout, destination and overflow error, then one reply"),
                ("sample_age_boundary", "2000 us accepted, 2001 us latches stale fault"),
                ("missed_deadline", "one delayed tick, timing fault, clear, checks repeated, disarmed"),
                ("permanent_inhibit", "16 rejected motion requests across fault, clear and reset"),
                ("negative_controls", "writes, armed image, wrong images and one-byte flash overrun rejected"),
            ]),
    7: dict(target="gimbal-mcu-renode-plant-test", suite="plant.robot", image="plant", sources=SIM, machine=PLANT,
            first=9, timeout=620, cases=[
                ("deterministic_replay", "identical repeated traces, native replay within tolerance at every tick"),
                ("tracking_and_expiry", "overshoot <=15%, final error <=0.5 deg, exact expiry ticks, reversed axis inhibited"),
                ("corrupt_exchanges", "each bad exchange named at its tick with no plant step"),
            ]),
}
# Deliberately broken images, made from each board's main.cpp. An edit must match exactly once.
MUTANTS = {
    6: {"mutant-arm": ("if (link.poll(tick.now_us)) {",
                       "const bool clear = link.poll(tick.now_us);\n"
                       "        if (link.opcode == 0xf0) { controller.arm(Gimbal::Source::DIAGNOSTIC); }\n"
                       "        if (clear) {"),
        "mutant-write": ("Inhibited_Drive::apply(requested);",
                         "*reinterpret_cast<volatile uint32_t *>(0x50000000) = 0;")},
    # Tick 200 is AT in plant_scenarios.py.
    7: {"mutant-twice": ("        send(out);", "        send(out);\n        if (out.tick == 200) { send(out); }"),
        "mutant-partial": ("i < sizeof(words) / 4; i++", "i + (response.tick == 200) < sizeof(words) / 4; i++")},
}


class Blocked(Exception):
    pass


def locate_renode():
    command = os.environ.get("RENODE") or shutil.which("renode")
    if command:
        return shutil.which(command)
    cache = Path.home() / ".cache/ardupilot/renode"
    selection = cache / "selected.json"
    if selection.is_file():
        selected = json.loads(selection.read_text())
        return shutil.which(cache / selected["install"] / selected["executable"])
    return None


def fingerprint():
    files = [ROOT / "tools/dev.mk", ROOT / "sitl/gimbal_sim.py", ROOT / "sitl/target_properties.py", MCU / "simulation.py", MCU / "axis_pid.c", MCU / "axis_pid.h"]
    for directory in (BOARDS, HERE.parent, MCU / "core", MCU / "hal"):
        files.extend(p for p in directory.rglob("*") if p.is_file() and "__pycache__" not in p.parts)
    hashes = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in sorted(files)}
    return dict(revision=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT,
                                                  text=True).strip(),
                sha256=hashlib.sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest(),
                files=hashes)


def execute(task, work, report, log):
    spec = TASKS[task]
    scratch = work / "tmp"
    scratch.mkdir()
    env = dict(os.environ, HOME=str(scratch), TMPDIR=str(scratch), XDG_CONFIG_HOME=str(scratch),
               XDG_CACHE_HOME=str(scratch), DOTNET_CLI_HOME=str(scratch), LC_ALL="C",
               DIAG_WORK=str(work), PYTHONDONTWRITEBYTECODE="1", PYTHONPATH=str(ROOT),
               GIMBAL_CONTROLLER_LIB=str(work / "controller_sim_a8.so"))

    def run(*args, timeout=60, check=True):
        cmd = list(map(str, args))
        print("$", shlex.join(cmd), file=log, flush=True)
        try:
            proc = subprocess.run(cmd, cwd=work, env=env, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, timeout=timeout)
        except FileNotFoundError as exc:
            raise Blocked(f"missing tool: {exc.filename}") from exc
        print(proc.stdout, file=log, flush=True)
        if check:
            proc.check_returncode()
        return proc

    def tool(name, *args):
        return run(ARM + name, *args).stdout

    versions = report["tools"]
    for name in ("gcc", "g++", "objcopy", "nm", "readelf", "objdump"):
        versions[ARM + name] = tool(name, "--version").splitlines()[0]
    flags = ["-mcpu=cortex-m4", "-mthumb", "-mfloat-abi=soft", "-Os", "-g", "-ffreestanding",
             "-Wall", "-Wextra", "-Werror"]

    def build(name, sources):
        objects = []
        for source in sources:
            target = f"{source.parent.name}_{source.stem}.o"
            if source.suffix == ".c":
                tool("gcc", *flags, "-std=c11", "-c", source, "-o", target)
            else:
                # Mutants are compiled from the work directory with the board's relative includes.
                tool("g++", *flags, *CPP, "-iquote", spec["sources"][0].parent, "-c", source, "-o", target)
            objects.append(target)
        tool("g++", *flags, "-nostdlib", "-T", BOOT / "image.ld", f"-Wl,-Map,{name}.map",
             *objects, "-lm", "-lc", "-lgcc", "-o", name + ".elf")

    build(spec["image"], [BOOT / "boot.cpp", *spec["sources"], *CORE])
    algorithm, usage = inspect_elf(work, tool, spec["image"], spec["machine"])
    report["resources"].update(usage)
    report["algorithm"] = algorithm
    report["elf_sha256"] = hashlib.sha256((work / (spec["image"] + ".elf")).read_bytes()).hexdigest()
    main_source, *others = spec["sources"]
    original = main_source.read_text()
    for name, (old, new) in MUTANTS[task].items():
        if original.count(old) != 1:
            raise RuntimeError(f"{name} no longer applies to {main_source}")
        (work / (name + ".cpp")).write_text(original.replace(old, new))
        build(name, [BOOT / "boot.cpp", work / (name + ".cpp"), *others, *CORE])

    renode = locate_renode()
    if not renode:
        raise Blocked("Renode missing. Set RENODE or install in the ArduPilot cache.")
    env["DIAG_RENODE"] = str(Path(renode).resolve())
    versions["renode"] = run(env["DIAG_RENODE"], "--version").stdout.strip()
    for python in (BUILD / "robot/bin/python", Path(sys.executable)):
        if python.is_file():
            probe = run(python, "-B", "-c", "import robot; print(robot.__version__)", check=False)
            if probe.returncode == 0:
                versions["Robot Framework"] = probe.stdout.strip()
                break
    else:
        raise Blocked("Robot Framework missing. Install robotframework in build/gimbal_mcu/robot.")

    # Keep the target optimized and instrument a separate host executable.
    host = ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", "-fno-omit-frame-pointer", "-no-pie"]
    for compiler in ("gcc", "g++"):
        versions[compiler] = run(compiler, "--version").stdout.splitlines()[0]
    if task == 6:
        run("gcc", *host, "-std=c11", "-c", MCU / "axis_pid.c", "-o", "host_pid.o")
        run("g++", *host, *CPP, HERE / "host_test.cpp", DIAG[2], *CORE[:-1], "host_pid.o", "-o", "host_test")
        host_check = run("./host_test", check=False)
        report["host_sanitizers_exit"] = host_check.returncode
        if host_check.returncode:
            report["first_failure"] = dict(case="host sanitizers", expected=0, observed=host_check.returncode)
    else:
        # The independent native side of RN-09, and the library the offline tuner needs.
        native = ["-O2", "-Wall", "-Wextra", "-Werror", "-fPIC"]
        run("gcc", *native, "-std=c11", "-c", MCU / "axis_pid.c", "-o", "native_pid.o")
        run("g++", *native, *CPP, "-shared", *CORE[:-1], BOARDS / "sim_a8/profile.cpp",
            MCU / "sim/controller_abi.cpp", "native_pid.o", "-lm", "-o", "controller_sim_a8.so")
        run("make", "-C", ROOT, "-f", "tools/dev.mk", "build/gimbal_mcu/axis_pid.so")

    header = dict(schema_version=1, profile=spec["machine"]["profile"], configuration=spec["machine"],
                  sections=usage["sections"], algorithm=algorithm, initial_state="BOOT", seed=None,
                  initial_sp=usage["initial_sp"], reset_vector=usage["reset_vector"],
                  axis_order=["roll", "pitch", "yaw"], command_encoding="A8 v2 UART hex",
                  payload="fixed zero pose and rate", result_blockers=report["blockers"])
    (work / "header.json").write_text(json.dumps(header, indent=2))
    (work / "poison.bin").write_bytes(b"\xa5" * PROFILE["memory"]["ram"]["bytes"])
    ids = [item["id"] for item in report["checks"]]

    def robot(name):
        return run(python, "-B", "-m", "robot", "--console", "none", "--log", "NONE", "--report", "NONE",
                   "--output", f"output-{name}.xml", "--test", name, HERE / spec["suite"], check=False,
                   timeout=spec["timeout"]).returncode

    # One Robot process per check. Each starts its own Renode processes.
    with ThreadPoolExecutor(len(ids)) as pool:
        codes = list(pool.map(robot, ids))
    run(python, "-B", "-m", "robot.rebot", "--log", "NONE", "--report", "NONE", "--output", "output.xml",
        "--name", f"{spec['machine']['profile']} {algorithm}",
        "--merge", *(f"output-{name}.xml" for name in ids), check=False)
    collected = ET.parse(work / "output.xml").findall(".//test")
    found = [t.get("name") for t in collected]
    for item in report["checks"]:
        path = work / (item["name"] + ".json")
        if path.is_file():
            item.update(json.loads(path.read_text()))
        if (found.count(item["id"]) != 1 or
                collected[found.index(item["id"])].find("status").get("status") != "PASS" or
                item["status"] != "pass" or not item["observed"]):
            item["status"] = "fail"
            item.setdefault("error", "missing, skipped or failed Robot check, see output.xml")
            if not report["first_failure"]:
                report["first_failure"] = dict(case=item["id"], expected=item["expected"],
                                               observed=item["error"])
    measurements = [m for item in report["checks"] for m in item["observed"].values()
                    if isinstance(m, dict) and "virtual_max_tick_us" in m]
    if measurements:
        report["resources"].update(virtual_max_tick_us=max(m["virtual_max_tick_us"] for m in measurements),
                                   virtual_overruns=sum(m["virtual_overruns"] for m in measurements),
                                   virtual_deadline_us=800)
    stack = [int(m[1]) for path in work.glob("*.log")
             for m in re.finditer(r"^STACK (\d+)", path.read_text(), re.M)]
    report["resources"].update(emulated_stack_max_bytes=max(stack, default=None),
                               stack_limit_bytes=PROFILE["memory"]["stack_bytes"] - STACK_MARGIN)
    if any(codes) or sorted(found) != sorted(ids) or report["first_failure"]:
        raise RuntimeError(f"Robot exits {codes}, collected {found}")


def main():
    task = int(sys.argv[1])
    spec = TASKS[task]
    argv = ["make", "-f", "tools/dev.mk", spec["target"]]
    run_id = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    work = BUILD / run_id / str(task)
    work.mkdir(parents=True)
    checks = [dict(id=f"RN-{i:02}", name=name, status="blocked", tolerance=0,
                   expected=expected, observed={}, artifacts=[])
              for i, (name, expected) in enumerate(spec["cases"], spec["first"])]
    report = dict(schema_version=1, task_id=task, result="blocked", argv=argv,
                  runner_argv=[sys.executable, *sys.argv], source=None,
                  tools=dict(python=platform.python_version()), backend="Renode Cortex-M4",
                  profile=spec["machine"]["profile"], configuration=dict(platform=PROFILE, machine=spec["machine"]), algorithm=None,
                  config_sha256=hashlib.sha256((HERE / "platform.json").read_bytes()).hexdigest(),
                  seed=None, checks=checks, blockers=[], first_failure=None, replay_argv=argv,
                  resources=dict(provenance="synthetic ELF/map only", limits=PROFILE["memory"],
                                 physical_timing="unverified", physical_stack="unverified",
                                 hardware_fidelity="unverified", max_tick_us=None))
    with (work / "test.log").open("w") as log:
        try:
            report["source"] = fingerprint()
            execute(task, work, report, log)
        except Blocked as exc:
            report["blockers"].append(str(exc))
            traceback.print_exc(file=log)
        except Exception as exc:
            if not report["first_failure"]:
                report["first_failure"] = dict(case="diagnostic suite", expected="complete",
                                               observed=str(exc))
            traceback.print_exc(file=log)
        if report["first_failure"]:
            report["result"] = "fail"
        if report["blockers"]:
            report["result"] = "blocked"
            if not report["first_failure"]:
                report["first_failure"] = dict(case="prerequisites", expected="tools",
                                               observed=report["blockers"])
        elif not report["first_failure"] and all(c["status"] == "pass" for c in checks):
            report.update(result="pass", replay_argv=None)
        (work / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"{report['profile']} {report['algorithm']}  result {report['result']}")
        for item in checks:
            line = f"{item['id']} {item['name']} {item['status']} {item.get('error', '')}"
            print(line, file=log)
            print(line)
        for reason in report["blockers"]:
            print(reason)
            print(reason, file=log)
        if report["first_failure"] and report["first_failure"]["case"] != "prerequisites":
            print(report["first_failure"])
        print("result", report["result"], file=log)
        print(f"result {report['result']}  {work.relative_to(ROOT)}/report.json")
    return 0 if report["result"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main())
