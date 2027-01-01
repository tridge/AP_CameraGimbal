#!/usr/bin/env python3
"""A8 gimbal simulator with the replacement firmware's link additions.

A protocol fixture for include/apcam/gimbal_mcu_link.h, not the replacement
controller: it does not run gimbal_mcu/core. The motion model is gimbal_sim.py.

--settings keeps parameters over a restart. --journal records each motion command
and storage write. --control is a JSON file, read whenever it changes, which sets:
state, mode, owner, health, faults, yielding, refusal (a number), status (false stops STATUS), old (no motors-off message), rearm (motors on again), deaf (ignore
parameter requests), drop_replies (lose the next N write or motors-off replies), storage_fails.
"""

import json
import math
import os
import struct
import sys
from pathlib import Path

try:
    from . import gimbal_sim as stock
except ImportError:
    import gimbal_sim as stock

STATUS, PARAM_READ, PARAM_WRITE, DISARM, HEALTH = 0x60, 0x61, 0x62, 0x63, 0x64
CONTROL_FREE, HAS_DISARM, UNSAVED, REDUCED, REFUSAL_SHIFT = 1, 2, 4, 8, 4
STATES = ("boot", "checks", "ready", "active", "fault", "update_pending")
OWNERS = ("none", "camera", "vehicle", "web", "diagnostic")
STORED, UNKNOWN, OUT_OF_RANGE, BUSY, STORAGE, READ_ONLY = range(6)
VERSION = "sitl-mcu 1.0"
# The settings of gimbal_mcu/protocols/core_settings.cpp with the sim_a8 profile.
# gimbal_mcu/tests/check_sim_settings.py fails if the two tables differ.
# name: type (1 integer), writable, default, minimum, maximum, unit


def axis_settings(axis, low, high, kd):
    gains = {"kp": 0.16, "ki": 0.005, "kd": kd}
    return {
        f"{axis}_rate_max": (0, 1, 60, 1, 60, "deg/s"),
        f"{axis}_accel_max": (0, 1, 1145.916, 10, 1145.916, "deg/s2"),
        f"{axis}_min": (0, 0, low, -360, 360, "deg"),
        f"{axis}_max": (0, 0, high, -360, 360, "deg"),
        f"{axis}_centre": (0, 0, 0, -360, 360, "deg"),
        **{f"{axis}_{name}": (0, 0, gain, gain, gain, "") for name, gain in gains.items()},
    }


PARAMETERS = {**axis_settings("roll", -30, 30, 0.005), **axis_settings("pitch", -90, 25, 0.009),
              **axis_settings("yaw", -135, 135, 0.009)}


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


