"""Offline SIYI diagnostic gate. Run from the repository root via tools/dev.mk."""
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import sys
import traceback
import xml.etree.ElementTree as ET

from memory import PROFILE, inspect_elf

HERE = Path(__file__).resolve().parent
MCU = HERE.parents[1]
ROOT = MCU.parent
BUILD = ROOT / "build/gimbal_mcu"
BOARD = MCU / "boards/siyi_a8_diag"
ARM = "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-"
ARGV = ["make", "-f", "tools/dev.mk", "gimbal-mcu-renode-test"]
CASES = [
    ("cold_and_warm_boot", "two cold boots and one warm reset, clean epochs"),
    ("thousand_interrupts", "1000 consecutive ticks and SysTick exceptions after startup"),
    ("every_uart_split", "one exact fixed pose response at completion, every split"),
    ("uart_recovery", "one CRC, timeout, destination and overflow error, then one reply"),
    ("sample_age_boundary", "2000 us accepted, 2001 us latches stale fault"),
    ("missed_deadline", "one delayed tick, timing fault, clear, CHECKS then READY"),
    ("permanent_inhibit", "16 rejected motion requests across fault, clear and reset"),
    ("negative_controls", "eight zero writes detected and one-byte flash overrun rejected"),
]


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
    files = [ROOT / "tools/dev.mk", MCU / "axis_pid.c", MCU / "axis_pid.h"]
    for directory in (BOARD, HERE, MCU / "core", MCU / "hal"):
        files.extend(p for p in directory.rglob("*") if p.is_file() and "__pycache__" not in p.parts)
    hashes = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in sorted(files)}
    return dict(revision=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT,
                                                  text=True).strip(),
                sha256=hashlib.sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest(),
                files=hashes)


def execute(work, report, log):
    scratch = work / "tmp"
    scratch.mkdir()
    env = dict(os.environ, HOME=str(scratch), TMPDIR=str(scratch), XDG_CONFIG_HOME=str(scratch),
               XDG_CACHE_HOME=str(scratch), DOTNET_CLI_HOME=str(scratch), LC_ALL="C",
               DIAG_WORK=str(work), PYTHONDONTWRITEBYTECODE="1")

    def run(*args, timeout=60, check=True):
        cmd = list(map(str, args))
        print("$", shlex.join(cmd), file=log, flush=True)
        proc = subprocess.run(cmd, cwd=work, env=env, text=True, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=timeout)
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
    cpp = ["-std=gnu++17", "-fno-exceptions", "-fno-rtti"]
    tool("gcc", *flags, "-std=c11", "-c", MCU / "axis_pid.c", "-o", "axis_pid.o")
    for unit in ("startup", "uart"):
        tool("g++", *flags, *cpp, "-c", BOARD / (unit + ".cpp"), "-o", unit + ".o")
    tool("g++", *flags, *cpp, "-nostdlib", "-T", BOARD / "diagnostic.ld", "-Wl,-Map,diag.map",
         "startup.o", "uart.o", "axis_pid.o", "-lc", "-lgcc", "-o", "diag.elf")
    algorithm, usage = inspect_elf(work, tool)
    report["resources"].update(usage)
    report["algorithm"] = algorithm
    report["elf_sha256"] = hashlib.sha256((work / "diag.elf").read_bytes()).hexdigest()
    if "stub" in algorithm.lower():
        if not report["blockers"]:
            report["blockers"].append("Stub controller in use.")
    elif "Gimbal::Controller::step" not in tool("nm", "-C", "diag.elf"):
        report["blockers"].append("Cannot verify linked Gimbal::Controller::step")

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
    run("gcc", *host, "-std=c11", "-c", MCU / "axis_pid.c", "-o", "host_pid.o")
    run("g++", *host, *cpp, HERE / "host_test.cpp", "host_pid.o", "-o", "host_test")
    host_check = run("./host_test", check=False)
    report["host_sanitizers_exit"] = host_check.returncode
    if host_check.returncode:
        report["first_failure"] = dict(case="host sanitizers", expected=0,
                                       observed=host_check.returncode)

    header = dict(schema_version=1, profile=PROFILE["profile"], configuration=PROFILE,
                  algorithm=algorithm, initial_state="BOOT", seed=None,
                  initial_sp=usage["initial_sp"], reset_vector=usage["reset_vector"],
                  axis_order=["roll", "pitch", "yaw"], command_encoding="A8 v2 UART hex",
                  payload="fixed zero pose and rate", result_blockers=report["blockers"])
    (work / "header.json").write_text(json.dumps(header, indent=2))
    (work / "poison.bin").write_bytes(b"\xa5" * PROFILE["memory"]["ram"]["bytes"])
    suite = ("BLOCKED " if report["blockers"] else "") + "Diagnostic checks " + algorithm
    robot = run(python, "-B", "-m", "robot", "--console", "none", "--log", "NONE",
                "--report", "NONE", "--name", suite,
                HERE / "diagnostics.robot", check=False, timeout=8 * 60 + 15)
    collected = ET.parse(work / "output.xml").findall(".//test")
    ids = [t.get("name") for t in collected]
    for item in report["checks"]:
        path = work / (item["name"] + ".json")
        if path.is_file():
            item.update(json.loads(path.read_text()))
        if (ids.count(item["id"]) != 1 or
                collected[ids.index(item["id"])].find("status").get("status") != "PASS" or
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
    if robot.returncode or len(ids) != len(CASES) or report["first_failure"]:
        raise RuntimeError(f"Robot exit {robot.returncode}, collected {ids}")


def main():
    run_id = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    work = BUILD / run_id / "6"
    work.mkdir(parents=True)
    checks = [dict(id=f"RN-{i:02}", name=name, status="blocked", tolerance=0,
                   expected=expected, observed={}, artifacts=[])
              for i, (name, expected) in enumerate(CASES, 1)]
    report = dict(schema_version=1, task_id=6, result="blocked", argv=ARGV,
                  runner_argv=[sys.executable, *sys.argv], source=None,
                  tools=dict(python=platform.python_version()), backend="Renode Cortex-M4",
                  profile=PROFILE["profile"], configuration=PROFILE, algorithm=None,
                  config_sha256=hashlib.sha256((HERE / "platform.json").read_bytes()).hexdigest(),
                  seed=None, checks=checks, blockers=[], first_failure=None, replay_argv=ARGV,
                  resources=dict(provenance="synthetic ELF/map only", limits=PROFILE["memory"],
                                 physical_timing="unverified", physical_stack="unverified",
                                 hardware_fidelity="unverified", max_tick_us=None))
    with (work / "test.log").open("w") as log:
        try:
            report["source"] = fingerprint()
            if "Temporary_Controller_Stub" in (BOARD / "controller_adapter.h").read_text():
                report["blockers"].append("Temporary_Controller_Stub in use. Portable Gimbal::Controller pending.")
            execute(work, report, log)
        except (Blocked, FileNotFoundError) as exc:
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
                report["first_failure"] = dict(case="prerequisites", expected="real controller and tools",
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
