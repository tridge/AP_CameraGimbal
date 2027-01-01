import math
import struct
import unittest

from sitl.gimbal_sim import (A8_CAMERA_CPU, GIMBAL_MCU, TUNNEL_COMMAND,
                             a8_private_frame, parse_a8_private, parse_siyi, siyi_frame)
from .simulation import BASELINE, INERTIA, TORQUE_LIMIT, Controller, MechanicalA8, trial, tune


def from_camera(command, payload):
    return a8_private_frame(0x09, 1, command, payload, source=A8_CAMERA_CPU,
                            destination=GIMBAL_MCU)


class AxisTest(unittest.TestCase):
    def test_saturation_and_release(self):
        pid = Controller(*BASELINE, TORQUE_LIMIT)
        for sign in (1, -1):
            for _ in range(200):
                self.assertAlmostEqual(pid.torque(sign * 2, 0), sign * TORQUE_LIMIT)
            self.assertEqual(pid.integral_torque, 0)
            self.assertEqual(pid.torque(0, 0), 0)

    def test_integral_reaches_limit_and_unwinds(self):
        pid = Controller(0, 1, 0, TORQUE_LIMIT)
        self.assertAlmostEqual(pid.torque(1, 0, .03), TORQUE_LIMIT)
        self.assertAlmostEqual(pid.torque(-1, 0, .01), TORQUE_LIMIT - .01)

    def test_invalid_sample_clears_integral(self):
        pid = Controller(*BASELINE, TORQUE_LIMIT)
        for sample in [(0, 0, 0), (math.nan, 0, .001), (0, math.inf, .001)]:
            pid.torque(.1, 0)
            self.assertGreater(pid.integral_torque, 0)
            with self.assertRaises(ValueError):
                pid.torque(*sample)
            self.assertEqual(pid.integral_torque, 0)


class A8Test(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.gains = {name: tune(inertia) for name, inertia in INERTIA.items()}

    def test_tracking_with_disturbance(self):
        for name, inertia in INERTIA.items():
            for load, angle in [(1, 10), (1.25, -8), (0.9, 6)]:
                with self.subTest(axis=name, load=load):
                    score = trial(self.gains[name], inertia * load, angle)
                    self.assertLess(score, trial(BASELINE, inertia * load, angle))
                    self.assertTrue(math.isfinite(score))

    def test_tunneled_angle_and_attitude(self):
        for direction in (1, 2):
            with self.subTest(direction=direction):
                sim = MechanicalA8(direction, self.gains)
                sim.axes["roll"].angle = math.radians(5)
                sign = 1 if direction == 1 else -1
                payload = struct.pack("<hh", -120 * sign, -150 * sign)
                sim.handle_private(from_camera(TUNNEL_COMMAND, siyi_frame(1, 1, 0x0e, payload)))
                sim.advance(1800)
                self.assertAlmostEqual(sim.pitch, -15, delta=.25)
                self.assertAlmostEqual(sim.yaw, 12, delta=.25)
                self.assertAlmostEqual(sim.roll, 0, delta=.25)
                reply = sim.handle_private(from_camera(TUNNEL_COMMAND, siyi_frame(1, 2, 0x0d)))
                flags, _, src, dst, _, command, packet = parse_a8_private(reply)
                self.assertEqual((flags, src, dst, command),
                                 (0x0a, GIMBAL_MCU, A8_CAMERA_CPU, TUNNEL_COMMAND))
                _, _, opcode, attitude = parse_siyi(packet)
                self.assertEqual(opcode, 0x0d)
                yaw, pitch, roll = struct.unpack_from("<hhh", attitude)
                self.assertAlmostEqual(yaw, -120 * sign, delta=3)
                self.assertAlmostEqual(pitch, -150 if direction == 1 else -1650, delta=3)
                self.assertAlmostEqual(roll, 0, delta=3)

    def test_rate_stop_and_recenter(self):
        sim = MechanicalA8(1, self.gains)
        sim.handle_private(from_camera(0x06, struct.pack("<bb", 20, -20)))
        sim.advance(500)
        self.assertGreater(sim.yaw, -38)
        self.assertLess(sim.pitch, -20)
        sim.handle_private(from_camera(0x06, bytes(2)))
        sim.advance(500)
        self.assertAlmostEqual(sim.pitch_rate, 0, delta=.1)
        self.assertAlmostEqual(sim.yaw_rate, 0, delta=.1)
        sim.handle_private(from_camera(0x07, bytes([1])))
        sim.advance(1800)
        self.assertAlmostEqual(sim.pitch, 0, delta=.25)
        self.assertAlmostEqual(sim.yaw, 0, delta=.25)
