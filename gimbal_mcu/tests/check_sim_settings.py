#!/usr/bin/env python3
"""Compare the SITL settings table with the one the MCU code reports on stdin."""
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "sitl"))
from gimbal_mcu_sim import PARAMETERS  # noqa: E402


def f32(value):
    return struct.unpack("<f", struct.pack("<f", float(value)))[0]


core = {}
for line in sys.stdin:
    name, kind, writable, default, low, high, unit = line.rstrip("\n").split(" ")
    core[name] = (int(kind), int(writable), f32(default), f32(low), f32(high), unit)
simulated = {name: (row[0], row[1], *map(f32, row[2:5]), row[5]) for name, row in PARAMETERS.items()}
if not core or list(core.items()) != list(simulated.items()):
    for name in {**core, **simulated}:
        if core.get(name) != simulated.get(name):
            print(f"{name}: core {core.get(name)}, simulator {simulated.get(name)}")
    sys.exit("FAIL simulator settings differ from the controller's")
print(f"PASS simulator has the controller's {len(core)} settings")
