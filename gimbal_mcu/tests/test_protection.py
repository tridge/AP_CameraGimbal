"""Runaway and stall protection of the synthetic A8 boards, torque and voltage drives.

Limits below are worked out from the profile's thresholds and gains, not from runs.
"""
import json
import math
import struct
import sys
import unittest

from sitl.gimbal_sim import TUNNEL_COMMAND, A8_CAMERA_CPU, GIMBAL_MCU, a8_private_frame, siyi_frame
from gimbal_mcu.sim import controller as core
from gimbal_mcu.sim.plant import Sensors
from gimbal_mcu.simulation import MechanicalA8

GAINS = core.DEFAULT_GAINS
LOADS = (0.9, 1.0, 1.25)
QUANTUM = 2 * math.pi / 4096
VOLTAGE = core.BOARD == "sim_a8_voltage"
# 25% demand needs 0.25 * limit / kp of error, 1.8 degrees for both boards. The joint may
# then travel 3 degrees. The last 0.7 covers sensor age and the distance covered in the
# ticks around each threshold at no more than 6 rad/s (0.34 degrees per tick).
FULL = 5.0 if VOLTAGE else 0.020
TRAVEL_BOUND_DEG = max(math.degrees(0.25 * FULL / GAINS[axis][0]) for axis in core.AXES) + 3.0 + 0.7
# After inhibit nothing brakes the joint, so only motion before inhibit is bounded.
TIME_BOUND_MS = 500 + 200  # a joint resting on its stop trips as a stall instead


def frame(opcode, payload):
    return a8_private_frame(0x09, 1, TUNNEL_COMMAND, siyi_frame(1, 1, opcode, payload),
                            source=A8_CAMERA_CPU, destination=GIMBAL_MCU)


def angle_frame(direction, yaw_deg, pitch_deg):
    """Joint angles as the camera would send them for this mounting direction."""
    sign = 1 if direction == 1 else -1
    return frame(0x0E, struct.pack("<hh", round(-yaw_deg * 10) * sign, round(pitch_deg * 10) * sign))


def only(index, value, other):
    return tuple(value if axis == index else other for axis in range(3))


class ProtectionTest(unittest.TestCase):
    def check(self, name, observed, expected, tolerance=0):
        passed = observed == expected if tolerance == 0 else abs(observed - expected) <= tolerance
        self.record(name, passed, observed, expected, tolerance)

    def at_most(self, name, observed, limit):
        self.record(name, observed <= limit, observed, f"at most {limit:.3f}", None)

    def record(self, name, passed, observed, expected, tolerance):
        print(json.dumps({"id": self.requirement, "test": self.id().split(".")[-1], "check": name,
                          "status": "pass" if passed else "fail", "expected": expected, "tolerance": tolerance,
                          "observed": observed}), flush=True)
        self.failed |= not passed

    def setUp(self):
        self.failed = False

    def tearDown(self):
        self.assertFalse(self.failed, "see the failed checks")


