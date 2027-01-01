"""Reference model of docs/gimbal-mcu.md section 4, written from the specification and the
public headers only. It was written before controller.cpp was read. Control laws are absent:
it predicts state, enabled mask, faults, lease and command result, not demands."""
import math

BOOT, CHECKS, READY, ACTIVE, FAULT, UPDATE = range(6)
(F_CONFIG, F_REVERSED, F_EARLY, F_DEADLINE, F_FUTURE, F_SREV, F_STALE, F_AXIS, F_NONFINITE, F_TRAVEL,
 F_SPEED, F_DRIVE, F_CONTROL) = (1 << n for n in range(13))
F_UNCALIBRATED = 1 << 18
HOLD, ANGLE, RATE, RECENTER, KEEP_ALIVE = range(5)
(C_NONE, C_OK, C_INACTIVE, C_SOURCE, C_FUTURE, C_EXPIRED, C_REPLAYED, C_LIFETIME, C_LEASE, C_MODE, C_FRAME,
 C_AXES, C_TARGET) = range(13)
S_NONE, S_DISARMED, S_LEASE, S_FAULT, S_UPDATE = range(5)
SOURCES = (1, 2, 3, 4)

# Added after the first comparison. The specification leaves these open, or the public header
# settles them, so the controller's behaviour is accepted. --raw turns them off.
CHOICES = {
    "first_tick": "the first tick only establishes time; its sample is not judged",
    "rearm_replaces": "a second arm call before the tick replaces the first",
    "result_order": "which reason is given when a command breaks several rules",
    "keep_alive_takeover": "KEEP_ALIVE never takes a lease, as the header says",
    "target_bound": "a finite target beyond 1000 is refused instead of clamped",
    "sample_clock": "clear and update exit forget the last sample time; a reversed sample does not replace it",
    "update_pause": "a late tick during an update is no fault, flash writes pause the loop",
    "update_from_boot": "update entry is refused in BOOT",
}


