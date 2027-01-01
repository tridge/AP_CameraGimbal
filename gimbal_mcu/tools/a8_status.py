"""Status request 0x70 of the replacement A8 gimbal firmware: request and decoder.

No transport. Send request() to the gimbal's USB serial port and pass what comes back to
decode(). The factory loader and stock application do not answer this request.
"""
import struct

import a8_loader_protocol as proto

COMMAND = 0x70
REFUSED, FLASH_FAILED = 0xEE, 0xE1
HEALTH = ("crystal", "imu_found", "imu_valid", "encoder_yaw", "encoder_roll", "encoder_pitch",
          "healthy", "usb_serviced", "motors_active", "heater_cut_off")
LAYOUT = struct.Struct("<B20sHHHBBIIHBBIIIIIIHHH")
FIELDS = ("layout", "build_id", "boots", "unfinished_boots", "crashes", "guard_status", "warm_boot",
          "reset_flags", "uptime_ms", "health", "controller_state", "config_error", "controller_faults",
          "sensor_timeouts", "fault_count", "fault_cause", "fault_pc", "fault_cfsr", "usb_bus_resets",
          "usb_restarts", "usb_dropped_replies")


def request() -> bytes:
    return proto.build_frame(COMMAND)


def frames(data: bytes):
    """Every well-formed reply as (command, sequence, payload)."""
    i = 0
    while i + 12 <= len(data):
        end = i + 11 + data[i + 3]
        if data[i] == 0xAA and data[i + 4] == 0x55 and data[i + 7:i + 10] == b"\x2e\xd0\xf0" \
                and end < len(data) and data[end] == 0x66:
            yield data[i + 10], data[i + 5] | data[i + 6] << 8, data[i + 11:end]
            i = end + 1
        else:
            i += 1


def decode(data: bytes) -> dict:
    """The last status reply in data. Raises ValueError if there is none."""
    payloads = [p for command, _, p in frames(data) if command == COMMAND and len(p) == LAYOUT.size and p[0] == 1]
    if not payloads:
        raise ValueError("no status reply")
    status = dict(zip(FIELDS, LAYOUT.unpack(payloads[-1])))
    status["build_id"] = status["build_id"].hex()
    status["health"] = [name for bit, name in enumerate(HEALTH) if status["health"] >> bit & 1]
    return status
