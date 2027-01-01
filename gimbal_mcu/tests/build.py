"""Compile the controller for the host and for a Cortex-M4F with the same sources."""
import os
from pathlib import Path

from .evidence import ROOT, Blocked

MCU = ROOT / "gimbal_mcu"
ARM = os.environ.get("GIMBAL_ARM_PREFIX", "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-")
WARNINGS = ["-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-Wdouble-promotion"]
CXX_FLAGS = ["-std=gnu++17", "-fno-exceptions", "-fno-rtti", "-fno-math-errno", "-Wold-style-cast", "-Wswitch-enum"]
HOST_MODES = {
    "sanitized": ["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
    "optimized": ["-O2"],
}
ARM_FLAGS = ["-mcpu=cortex-m4", "-mthumb", "-mfpu=fpv4-sp-d16", "-mfloat-abi=hard", "-Os", "-g",
             "-ffreestanding", "-ffunction-sections", "-fdata-sections", "-fcallgraph-info=su"]
BOARD = {"pid_min": "sim_a8", "servo_min": "sim_two_axis", "pid_voltage": "sim_a8_voltage"}


def core_sources(algorithm, mcu=MCU):
    """Only the selected algorithm is ever given to the compiler."""
    sources = [mcu / "core" / name for name in ("controller.cpp", "profile.cpp", "trajectory.cpp", "monitor.cpp", f"{algorithm}.cpp")]
    sources.append(mcu / "boards" / BOARD[algorithm] / "profile.cpp")
    if algorithm != "servo_min":
        sources.append(mcu / "axis_pid.c")
    return sources


def compile_objects(evidence, sources, algorithm, output, cc, cxx, flags):
    output.mkdir(parents=True, exist_ok=True)
    objects = []
    for source in sources:
        if not Path(source).is_file():
            raise Blocked(f"missing source: {source}")
        target = output / f"{Path(source).parent.name}_{Path(source).stem}.o"
        language = [cc, "-std=c11"] if Path(source).suffix == ".c" else [
            cxx, *CXX_FLAGS, f"-DGIMBAL_ALGORITHM_{algorithm.upper()}"]
        evidence.run([*language, *WARNINGS, *flags, "-c", source, "-o", target])
        objects.append(target)
    return objects


def host_program(evidence, name, sources, algorithm, mode, mcu=MCU, shared=False):
    output = evidence.directory / "objects" / f"{name}-{mode}"
    flags = HOST_MODES[mode] + (["-fPIC"] if shared else [])
    objects = compile_objects(evidence, [*core_sources(algorithm, mcu), *sources], algorithm, output,
                              evidence.tool("gcc"), evidence.tool("g++"), flags)
    target = evidence.directory / (f"{name}-{mode}" + (".so" if shared else ""))
    evidence.run([evidence.tool("g++"), *flags, *(["-shared"] if shared else []), *objects, "-lm", "-o", target])
    return target


def arm_tool(evidence, name):
    return evidence.tool(ARM + name)


def arm_image(evidence, algorithm, extra_sources=(), suffix=""):
    """Link the measurement fixture. Returns the ELF, its map and the call graphs."""
    output = evidence.directory / "objects" / f"arm-{algorithm}{suffix}"
    gxx = arm_tool(evidence, "g++")
    objects = compile_objects(evidence, [*core_sources(algorithm), MCU / "tests/link_fixture.cpp", *extra_sources],
                              algorithm, output, arm_tool(evidence, "gcc"), gxx, ARM_FLAGS)
    elf = evidence.directory / f"{algorithm}{suffix}.elf"
    link_map = elf.with_suffix(".map")
    keep = ["-Wl,-u,axis_pid_step"] if extra_sources else []
    evidence.run([gxx, *ARM_FLAGS, "-nostartfiles", "--specs=nosys.specs", "--specs=nano.specs", "-Wl,--gc-sections",
                  "-Wl,-n", *keep, f"-Wl,-Map={link_map}", "-T", MCU / "tests/link_fixture.ld", *objects, "-o", elf])
    return elf, link_map, [path.with_suffix(".ci") for path in objects]
