"""Random sequences through the reference model and the C++ controller.
python3 -m gimbal_mcu.tests.review.differential [--raw | --known] [first seed] [sequences]
--raw also reports the differences in model.CHOICES, which the specification leaves open.
--known reproduces model.FINDINGS, so any difference it prints is new."""
import collections
import ctypes
import math
import random
import struct
import sys

from . import build, model

NAMES = ("state", "enabled", "faults", "command", "lease", "stop")
TICKS = 400
WRAP = 1 << 64


def f32(value):
    return struct.unpack("f", struct.pack("f", value))[0]


def next_up(value, steps=1):
    bits = struct.unpack("i", struct.pack("f", value))[0]
    return struct.unpack("f", struct.pack("i", bits + (steps if value > 0 else -steps)))[0]


def load(algorithm):
    lib = ctypes.CDLL(str(build.build("abi", [build.REVIEW / "abi.cpp"], algorithm, ["-O2", "-fPIC", "-shared"])))
    lib.review_new.restype = ctypes.c_void_p
    lib.review_arm.restype = lib.review_call.restype = ctypes.c_bool
    for function in (lib.review_delete, lib.review_arm, lib.review_call, lib.review_step):
        function.argtypes = [ctypes.c_void_p] + {"review_arm": [ctypes.c_uint8], "review_call": [ctypes.c_int],
                             "review_step": [ctypes.c_void_p] * 4}.get(function.__name__, [])
    return lib