class Model:
    """profile: dict with period_min, period_max, age, lifetime, lease and axis, a list of None or
    (continuous, lo, hi, margin, overspeed or None)."""

    def __init__(self, profile, valid=True, choices=frozenset()):
        self.choices = choices
        self.p, self.valid = profile, valid
        self.present = sum(1 << n for n, axis in enumerate(profile["axis"]) if axis)
        self.state, self.faults, self.stop = BOOT, 0, S_NONE
        self.last = self.last_sample = None
        self.pending = self.lease = 0
        self.lease_start = self.last_receipt = 0
        self.unseen = self.stopped = False

    def _inhibit(self, state, reason):
        self.state, self.stop = state, reason
        self.pending = self.lease = 0

    def arm(self, source):
        if not self.valid or self.state != READY or self.unseen or source not in SOURCES or (
                self.pending and "rearm_replaces" not in self.choices):
            return False
        self.pending = source
        return True

    def disarm(self):
        self.pending = 0
        if self.state == ACTIVE:
            self._inhibit(READY, S_DISARMED)
            self.unseen = True  # one inhibited tick must come before the next arm

    def clear(self):
        if not self.valid or self.state != FAULT:
            return False
        self.state, self.faults = CHECKS, 0
        if "sample_clock" in self.choices:
            self.last_sample = None
        return True

    def enter_update(self):
        if self.state in (ACTIVE, UPDATE) or not self.valid:
            return False
        if self.state == BOOT and "update_from_boot" in self.choices:
            return False
        self._inhibit(UPDATE, S_UPDATE)
        return True

    def leave_update(self):
        if self.state != UPDATE:
            return False
        self.state, self.stop = (FAULT, S_FAULT) if self.faults else (CHECKS, self.stop)
        if "sample_clock" in self.choices:
            self.last_sample = None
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
            previous = self.last_sample
            if previous is not None and s["time"] < previous:
                out |= F_SREV
            if now - s["time"] > self.p["age"]:
                out |= F_STALE
            if not out & F_SREV or "sample_clock" not in self.choices:
                self.last_sample = s["time"]
        if s["drive"]:
            out |= F_DRIVE  # also a drive the profile does not use
        for n, axis in enumerate(self.p["axis"]):
            if not axis:
                continue
            _, lo, hi, margin, overspeed = axis
            angle, rate = s["angle"][n], s["rate"][n]
            if not s["valid"] >> n & 1:
                out |= F_AXIS
            if not math.isfinite(angle):
                out |= F_NONFINITE
            elif not lo - margin <= angle <= hi + margin:
                out |= F_TRAVEL
            if overspeed is not None and not math.isfinite(rate):
                out |= F_NONFINITE
            elif overspeed is not None and abs(rate) > overspeed:
                out |= F_SPEED
        return out

    def _command(self, now, c):
        if self.state != ACTIVE:
            return C_INACTIVE
        keep = c["mode"] == KEEP_ALIVE
        reasons = []
        if c["source"] not in SOURCES:
            reasons.append(C_SOURCE)
        if c["receipt"] > now:
            reasons.append(C_FUTURE)
        if c["expiry"] <= now:
            reasons.append(C_EXPIRED)
        if c["receipt"] < self.last_receipt:
            reasons.append(C_REPLAYED)
        if self.stopped and c["receipt"] == self.last_receipt and c["mode"] in (ANGLE, RATE, RECENTER):
            reasons.append(C_REPLAYED)
        if c["expiry"] <= c["receipt"] or c["expiry"] - c["receipt"] > self.p["lifetime"]:
            reasons.append(C_LIFETIME)
        if c["source"] != self.lease and (not c["takeover"] or (keep and "keep_alive_takeover" in self.choices)):
            reasons.append(C_LEASE)
        if c["mode"] not in range(5):
            reasons.append(C_MODE)
        if not keep:
            if c["frame"] != 0:
                reasons.append(C_FRAME)
            if not c["axes"] or c["axes"] & ~self.present:
                reasons.append(C_AXES)
            key = {ANGLE: "angle", RATE: "rate"}.get(c["mode"])
            bound = 1000.0 if "target_bound" in self.choices else 3.5e38
            if key and any(c["axes"] >> n & 1 and not abs(c[key][n]) <= bound for n in range(3)):
                reasons.append(C_TARGET)
        if "result_order" in self.choices:
            order = (C_SOURCE, C_FUTURE, C_REPLAYED, C_LIFETIME, C_EXPIRED, C_MODE, C_LEASE, C_FRAME, C_AXES, C_TARGET)
            reasons.sort(key=order.index)
        return reasons[0] if reasons else C_OK

    def step(self, now, sample, command):
        """Returns (state, enabled, faults, command result, lease source, stop reason)."""
        result = C_NONE
        if not self.valid:
            self.faults |= F_CONFIG
            if self.state != FAULT:
                self._inhibit(FAULT, S_FAULT)
            return FAULT, 0, self.faults, C_INACTIVE if command else C_NONE, 0, self.stop
        first = self.last is None
        pending, self.pending = self.pending, 0
        if first and "first_tick" in self.choices:
            self.last, self.state = now, CHECKS
            if sample["drive"]:
                self.faults = F_DRIVE
                self._inhibit(FAULT, S_FAULT)
            return self.state, 0, self.faults, C_INACTIVE if command else C_NONE, 0, self.stop
        faults = self._time(now) | self._sample(now, sample)
        if self.state == UPDATE and "update_pause" in self.choices:
            faults &= ~F_DEADLINE
        uncalibrated = self.present & ~sample["calibrated"]
        if uncalibrated and self.state in (READY, ACTIVE):
            faults |= F_UNCALIBRATED
        self.unseen = False
        if faults:
            self.faults |= faults
            if self.state not in (UPDATE, FAULT):
                self._inhibit(FAULT, S_FAULT)
        elif first and self.state == BOOT:
            self.state = CHECKS
        elif self.state == CHECKS:
            self.state = CHECKS if uncalibrated else READY
        elif self.state == READY and pending:
            self.state, self.lease, self.stop = ACTIVE, pending, S_NONE
            self.lease_start = self.last_receipt = now
            self.stopped = False
        elif self.state == ACTIVE and now - self.lease_start >= self.p["lease"]:
            self._inhibit(READY, S_LEASE)
        if command:
            result = self._command(now, command)
            if result == C_OK:
                self.stopped = command["mode"] == HOLD or (self.stopped and command["receipt"] == self.last_receipt)
                self.lease, self.lease_start = command["source"], command["receipt"]
                self.last_receipt = command["receipt"]
        enabled = self.present if self.state == ACTIVE else 0
        return self.state, enabled, self.faults, result, self.lease, self.stop