class ReplacementGimbal(stock.Gimbal):
    def __init__(self, direction, backend, args):
        if backend != "a8":
            raise SystemExit("the replacement MCU messages are only defined for the A8")
        super().__init__(direction, backend)
        self.settings, self.journal, self.control_path = args.settings, args.journal, args.control
        self.values = {name: f32(item[2]) for name, item in PARAMETERS.items()}
        if self.settings and self.settings.exists():
            self.values.update(json.loads(self.settings.read_text()))
        self.control, self.control_stamp = {}, None
        self.boot_id = int.from_bytes(os.urandom(4), "little")
        self.next_status = 0
        self.last_write = None
        self.disarmed = self.unsaved = False

    def log(self, **event):
        if self.journal:
            with self.journal.open("a") as output:
                output.write(json.dumps(event) + "\n")

    def read_control(self):
        if not self.control_path or not self.control_path.exists():
            return
        stamp = self.control_path.stat().st_mtime_ns
        if stamp != self.control_stamp:
            self.control_stamp = stamp
            self.control = json.loads(self.control_path.read_text())
            self.disarmed = self.disarmed and not self.control.get("rearm")
            if not self.accepts_motion():
                self.target, self.commanded_rates = None, (0.0, 0.0)

    def state(self):
        state = self.control.get("state", "active")
        return "ready" if self.disarmed and state == "active" else state

    def control_free(self):
        return self.control.get("owner", "none") not in ("vehicle", "diagnostic")

    def accepts_motion(self):
        return self.state() == "active" and self.control_free()

    def extra_frames(self, now):
        self.read_control()
        if now < self.next_status or not self.control.get("status", True):
            return ()
        self.next_status = now + 0.2
        mode = 1 if self.target else 2 if any(self.commanded_rates) else 0
        flags = (0 if self.control.get("old") else HAS_DISARM) | (CONTROL_FREE if self.control_free() else 0) | (UNSAVED if self.unsaved else 0)
        flags |= (REDUCED if self.control.get("yielding") else 0) | self.control.get("refusal", 0) << REFUSAL_SHIFT
        payload = struct.pack("<BBBBBBBBIII24s", 1, STATES.index(self.state()),
                              self.control.get("mode", mode), OWNERS.index(self.control.get("owner", "none")),
                              self.control.get("health", 1), len(PARAMETERS), int(self.disarmed), flags,
                              self.control.get("faults", 0),
                              self.boot_id, int((now - self.started) * 1000) & 0xFFFFFFFF, VERSION.encode())
        health = struct.pack("<7BI", 1, 1, 1, 1, 1, 0, (1 if self.control.get("horizon") else 0) | (2 if self.disarmed else 0), self.boot_id)
        return (self.frame(0x08, STATUS, payload), self.frame(0x08, HEALTH, health))

    def frame(self, flags, command, payload):
        self.sequence = (self.sequence + 1) & 0xFFFF
        return stock.a8_private_frame(flags, self.sequence, command, payload)

    def handle_siyi(self, packet):
        _control, _sequence, opcode, payload = stock.parse_siyi(packet)
        if opcode in (0x07, 0x08, 0x0E):
            accepted = self.accepts_motion()
            self.log(motion=opcode, payload=payload.hex(), accepted=accepted)
            if not accepted:
                return None
        return super().handle_siyi(packet)

    def handle_private(self, data):
        self.read_control()
        _flags, _sequence, source, destination, link, command, payload = stock.parse_a8_private(data)
        if (link != stock.PRIVATE_LINK or command not in (PARAM_READ, PARAM_WRITE, DISARM, HEALTH) or
                source != stock.A8_CAMERA_CPU or destination != stock.GIMBAL_MCU):
            return super().handle_private(data)
        if command == HEALTH:
            self.log(answered=struct.unpack("<I", payload)[0] == self.boot_id)
            return None
        if self.control.get("deaf") or (command == DISARM and self.control.get("old")):
            return None
        if command == PARAM_READ:
            return self.read_parameter(payload)
        reply = self.disarm(payload) if command == DISARM else self.frame(0x0A, PARAM_WRITE, self.write_parameter(payload))
        if self.control.get("drop_replies", 0) > 0:
            self.control["drop_replies"] -= 1
            return None
        return reply

    def disarm(self, payload):
        request, boot_id = struct.unpack("<II", payload)
        if boot_id == self.boot_id:
            self.disarmed = True
            self.target, self.commanded_rates = None, (0.0, 0.0)
            self.log(disarmed=True)
        return self.frame(0x0A, DISARM, struct.pack("<IIB", request, self.boot_id, boot_id != self.boot_id))

    def read_parameter(self, payload):
        index, name = struct.unpack("<B16s", payload)
        name = name.rstrip(b"\0").decode("ascii", "replace")
        if index != 255:
            name = list(PARAMETERS)[index] if index < len(PARAMETERS) else ""
        if name not in PARAMETERS:
            return self.frame(0x0A, PARAM_READ, struct.pack("<B16sBB16s8s", index, name.encode(), 255, 0, b"", b""))
        kind, writable, default, low, high, unit = PARAMETERS[name]
        return self.frame(0x0A, PARAM_READ, struct.pack(
            "<B16sBBffff8s", index, name.encode(), kind, writable,
            self.values[name], low, high, default, unit.encode()))

    def write_parameter(self, payload):
        request, raw, value = struct.unpack("<I16sf", payload)
        if self.last_write and self.last_write[0] == payload:
            return self.last_write[1]
        name = raw.rstrip(b"\0").decode("ascii", "replace")
        result = self.store(name, value)
        reply = struct.pack("<I16sBf", request, raw, result, self.values.get(name, 0))
        self.last_write = (payload, reply) if result == STORED else None
        return reply

    def store(self, name, value):
        if name not in PARAMETERS:
            return UNKNOWN
        kind, writable, _default, low, high, _unit = PARAMETERS[name]
        if not writable:
            return READ_ONLY
        if not math.isfinite(value) or not f32(low) <= value <= f32(high) or (kind == 1 and value != int(value)):
            return OUT_OF_RANGE
        # A change restarts the controller, so the MCU refuses it while armed or in fault.
        if self.state() in ("active", "fault", "update_pending"):
            return BUSY
        if value == self.values[name] and not self.unsaved:
            return STORED
        self.unsaved = bool(self.control.get("storage_fails"))
        if self.unsaved:
            return STORAGE
        values = {**self.values, name: value}
        if self.settings:
            temporary = self.settings.with_suffix(".tmp")
            temporary.write_text(json.dumps(values))
            temporary.replace(self.settings)
        self.values = values
        self.log(stored=name, value=value)
        return STORED


def add_arguments(parser):
    parser.set_defaults(backend="a8")
    parser.add_argument("--settings", type=Path, help="JSON file holding the stored parameters")
    parser.add_argument("--journal", type=Path, help="append motion commands and storage writes")
    parser.add_argument("--control", type=Path, help="JSON file which sets the reported conditions")


if __name__ == "__main__":
    sys.exit(stock.main(ReplacementGimbal, add_arguments))
