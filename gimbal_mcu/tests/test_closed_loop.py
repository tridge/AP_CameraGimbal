"""Task 3: A8 command frames -> portable controller -> synthetic mechanics -> wire pose.

Expected values come from the A8 wire format, the target header's measured rate curve,
the sim_a8 limits or a closed-form solution. Run through run_task.py closed-loop.
"""
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import unittest

from sitl.gimbal_sim import (A8_CAMERA_CPU, GIMBAL_MCU, TUNNEL_COMMAND, a8_private_frame,
                             parse_a8_private, parse_siyi, siyi_frame)
from gimbal_mcu.sim import controller as core
from gimbal_mcu.sim.plant import Joint, Sensors
from gimbal_mcu.sim.trace import first_failure, replay
from gimbal_mcu.simulation import INERTIA, MechanicalA8, tune

ARTIFACTS = Path(os.environ["GIMBAL_EVIDENCE_DIR"])
GAINS = {name: tune(inertia) for name, inertia in INERTIA.items()}
UPRIGHT, INVERTED = 1, 2


def private(command, payload):
    return a8_private_frame(0x09, 1, command, payload, source=A8_CAMERA_CPU, destination=GIMBAL_MCU)


def tunnel(opcode, payload=b"", reply=False):
    return private(TUNNEL_COMMAND, siyi_frame(2 if reply else 1, 1, opcode, payload))


def rate_frame(yaw, pitch):
    return private(0x06, struct.pack("<bb", yaw, pitch))


