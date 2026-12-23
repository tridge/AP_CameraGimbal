#!/usr/bin/env python3
"""MT11/A8/ZR10 gimbal-controller simulator using the private protocol over UDP."""

import argparse
import math
import os
import select
import signal
import socket
import struct
import sys
import time
from pathlib import Path

try:
    from .target_properties import TARGETS, transform
except ImportError:
    from target_properties import TARGETS, transform


MT11_CAMERA_CPU = 0x34
A8_CAMERA_CPU = 0x2C
GIMBAL_MCU = 0x2E
PRIVATE_LINK = 0x6B
TUNNEL_COMMAND = 0x16


def crc16(data):
    value = 0
    for byte in data:
        value ^= byte << 8
        for _ in range(8):
            value = ((value << 1) ^ 0x1021) & 0xFFFF if value & 0x8000 else (value << 1) & 0xFFFF
    return value


def crc8(data):
    value = 0
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = ((value >> 1) ^ 0x8C) if value & 1 else value >> 1
    return value


def mt11_private_frame(control, sequence, command, payload=b"", *,
                       source=GIMBAL_MCU, destination=MT11_CAMERA_CPU, link=PRIVATE_LINK):
    header = bytearray(12)
    header[0] = 0xAA
    header[1] = control
    header[2] = 3
    struct.pack_into("<H", header, 3, len(payload))
    header[5] = crc8(header[:5])
    struct.pack_into("<H", header, 6, sequence)
    header[8] = source
    header[9] = destination
    header[10] = link
    header[11] = command
    result = bytes(header) + payload
    return result + struct.pack("<H", crc16(result))


def parse_mt11_private(data):
    if len(data) < 14 or data[0] != 0xAA or data[2] != 3 or crc8(data[:5]) != data[5]:
        raise ValueError("bad private header")
    payload_length = struct.unpack_from("<H", data, 3)[0]
    if len(data) != payload_length + 14 or crc16(data[:-2]) != struct.unpack_from("<H", data, len(data) - 2)[0]:
        raise ValueError("bad private length or CRC")
    sequence = struct.unpack_from("<H", data, 6)[0]
    return data[1], sequence, data[8], data[9], data[10], data[11], data[12:-2]


def a8_private_frame(control, sequence, command, payload=b"", *,
                     source=GIMBAL_MCU, destination=A8_CAMERA_CPU, link=PRIVATE_LINK):
    if len(payload) > 255:
        raise ValueError("A8 private payload is too large")
    header = bytearray((
        0xAA, control, 0x02, len(payload), 0, sequence & 0xFF,
        sequence >> 8, source, destination, link, command,
    ))
    header[4] = crc8(header[:4])
    result = bytes(header) + payload
    return result + struct.pack("<H", crc16(result))


def parse_a8_private(data):
    if (len(data) < 13 or data[0] != 0xAA or data[2] != 0x02 or
            crc8(data[:4]) != data[4]):
        raise ValueError("bad A8 private header")
    payload_length = data[3]
    if (len(data) != payload_length + 13 or
            crc16(data[:-2]) != struct.unpack_from("<H", data, len(data) - 2)[0]):
        raise ValueError("bad A8 private length or CRC")
    sequence = struct.unpack_from("<H", data, 5)[0]
    return data[1], sequence, data[7], data[8], data[9], data[10], data[11:-2]


def siyi_frame(control, sequence, opcode, payload=b""):
    result = struct.pack("<BBBHHB", 0x55, 0x66, control, len(payload), sequence, opcode) + payload
    return result + struct.pack("<H", crc16(result))


def parse_siyi(data):
    if len(data) < 10 or data[:2] != b"\x55\x66":
        raise ValueError("bad SIYI header")
    payload_length = struct.unpack_from("<H", data, 3)[0]
    if len(data) != payload_length + 10 or crc16(data[:-2]) != struct.unpack_from("<H", data, len(data) - 2)[0]:
        raise ValueError("bad SIYI length or CRC")
    return data[2], struct.unpack_from("<H", data, 5)[0], data[7], data[8:-2]


