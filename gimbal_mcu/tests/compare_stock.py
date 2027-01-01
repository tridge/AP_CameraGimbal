"""Run the stock 0.4.9 control task and the stabiliser on identical inputs and compare every tick.

Needs the private evidence folder and a Python with Unicorn, so it is not part of a clean checkout:
  GIMBAL_A8_EVIDENCE (default ~/gimble-evidence/firmware/evidence)
Usage: compare_stock.py LIBRARY SCENARIO [--inverted]   prints one JSON line.

Two comparisons run together:
  1. Shared inputs. The stock voltages alone drive the plant, and both programs see its samples. Nothing
     corrects the stabiliser here, so its rate integrators add up any tiny difference for the whole run.
     Each q difference above tolerance must be that stored integral and nothing else (q_new_v).
  2. Twin. The stabiliser also flies its own copy of the plant, where feedback does correct it.

The stock voltages drive a synthetic plant (sim/gimbal_plant.h). Its sensor samples, quantised to the
part's own counts, go to both programs, so the plant decides only which inputs are visited.
"""
import ctypes as C
import json
import math
import os
from pathlib import Path
import struct
import sys

EVIDENCE = Path(os.environ.get("GIMBAL_A8_EVIDENCE", Path.home() / "gimble-evidence/firmware/evidence"))

# Fixed before the first comparison. Full scale is 5 V for q and 45 rad/s for the angle loops.
TOLERANCE = {
    "attitude_deg": 0.01,
    "angle_out_rads": 0.02,
    "rate_integral_v": 0.05,
    "q_v": 0.05,
    "q_new_v": 0.02,
    "target_deg": 0.01,
    "bias_degs": 0.001,
    "twin_camera_deg": 0.05,
}
TWIN_STATE_TICKS = 40  # transitions may move by a few samples
STORED = ("rate_integral_v", "q_v")  # may exceed tolerance when q_new_v explains it
RATE_MAX = math.radians(75)
B = 0x20000000


def smooth(t, start, length, size):
    x = min(max((t - start) / length, 0.0), 1.0)
    return size * (x - math.sin(2 * math.pi * x) / (2 * math.pi))


# Each scenario: duration, motion mode, {time: command}, base(t) -> roll, pitch, yaw in degrees, vehicle messages.
def still(t): return 0, 0, 0
def tilts(t): return smooth(t, 1.7, 1, 10), smooth(t, 2.7, 1, -12), smooth(t, 3.7, 1, 15)
def shake(t):
    a = min(max(t - 1.6, 0), 1)
    return a * 3 * math.sin(9 * t), a * 4 * math.sin(13 * t), a * 5 * math.sin(6 * t)
def turn(t): return 2 * math.sin(3 * t) * min(t, 1), 0, smooth(t, 1.7, 2.5, 60)
def jolt(t): return 0, smooth(t, 2.0, 0.06, 25), smooth(t, 3.5, 0.05, -20)
def fly(t): return smooth(t, 1, 1, 8) + math.sin(4 * t), smooth(t, 2, 1, -6), 100 + smooth(t, 3, 3, 110)


SCENARIOS = {
    "centre": (1.6, None, {}, still, False),
    "angles": (5.5, 0, {1.6: ("angle", -20, 30), 3.6: ("angle", 5, -10)}, still, False),
    "rates": (5.5, 0, {1.6: ("speed", 60, 100), 3.0: ("speed", -100, -100), 5.0: ("speed", 0, 0)}, still, False),
    "tilts": (5.0, 0, {}, tilts, False),
    "shake": (4.5, 0, {2.8: ("angle", -30, 0)}, shake, False),
    "follow": (5.5, 1, {4.3: ("angle", -45, 20)}, turn, False),
    "jolt": (5.0, 0, {}, jolt, False),
    "power": (4.5, 1, {1.5: ("off",), 1.9: ("on",)}, still, False),
    "push": (5.0, 1, {2.0: ("push", 0.0, 0.0, 0.018), 2.05: ("push", 0, 0, 0), 3.5: ("push", 0.0, -0.017, 0.0),
                      3.53: ("push", 0, 0, 0)}, still, False),
    "aided": (9.0, 0, {7.0: ("speed", -40, -30), 8.0: ("angle", -10, 10)}, fly, True),
}


def load(path):
    lib = C.CDLL(path)
    lib.session_new.restype = C.c_void_p
    return lib


