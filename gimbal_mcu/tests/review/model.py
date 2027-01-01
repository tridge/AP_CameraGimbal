"""Reference model of docs/gimbal-mcu.md section 4, written from the specification and the
public headers only. It was written before controller.cpp was read. Control laws are absent:
it predicts state, enabled mask, faults, lease and command result, not demands."""
import math

BOOT, CHECKS, READY, ACTIVE, FAULT, UPDATE = range(6)
(F_CONFIG, F_REVERSED, F_EARLY, F_DEADLINE, F_FUTURE, F_SREV, F_STALE, F_AXIS, F_NONFINITE, F_TRAVEL,
 F_SPEED, F_DRIVE, F_CONTROL) = (1 << n for n in range(13))
HOLD, ANGLE, RATE, RECENTER, KEEP_ALIVE = range(5)
(C_NONE, C_OK, C_INACTIVE, C_SOURCE, C_FUTURE, C_EXPIRED, C_REPLAYED, C_LIFETIME, C_LEASE, C_MODE, C_FRAME,
 C_AXES, C_TARGET) = range(13)
S_NONE, S_DISARMED, S_LEASE, S_FAULT, S_UPDATE = range(5)
SOURCES = (1, 2, 3, 4)


class Model:
    """profile: dict with period_min, period_max, age, lifetime, lease and axis, a list of None or
    (continuous, lo, hi, margin, overspeed or None)."""

    def __init__(self, profile, valid=True):
        self.p, self.valid = profile, valid
        self.present = sum(1 << n for n, axis in enumerate(profile["axis"]) if axis)
        self.state, self.faults, self.stop = BOOT, 0, S_NONE
        self.last = self.last_sample = None
        self.pending = self.lease = 0
        self.lease_start = self.last_receipt = 0

    def _inhibit(self, state, reason):
        self.state, self.stop = state, reason
        self.pending = self.lease = 0

    def arm(self, source):
        if not self.valid or self.state != READY or source not in SOURCES or self.pending:
            return False
        self.pending = source
        return True

    def disarm(self):
        self.pending = 0
        if self.state == ACTIVE:
            self._inhibit(READY, S_DISARMED)

    def clear(self):
        if not self.valid or self.state != FAULT:
            return False
        self.state, self.faults, self.stop = CHECKS, 0, S_NONE
        return True

    def enter_update(self):
        if not self.valid or self.state in (ACTIVE, UPDATE):
            return False
        self._inhibit(UPDATE, S_UPDATE)
        return True

    def leave_update(self):
        if self.state != UPDATE:
            return False
        self.state = FAULT if self.faults else CHECKS
        return True

    def _time(self, now):
        last, self.last = self.last, now
        if last is None:
            return 0
        if now <= last:
            return F_REVERSED
        if now - last < self.p["period_min"]:
            return F_EARLY
        return F_DEADLINE if now - last > self.p["period_max"] else 0

    def _sample(self, now, s):
        out = 0
        if s["time"] > now:
            out |= F_FUTURE
        else:
            if self.last_sample is not None and s["time"] < self.last_sample:
                out |= F_SREV
            if now - s["time"] > self.p["age"]:
                out |= F_STALE
            self.last_sample = s["time"]
        for n, axis in enumerate(self.p["axis"]):
            if not axis:
                continue
            _, lo, hi, margin, overspeed = axis
            angle, rate = s["angle"][n], s["rate"][n]
            if not s["valid"] >> n & 1:
                out |= F_AXIS
            if s["drive"] >> n & 1:
                out |= F_DRIVE
            if not math.isfinite(angle) or (overspeed is not None and not math.isfinite(rate)):
                out |= F_NONFINITE
                continue
            if not axis[0] and not lo - margin <= angle <= hi + margin:
                out |= F_TRAVEL
            if overspeed is not None and abs(rate) > overspeed:
                out |= F_SPEED
        return out

    def _command(self, now, c):
        if self.state != ACTIVE:
            return C_INACTIVE
        if c["source"] not in SOURCES:
            return C_SOURCE
        if c["receipt"] > now:
            return C_FUTURE
        if c["expiry"] <= now:
            return C_EXPIRED
        if c["receipt"] < self.last_receipt:
            return C_REPLAYED
        if c["expiry"] <= c["receipt"] or c["expiry"] - c["receipt"] > self.p["lifetime"]:
            return C_LIFETIME
        if c["source"] != self.lease and not c["takeover"]:
            return C_LEASE
        if c["mode"] not in range(5):
            return C_MODE
        if c["mode"] == KEEP_ALIVE:
            return C_OK
        if c["frame"] != 0:
            return C_FRAME
        if not c["axes"] or c["axes"] & ~self.present:
            return C_AXES
        key = {ANGLE: "angle", RATE: "rate"}.get(c["mode"])
        if key and any(c["axes"] >> n & 1 and not math.isfinite(c[key][n]) for n in range(3)):
            return C_TARGET
        return C_OK

    def step(self, now, sample, command):
        """Returns (state, enabled, faults, command result, lease source, stop reason)."""
        result = C_NONE
        if not self.valid:
            self.faults |= F_CONFIG
            self.state = FAULT
            return FAULT, 0, self.faults, C_INACTIVE if command else C_NONE, 0, S_FAULT
        first = self.last is None
        pending, self.pending = self.pending, 0
        faults = self._time(now) | self._sample(now, sample)
        if faults:
            self.faults |= faults
            if self.state != UPDATE:
                self._inhibit(FAULT, S_FAULT)
        elif first and self.state == BOOT:
            self.state = CHECKS
        elif self.state == CHECKS:
            self.state = READY
        elif self.state == READY and pending:
            self.state, self.lease, self.stop = ACTIVE, pending, S_NONE
            self.lease_start = self.last_receipt = now
        elif self.state == ACTIVE and now - self.lease_start >= self.p["lease"]:
            self._inhibit(READY, S_LEASE)
        if command:
            result = self._command(now, command)
            if result == C_OK:
                self.lease, self.lease_start = command["source"], command["receipt"]
                self.last_receipt = command["receipt"]
        enabled = self.present if self.state == ACTIVE else 0
        return self.state, enabled, self.faults, result, self.lease, self.stop
