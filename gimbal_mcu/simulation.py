"""Host-only A8 axis simulation. All mechanical constants are synthetic."""
import ctypes as ct
from dataclasses import dataclass
from itertools import product
from math import degrees, radians
from pathlib import Path

from sitl.gimbal_sim import Gimbal, clamp
from sitl.target_properties import transform

DT = 0.001
TORQUE_LIMIT = 0.020
BASELINE = (0.035, 0.004, 0.005)
LIBRARY = Path(__file__).resolve().parents[1] / "build/gimbal_mcu/axis_pid.so"


class Controller(ct.Structure):
    _fields_ = [(name, ct.c_float) for name in
                ("kp", "ki", "kd", "torque_limit", "integral_torque")]

    def torque(self, error, rate, dt=DT):
        output = ct.c_float()
        if not step_pid(ct.byref(self), error, rate, dt, ct.byref(output)):
            raise ValueError("Invalid PID input")
        return output.value


step_pid = ct.CDLL(str(LIBRARY)).axis_pid_step
step_pid.argtypes = [ct.POINTER(Controller), ct.c_float, ct.c_float, ct.c_float,
                     ct.POINTER(ct.c_float)]
step_pid.restype = ct.c_bool


@dataclass
class Axis:
    inertia: float  # kg m²
    controller: Controller
    angle: float = 0.0  # radians
    rate: float = 0.0  # radians per second
    damping: float = 0.0004  # N m s/rad

    def step(self, target, disturbance=0.0):
        torque = self.controller.torque(target - self.angle, self.rate)
        acceleration = (torque + disturbance - self.damping * self.rate) / self.inertia
        self.rate += acceleration * DT
        self.angle += self.rate * DT


def trial(gains, inertia, step_deg=10.0):
    """Score a step followed by a short external torque pulse. Lower is better."""
    axis = Axis(inertia, Controller(*gains, TORQUE_LIMIT))
    target = radians(step_deg)
    error_area = 0.0
    peak = 0.0
    for tick in range(1000):
        axis.step(target, 0.003 if 500 <= tick < 540 else 0.0)
        error_area += abs(target - axis.angle) * DT
        peak = max(peak, abs(axis.angle))
    if peak > 1.15 * abs(target) or abs(target - axis.angle) > radians(0.5):
        return float("inf")
    return error_area


def tune(inertia):
    """Search a bounded set offline, retaining baseline if the holdout regresses."""
    candidates = product((0.05, 0.10, 0.16), (0.005, 0.02), (0.005, 0.009, 0.014))
    nominee = min(candidates, key=lambda gains: trial(gains, inertia))
    if trial(nominee, inertia) >= trial(BASELINE, inertia):
        return BASELINE
    heavier = 1.25 * inertia
    if trial(nominee, heavier, -8) >= trial(BASELINE, heavier, -8):
        return BASELINE
    return nominee


class MechanicalA8(Gimbal):
    """Use the existing A8 protocol and transforms with a deterministic clock."""

    def __init__(self, mounting_direction, gains):
        super().__init__(mounting_direction, "a8")
        self.roll_rate = 0.0
        self.axes = {}
        self.setpoints = {}
        for name, inertia in INERTIA.items():
            angle = getattr(self, name)
            self.axes[name] = Axis(inertia, Controller(*gains[name], TORQUE_LIMIT),
                                   radians(angle))
            self.setpoints[name] = angle

    def wire_pose(self, channel="feedback", rates=False):
        if not rates:
            return super().wire_pose(channel)
        return transform(self.properties, channel, self.mounting_direction == 2,
                         (self.roll_rate, self.pitch_rate, self.yaw_rate), rates=True, inverse=True)

    def update(self):
        # Protocol callbacks may request a wall-clock update. Only advance()
        # moves the joints so command latency is repeatable across hosts.
        pass

    def advance(self, ticks):
        for _ in range(ticks):
            for name, axis in self.axes.items():
                target = 0.0  # Hold roll level.
                if name != "roll":
                    old = self.setpoints[name]
                    if self.target is None:
                        pitch_rate, yaw_rate = self.commanded_rates
                        target = old + (pitch_rate if name == "pitch" else yaw_rate) * DT
                    else:
                        yaw, pitch = self.target
                        step = self.properties["gimbal_rate_max"] * DT
                        target = clamp(pitch if name == "pitch" else yaw, old-step, old+step)
                    target = clamp(target, self.properties[f"gimbal_{name}_min"],
                                   self.properties[f"gimbal_{name}_max"])
                self.setpoints[name] = target
                axis.step(radians(target))
                setattr(self, name, degrees(axis.angle))
                setattr(self, name + "_rate", degrees(axis.rate))


INERTIA = {"roll": 0.00012, "pitch": 0.00020, "yaw": 0.00032}