def signed_byte(value):
    return value - 256 if value >= 128 else value


def clamp(value, minimum, maximum):
    return max(minimum, min(maximum, value))


class Gimbal:
    def __init__(self, mounting_direction, backend="mt11"):
        self.stream_hz = 0 if backend in ("mt11", "c11") else 10
        self.encoder_hz = 0     # MT11 joint encoder stream
        self.backend = backend
        self.properties = TARGETS[backend]
        self.mounting_direction = mounting_direction
        self.yaw = -38.0 if backend != "mt11" else 0.0
        self.pitch = -20.0
        self.roll = 0.0
        self.yaw_rate = 0.0
        self.pitch_rate = 0.0
        self.commanded_rates = (0.0, 0.0)
        self.target = None
        self.private_rate_active = False
        self.mode = 0
        self.laser = None       # None: a range is given whatever the laser state
        self.zoom = 1.0
        self.zoom_rate = 0.0
        self.sequence = 1
        self.measure = False
        self.measure_source = 0
        self.last_update = time.monotonic()
        self.started = self.last_update
        self.attitude_window = 0
        self.attitude_count = 0
        self.external_attitude = False
        self.drive_enabled = True
        self.gyro_complete_at = None

    def update_attitude_window(self):
        # MT11 11/B4 reports the last completed second. SITL has only
        # the SDK/22 input, no native MAVLink stream into the MCU.
        window = int(time.monotonic() - self.started)
        if window != self.attitude_window:
            self.external_attitude = window == self.attitude_window + 1 and self.attitude_count >= 6
            self.attitude_window = window
            self.attitude_count = 0

    def update(self):
        now = time.monotonic()
        elapsed = min(now - self.last_update, 0.25)
        self.last_update = now
        self.zoom = clamp(self.zoom + self.zoom_rate * elapsed, 1, self.properties['zoom_max'])
        if not self.drive_enabled:
            # Motors released: commands are not executed.
            self.yaw_rate = self.pitch_rate = 0.0
        elif self.target is not None:
            target_yaw, target_pitch = self.target
            maximum_step = self.properties["gimbal_rate_max"] * elapsed
            yaw_error = target_yaw - self.yaw
            if self.properties["gimbal_yaw_continuous"]:
                yaw_error = self.wrap_angle(yaw_error)
            pitch_error = target_pitch - self.pitch
            yaw_step = clamp(yaw_error, -maximum_step, maximum_step)
            pitch_step = clamp(pitch_error, -maximum_step, maximum_step)
            self.yaw = self.constrain_yaw(self.yaw + yaw_step)
            self.pitch = clamp(self.pitch + pitch_step, self.properties["gimbal_pitch_min"], self.properties["gimbal_pitch_max"])
            self.yaw_rate = yaw_step / elapsed if elapsed > 0 else 0.0
            self.pitch_rate = pitch_step / elapsed if elapsed > 0 else 0.0
            if abs(yaw_error) < 0.1 and abs(pitch_error) < 0.1:
                self.target = None
                self.yaw_rate = 0.0
                self.pitch_rate = 0.0
                self.commanded_rates = (0.0, 0.0)
        else:
            tau = self.properties.get("sim_rate_time_constant", 0)
            steps, rates = [], []
            for actual, demand in zip((self.pitch_rate, self.yaw_rate), self.commanded_rates):
                if tau > 0:
                    decay = math.exp(-elapsed / tau)
                    steps.append(demand * elapsed + (actual - demand) * tau * (1 - decay))
                    rates.append(demand + (actual - demand) * decay)
                else:
                    steps.append(demand * elapsed)
                    rates.append(demand)
            self.pitch_rate, self.yaw_rate = rates
            self.yaw = self.constrain_yaw(self.yaw + steps[1])
            self.pitch = clamp(self.pitch + steps[0], self.properties["gimbal_pitch_min"], self.properties["gimbal_pitch_max"])

    def vendor_rate_response(self, axis, command):
        """Map a quantised SDK command to physical motion, not desired rate.

        Optional target curves contain signed (command, deg/s) pairs. Signed
        knots allow different positive/negative response. Unmeasured commands
        extrapolate the nearest segment; calibration notes document coverage.
        """
        command = clamp(command, -100, 100)
        if command == 0:
            return 0.0
        # MT11 private demands use the same scaling without the SDK deadband.
        curve = None if self.private_rate_active else self.properties.get("sim_" + axis + "_rate_curve")
        if curve:
            if len(curve) < 4 or len(curve) % 2 or any(
                    curve[i] >= curve[i + 2] for i in range(0, len(curve) - 2, 2)):
                raise ValueError("invalid " + axis + " rate response curve")
            segment = len(curve) - 4
            for i in range(0, len(curve) - 2, 2):
                if command <= curve[i + 2]:
                    segment = i
                    break
            x1, y1, x2, y2 = curve[segment:segment + 4]
            rate = y1 + (command - x1) * (y2 - y1) / (x2 - x1)
        else:
            rate = command * self.properties["vendor_" + axis + "_rate_full_scale"] / 100
        return rate * self.properties.get("sim_" + axis + "_rate_gain", 1.0)

    def constrain_yaw(self, value):
        if self.properties["gimbal_yaw_continuous"]:
            return self.wrap_angle(value)
        return clamp(value,self.properties["gimbal_yaw_min"],self.properties["gimbal_yaw_max"])

    @staticmethod
    def wrap_angle(value):
        return (value + 180.0) % 360.0 - 180.0

    def wire_pose(self, channel="feedback", rates=False):
        vector = (0, self.pitch_rate, self.yaw_rate) if rates else (self.roll, self.pitch, self.yaw)
        return transform(self.properties, channel, self.mounting_direction == 2,
                         vector, rates=rates, inverse=True)

    def wire_pitch(self):
        return self.wire_pose()[1]

    def wire_pitch_rate(self):
        return self.wire_pose(rates=True)[1]

    def attitude(self):
        roll, pitch, yaw = self.wire_pose()
        roll_rate, pitch_rate, yaw_rate = self.wire_pose(rates=True)
        return struct.pack("<hhhhhh", *[round(v * 10) for v in
                           (yaw, pitch, roll, yaw_rate, pitch_rate, roll_rate)])

    def encoders(self):
        # the model has no base motion, so the joints follow the attitude
        roll, pitch, yaw = self.wire_pose()
        return struct.pack("<hhh", round(yaw * 10), round(pitch * 10), round(roll * 10))

    def stream_encoders(self):
        sequence = self.sequence
        self.sequence = (self.sequence + 1) & 0xFFFF
        return mt11_private_frame(0x0A, sequence, TUNNEL_COMMAND,
                                  siyi_frame(2, sequence, 0x26, self.encoders()))

    def private_attitude(self):
        roll, pitch, yaw = self.wire_pose("private_feedback")
        return struct.pack("<hhh", round((yaw % 360) * 10), round(pitch * 10), round(roll * 10))

    def mt11_imu(self):
        # Idealized zero-roll IMU with gravity only and a steady 55 C heater.
        _, pitch, yaw = self.wire_pose(rates=True)
        sign = -1 if self.mounting_direction == 2 else 1
        # Pitch rotates about IMU X. Yaw rotates about the vertical in IMU axes.
        angle = math.radians(self.pitch)
        vertical_y, vertical_z = math.sin(angle), sign * math.cos(angle)
        rates = (sign * pitch, yaw * vertical_y, yaw * vertical_z)
        gyro = [int(v * 32768 / 6500) for v in (*rates, math.hypot(*rates))]
        return struct.pack('<9iBB', *gyro, 0, int(100 * vertical_y),
                           int(100 * vertical_z), 100, 5500, 1, 3)

    def set_rates(self, payload, private=False):
        self.private_rate_active = private and any(payload)
        self.update()
        self.target = None
        # Rate command 0x07 is positive right on both controllers even
        # though MT11 attitude report 0x0d is positive left.
        _, pitch_rate, yaw_rate = transform(
            self.properties, "rate_command", self.mounting_direction == 2,
            (0, self.vendor_rate_response("pitch", signed_byte(payload[1])),
             self.vendor_rate_response("yaw", signed_byte(payload[0]))), rates=True, inverse=True)
        self.commanded_rates = (pitch_rate, yaw_rate)
        if not self.properties.get("sim_rate_time_constant", 0):
            self.pitch_rate, self.yaw_rate = self.commanded_rates

    def handle_siyi(self, packet):
        _control, sequence, opcode, payload = parse_siyi(packet)
        reply = None
        if opcode == 0x01:
            if getattr(self, "no_version_reply", False): return None
            reply = (bytes.fromhex("0901007b0102007a06010079") if self.backend=="zt30"
                     else bytes((0, 4, 9, 1, 0, 0, 0, 4, 9, 0, 0, 0)))
        elif opcode == 0x02:
            # AP_Mount_Siyi recognises the MT11's ZT30-compatible command set
            # from the standard SIYI 7A hardware prefix.
            reply = {"mt11": b"7A-MT11-SITL", "a8": b"73-A8-SITL", "zr10": b"6B-ZR10-SITL", "zt30": b"7A-ZT30-SITL"}[self.backend]
        elif opcode == 0x07 and len(payload) == 2:
            if not self.private_rate_active:
                self.set_rates(payload)
        elif opcode == 0x08 and len(payload) == 1:
            if payload[0] == 1:
                self.target = (0.0, 0.0)
            elif payload[0] == 2:
                self.target = (self.yaw, self.properties["gimbal_pitch_min"])
            elif payload[0] == 3:
                self.target = (self.yaw, self.properties["gimbal_pitch_max"])
            reply = b"\x01"
        elif opcode == 0x0C and len(payload) == 1 and 3 <= payload[0] <= 5:
            self.mode = payload[0] - 3
            reply = bytes((self.mode,))
            opcode = 0x19
        elif opcode == 0x0D and not payload:
            reply = self.attitude()
        elif opcode == 0x0E and len(payload) >= 4:
            yaw, pitch = struct.unpack_from("<hh", payload)
            self.update()
            _, pitch, yaw = transform(self.properties, "angle_command",
                                       self.mounting_direction == 2, (0, pitch / 10, yaw / 10), inverse=True)
            self.target = (clamp(yaw, self.properties["gimbal_yaw_min"], self.properties["gimbal_yaw_max"]),
                           clamp(pitch, self.properties["gimbal_pitch_min"], self.properties["gimbal_pitch_max"]))
            reply = self.attitude()[:6]
        elif opcode == 0x15 and not payload:
            if self.laser is False:
                return None     # as the MT11: no range while the laser is off
            distance_dm = round(125 + 20 * math.sin((time.monotonic() - self.started) * 0.7))
            reply = struct.pack("<H", distance_dm)
        elif opcode == 0x17 and not payload:
            reply = struct.pack("<ii", 1491234567, -351234567)
        elif opcode == 0x18 and not payload:
            reply = bytes((int(self.zoom), round((self.zoom % 1) * 10)))
        elif opcode == 0x16 and not payload:
            reply = bytes((int(self.properties["zoom_max"]), 0))
        elif opcode == 0x19 and not payload:
            reply = bytes((self.mode,))
        elif opcode == 0x26 and not payload and self.backend == "mt11":
            reply = self.encoders()
        elif opcode == 0x25 and len(payload) == 2 and payload[0] == 3 and self.backend == "mt11":
            self.encoder_hz = {0: 0, 1: 2, 2: 4, 3: 5, 4: 10, 5: 20, 6: 50, 7: 100}.get(payload[1], 0)
            reply = bytes((3,))
        elif opcode in (0x22, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x32, 0x3E, 0x71):
            if self.backend == "mt11" and opcode == 0x22 and len(payload) == 28:
                self.update_attitude_window()
                self.attitude_count += 1
            if opcode == 0x32 and payload and self.laser is not None:
                self.laser = payload[0] != 0
            reply = b"\x01"
        if reply is None:
            return None
        return siyi_frame(2, sequence, opcode, reply)

    def apply_preset(self, preset):
        self.update()
        # 1: centre both; 2: centre yaw and look down;
        # 3: centre yaw only; 4: look down, preserving yaw.
        yaw = self.yaw if preset == 4 else 0.0
        pitch = self.pitch if preset == 3 else (
            -90.0 if preset in (2, 4) else 0.0)
        self.target = (yaw, clamp(pitch, self.properties['gimbal_pitch_min'],
                                  self.properties['gimbal_pitch_max']))
        self.commanded_rates = (0.0, 0.0)

    def handle_private(self, data):
        if self.backend == "c11":
            if (len(data) < 12 or data[:5] != b"#TPUG" or data[6:7] != b"w"
                    or int(data[5:6], 16) != len(data) - 12
                    or int(data[-2:], 16) != sum(data[:-2]) % 256):
                raise ValueError("invalid C11 UART frame")
            command, payload = data[7:10], data[10:-2]
            if command == b"GAA":
                self.stream_hz = int(payload, 16)
            elif command == b"GAM" and len(payload) == 12:
                def degrees(field):
                    return int.from_bytes(bytes.fromhex(field.decode()), "big", signed=True) / 100
                _, pitch, yaw = transform(self.properties, "angle_command", self.mounting_direction == 2,
                                          (0, degrees(payload[6:10]), degrees(payload[:4])), inverse=True)
                self.target = (yaw, pitch)
            elif command == b"GSM" and payload == b"0000":
                self.target = None
                self.commanded_rates = (0, 0)
            return None

        if self.properties['vendor_protocol'] == 2:
            if len(data) != 40 or data[:2] != b"\xa9\x5b" or crc16(data):
                raise ValueError("bad XFRobot MCU frame")
            if not data[7] & 0x40:
                roll, pitch, yaw = (struct.unpack_from('<h', data, offset)[0] / 100 for offset in (5, 8, 11))
                _, pitch, yaw = transform(self.properties, 'angle_command', self.mounting_direction == 2,
                                          (roll, pitch, yaw), inverse=True)
                self.target = (yaw, pitch)
            return self.z1_attitude()

        if self.backend != "mt11":
            parsed = parse_a8_private(data)
            camera_cpu = A8_CAMERA_CPU
        else:
            parsed = parse_mt11_private(data)
            camera_cpu = MT11_CAMERA_CPU
        _control, _sequence, source, destination, link, command, payload = parsed
        if destination == GIMBAL_MCU and link == 0x11:
            if _control not in (0x08, 0x09):
                return None
            if self.backend == "a8" and command in (0x9A, 0x9B):
                # A8 firmware needs camera-originated 6b/06,07 translations.
                return None
            # Native commands share the stock MCU's SDK motion handlers.
            # See docs/unigcs.md for capture and firmware evidence.
            reply = None
            if command == 0xA0 and not payload:
                reply = bytes.fromhex("0600018a000000000601008a00000000000001") if self.backend == 'mt11' else (
                    bytes((9, 4, 0, 0, 0, 0, 0, 0, 9, 4, 0, 0, 0, 0, 0, 0, 0, 0, 1)))
            elif command == 0x79 and not payload:
                reply = self.mt11_imu()
            elif command == 0x7a and payload in (bytes([0]), bytes([1])):
                self.drive_enabled = bool(payload[0])
            elif command == 0x78 and len(payload) == 1:
                moving = math.hypot(self.yaw_rate, self.pitch_rate) > 0.3
                if payload[0] == 2:
                    reply = bytes((2, moving))
                elif payload[0] == 1:
                    self.gyro_complete_at = time.monotonic() + 1.875
                elif payload[0] == 0:
                    result = 0
                    if self.gyro_complete_at is not None and time.monotonic() >= self.gyro_complete_at:
                        result = 2 if self.drive_enabled else 5 if moving else 1
                        self.gyro_complete_at = None
                    reply = bytes((0, result != 0, result))
            elif command == 0xB4 and not payload:
                if self.backend == 'mt11':
                    self.update_attitude_window()
                    reply = bytes((self.external_attitude,))
                else:
                    reply = bytes((self.mounting_direction,))
            elif command == 0xC2 and not payload:
                reply = b"\x00"  # observed stock startup response; meaning unconfirmed
            elif self.backend == 'mt11' and command == 0xBA and not payload:
                reply = bytes((self.measure, 2))
            elif self.backend == 'mt11' and command == 0xBB and payload in (b'\x00', b'\x01'):
                self.measure = bool(payload[0])
                self.measure_source = source
                reply = payload
            elif command == 0x9A and len(payload) == 2:
                if all(-100 <= value <= 100 for value in struct.unpack('<bb', payload)):
                    self.set_rates(payload, private=self.backend == "mt11")
                    reply = b"\x01"
            elif command == 0x9B and len(payload) == 1:
                if 1 <= payload[0] <= 4:
                    self.apply_preset(payload[0])
                    reply = b"\x01"
                else:
                    reply = b"\x00"
            # MT11 IMU snapshot replies even without the ACK bit.
            if reply is None or (not _control & 1 and command != 0x79):
                return None
            self.sequence = (self.sequence + 1) & 0xFFFF
            build = mt11_private_frame if self.backend == 'mt11' else a8_private_frame
            return build(0x0A, self.sequence, command, reply, destination=source, link=link)
        if source != camera_cpu or destination != GIMBAL_MCU or link != PRIVATE_LINK:
            return None
        reply = None
        if self.backend == "a8" and command in (0x06, 0x07):
            if _control not in (0x08, 0x09):
                return None
            if command == 0x06 and len(payload) == 2:
                if all(-100 <= value <= 100 for value in struct.unpack('<bb', payload)):
                    self.handle_siyi(siyi_frame(0, _sequence, 0x07, payload))
            elif command == 0x07 and len(payload) == 1 and 1 <= payload[0] <= 4:
                # Inverted A8 hardware only honoured native yaw centring;
                # the camera backend must supply explicit pitch targets.
                if self.mounting_direction != 2 or payload[0] == 3:
                    self.apply_preset(payload[0])
            return None
        if self.backend == "zr10" and command in (0x04, 0x05, 0x06, 0x07, 0x37):
            if command == 0x37 and len(payload) == 2:
                self.update()
                self.zoom_rate = 0.0
                self.zoom = clamp(payload[0] + payload[1] * .1, 1, 30)
            elif command == 0x04 and len(payload) == 1:
                self.update()
                self.zoom_rate = clamp(signed_byte(payload[0]), -1, 1)
            elif command in (0x06, 0x07):
                self.handle_siyi(siyi_frame(1, _sequence, {0x06: 0x07, 0x07: 0x08}[command], payload))
            return None
        if command == 0x17:
            reply = bytes((self.mounting_direction,))
        elif self.backend != "mt11" and command == 0x15:
            if payload:
                self.mode = payload[0]
            reply = bytes((self.mode,))
        elif command == TUNNEL_COMMAND:
            reply = self.handle_siyi(payload)
        if reply is None:
            return None
        sequence = self.sequence
        self.sequence = (self.sequence + 1) & 0xFFFF
        if self.backend != "mt11":
            return a8_private_frame(0x0A, sequence, command, reply)
        return mt11_private_frame(0x0A, sequence, command, reply)

    def z1_attitude(self):
        reply = bytearray(24)
        reply[:2] = b"\xb5\x9a"
        roll, pitch, yaw = self.wire_pose()
        for offset, value in ((12, roll), (14, pitch), (16, yaw), (18, pitch), (20, roll), (22, yaw)):
            struct.pack_into('<h', reply, offset, round(value * 100))
        return bytes(reply) + struct.pack('>H', crc16(reply))

    def stream_attitude(self):
        if self.backend == "c11":
            roll, pitch, yaw = self.wire_pose("private_feedback")
            frame = b"#tpUGCrGAC" + "".join(f"{round(v * 100) & 0xffff:04X}"
                                             for v in (yaw, pitch, roll)).encode()
            return frame + f"{sum(frame) % 256:02X}".encode()
        if self.properties['vendor_protocol'] == 2:
            return self.z1_attitude()

        if self.backend == "mt11":
            return None
        sequence = self.sequence
        self.sequence = (self.sequence + 1) & 0xFFFF
        return a8_private_frame(0x0A, sequence, 0x50,
                                self.private_attitude())


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=37261)
    parser.add_argument("--backend", choices=tuple(TARGETS), default="mt11")
    parser.add_argument("--orientation", choices=("upright", "inverted"), default="upright")
    parser.add_argument("--no-version-reply", action="store_true", help="simulate unknown MCU firmware versions")
    parser.add_argument("--laser-off", action="store_true",
                        help="give no laser range until the laser is turned on, as the MT11 does")
    parser.add_argument("--ready-file", type=Path,
                        help="create this file after the UDP socket is bound")
    return parser.parse_args()