def sequence(lib, seed, variant, choices):
    """Returns None, or the first difference as (kind, tick, recent history)."""
    rng = random.Random(seed)
    timing, limits, flags = (ctypes.c_uint32 * 5)(), (ctypes.c_float * 12)(), (ctypes.c_uint8 * 3)()
    core = lib.review_new(variant, timing, limits, flags)
    axes = [(bool(flags[n] & 2), limits[4 * n], limits[4 * n + 1], 0.0, limits[4 * n + 2] if flags[n] & 4 else None)
            if flags[n] & 1 else None for n in range(3)]
    reference = model.Model(dict(zip(("period_min", "period_max", "age", "lifetime", "lease"), timing), axis=axes),
                            variant != 2, choices)
    calls = {0: reference.disarm, 1: reference.clear, 2: reference.enter_update, 3: reference.leave_update}
    now = rng.choice((0, 0, 1000, 10**9, WRAP - 100000, WRAP - 3000))
    sample_time, receipt, history = now, now, collections.deque(maxlen=12)
    bad = rng.choice((0.0, 0.01, 0.05, 0.3))
    times, floats = (ctypes.c_uint64 * 4)(), (ctypes.c_float * 12)()
    data, out = (ctypes.c_uint8 * 8)(), (ctypes.c_uint32 * 6)()
    try:
        for tick in range(TICKS):
            # Calls between ticks, often several at once.
            while rng.random() < 0.25 or (reference.state == model.READY and not reference.pending and rng.random() < 0.3):
                pick = rng.random()
                if pick < 0.6:
                    source = rng.choice((1, 2, 3, 4, 1, 2, 0, 5, 255))
                    name, got, want = f"arm({source})", lib.review_arm(core, source), reference.arm(source)
                else:
                    which = rng.choice((0, 1, 1, 1, 1, 2, 3, 3))
                    name = ("disarm", "clear", "enter_update", "leave_update")[which]
                    got, want = lib.review_call(core, which), calls[which]()
                    want = True if which == 0 else want
                history.append(f"{name} -> {got}")
                if got != want:
                    return f"{name.split('(')[0]} returned {got}, model {want}", tick, list(history)
            step = 1000
            if rng.random() < bad:
                step = rng.choice((0, -1, -1000, -10**6, 1, 499, 1501, 10**6, 1 << 32, (1 << 32) + 1000, 1 << 63))
            elif rng.random() < 0.1:
                step = rng.choice((500, 1500, 777))
            now = (now + step) % WRAP
            sample_time = now if rng.random() < 0.8 else max(sample_time, now - rng.randrange(5001))
            if rng.random() < bad:
                sample_time = rng.choice((now + 1, now - 5000, now - 5001, now - 4000, 0, WRAP - 1, now + 1000)) % WRAP
            angle, rate = [0.0] * 3, [0.0] * 3
            valid, drive = reference.present, 0
            for n in range(3):
                low, high, speed = limits[4 * n], limits[4 * n + 1], limits[4 * n + 2]
                angle[n] = f32(rng.choice((0.0, low, high, rng.uniform(low, high))))
                rate[n] = f32(rng.choice((0.0, speed, -speed, rng.uniform(-speed, speed))))
                if rng.random() < bad / 2:
                    angle[n] = rng.choice((math.nan, math.inf, -math.inf, 3e38, next_up(high or 1.0), next_up(low or -1.0)))
                if rng.random() < bad / 2:
                    rate[n] = rng.choice((math.nan, math.inf, -math.inf, 3e38, next_up(speed or 1.0), -next_up(speed or 1.0)))
            if rng.random() < bad:
                valid = rng.randrange(256)
            if rng.random() < bad:
                drive = rng.randrange(256)
            command = None
            if rng.random() < 0.3:
                receipt = rng.choice((now, now, now, now - rng.randrange(3000), receipt, receipt - 1, now + 1)) % WRAP
                life = rng.choice((1000, 5000, 14999, 15000, 15000, 15001, 0, -1, 1, 1 << 40))
                target = [f32(rng.choice((0.0, 0.5, -3.0, 100.0))) for _ in range(6)]
                if rng.random() < 0.15:
                    target[rng.randrange(6)] = rng.choice((math.nan, math.inf, -math.inf))
                command = dict(receipt=receipt, expiry=(receipt + life) % WRAP, angle=target[:3], rate=target[3:],
                               source=rng.choice((1, 1, 1, 2, 2, 3, 4, 0, 5, 255)), mode=rng.choice((0, 1, 2, 3, 4, 4, 5, 255)),
                               frame=rng.choice((0,) * 9 + (1, 255)), takeover=rng.random() < 0.3,
                               axes=rng.choice((reference.present,) * 5 + (2, 4, 1, 0, 8, 255)))
            sample = dict(time=sample_time, angle=angle, rate=rate, valid=valid, drive=drive)
            c = command or dict(receipt=0, expiry=0, angle=[0] * 3, rate=[0] * 3, source=0, mode=0, frame=0, axes=0, takeover=0)
            times[:] = [now, sample_time, c["receipt"], c["expiry"]]
            floats[:] = angle + rate + c["angle"] + c["rate"]
            data[:] = [valid, drive, command is not None, c["source"], c["mode"], c["frame"], c["axes"], c["takeover"]]
            lib.review_step(core, times, floats, data, out)
            want = reference.step(now, sample, command)
            history.append(f"step now={now} dt={step} sample={sample} command={command} -> core {tuple(out)} model {want}")
            if tuple(out) != want:
                wrong = [f"{name} {a} model {b}" for name, a, b in zip(NAMES, out, want) if a != b]
                return "; ".join(wrong), tick, list(history)
        return None
    finally:
        lib.review_delete(core)


def main():
    arguments = [a for a in sys.argv[1:] if not a.startswith("--")]
    first, count = int(arguments[0]) if arguments else 0, int(arguments[1]) if len(arguments) > 1 else 1500
    choices = frozenset() if "--raw" in sys.argv else frozenset(model.CHOICES)
    if "--known" in sys.argv:
        choices |= frozenset(model.FINDINGS)
    kinds, examples = collections.Counter(), {}
    for algorithm in build.BOARD:
        lib = load(algorithm)
        for seed in range(first, first + count):
            variant = (0, 0, 2, 0, 0, 1)[seed % 6] if algorithm == "pid_min" else (0, 0, 2)[seed % 3]
            found = sequence(lib, seed, variant, choices)
            if found:
                key = (algorithm, "rejected profile" if variant == 2 else "valid profile", found[0])
                kinds[key] += 1
                if key not in examples or found[1] < examples[key][1]:
                    examples[key] = (seed, found[1], found[2])
    print(f"{2 * count} sequences of up to {TICKS} ticks, {sum(kinds.values())} differ")
    for key, number in kinds.most_common(25):
        seed, tick, history = examples[key]
        print(f"{number:6} {key} first at seed {seed} tick {tick}")
        for line in history[-3:]:
            print("         ", line[:420])
    return bool(kinds)


if __name__ == "__main__":
    sys.exit(main())