class WrongWiringTest(ProtectionTest):
    requirement = "GUARD-REVERSED"

    def runaway(self, sim, ticks=3000):
        """Run until a fault. Returns (travel per axis in degrees, ms from first demand, faults)."""
        begin = [sim.axes[name].angle for name in core.AXES]
        travel = [0.0] * 3
        started = None
        for _ in range(ticks):
            before = [math.degrees(abs(sim.axes[name].angle - at)) for name, at in zip(core.AXES, begin)]
            sim.advance(1)
            travel = [max(pair) for pair in zip(travel, before)]
            if sim.output.fault_bits:
                inhibited = sim.output.enabled_axes == 0 and not any(
                    axis.torque_nm or axis.voltage_v for axis in sim.output.axis)
                return travel, sim.now_us / 1000 - (started or 0), core.fault_names(sim.output.fault_bits), inhibited
            largest = max(max(abs(axis.torque_nm), abs(axis.voltage_v)) for axis in sim.output.axis)
            if started is None and largest > 0.01 * FULL:
                started = sim.now_us / 1000
        return travel, math.inf, [], False

    def test_reversed_axis(self):
        """Each motor reversed, both mountings, three loads, mid-travel and near each limit."""
        places = {"roll": (0.0, 27.0, -27.0), "pitch": (-20.0, 23.0, -88.0), "yaw": (0.0, 133.0, -133.0)}
        for index, name in enumerate(core.AXES):
            worst_travel = worst_time = 0.0
            causes = set()
            for direction in (1, 2):
                for load in LOADS:
                    for place in places[name]:
                        for toward in (-1, 1):
                            sim = MechanicalA8(direction, GAINS, polarity=only(index, -1, 1), load=load,
                                               start={name: place})
                            if name == "roll":
                                # No wire command moves roll. Knock it off its held pose.
                                sim.axes["roll"].rate = toward * 0.3
                            else:
                                step = {"pitch": sim.pitch, "yaw": sim.yaw}
                                step[name] += 30 * toward
                                sim.handle_private(angle_frame(direction, step["yaw"], step["pitch"]))
                            travel, time_ms, faults, inhibited = self.runaway(sim)
                            # Commands clamp at travel, so a 30 degree request toward a limit 2
                            # degrees away is a 2 degree step. Every case must still trip.
                            if not faults or not inhibited:
                                self.check(f"{name} at {place} toward {toward} load {load} mounting {direction}",
                                           (faults, inhibited), "a fault and no output")
                            causes |= set(faults)
                            worst_travel = max(worst_travel, travel[index])
                            worst_time = max(worst_time, time_ms)
            self.at_most(f"{name} worst travel before inhibit, degrees", worst_travel, TRAVEL_BOUND_DEG)
            self.at_most(f"{name} worst time before inhibit, ms", worst_time, TIME_BOUND_MS)
            self.check(f"{name} causes are protection faults",
                       causes <= {"OPPOSED", "STALLED", "TRACKING", "OVERSPEED"}, True)

    def test_reversal_while_running(self):
        """The start-up check has passed and full demand is available when the motor reverses."""
        for index, name in enumerate(core.AXES):
            worst = {"holding": (0.0, 0.0), "moving at full speed": (0.0, 0.0)}
            for direction in (1, 2):
                for load in LOADS:
                    for toward in (-1, 1):
                        for case in worst:
                            if name == "roll" and case != "holding":
                                continue  # roll has no wire command
                            sim = MechanicalA8(direction, GAINS, load=load, start={"pitch": -30.0, "yaw": 0.0})
                            sim.advance(400)
                            self.assertEqual(sim.output.unproven_axes, 0)
                            goal = {"pitch": -30.0, "yaw": 0.0}
                            if case == "holding":
                                if name == "roll":
                                    sim.axes["roll"].rate = toward * 0.3
                                else:
                                    goal[name] += 20 * toward
                            else:
                                goal[name] += 50 * toward
                            if name != "roll":
                                sim.handle_private(angle_frame(direction, goal["yaw"], goal["pitch"]))
                            if case != "holding":
                                sim.advance(400)
                                self.assertGreater(abs(sim.axes[name].rate), 0.9)
                            sim.polarity = only(index, -1, 1)
                            at_us = sim.now_us
                            travel, _, faults, inhibited = self.runaway(sim)
                            if not faults or not inhibited:
                                self.check(f"{name} {case} load {load} toward {toward}", (faults, inhibited), "a fault")
                            worst[case] = (max(worst[case][0], travel[index]),
                                           max(worst[case][1], (sim.now_us - at_us) / 1000))
            for case, (travel, time_ms) in worst.items():
                if time_ms:
                    # A moving joint starts behind its setpoint by up to 60 deg/s * kd / kp.
                    extra = 60 * GAINS[name][2] / GAINS[name][0] if case != "holding" else 0.0
                    self.at_most(f"{name} {case}: worst travel, degrees", travel, TRAVEL_BOUND_DEG + extra)
                    self.at_most(f"{name} {case}: worst time, ms", time_ms, TIME_BOUND_MS)

    def test_wrong_encoder_sign(self):
        """Angle only, speed only, and both reversed. Both together equals a reversed motor."""
        for index, name in enumerate(core.AXES):
            for label, signs in (("angle", {"angle_sign": only(index, -1, 1)}), ("speed", {"rate_sign": only(index, -1, 1)}),
                                 ("both", {"angle_sign": only(index, -1, 1), "rate_sign": only(index, -1, 1)})):
                for direction in (1, 2):
                    sim = MechanicalA8(direction, GAINS, Sensors(**signs), start={"roll": 0.0, "pitch": 0.0, "yaw": 0.0})
                    if name == "roll":
                        sim.axes["roll"].rate = 0.3
                    else:
                        sim.handle_private(angle_frame(direction, 20.0, 20.0))
                    travel, time_ms, faults, inhibited = self.runaway(sim)
                    self.check(f"{name} {label} sign, mounting {direction}, trips", (bool(faults), inhibited), (True, True))
                    # A wrong speed sign counts each degree twice against the 6 degree mismatch
                    # limit. The motion can straddle two windows of up to 3 degrees each.
                    bound = 6.0 + 0.7 if label == "speed" else TRAVEL_BOUND_DEG
                    self.at_most(f"{name} {label} sign, mounting {direction}, travel", travel[index], bound)

    def test_swapped_axes(self):
        for label, order in (("roll-pitch", (1, 0, 2)), ("pitch-yaw", (0, 2, 1)), ("roll-yaw", (2, 1, 0))):
            for direction in (1, 2):
                sim = MechanicalA8(direction, GAINS, drive_map=order, start={"pitch": 0.0, "yaw": 0.0})
                sim.handle_private(angle_frame(direction, 20.0, -20.0))
                travel, time_ms, faults, inhibited = self.runaway(sim)
                self.check(f"{label} mounting {direction} trips", (bool(faults), inhibited), (True, True))
                # A swapped pair is pushed by the other axis' error, up to the tracking limit.
                self.at_most(f"{label} mounting {direction} travel", max(travel), 15.0 + TRAVEL_BOUND_DEG)
                self.at_most(f"{label} mounting {direction} time", time_ms, TIME_BOUND_MS)

    def test_disconnected_motor(self):
        for index, name in ((1, "pitch"), (2, "yaw")):
            sim = MechanicalA8(1, GAINS, polarity=only(index, 0, 1), start={"pitch": 0.0, "yaw": 0.0})
            sim.handle_private(angle_frame(1, 20.0, -20.0))
            _, _, faults, inhibited = self.runaway(sim)
            self.check(f"{name} trips", (bool(set(faults) & {"STALLED", "TRACKING"}), inhibited), (True, True))

    def test_overspeed(self):
        sim = MechanicalA8(1, GAINS)
        sim.axes["yaw"].rate = 6.1  # the profile's limit is 6
        sim.advance(1)
        self.check("fault", "OVERSPEED" in core.fault_names(sim.output.fault_bits), True)
        self.check("inhibited", sim.output.enabled_axes, 0)


