"""Linear stability margins of the STABILISE loops, broken at the motor voltage, for one rigid axis.

Loop gain K is joint acceleration per volt, in rad/s^2 per V. Motor torque and inertia are unknown for the
A8 Mini, so K is the axis of every table here and not a measured value.
"""
import cmath
import json
import math
from pathlib import Path
import re

HZ = 4000.0
SOURCE = Path(__file__).resolve().parents[1] / "core/stabiliser.cpp"


def gains():
    """(kp, ki, kd) per axis and the angle gain, read from the source under test."""
    text = SOURCE.read_text()
    number = r"([-\d.e]+)f"
    angle = float(re.search(r"STABILISE_ANGLE = \{" + number, text)[1])
    block = re.search(r"STABILISE_RATE\[AXIS_COUNT\] = \{(.*?)\};", text, re.S)[1]
    rows = [tuple(float(x) for x in re.findall(number, row)[:3]) for row in re.findall(r"\{([^{}]*)\}", block)]
    return dict(zip(("roll", "pitch", "yaw"), rows)), angle


def open_loop(f, k, axis, delay_ticks, winding_s=0.0002, damping=3.0):
    (kp, ki, kd), angle = gains_cache[0][axis], gains_cache[1]
    s = 2j * math.pi * f
    z = cmath.exp(s / HZ)
    control = kp + ki / (1 - 1 / z) + kd * (1 - 1 / z)
    w = math.tan(math.pi * 300 / HZ)  # 300 Hz Butterworth, bilinear
    p = (z - 1) / (z + 1) / w
    low_pass = 1 / (p * p + math.sqrt(2) * p + 1)
    hold = (1 - 1 / z) * HZ / s  # zero order hold of the voltage for one tick
    plant = k / (s + damping) / (1 + s * winding_s)
    # Angle loop: 500 Hz hold, and one 1 kHz estimator interval before it.
    slow = (1 - cmath.exp(-s * 0.002)) / (s * 0.002) * cmath.exp(-s * 0.001)
    return control * plant * hold * cmath.exp(-s * delay_ticks / HZ) * (low_pass + angle * slow / s)


gains_cache = gains()


def sweep(axis, delay_ticks):
    """Frequency, magnitude at K = 1 and unwrapped phase in degrees."""
    rows, phase = [], None
    for i in range(3060):
        f = 0.2 * 1.003 ** i
        if f >= HZ / 2:
            break
        value = open_loop(f, 1.0, axis, delay_ticks)
        raw = math.degrees(cmath.phase(value))
        phase = raw - 360 * (raw > 0) if phase is None else phase + (raw - phase + 180) % 360 - 180
        rows.append((f, abs(value), phase))
    return rows


def window(axis, delay_ticks):
    """Lowest and highest stable K. The loop is conditionally stable: three integrators at low frequency."""
    low = high = None
    rows = sweep(axis, delay_ticks)
    for (_, size, a), (_, _, b) in zip(rows, rows[1:]):
        if low is None and a < -180 <= b:
            low = 1 / size
        elif low is not None and a >= -180 > b:
            high = 1 / size
            break
    return low, high


def phase_margin(k, axis, delay_ticks):
    rows = sweep(axis, delay_ticks)
    return min((180 + a for (_, size, a), (_, after, _) in zip(rows, rows[1:]) if k * size >= 1 > k * after), default=None)


if __name__ == "__main__":
    for axis in ("pitch", "roll", "yaw"):
        for delay in (0, 1, 2, 4):
            low, high = window(axis, delay)
            phases = {k: round(phase_margin(k, axis, delay) or 0, 1) for k in (30, 50, 100, 150, 200, 300, 400, 500)}
            print(json.dumps({"axis": axis, "extra_delay_ticks": delay, "stable_K": [round(low, 1), round(high)],
                              "phase_margin_deg_at_K": phases}))
