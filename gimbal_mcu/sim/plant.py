"""Independent rotary joints and their sensors. All constants are synthetic.

Not modelled yet: axis coupling, gravity imbalance, base motion, dry friction and
actuator lag.
"""
from collections import deque
from dataclasses import dataclass, field
import math
import random


@dataclass
class Joint:
    inertia: float  # kg m^2
    angle: float = 0.0  # rad
    rate: float = 0.0  # rad/s
    damping: float = 0.0004  # N m s/rad
    low: float = -math.inf  # hard stops, rad
    high: float = math.inf

    def step(self, torque_nm, dt_s, substeps=1):
        """Semi-implicit Euler. Torque is constant over dt_s."""
        dt_s /= substeps
        for _ in range(substeps):
            self.rate += (torque_nm - self.damping * self.rate) / self.inertia * dt_s
            self.angle += self.rate * dt_s
            if not self.low <= self.angle <= self.high:
                self.angle = min(max(self.angle, self.low), self.high)
                self.rate = 0.0  # inelastic stop


# Invented voltage-driven motor: 0.02 N m at 5 V when still, no torque at 25 rad/s.
MOTOR_NM_PER_V = 0.004
MOTOR_NM_PER_RADS = 0.0008


def motor_torque(voltage_v, rate_rads):
    """Resistance and back EMF only. Inductance is ignored at this time scale."""
    return MOTOR_NM_PER_V * voltage_v - MOTOR_NM_PER_RADS * rate_rads


@dataclass
class Sensors:
    """Turns true joint states into timestamped samples. The defaults are ideal."""
    seed: int = 0
    bias_rad: float = 0.0
    quantum_rad: float = 0.0
    delay_ticks: int = 0
    jitter_us: int = 0      # random extra age
    dropout: float = 0.0    # chance that a tick repeats the previous sample
    angle_sign: tuple = (1, 1, 1)  # -1 models an encoder that counts backwards
    rate_sign: tuple = (1, 1, 1)
    rate_filter_s: float = 0.0  # derive speed from the quantized angle with this low-pass
    frozen: bool = False    # no new samples at all
    rng: random.Random = field(init=False)
    history: deque = field(init=False)
    last: tuple = field(init=False, default=None)

    def __post_init__(self):
        self.rng = random.Random(self.seed)
        self.history = deque(maxlen=self.delay_ticks + 1)

    def read(self, now_us, joints):
        """Return (time_us, angles, rates) with joints in roll, pitch, yaw order."""
        self.history.append((now_us, [joint.angle for joint in joints], [joint.rate for joint in joints]))
        if self.last and (self.frozen or self.rng.random() < self.dropout):
            return self.last
        time_us, angles, rates = self.history[0]
        if self.jitter_us:
            time_us -= self.rng.randint(0, self.jitter_us)
        angles = [angle + self.bias_rad for angle in angles]
        if self.quantum_rad:
            angles = [round(angle / self.quantum_rad) * self.quantum_rad for angle in angles]
        angles = [angle * sign for angle, sign in zip(angles, self.angle_sign)]
        rates = [rate * sign for rate, sign in zip(rates, self.rate_sign)]
        # Sample times never reverse: a late reading keeps the newer timestamp.
        if self.last:
            time_us = max(time_us, self.last[0])
        if self.rate_filter_s:
            rates = [0.0] * 3
            if self.last:
                elapsed = (time_us - self.last[0]) * 1e-6
                blend = elapsed / (elapsed + self.rate_filter_s)
                rates = [old + blend * ((new - before) / elapsed - old) if elapsed else old
                         for old, new, before in zip(self.last[2], angles, self.last[1])]
        self.last = (time_us, angles, rates)
        return self.last