class NormalUseTest(ProtectionTest):
    requirement = "GUARD-NORMAL"
    SENSORS = {
        "ideal": {},
        "4096 counts": {"quantum_rad": QUANTUM},
        "4096 counts, derived speed": {"quantum_rad": QUANTUM, "rate_filter_s": 0.005},
    }

    def sims(self, **options):
        for load in LOADS:
            for direction in (1, 2):
                for label, sensors in self.SENSORS.items():
                    sim = MechanicalA8(direction, GAINS, Sensors(**sensors), load=load, **options)
                    sim.advance(400)
                    yield f"load {load} mounting {direction} {label}", direction, sim

    def healthy(self, name, sim):
        self.check(name, (core.fault_names(sim.output.fault_bits), sim.output.enabled_axes), ([], 7))

    def test_disturbance_pulse(self):
        for name, _, sim in self.sims():
            sim.advance(40, disturbance=(0.003, 0.003, 0.003))
            sim.advance(1000)
            self.healthy(name, sim)

    def test_largest_steps(self):
        for name, direction, sim in self.sims():
            for yaw, pitch in ((135, 25), (-135, -90), (135, -90), (0, 0)):
                sim.handle_private(angle_frame(direction, yaw, pitch))
                sim.advance(4600)
            self.healthy(name, sim)
            self.check(name + " arrives", abs(sim.yaw) < 0.5 and abs(sim.pitch) < 0.5, True)

    def test_maximum_rate(self):
        for name, _, sim in self.sims(start={"pitch": 0.0, "yaw": 0.0}):
            for yaw, pitch in ((100, 100), (-100, -100), (100, -100), (0, 0)):
                for _ in range(4):
                    sim.handle_private(a8_private_frame(0x09, 1, 0x06, struct.pack("<bb", yaw, pitch),
                                                        source=A8_CAMERA_CPU, destination=GIMBAL_MCU))
                    sim.advance(300)
            self.healthy(name, sim)

    def test_hand_push(self):
        """Half the motor's strength for 0.2 s, shaped like a push, each way on every axis."""
        for name, _, sim in self.sims(start={"pitch": -30.0, "yaw": 0.0}):
            furthest = 0.0
            for index in range(3):
                for sign in (1, -1):
                    for tick in range(200):
                        push = sign * 0.010 * math.sin(math.pi * tick / 200)
                        sim.advance(1, disturbance=only(index, push, 0.0))
                        furthest = max(furthest, abs((sim.roll, sim.pitch + 30, sim.yaw)[index]))
                    sim.handle_private(frame(0x0D, b""))  # a poll keeps the lease
                    sim.advance(600)
            self.healthy(name, sim)
            self.check(name + " was really moved", furthest > 1.5, True)

    def test_startup(self):
        for name, _, sim in self.sims():
            self.check(name + " proves every axis", sim.output.unproven_axes, 0)
        sim = MechanicalA8(1, GAINS)
        self.check("unproven just after arming", sim.output.unproven_axes, 7)
        sim.handle_private(angle_frame(1, 30.0, 10.0))
        peak = 0.0
        while sim.output.unproven_axes & 0b110 == 0b110:
            sim.advance(1)
            if sim.output.unproven_axes & 0b110 == 0b110:
                peak = max(peak, *(max(abs(a.torque_nm), abs(a.voltage_v)) for a in sim.output.axis))
        self.at_most("demand before proof", peak, 0.3 * FULL * (1 + 1e-6))
        sim.advance(1500)
        self.healthy("moves normally afterwards", sim)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
