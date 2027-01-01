"""Host compiles for the review tests. They share the core's flags but not its evidence code."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import subprocess

JOBS = int(os.environ.get("GIMBAL_JOBS", "4"))  # other work shares this machine
MCU = Path(__file__).resolve().parents[2]
REVIEW = Path(__file__).resolve().parent
OUT = MCU.parent / "build/gimbal_mcu/review"
SANITIZED = ["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
BOARD = {"pid_min": "sim_a8", "servo_min": "sim_two_axis", "pid_voltage": "sim_a8_voltage"}


CONTROLLER = ("controller", "profile", "trajectory", "monitor")
STABILISER = ("estimator", "imu", "kinematics", "pointing", "sensor_guard", "stabiliser", "vehicle_aid")


def build(name, sources, algorithm, flags, mcu=MCU, out=OUT, quiet=False, core=CONTROLLER):
    """Returns the target, or None when quiet and the source does not compile."""
    work = Path(out) / f"{name}-{algorithm}"
    work.mkdir(parents=True, exist_ok=True)
    files = [mcu / "core" / f"{stem}.cpp" for stem in (*core, algorithm)]
    files += [mcu / "boards" / BOARD[algorithm] / "profile.cpp", mcu / "hal/actuator_group.cpp", *map(Path, sources)]
    if algorithm != "servo_min":
        files.append(mcu / "axis_pid.c")

    def one(source):
        target = work / f"{source.parent.name}_{source.stem}.o"
        language = ["gcc", "-std=c11"] if source.suffix == ".c" else [
            "g++", "-std=gnu++17", "-fno-exceptions", "-fno-rtti", "-fno-math-errno", f"-DGIMBAL_ALGORITHM_{algorithm.upper()}"]
        subprocess.run([*language, "-Wall", "-Wextra", *flags, "-c", source, "-o", target], check=True,
                       capture_output=quiet)
        return target
    try:
        with ThreadPoolExecutor(JOBS) as pool:
            objects = list(pool.map(one, files))
        target = work / name
        subprocess.run(["g++", *flags, *objects, "-lm", "-o", target], check=True, capture_output=quiet)
    except subprocess.CalledProcessError:
        if quiet:
            return None
        raise
    return target
