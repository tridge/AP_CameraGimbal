"""Python view of Gimbal::Controller built for one simulated A8 board."""
import ctypes as ct
import os
from pathlib import Path

LIBRARY = Path(os.environ.get("GIMBAL_CONTROLLER_LIB") or
               Path(__file__).resolve().parents[2] / "build/gimbal_mcu/controller_sim_a8.so")
AXES = ("roll", "pitch", "yaw")
ALL_AXES = 7
CAMERA = 1  # Source::CAMERA
HOLD, ANGLE, RATE, RECENTER, KEEP_ALIVE = range(5)
STATES = ("BOOT", "CHECKS", "READY", "ACTIVE", "FAULT", "UPDATE_PENDING")
FAULTS = ("CONFIG", "TIME_REVERSED", "TIME_EARLY", "DEADLINE_MISSED", "SAMPLE_FUTURE", "SAMPLE_REVERSED",
          "SAMPLE_STALE", "AXIS_INVALID", "NON_FINITE", "OUT_OF_TRAVEL", "OVERSPEED", "DRIVE", "CONTROL",
          "OPPOSED", "STALLED", "TRACKING", "SENSOR_MISMATCH", "OVERLOAD", "UNCALIBRATED")
DEGRADED = ("NONE", "HELD", "TRACKING")
RESULTS = ("NONE", "ACCEPTED", "NOT_ACTIVE", "BAD_SOURCE", "FUTURE", "EXPIRED", "REPLAYED", "BAD_LIFETIME",
           "LEASE_HELD", "BAD_MODE", "BAD_FRAME", "BAD_AXES", "BAD_TARGET", "NO_ATTITUDE", "NO_HEADING")
STOPS = ("NONE", "DISARMED", "LEASE_EXPIRED", "FAULT", "UPDATE")
VOLTAGE = 4  # Drive_Kind::VOLTAGE
Vector = ct.c_float * 3


class Attitude(ct.Structure):
    _fields_ = [("time_us", ct.c_uint64), ("quaternion_wxyz", ct.c_float * 4), ("valid", ct.c_bool)]


class Sample(ct.Structure):
    _fields_ = [("time_us", ct.c_uint64), ("angle_rad", Vector), ("rate_rads", Vector), ("valid_axes", ct.c_uint8),
                ("drive_fault_axes", ct.c_uint8), ("calibrated_axes", ct.c_uint8),
                ("drive_fault_time_us", ct.c_uint64), ("aircraft", Attitude)]


class Command(ct.Structure):
    _fields_ = [("receipt_us", ct.c_uint64), ("expiry_us", ct.c_uint64), ("angle_rad", Vector), ("rate_rads", Vector),
                ("source", ct.c_uint8), ("mode", ct.c_uint8), ("earth_axes", ct.c_uint8), ("axes", ct.c_uint8),
                ("takeover", ct.c_bool)]


class AxisOutput(ct.Structure):
    _fields_ = [("kind", ct.c_uint8), ("torque_nm", ct.c_float), ("rate_rads", ct.c_float), ("position_rad", ct.c_float),
                ("voltage_v", ct.c_float)]


class Output(ct.Structure):
    _fields_ = [("enabled_axes", ct.c_uint8), ("axis", AxisOutput * 3), ("state", ct.c_uint8),
                ("fault_bits", ct.c_uint32), ("primary_fault", ct.c_uint8), ("fault_time_us", ct.c_uint64),
                ("stop_reason", ct.c_uint8), ("command_result", ct.c_uint8), ("lease_source", ct.c_uint8),
                ("saturated_axes", ct.c_uint8), ("setpoint_rad", Vector), ("setpoint_rads", Vector), ("unproven_axes", ct.c_uint8), ("degraded_axes", ct.c_uint8),
                ("degraded_reason", ct.c_uint8 * 3), ("uncalibrated_axes", ct.c_uint8),
                ("drive_fault_time_us", ct.c_uint64), ("probing", ct.c_bool)]


library = ct.CDLL(str(LIBRARY))
library.gimbal_init.argtypes = [ct.c_void_p, Vector * 3]
library.gimbal_init.restype = ct.c_uint8
library.gimbal_arm.argtypes = [ct.c_void_p, ct.c_uint8]
library.gimbal_arm.restype = ct.c_bool
library.gimbal_disarm.argtypes = [ct.c_void_p]
library.gimbal_disarm.restype = None
library.gimbal_clear_fault.argtypes = [ct.c_void_p]
library.gimbal_clear_fault.restype = ct.c_bool
library.gimbal_step.argtypes = [ct.c_void_p, ct.c_uint64, ct.POINTER(Sample), ct.POINTER(Command), ct.POINTER(Output)]
library.gimbal_step.restype = None
library.gimbal_limits.argtypes = [ct.c_uint8, Vector, ct.POINTER(ct.c_uint32)]
library.gimbal_limits.restype = None

library.gimbal_board.restype = ct.c_char_p
BOARD = library.gimbal_board().decode()
_gains = (Vector * 3)()
library.gimbal_default_gains(_gains)
DEFAULT_GAINS = {name: tuple(axis) for name, axis in zip(AXES, _gains)}

_sizes = (ct.c_size_t * 4)()
library.gimbal_sizes(_sizes)
if tuple(_sizes[1:]) != tuple(ct.sizeof(record) for record in (Sample, Command, Output)):
    raise ImportError("controller records do not match sim/controller.py")


def limits(axis):
    """Return (min_rad, max_rad, rate_max_rads, sample_age_max_us) of one profile axis."""
    values, age = Vector(), ct.c_uint32()
    library.gimbal_limits(axis, values, ct.byref(age))
    return (*values, age.value)


class Controller:
    """One caller-owned instance. gains holds (kp, ki, kd) in roll, pitch, yaw order."""

    def __init__(self, gains):
        self._storage = ct.create_string_buffer(_sizes[0] + 16)
        address = ct.addressof(self._storage)
        self._handle = ct.c_void_p(address + -address % 16)
        error = library.gimbal_init(self._handle, (Vector * 3)(*(Vector(*axis) for axis in gains)))
        if error:
            raise ValueError(f"controller refused its configuration, Config_Error {error}")

    def arm(self, source=CAMERA):
        return library.gimbal_arm(self._handle, source)

    def disarm(self):
        library.gimbal_disarm(self._handle)

    def clear_fault(self):
        return library.gimbal_clear_fault(self._handle)

    def step(self, now_us, sample, command=None):
        output = Output()
        library.gimbal_step(self._handle, now_us, ct.byref(sample), ct.byref(command) if command else None,
                            ct.byref(output))
        return output


def fault_names(bits):
    return [name for bit, name in enumerate(FAULTS) if bits >> bit & 1]
