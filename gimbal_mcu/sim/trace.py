"""Record controller runs as newline-delimited JSON and replay them.

Replay feeds the recorded inputs to a fresh controller. It exits 0 when every output
is reproduced, including a recorded failure, and prints the first failing tick.

    python3 -m gimbal_mcu.sim.trace build/gimbal_mcu/<run>/closed-loop/<name>.ndjson
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import sys

from .controller import AXES, CAMERA, Command, Controller, Sample, Vector

PROFILE = Path(__file__).resolve().parents[1] / "boards/sim_a8/profile.cpp"
TRACKING_LIMIT_RAD = math.radians(10)  # observer's bound, not a controller fault
TOLERANCE = {"version": 1, "torque_nm": 1e-6, "setpoint_rad": 1e-6}


def pack(value):
    """JSON has no NaN or infinity, so tag them."""
    if isinstance(value, float) and not math.isfinite(value):
        return {"float": repr(value)}
    return value


def unpack(value):
    return float(value["float"]) if isinstance(value, dict) else value


def profile_hash():
    return hashlib.sha256(PROFILE.read_bytes()).hexdigest()


def observed(output, sample):
    tracking = sum(1 << axis for axis in range(3)
                   if abs(output.setpoint_rad[axis] - sample.angle_rad[axis]) <= TRACKING_LIMIT_RAD)
    return {"tracking_axes": tracking, "enabled_axes": output.enabled_axes, "state": output.state, "fault_bits": output.fault_bits,
            "command_result": output.command_result, "stop_reason": output.stop_reason,
            "torque_nm": [pack(axis.torque_nm) for axis in output.axis],
            "setpoint_rad": [pack(value) for value in output.setpoint_rad]}


class Recorder:
    def __init__(self, gains, seed):
        self.header = {"schema_version": 1, "profile": "sim_a8", "profile_sha256": profile_hash(),
                       "algorithm": "pid_min", "algorithm_version": 1, "seed": seed, "initial_state": "BOOT",
                       "axis_order": list(AXES), "gains": [list(axis) for axis in gains], "tolerance": TOLERANCE,
                       "tracking_limit_rad": TRACKING_LIMIT_RAD}
        self.ticks = []

    def add(self, now_us, events, sample, command, disturbance, output, expected):
        self.ticks.append({
            "tick": len(self.ticks), "now_us": now_us, "events": events,
            "sample": {"time_us": sample.time_us, "age_us": now_us - sample.time_us, "valid_axes": sample.valid_axes,
                       "drive_fault_axes": sample.drive_fault_axes,
                       "angle_rad": [pack(v) for v in sample.angle_rad], "rate_rads": [pack(v) for v in sample.rate_rads]},
            "command": None if command is None else {
                "receipt_us": command.receipt_us, "expiry_us": command.expiry_us, "source": command.source,
                "mode": command.mode, "frame": command.frame, "axes": command.axes, "takeover": command.takeover,
                "angle_rad": [pack(v) for v in command.angle_rad], "rate_rads": [pack(v) for v in command.rate_rads]},
            "disturbance_nm": list(disturbance), "expected": expected, "observed": observed(output, sample)})

    def save(self, path):
        with Path(path).open("w") as stream:
            for record in (self.header, *self.ticks):
                stream.write(json.dumps(record, allow_nan=False) + "\n")


def first_failure(ticks):
    """First tick whose observation differs from an independently expected field."""
    for tick in ticks:
        for name, value in tick["expected"].items():
            if tick["observed"][name] != value:
                return {"tick": tick["tick"], "now_us": tick["now_us"], "field": name, "expected": value,
                        "observed": tick["observed"][name]}
    return None


def differs(name, recorded, actual, tolerance):
    if name not in tolerance:
        return recorded != actual
    return any(a != b and not abs(unpack(a) - unpack(b)) <= tolerance[name] for a, b in zip(recorded, actual))


def replay(path):
    """Return (first divergence from the recording, first failure, ticks replayed)."""
    lines = Path(path).read_text().splitlines()
    header, ticks = json.loads(lines[0]), [json.loads(line) for line in lines[1:]]
    if header["schema_version"] != 1 or not ticks:
        raise ValueError("unsupported or empty trace")
    if header["profile_sha256"] != profile_hash():
        raise ValueError("trace was recorded with a different sim_a8 profile")
    controller = Controller(header["gains"])
    for tick in ticks:
        for event in tick["events"]:
            {"arm": lambda: controller.arm(CAMERA), "disarm": controller.disarm,
             "clear_fault": controller.clear_fault}[event]()
        fields = {**tick["sample"]}
        fields.pop("age_us")
        records = []
        for kind, values in ((Sample, fields), (Command, tick["command"])):
            records.append(None if values is None else kind(**{
                name: Vector(*map(unpack, value)) if isinstance(value, list) else value for name, value in values.items()}))
        actual = observed(controller.step(tick["now_us"], *records), records[0])
        for name, value in actual.items():
            if differs(name, tick["observed"][name], value, header["tolerance"]):
                return ({"tick": tick["tick"], "field": name, "recorded": tick["observed"][name], "replayed": value},
                        first_failure(ticks), tick["tick"])
        tick["observed"] = actual
    return None, first_failure(ticks), len(ticks)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("trace", type=Path)
    divergence, failure, count = replay(parser.parse_args().trace)
    print(json.dumps({"reproduced": divergence is None, "ticks": count, "divergence": divergence,
                      "first_failure": failure}))
    return divergence is not None


if __name__ == "__main__":
    sys.exit(main())