class LoopTest(unittest.TestCase):
    def check(self, requirement, name, observed, expected, tolerance=0):
        passed = observed == expected if tolerance == 0 else abs(observed - expected) <= tolerance
        print(json.dumps({"id": requirement, "test": self.id().split(".")[-1], "check": name,
                          "status": "pass" if passed else "fail", "expected": expected, "tolerance": tolerance,
                          "observed": observed}), flush=True)
        if not passed:
            self.failed = True

    def setUp(self):
        self.failed = False

    def tearDown(self):
        self.assertFalse(self.failed, "see the failed checks")

    def wire(self, sim):
        """Yaw, pitch, roll in degrees as the camera reads them over opcode 0x0d."""
        reply = sim.handle_private(private(TUNNEL_COMMAND, siyi_frame(1, 2, 0x0D)))
        _, _, _, _, _, _, packet = parse_a8_private(reply)
        _, _, _, attitude = parse_siyi(packet)
        return [value / 10 for value in struct.unpack_from("<hhh", attitude)]

    def active(self, sim):
        return (core.STATES[sim.output.state], sim.output.enabled_axes) == ("ACTIVE", core.ALL_AXES)

    # Commands through both mounting orientations

    def test_angle_command(self):
        # Wire yaw is positive left when upright. Inverted mounting turns both signs and
        # reports pitch as 180 degrees minus the joint. Joint target: yaw 12, pitch -15.
        cases = ((UPRIGHT, (-120, -150), (-12.0, -15.0)), (INVERTED, (120, 150), (12.0, -165.0)))
        for direction, counts, wire in cases:
            sim = MechanicalA8(direction, GAINS)
            sim.handle_private(tunnel(0x0E, struct.pack("<hh", *counts)))
            sim.advance(1800)
            name = f"orientation {direction} "
            yaw, pitch, roll = self.wire(sim)
            self.check("LOOP-POSE", name + "wire yaw", yaw, wire[0], 0.3)
            self.check("LOOP-POSE", name + "wire pitch", pitch, wire[1], 0.3)
            self.check("LOOP-POSE", name + "wire roll", roll, 0.0, 0.3)
            self.check("LOOP-POSE", name + "true yaw", math.degrees(sim.axes["yaw"].angle), 12.0, 0.25)
            self.check("LOOP-POSE", name + "true pitch", math.degrees(sim.axes["pitch"].angle), -15.0, 0.25)
            self.check("LOOP-POSE", name + "controller active", self.active(sim), True)

    def test_speed_and_travel_limits(self):
        for direction, sign in ((UPRIGHT, 1), (INVERTED, -1)):
            sim = MechanicalA8(direction, GAINS)
            sim.handle_private(tunnel(0x0E, struct.pack("<hh", -1700 * sign, 890 * sign)))
            fastest = furthest = 0.0
            for _ in range(4500):
                sim.advance(1)
                fastest = max(fastest, *(abs(math.degrees(value)) for value in sim.output.setpoint_rads))
                furthest = max(furthest, sim.pitch)
            name = f"orientation {direction} "
            self.check("LOOP-LIMIT", name + "setpoint speed", fastest, 60.0, 0.01)
            self.check("LOOP-LIMIT", name + "pitch stops at 25", sim.pitch, 25.0, 0.25)
            self.check("LOOP-LIMIT", name + "pitch stays off the hard fault", furthest < 28.0, True)
            self.check("LOOP-LIMIT", name + "yaw stops at 135", sim.yaw, 135.0, 0.25)

    def test_rate_release(self):
        for direction in (UPRIGHT, INVERTED):
            sim = MechanicalA8(direction, GAINS)
            for _ in range(3):  # a live link repeats the request
                sim.handle_private(rate_frame(20, -20))
                sim.advance(300)
            name = f"orientation {direction} "
            # Measured stock response for SDK +20 yaw and -20 pitch in target_a8.h.
            self.check("LOOP-RATE", name + "yaw speed", sim.yaw_rate, 17.8, 0.3)
            self.check("LOOP-RATE", name + "pitch speed", sim.pitch_rate, -14.6, 0.3)
            before = sim.yaw
            sim.handle_private(rate_frame(0, 0))
            sim.advance(600)
            self.check("LOOP-RATE", name + "yaw stopped", sim.yaw_rate, 0.0, 0.1)
            self.check("LOOP-RATE", name + "pitch stopped", sim.pitch_rate, 0.0, 0.1)
            # The joint trails its setpoint by rate * (kd + damping) / kp, then the setpoint
            # ramps down over rate^2 / (2 * 20 rad/s2). Integral action is small here.
            kp, _, kd = GAINS["yaw"]
            distance = 17.8 * (kd + 0.0004) / kp + math.degrees(math.radians(17.8) ** 2 / 40)
            self.check("LOOP-RATE", name + "stopping distance", sim.yaw - before, distance, 0.15)
            self.check("LOOP-RATE", name + "still holding", self.active(sim), True)

    def test_dropped_stop(self):
        for direction in (UPRIGHT, INVERTED):
            sim = MechanicalA8(direction, GAINS)
            sim.handle_private(rate_frame(20, 0))
            sent_us = sim.now_us
            sim.advance(599)
            name = f"orientation {direction} "
            self.check("LOOP-DROPPED-STOP", name + "moving until expiry", sim.output.setpoint_rads[2] > 0.3, True)
            sim.advance(1)
            self.check("LOOP-DROPPED-STOP", name + "expiry tick", sim.now_us - sent_us, 600000)
            self.check("LOOP-DROPPED-STOP", name + "integration stops at once", sim.output.setpoint_rads[2], 0.0)
            frozen = sim.output.setpoint_rad[2]
            sim.advance(1000)
            self.check("LOOP-DROPPED-STOP", name + "setpoint frozen", sim.output.setpoint_rad[2], frozen)
            self.check("LOOP-DROPPED-STOP", name + "joint stopped", sim.yaw_rate, 0.0, 0.1)
            # The link stays silent. The 5 s lease counts from the rate command.
            sim.advance(3399)
            self.check("LOOP-DROPPED-STOP", name + "held until the lease ends", self.active(sim), True)
            sim.advance(1)
            self.check("LOOP-DROPPED-STOP", name + "lease expiry inhibits", sim.output.enabled_axes, 0)
            self.check("LOOP-DROPPED-STOP", name + "reason", core.STOPS[sim.output.stop_reason], "LEASE_EXPIRED")
            sim.handle_private(rate_frame(20, 0))
            sim.advance(100)
            self.check("LOOP-DROPPED-STOP", name + "link recovery does not move", sim.output.enabled_axes, 0)
            # Polling alone keeps the lease but never the motion.
            sim = MechanicalA8(direction, GAINS)
            sim.handle_private(rate_frame(20, 0))
            for _ in range(70):
                self.wire(sim)
                sim.advance(100)
            self.check("LOOP-DROPPED-STOP", name + "polling keeps the pose held", self.active(sim), True)
            self.check("LOOP-DROPPED-STOP", name + "polling does not extend motion", sim.yaw_rate, 0.0, 0.1)

    def test_recenter(self):
        for direction in (UPRIGHT, INVERTED):
            sim = MechanicalA8(direction, GAINS)
            sim.axes["roll"].angle = math.radians(2)
            sim.handle_private(tunnel(0x08, b"\x01"))
            sim.advance(1800)
            for axis in core.AXES:
                self.check("LOOP-RECENTER", f"orientation {direction} {axis}", getattr(sim, axis), 0.0, 0.25)

    def test_disturbance(self):
        sim = MechanicalA8(UPRIGHT, GAINS)
        sim.advance(200)
        sim.advance(40, disturbance=(0.003, 0.003, 0.003))
        moved = max(abs(sim.roll), abs(sim.pitch + 20), abs(sim.yaw + 38))
        self.check("LOOP-POSE", "pulse is felt", moved > 0.05, True)
        sim.advance(960)
        for axis, held in zip(core.AXES, (0.0, -20.0, -38.0)):
            self.check("LOOP-POSE", f"{axis} recovers", getattr(sim, axis), held, 0.25)

    # Faults and recovery

    def test_stale_input(self):
        for direction in (UPRIGHT, INVERTED):
            sim = MechanicalA8(direction, GAINS)
            sim.handle_private(rate_frame(20, -20))
            sim.advance(200)
            sim.sensors.frozen = True
            sim.expected = {"enabled_axes": 7}
            sim.advance(5)  # the last sample is now 5000 us old, equal to the limit
            name = f"orientation {direction} "
            self.check("LOOP-FAULT", name + "limit age still controlled", self.active(sim), True)
            sim.expected = {"enabled_axes": 0}
            sim.advance(1)
            self.check("LOOP-FAULT", name + "stale tick inhibits all axes", sim.output.enabled_axes, 0)
            self.check("LOOP-FAULT", name + "no torque", [axis.torque_nm for axis in sim.output.axis], [0.0] * 3)
            self.check("LOOP-FAULT", name + "cause", core.fault_names(sim.output.fault_bits), ["SAMPLE_STALE"])
            rate = sim.axes["yaw"].rate
            sim.advance(100)
            decay = rate * math.exp(-0.0004 / INERTIA["yaw"] * 0.1)
            self.check("LOOP-FAULT", name + "joint coasts freely", sim.axes["yaw"].rate, decay, abs(rate) * 1e-3)
            sim.sensors.frozen = False
            sim.advance(50)
            self.check("LOOP-FAULT", name + "fresh data does not clear", core.STATES[sim.output.state], "FAULT")
            self.check("LOOP-FAULT", name + "arm refused", sim.arm(), False)
            self.check("LOOP-FAULT", name + "clear", sim.clear_fault(), True)
            sim.advance(20)
            self.check("LOOP-FAULT", name + "clear does not arm", sim.output.enabled_axes, 0)
            held = sim.yaw
            self.check("LOOP-FAULT", name + "arm", sim.arm(), True)
            sim.expected = {"enabled_axes": 7}
            sim.advance(500)
            self.check("LOOP-FAULT", name + "holds the pose found", sim.yaw, held, 1.0)
            self.check("LOOP-FAULT", name + "old motion is not replayed", sim.yaw_rate, 0.0, 0.1)
            path = ARTIFACTS / f"stale-input-{direction}.ndjson"
            sim.recorder.save(path)
            divergence, failure, count = replay(path)
            self.check("LOOP-REPLAY", name + "healthy trace reproduces", (divergence, failure), (None, None))
            self.check("LOOP-REPLAY", name + "every tick replayed", count, sim.now_us // 1000)

    def test_disarm(self):
        for direction in (UPRIGHT, INVERTED):
            sim = MechanicalA8(direction, GAINS)
            sim.handle_private(rate_frame(50, 0))
            sim.advance(200)
            sim.disarm()
            sim.handle_private(rate_frame(50, 0))
            sim.advance(1)
            name = f"orientation {direction} "
            self.check("LOOP-DISARM", name + "inhibited next tick", sim.output.enabled_axes, 0)
            self.check("LOOP-DISARM", name + "command refused", core.RESULTS[sim.output.command_result], "NOT_ACTIVE")
            sim.advance(2000)
            sim.arm()
            sim.advance(300)
            self.check("LOOP-DISARM", name + "rearm holds", sim.yaw_rate, 0.0, 0.1)

    def test_never_arms_by_itself(self):
        sim = MechanicalA8(UPRIGHT, GAINS, auto_arm=False)
        for _ in range(20):
            sim.handle_private(rate_frame(50, 50))
            sim.advance(50)
        self.check("LOOP-DISARM", "unarmed stays inhibited", any(
            tick["observed"]["enabled_axes"] for tick in sim.recorder.ticks), False)
        self.check("LOOP-DISARM", "unarmed joints do not move", [sim.yaw, sim.pitch], [-38.0, -20.0])

    def test_failing_tick_is_kept(self):
        """Deliberate failure: a pitch motor wired backwards runs away to its stop.

        No controller fault covers this yet. The observer's tracking bound catches it.
        """
        runs = {}
        for name, polarity in (("correct", (1, 1, 1)), ("reversed-pitch", (1, -1, 1))):
            sim = MechanicalA8(UPRIGHT, GAINS, polarity=polarity)
            sim.expected = {"enabled_axes": 7, "tracking_axes": 7}
            sim.handle_private(tunnel(0x0E, struct.pack("<hh", 0, 0)))
            sim.advance(1000)
            runs[name] = sim
        self.check("LOOP-NEGATIVE", "correct wiring passes the same check",
                   first_failure(runs["correct"].recorder.ticks), None)
        sim = runs["reversed-pitch"]
        failure = first_failure(sim.recorder.ticks)
        self.check("LOOP-NEGATIVE", "reversed wiring is caught", failure is not None, True)
        if not failure:
            return
        runaway = next(tick["tick"] for tick in sim.recorder.ticks if tick["observed"]["enabled_axes"] == 7 and abs(
            tick["observed"]["setpoint_rad"][1] - tick["sample"]["angle_rad"][1]) > math.radians(10))
        self.check("LOOP-NEGATIVE", "failing tick is the first beyond 10 degrees", failure["tick"], runaway)
        self.check("LOOP-NEGATIVE", "only pitch has failed", failure["observed"], 0b101)
        path = ARTIFACTS / "negative-reversed-pitch.ndjson"
        sim.recorder.save(path)
        argv = [sys.executable, "-B", "-m", "gimbal_mcu.sim.trace", str(path)]
        (ARTIFACTS / "negative-first-failure.json").write_text(
            json.dumps({"first_failure": failure, "replay_argv": argv}, indent=1) + "\n")
        done = subprocess.run(argv, capture_output=True, text=True)
        result = json.loads(done.stdout)
        self.check("LOOP-NEGATIVE", "fresh process reproduces it", (done.returncode, result["reproduced"]), (0, True))
        self.check("LOOP-NEGATIVE", "same first failing tick", result["first_failure"], failure)
        # A replay that compared nothing would also "reproduce". Change one recorded output.
        lines = path.read_text().splitlines()
        record = json.loads(lines[100])
        record["observed"]["torque_nm"][1] += 0.001
        lines[100] = json.dumps(record)
        altered = ARTIFACTS / "negative-altered.ndjson"
        altered.write_text("\n".join(lines) + "\n")
        done = subprocess.run([*argv[:-1], str(altered)], capture_output=True, text=True)
        self.check("LOOP-NEGATIVE", "altered recording is refused",
                   (done.returncode, json.loads(done.stdout)["divergence"]["tick"]), (1, 99))

    # Plant and sensors

    def test_plant_against_analysis(self):
        inertia, damping = 0.0002, 0.0004
        joint = Joint(inertia, rate=2.0)
        for _ in range(500):
            joint.step(0.0, 0.001)
        decay = math.exp(-damping / inertia * 0.5)
        self.check("LOOP-PLANT", "free decay rate", joint.rate, 2.0 * decay, 0.002)
        self.check("LOOP-PLANT", "free decay angle", joint.angle, 2.0 * inertia / damping * (1 - decay), 0.002)
        errors = []
        for substeps in (1, 2):
            joint = Joint(inertia)
            for _ in range(500):
                joint.step(0.001, 0.001, substeps)
            final = 0.001 / damping
            rate = final * (1 - decay)
            angle = final * (0.5 - inertia / damping * (1 - decay))
            self.check("LOOP-PLANT", f"constant torque rate, {substeps} substeps", joint.rate, rate, 0.002)
            errors.append(abs(joint.angle - angle))
        self.check("LOOP-PLANT", "half step halves the error", errors[1] / errors[0], 0.5, 0.05)
        joint = Joint(inertia, low=-0.1, high=0.1)
        for _ in range(1000):
            joint.step(0.01, 0.001)
        self.check("LOOP-PLANT", "hard stop", (joint.angle, joint.rate), (0.1, 0.0))

    def test_plant_step_convergence(self):
        worst = 0.0
        sims = [MechanicalA8(UPRIGHT, GAINS, substeps=substeps) for substeps in (1, 2)]
        for sim in sims:
            sim.handle_private(tunnel(0x0E, struct.pack("<hh", -120, -150)))
        for _ in range(1500):
            for sim in sims:
                sim.advance(1)
            worst = max(worst, abs(sims[0].yaw - sims[1].yaw), abs(sims[0].pitch - sims[1].pitch))
        self.check("LOOP-PLANT", "closed loop within 0.1 degrees at half the step", worst, 0.0, 0.1)

    def test_imperfect_sensors(self):
        bias = math.radians(0.2)
        for seed in (17, 18, 19):
            for direction, sign in ((UPRIGHT, 1), (INVERTED, -1)):
                sim = MechanicalA8(direction, GAINS, Sensors(
                    seed=seed, bias_rad=bias, quantum_rad=math.radians(0.02), delay_ticks=1, jitter_us=300, dropout=0.05))
                sim.expected = {"enabled_axes": 7}
                sim.handle_private(tunnel(0x0E, struct.pack("<hh", -120 * sign, -150 * sign)))
                sim.advance(2500)
                name = f"seed {seed} orientation {direction} "
                # The loop can only centre the biased reading, so the joint sits 0.2 below.
                self.check("LOOP-SENSOR", name + "yaw", math.degrees(sim.axes["yaw"].angle), 11.8, 0.3)
                self.check("LOOP-SENSOR", name + "pitch", math.degrees(sim.axes["pitch"].angle), -15.2, 0.3)
                self.check("LOOP-SENSOR", name + "never inhibited", first_failure(sim.recorder.ticks), None)

    def test_profile_matches_target(self):
        target = MechanicalA8(UPRIGHT, GAINS).properties
        for index, axis in ((1, "pitch"), (2, "yaw")):
            low, high, rate, age_us = core.limits(index)
            self.check("LOOP-LIMIT", f"{axis} minimum", math.degrees(low), float(target[f"gimbal_{axis}_min"]), 1e-4)
            self.check("LOOP-LIMIT", f"{axis} maximum", math.degrees(high), float(target[f"gimbal_{axis}_max"]), 1e-4)
            self.check("LOOP-LIMIT", f"{axis} speed", math.degrees(rate), float(target["gimbal_rate_max"]), 1e-4)
            self.check("LOOP-FAULT", f"{axis} sample age limit used here", age_us, 5000)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
