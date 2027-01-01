"""Host-only A8 axis simulation. All mechanical constants are synthetic."""
import ctypes as ct
from dataclasses import dataclass
from itertools import product
from math import degrees, radians
from pathlib import Path

from sitl.gimbal_sim import Gimbal
from sitl.target_properties import transform
from .sim import controller
from .sim.controller import AXES
from .sim.plant import Joint, Sensors, motor_torque
from .sim.trace import Recorder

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
    """A8 wire protocol and mechanics around the portable controller.

    The parent class decodes frames and applies mounting transforms. Every joint
    target, limit, timeout and torque comes from Gimbal::Controller. Joints move only
    in advance(), on a virtual clock. The adapter arms once at start, like a stock
    gimbal, and never again by itself.
    """

    TICK_US = 1000
    # Synthetic adapter choices. A rate must be repeated, so a lost stop cannot run on.
    RATE_LIFETIME_US = 600_000
    ANGLE_LIFETIME_US = 5_000_000

    def __init__(self, mounting_direction, gains, sensors=None, substeps=1, auto_arm=True, polarity=(1, 1, 1),
                 drive_map=(0, 1, 2), load=1.0, start=None):
        super().__init__(mounting_direction, "a8")
        self.roll_rate = 0.0
        self.now_us = 0
        self.substeps = substeps
        self.sensors = sensors or Sensors()
        self.polarity = polarity  # -1 models a motor wired backwards
        self.drive_map = drive_map  # which axis output reaches each joint
        for name, angle in (start or {}).items():
            setattr(self, name, angle)  # degrees
        ordered = [gains[name] for name in AXES]
        self.controller = controller.Controller(ordered)
        self.recorder = Recorder(ordered, self.sensors.seed)
        self.expected = {}  # fields an observer expects from here on
        self.output = None
        self.axes = {}
        for index, name in enumerate(AXES):
            low, high, _, _ = controller.limits(index)
            self.axes[name] = Joint(INERTIA[name] * load, radians(getattr(self, name)), low=low, high=high)
        self._motion = None
        self._alive = False
        self._events = []
        if auto_arm:
            self.advance(2)
            self.arm()
            self.advance(1)

    def arm(self):
        self._events.append("arm")
        return self.controller.arm()

    def disarm(self):
        self._events.append("disarm")
        self.controller.disarm()

    def clear_fault(self):
        self._events.append("clear_fault")
        return self.controller.clear_fault()

    def wire_pose(self, channel="feedback", rates=False):
        if not rates:
            return super().wire_pose(channel)
        return transform(self.properties, channel, self.mounting_direction == 2,
                         (self.roll_rate, self.pitch_rate, self.yaw_rate), rates=True, inverse=True)

    def update(self):
        # Protocol callbacks may request a wall-clock update. Only advance() moves.
        pass

    def handle_private(self, data):
        reply = super().handle_private(data)
        self._alive = True  # a valid frame shows the link is up
        return reply

    def handle_siyi(self, packet):
        self.target = self.commanded_rates = None
        reply = super().handle_siyi(packet)
        self._queue_motion()
        return reply

    def apply_preset(self, preset):
        super().apply_preset(preset)
        self._queue_motion()

    def _queue_motion(self):
        """Turn a decoded request in degrees into one core command. The newest wins."""
        if self.target is not None:
            yaw, pitch = self.target
            self._motion = self._command(controller.ANGLE, self.ANGLE_LIFETIME_US,
                                         angle_rad=(0.0, radians(pitch), radians(yaw)))
        elif self.commanded_rates is not None:
            pitch, yaw = self.commanded_rates
            self._motion = self._command(controller.RATE, self.RATE_LIFETIME_US,
                                         rate_rads=(0.0, radians(pitch), radians(yaw)))
        self.target = self.commanded_rates = None

    def _command(self, mode, lifetime_us, **vectors):
        return controller.Command(receipt_us=self.now_us, expiry_us=self.now_us + lifetime_us,
                                  source=controller.CAMERA, mode=mode, axes=controller.ALL_AXES,
                                  **{name: controller.Vector(*value) for name, value in vectors.items()})

    def advance(self, ticks, disturbance=(0.0, 0.0, 0.0)):
        """Run whole control ticks. Disturbance torque is in N m, roll, pitch, yaw."""
        joints = [self.axes[name] for name in AXES]
        for _ in range(ticks):
            self.now_us += self.TICK_US
            time_us, angles, rates = self.sensors.read(self.now_us, joints)
            sample = controller.Sample(time_us=max(time_us, 0), angle_rad=controller.Vector(*angles),
                                       rate_rads=controller.Vector(*rates), valid_axes=controller.ALL_AXES,
                                       calibrated_axes=controller.ALL_AXES)
            command = self._motion
            if command is None and self._alive:
                command = self._command(controller.KEEP_ALIVE, self.TICK_US * 2)
            self._motion, self._alive = None, False
            self.output = self.controller.step(self.now_us, sample, command)
            self.recorder.add(self.now_us, self._events, sample, command, disturbance, self.output, dict(self.expected))
            self._events = []
            for index, joint in enumerate(joints):
                source = self.drive_map[index]
                torque = 0.0
                if self.output.enabled_axes >> source & 1:
                    demand = self.output.axis[source]
                    if demand.kind == controller.VOLTAGE:
                        torque = motor_torque(demand.voltage_v * self.polarity[index], joint.rate)
                    else:
                        torque = demand.torque_nm * self.polarity[index]
                joint.step(torque + disturbance[index], self.TICK_US * 1e-6, self.substeps)
            # Report what the sensors saw, never the plant's true state.
            for index, name in enumerate(AXES):
                setattr(self, name, degrees(angles[index]))
                setattr(self, name + "_rate", degrees(rates[index]))


INERTIA = {"roll": 0.00012, "pitch": 0.00020, "yaw": 0.00032}