def compare(library, name, inverted):
    sys.path.insert(0, str(EVIDENCE / "claude-control"))
    from replay import Replay
    duration, mode, commands, base, messages = SCENARIOS[name]
    commands = dict(commands)
    r = Replay()
    lib = load(library)
    f32 = lambda a, n: struct.unpack(f"<{n}f", bytes(r.u.mem_read(a, 4 * n)))
    factory = r.e.call(0x08023894) & 0xFFFFFFFF  # factory calibration record in RAM
    trim = f32(factory + 0x2CC, 3)
    long_table = r.u.mem_read(factory + 0x350, 1)[0] == 0xA5
    columns = [list(f32(factory + o, 55)) + (list(f32(factory + x, 10)) if long_table else [])
               for o, x in ((0x38, 0x2D8), (0x114, 0x300), (0x1F0, 0x328))]
    table = [column[i] for i in range(len(columns[0])) for column in columns]
    user = r.e.call(0x08023ECC) & 0xFFFFFFFF  # user trims, used only when marked
    if r.u.mem_read(user + 1, 1)[0] == 0x8C:
        trim = tuple(a + b for a, b in zip(trim, f32(user + 0x10, 3)))
    # Includes the two alignment angles, built by the original function at boot.
    calibration = list(f32(B + 0x9538, 6)) + [f32(B + 0x1220, 1)[0], f32(B + 0x1224, 1)[0]] + list(trim)
    start = [math.radians(v) for v in base(0)]
    start[0] += math.pi * inverted
    neutral = (C.c_uint16 * 3)(r.aim[1], r.aim[2], r.aim[0])
    new = lambda: C.c_void_p(lib.session_new(neutral, (C.c_float * 11)(*calibration), (C.c_float * len(table))(*table),
                                   len(columns[0]), 7, int(inverted), (C.c_double * 3)(*start)))
    s, twin = new(), new()
    if not s or not twin:
        raise SystemExit("the stabiliser rejected the stored calibration")

    V3, V4, F3 = C.c_double * 3, C.c_double * 4, C.c_float * 3
    if name == "centre":  # inside the 5 degrees where CENTRE follows stock exactly
        for each in (s, twin):
            lib.session_joint(each, V3(*map(math.radians, (-3, 3.5, 4))))
    acc, gyro, joint, vehicle = V3(), V3(), V3(), V4()
    out, state = (C.c_double * 40)(), (C.c_int * 5)()
    worst = {k: [0.0, None] for k in TOLERANCE}
    over = {k: 0 for k in TOLERANCE}
    states, mismatched, peak, ticks = {}, [], 0.0, round(duration * 4000)
    rate, q = (C.c_float * 2)(0, 0), F3()
    kept, held_mode = [0, 0, 0], None
    first_over, q_twin, twin_ticks = None, F3(), 0
    true_stock, true_twin, out2, state2 = V3(), V3(), (C.c_double * 40)(), (C.c_int * 5)()
    if mode is not None and mode != 1:
        commands[1.2] = ("mode", mode)
    message_us = 0
    for k in range(1, ticks + 1):
        t = k / 4000
        now = k * 250
        pose = [math.radians(v) for v in base(t)]
        if inverted:
            pose[0] += math.pi
        lib.session_advance(s, q, V3(*pose))
        lib.session_sense(s, acc, gyro, joint, vehicle)
        acc2, gyro2, joint2, vehicle2 = V3(), V3(), V3(), V4()
        lib.session_advance(twin, q_twin, V3(*pose))
        lib.session_sense(twin, acc2, gyro2, joint2, vehicle2)
        lib.session_camera(s, true_stock)
        lib.session_camera(twin, true_twin)
        for at in [x for x in commands if t >= x]:
            what, *values = commands.pop(at)
            if what == "angle":
                r.set_angle(*values)
                for each in (s, twin):
                    lib.session_command(each, C.c_float(math.radians(values[0])), C.c_float(math.radians(values[1])))
            elif what == "speed":
                r.set_speed(*values)
                rate = (C.c_float * 2)(values[0] / 100 * RATE_MAX, -values[1] / 100 * RATE_MAX)
            elif what == "push":  # outside torque in N m, enough to force a fall back to LEVEL
                for each in (s, twin):
                    lib.session_disturb(each, V3(*values))
            elif what == "mode":
                r.set_motion_mode(*values)
            else:
                r.motors(what == "on")
        if messages and k % 80 == 1:
            w, x, y, z = vehicle
            euler = (math.atan2(2 * (w * x + y * z), 1 - 2 * (x * x + y * y)),
                     math.asin(max(-1, min(1, 2 * (w * y - x * z)))),
                     math.atan2(2 * (w * z + x * y), 1 - 2 * (y * y + z * z)))
            r.u.mem_write(0x2000310C, struct.pack("<I6f", 0, *euler, 0, 0, 0))
            count = struct.unpack("<H", r.u.mem_read(0x2000029A, 2))[0]
            r.u.mem_write(0x2000029A, struct.pack("<H", count + 1))
            message_us = now
            sent = (C.c_float * 4)(*vehicle)
        motion = r.b(0x1B84)
        p_deg, r_deg, y_deg = joint[1], joint[0], joint[2]
        o = r.tick(acc=tuple(acc), gyro=tuple(gyro), joint=(p_deg, r_deg, y_deg))
        raw = (C.c_int16 * 7)(*r.raw, r._t())
        counts = (C.c_uint16 * 3)(r.cnt[1], r.cnt[2], r.cnt[0])
        enabled = 1 if o["enabled"] else 0
        lib.session_step(s, C.c_uint64(now), raw, counts, enabled, motion, rate, sent if message_us else None,
                         C.c_uint64(message_us), out, state)
        raw2 = (C.c_int16 * 7)(*r.to_raw(tuple(acc2), tuple(gyro2)), r._t())
        counts2 = (C.c_uint16 * 3)(*(round(n + sign * a * 4096 / 360) % 4096
                                     for n, sign, a in zip(neutral, (-1, 1, 1), joint2)))
        lib.session_step(twin, C.c_uint64(now), raw2, counts2, enabled, motion, rate, sent if message_us else None,
                         C.c_uint64(message_us), out2, state2)
        q_twin = F3(*out2[3:6])
        twin_ticks += state2[0] != o["control_mode"]
        q = F3(o["v_roll"], o["v_pitch"], o["v_yaw"])

        m = list(out)
        sign = (1, -1, -1)
        wrap = lambda d: abs((d + 180) % 360 - 180)
        d = {
            "attitude_deg": max(wrap(m[i] - o[n]) for i, n in enumerate(("roll", "pitch", "yaw"))),
            "q_v": max(abs(m[3 + i] - v) for i, v in enumerate(q)),
            "twin_camera_deg": max(wrap(a - b) for a, b in zip(true_stock, true_twin)),
            "target_deg": max(abs(m[6] - o["target_pitch"]), abs(m[7] - o["target_yaw"])),
            "bias_degs": max(abs(m[8 + i] - o["bias_" + n]) for i, n in enumerate("xyz")),
        }
        if o["control_mode"] != state[0]:
            mismatched.append([t, o["control_mode"], state[0]])
        elif o["control_mode"] in (0, 1, 2):
            names = ("roll", "pitch", "yaw")
            d["angle_out_rads" if o["control_mode"] != 2 else "q_v"] = max(
                d["q_v"] if o["control_mode"] == 2 else 0,
                max(abs(m[14 + 6 * i] - o[n + "_ang_out"]) for i, n in enumerate(names)))
            if o["control_mode"] != 2:
                stored = [m[16 + 6 * i] - o[n + "_rate_int"] for i, n in enumerate(names)]
                d["rate_integral_v"] = max(map(abs, stored))
                # A transition clears the integrals after computing q, so use those from before it.
                kept, before, held_mode = stored, (stored if held_mode == o["control_mode"] else kept), o["control_mode"]
                # A limited output hides the stored difference, so allow anything up to it.
                d["q_new_v"] = max(max(0.0, abs(m[3 + i] - q[i]) - abs(before[i])) if abs(q[i]) > (4.99 if o["control_mode"] == 0 else 1.99)
                                   else abs(m[3 + i] - q[i] - sign[i] * before[i]) for i in range(3))
        for key, value in d.items():
            if not value <= worst[key][0]:
                worst[key] = [value, t]
            if not value <= TOLERANCE[key]:
                over[key] += 1
                if first_over is None:
                    first_over = [t, key, value, o["control_mode"]]
        states[o["control_mode"]] = states.get(o["control_mode"], 0) + 1
        peak = max(peak, *map(abs, q))
        if len(mismatched) > 400:
            break
    lib.session_free(s)
    lib.session_free(twin)
    strict = sum(n for key, n in over.items() if key not in STORED)
    return {
        "scenario": name, "mount": "inverted" if inverted else "upright", "ticks": ticks, "stock_states": states,
        "stock_mount": o["mount"], "aided": state[4], "peak_q_v": round(peak, 3), "faults": state[2],
        "state_mismatches": len(mismatched), "first_mismatch": mismatched[:1],
        "worst": {k: [float(f"{v[0]:.3g}"), v[1]] for k, v in worst.items()}, "over_tolerance": over,
        "first_over": first_over,
        "twin_state_ticks": twin_ticks, "stored_integral_only": not strict and any(over.values()),
        "pass": not mismatched and not strict and state[2] == state2[2] == 0 and twin_ticks <= TWIN_STATE_TICKS,
    }


if __name__ == "__main__":
    if not (EVIDENCE / "claude-control/replay.py").is_file():
        raise SystemExit(f"blocked: no stock evidence at {EVIDENCE}")
    print(json.dumps(compare(sys.argv[1], sys.argv[2], "--inverted" in sys.argv)))