def main():
    args = parse_args()
    if not 0 <= args.port <= 65535:
        raise SystemExit("port must be in 0..65535 (zero selects a free port)")
    stop = False

    def request_stop(_signum, _frame):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, request_stop)
    signal.signal(signal.SIGTERM, request_stop)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.host, args.port))
    bound_host, bound_port = sock.getsockname()
    gimbal = Gimbal(2 if args.orientation == "inverted" else 1, args.backend)
    gimbal.no_version_reply = args.no_version_reply
    if args.laser_off:
        gimbal.laser = False
    if args.ready_file is not None:
        args.ready_file.parent.mkdir(parents=True, exist_ok=True)
        temporary = args.ready_file.with_name(
            args.ready_file.name + f".{os.getpid()}.tmp")
        try:
            temporary.write_text(f"{bound_host}:{bound_port}\n", encoding="ascii")
            temporary.replace(args.ready_file)
        finally:
            temporary.unlink(missing_ok=True)
    print(f"gimbal-sim listening on udp://{bound_host}:{bound_port} "
          f"backend={args.backend} orientation={args.orientation}", flush=True)
    peer = None
    next_stream = time.monotonic() + 0.1
    next_measure = time.monotonic()
    next_encoders = time.monotonic()
    try:
        while not stop:
            wait = 0.05
            if peer is not None and gimbal.encoder_hz:
                wait = min(wait, max(next_encoders - time.monotonic(), 0))
            readable, _, _ = select.select((sock,), (), (), wait)
            gimbal.update()
            if readable:
                try:
                    data, peer = sock.recvfrom(8192)
                except (ConnectionResetError, ConnectionRefusedError):
                    # Windows reports ICMP port-unreachable on recvfrom when
                    # the camera restarts. Wait for its new UART connection.
                    peer = None
                    continue
                try:
                    reply = gimbal.handle_private(data)
                except (ValueError, struct.error) as error:
                    print(f"gimbal-sim rejected {len(data)} bytes from {peer}: {error}", file=sys.stderr, flush=True)
                else:
                    if reply is not None:
                        sock.sendto(reply, peer)
            now = time.monotonic()
            if peer is not None and gimbal.measure and now >= next_measure:
                next_measure = now + 1
                distance_dm = round(125 + 20 * math.sin((now - gimbal.started) * .7))
                for command, payload in ((0x89, struct.pack('<I', distance_dm)), (0xB0, bytes(8))):
                    gimbal.sequence = (gimbal.sequence + 1) & 0xffff
                    sock.sendto(mt11_private_frame(0x08, gimbal.sequence, command, payload,
                        destination=gimbal.measure_source, link=0x11), peer)
            if peer is not None and gimbal.encoder_hz and now >= next_encoders:
                sock.sendto(gimbal.stream_encoders(), peer)
                next_encoders += 1 / gimbal.encoder_hz
                if next_encoders < now:
                    next_encoders = now + 1 / gimbal.encoder_hz
            if peer is not None and gimbal.stream_hz and now >= next_stream:
                sock.sendto(gimbal.stream_attitude(), peer)
                next_stream = now + 1 / gimbal.stream_hz
    finally:
        sock.close()
        if args.ready_file is not None:
            args.ready_file.unlink(missing_ok=True)
    print("gimbal-sim stopped", flush=True)


if __name__ == "__main__":
    main()
