"""Robot keywords for RN-09 to RN-11. Every run below is its own Renode process."""
from concurrent.futures import ThreadPoolExecutor
import json
import math
import os
from pathlib import Path
import random
import struct

from gimbal_mcu.sim import controller as core
from gimbal_mcu.sim.plant import Sensors
from gimbal_mcu.sim.trace import replay

from memory import PLANT, verify_identity
from plant import ExchangeError, Session, replay_native
from scenarios import require

WORK = Path(os.environ["DIAG_WORK"])
CHECKS, READY, ACTIVE, FAULT = 1, 2, 3, 4  # core/types.h State
RANDOM_TICKS = 6000
LEASE_EXPIRED = 2  # Stop_Reason
OPPOSED = 13  # Fault
MS = 1000
LEASE_TICKS = PLANT["lease_us"] // MS
WEB = 3


def command(mode, tick, lifetime_ms, axes=core.ALL_AXES, source=core.CAMERA, angle=(0, 0, 0), rate=(0, 0, 0), **fields):
    return core.Command(receipt_us=tick * MS, expiry_us=(tick + lifetime_ms) * MS, source=source, mode=mode, axes=axes,
                        angle_rad=core.Vector(*angle), rate_rads=core.Vector(*rate), **fields)


def arm(session):
    """Two inhibited startup ticks, then an explicit arm in the third."""
    require([session.step()["state"] for _ in range(2)], [CHECKS, READY], "startup states")
    response = session.step(events=["arm"])
    require((response["state"], response["enabled_axes"]), (ACTIVE, 7), "armed")


def parallel(jobs):
    """Run named callables together. Every one must finish before a failure is raised."""
    with ThreadPoolExecutor(12) as pool:
        futures = {name: pool.submit(job) for name, job in jobs.items()}
    errors = {name: future.exception() for name, future in futures.items() if future.exception()}
    if errors:
        name, error = next(iter(errors.items()))
        raise AssertionError(f"{len(errors)} of {len(jobs)} runs failed, first {name}: "
                             f"{type(error).__name__}: {error}") from error
    return {name: future.result() for name, future in futures.items()}


# RN-09

def random_run(name, seed, ticks=RANDOM_TICKS):
    """Seeded commands, sensor errors and faults. Reacts only to the previous response."""
    rng = random.Random(seed)
    session = Session(name, WORK, seed=seed, pose=(0.1, -0.2, 0.3),
                      sensors=Sensors(seed=seed, bias_rad=0.002, quantum_rad=0.0005, delay_ticks=1, jitter_us=300,
                                      dropout=0.1))
    bad_samples = [dict(valid_axes=5), dict(drive_fault_axes=2), dict(angle_rad=(1, math.nan)),
                   dict(rate_rads=(2, math.inf)), dict(rate_rads=(0, 25.0)), dict(angle_rad=(0, 1.0)),
                   dict(time_us=10**9)]
    rng.shuffle(bad_samples)
    freeze = quiet = shove = 0
    push = [0.0] * 3
    try:
        for tick in range(1, ticks + 1):
            events, request, change, state = [], None, None, session.last and session.last["state"]
            if quiet:
                quiet -= 1
            elif state == FAULT:
                events, quiet = ["clear_fault"], 5
            elif state == READY:
                events, quiet = ["arm"], 20
            elif state == ACTIVE and rng.random() < 0.003:
                if rng.random() < 0.3:
                    freeze = 8  # longer than the 5 ms sample limit
                elif rng.random() < 0.2:
                    events = ["disarm"]
                elif bad_samples:
                    change = bad_samples.pop()
                quiet = 15
            session.sensors.frozen = freeze > 0
            freeze = max(freeze - 1, 0)
            if rng.random() < 0.012:
                request = command(rng.randrange(5), tick, rng.randrange(100, 1200), axes=rng.choice([1, 2, 4, 6, 7, 7]),
                                  source=rng.choice([1, 1, 1, WEB]), takeover=rng.random() < 0.5,
                                  angle=[rng.uniform(-0.45, 0.45) for _ in range(3)],
                                  rate=[rng.uniform(-1.2, 1.2) for _ in range(3)])
                fault = rng.randrange(12)
                if fault == 0:
                    request.angle_rad[0] = request.rate_rads[0] = math.nan
                elif fault == 1:
                    request.earth_axes = 1
                elif fault == 2:
                    request.receipt_us += 5 * MS
                elif fault == 3:
                    request.receipt_us, request.expiry_us = (tick - 2) * MS, tick * MS
                elif fault == 4:
                    request.expiry_us += 10**7
            if shove:
                shove -= 1
            elif rng.random() < 0.0015:
                # Stronger than the 0.02 N m drive, so the joint is forced against its demand.
                shove, push = 80, [0.0] * 3
                push[rng.randrange(3)] = rng.choice((-0.03, 0.03))
            disturbance = [rng.uniform(-0.002, 0.002) + (push[i] if shove else 0.0) for i in range(3)]
            session.step(events, request, disturbance, change)
    finally:
        path = session.save()
        session.close()
    return path


def edited(path, tick, name, edit):
    """Copy a trace with one emulated value changed."""
    lines = path.read_text().splitlines()
    record = json.loads(lines[tick])
    edit(record["wire"])
    lines[tick] = json.dumps(record)
    target = path.with_name(f"control-{name}.ndjson")
    target.write_text("\n".join(lines) + "\n")
    return target


def deterministic_replay(report):
    seeds = (17, 18, 19)
    paths = parallel({f"seed{seed}-{copy}": lambda seed=seed, copy=copy: random_run(f"seed{seed}-{copy}", seed)
                      for seed in seeds for copy in "ab"})
    observed = report["observed"]
    seen = dict(states=set(), results=set(), faults=0, modes=set(), saturated=0, peak=0.0, proven=0, probing=0)
    low, high = [math.inf] * 3, [-math.inf] * 3
    for seed in seeds:
        first, second = paths[f"seed{seed}-a"], paths[f"seed{seed}-b"]
        # The traces hold no host metadata, so whole files must match.
        require(first.read_bytes() == second.read_bytes(), True, f"seed {seed} repeats exactly")
        divergence, worst = replay_native(first)
        require(divergence, None, f"seed {seed} native replay")
        require(replay(first)[0], None, f"seed {seed} replay with sim/trace.py")
        records = [json.loads(line) for line in first.read_text().splitlines()[1:]]
        require([r["wire"]["tick"] for r in records], list(range(1, RANDOM_TICKS + 1)), "every tick recorded")
        for r in records:
            seen["states"].add(r["wire"]["state"])
            seen["results"].add(r["wire"]["command_result"])
            seen["faults"] |= r["wire"]["fault_bits"]
            seen["saturated"] |= r["wire"]["saturated_axes"]
            seen["peak"] = max(seen["peak"], *map(abs, r["wire"]["demand"]))
            seen["proven"] += r["wire"]["state"] == ACTIVE and not r["wire"]["unproven_axes"]
            seen["probing"] += r["wire"]["probing"]
            low, high = list(map(min, low, r["plant"]["angle_rad"])), list(map(max, high, r["plant"]["angle_rad"]))
            if r["command"] and r["wire"]["command_result"] == 1:
                seen["modes"].add(r["command"]["mode"])
        observed[f"seed{seed}"] = dict(ticks=len(records), worst_torque_error_nm=worst)
    # Without this spread of behaviour the agreement above would prove little.
    observed["coverage"] = dict(states=sorted(seen["states"]), results=sorted(seen["results"]),
                                modes=sorted(seen["modes"]), faults=core.fault_names(seen["faults"]), saturated_axes=seen["saturated"],
                                peak_torque_nm=seen["peak"], proven_ticks=seen["proven"], probing_ticks=seen["probing"],
                                travel_rad=[round(b - a, 3) for a, b in zip(low, high)])
    require(seen["states"] >= {CHECKS, READY, ACTIVE, FAULT} and seen["modes"] == set(range(5)) and
            len(seen["results"]) >= 8 and bin(seen["faults"]).count("1") >= 6, True, "behaviour coverage")
    require(seen["saturated"] == 7 and seen["peak"] > 0.019 and seen["proven"] > 500 and
            min(b - a for a, b in zip(low, high)) > 0.3 and seen["probing"] > 100, True, "motion coverage")
    # Negative controls. Another seed differs, and one changed value is found at its tick.
    base = paths["seed17-a"]
    require(base.read_bytes() != paths["seed18-a"].read_bytes(), True, "another seed differs")
    active = next(i for i, line in enumerate(base.read_text().splitlines()) if i > 1500 and
                  json.loads(line)["wire"]["enabled_axes"] == 7)

    def nudge(wire):
        wire["demand"][2] += 2e-6

    controls = dict(torque=nudge, state=lambda w: w.update(state=READY), fault=lambda w: w.update(fault_bits=8))
    for name, edit in controls.items():
        divergence, _ = replay_native(edited(base, active, name, edit))
        require(divergence and divergence["tick"], active, f"{name} control detected")
        observed[f"control_{name}"] = divergence


# RN-10

def bounds(angles, axis, target):
    """Section 6 acceptance on plant truth, over the last 0.2 s of the second after the step."""
    for i, name in enumerate(core.AXES):
        # Not the last angle alone: a joint that coasts after an inhibit may just pass the target.
        final = max(abs(a[i] - (target if i == axis else 0.0)) for a in angles[-200:])
        if final > math.radians(0.5):
            raise AssertionError(f"{name} final error {math.degrees(final):.3f} deg exceeds 0.5")
    overshoot = max(a[axis] * math.copysign(1, target) for a in angles) / abs(target) - 1
    if overshoot > 0.15:
        raise AssertionError(f"{core.AXES[axis]} overshoot {overshoot:.1%} exceeds 15%")
    return dict(overshoot=round(overshoot, 5), final_error_deg=round(math.degrees(abs(angles[-1][axis] - target)), 4))


def track(name, axis, load, target_deg):
    session = Session(name, WORK, load=load)
    target, angles = math.radians(target_deg), []
    try:
        arm(session)
        for i in range(1000):
            push = [0.0] * 3
            if 500 <= i < 540:
                push[axis] = 0.003
            goal = [target if j == axis else 0.0 for j in range(3)]
            request = command(core.ANGLE, session.tick + 1, 4000, axes=1 << axis, angle=goal) if i == 0 else None
            session.step(command=request, disturbance=push)
            angles.append([joint.angle for joint in session.joints])
    finally:
        path = session.save()
        session.close()
    require(replay_native(path)[0], None, f"{name} native replay")
    return bounds(angles, axis, target)


def expire(name, load):
    """A 300 ms rate on all axes, then silence until the 5 s lease ends."""
    rates = (0.3, -0.5, 0.8)
    session = Session(name, WORK, load=load)
    try:
        arm(session)
        start = session.tick + 1
        session.step(command=command(core.RATE, start, 300, rate=rates))
        while session.tick < start + 299:
            last = session.step()
        for i, rate in enumerate(rates):
            require(abs(last["setpoint_rads"][i] - rate) < 1e-5, True, "rate active on its last valid tick")
        frozen = session.step()  # tick start + 300 is the first at or after expiry
        require(frozen["setpoint_rads"], [0.0] * 3, "motion stops on the expiry tick")
        require(frozen["setpoint_rad"], last["setpoint_rad"], "stops where it was, without a jump to the measured pose")
        while session.tick < start + LEASE_TICKS - 1:
            response = session.step()
            require((response["setpoint_rad"], response["setpoint_rads"], response["enabled_axes"]),
                    (frozen["setpoint_rad"], [0.0] * 3, 7), f"held at tick {session.tick}")
        response = session.step()
        require((response["enabled_axes"], response["demand"], response["state"], response["stop_reason"],
                 response["lease_source"]), (0, [0.0] * 3, READY, LEASE_EXPIRED, 0), "first expired lease tick")
        # Late motion is refused and nothing rearms by itself.
        response = session.step(command=command(core.RATE, session.tick + 1, 300, rate=rates))
        require((response["enabled_axes"], response["command_result"]), (0, 2), "motion after expiry")
        for _ in range(50):
            require(session.step()["enabled_axes"], 0, "stays inhibited")
    finally:
        path = session.save()
        session.close()
    require(replay_native(path)[0], None, f"{name} native replay")
    return dict(motion_expiry_tick=start + 300, lease_expiry_tick=start + LEASE_TICKS,
                travel_deg=[round(math.degrees(v), 3) for v in frozen["setpoint_rad"]])


def reversed_axis(name, axis):
    """One motor wired backwards. Same step as track(), which trips nothing when wired correctly."""
    session = Session(name, WORK, polarity=[-1 if i == axis else 1 for i in range(3)])
    target, angles, tripped = math.radians(10), [], None
    try:
        arm(session)
        goal = [target if i == axis else 0.0 for i in range(3)]
        for i in range(1000):
            response = session.step(command=command(core.ANGLE, session.tick + 1, 4000, axes=1 << axis, angle=goal)
                                    if i == 0 else None)
            angles.append([joint.angle for joint in session.joints])
            if response["fault_bits"] and tripped is None:
                tripped, at = session.tick, angles[-1][axis]
                require((response["state"], response["primary_fault"], response["fault_time_us"]),
                        (FAULT, OPPOSED, tripped * MS), "latched as an opposed drive")
            # Every axis is inhibited from the detecting tick on. Nothing clears itself.
            require((response["enabled_axes"], any(response["demand"])), (0, False) if tripped else
                    (7, response["demand"] != [0.0] * 3), f"output at tick {session.tick}")
    finally:
        path = session.save()
        session.close()
    require(tripped is not None and at < 0, True, "ran away from the target, then tripped")
    require(abs(at) < math.radians(6), True, "stopped within twice the 3 degree opposed travel")
    require(replay_native(path)[0], None, f"{name} native replay")
    records = [json.loads(line)["wire"] for line in path.read_text().splitlines()[1:]]
    require([r["enabled_axes"] for r in records], [0, 0] + [7] * (tripped - 3) + [0] * (1003 - tripped + 1),
            "one inhibit, kept")
    try:
        bounds(angles, axis, target)
    except AssertionError as error:
        return dict(tripped_tick=tripped, angle_deg=round(math.degrees(at), 3), bounds_rejected=str(error))
    raise AssertionError("a reversed drive met the tracking bounds")


def tracking_and_expiry(report):
    jobs = {}
    for load, target in PLANT["loads"]:
        for axis, label in enumerate(core.AXES):
            name = f"track-{label}-{load}"
            jobs[name] = lambda n=name, a=axis, l=load, t=target: track(n, a, l, t)
        jobs[f"expire-{load}"] = lambda l=load: expire(f"expire-{l}", l)

    for axis, label in enumerate(core.AXES):
        jobs[f"reversed-{label}"] = lambda a=axis, l=label: reversed_axis(f"reversed-{l}", a)
    report["observed"].update(parallel(jobs))
    require(len(jobs), 15, "three axes at three loads, three expiries, three reversed drives")


# RN-11

AT = 200  # corrupted tick: moving, loaded and integrating


def word(value):
    return struct.pack("<I", value).hex()


def real(value):
    return struct.pack("<f", value).hex()


# Offsets follow boards/sim_a8_renode/mailbox.h. Each patch changes one field in the mailbox
# memory as the firmware commits, except where the commit word itself is the fault.
PATCHES = {
    "schema": ("schema", 0, word(2)),
    "epoch": ("epoch", 4, word(1)),
    "tick_behind": ("stale", 8, word(AT - 1)),
    "tick_ahead": ("out_of_order", 8, word(AT + 1)),
    "mask": ("mask", 12, word(15)),
    "timestamp": ("timestamp", 16, word(AT * MS + 1)),
    "kind_position": ("kind", 36, word(3)),
    "kind_none_enabled": ("kind", 32, word(0)),
    "kind_unknown": ("kind", 40, word(77)),
    "demand_nan": ("non_finite", 44, real(math.nan)),
    "demand_infinite": ("non_finite", 52, real(math.inf)),
    "demand_limit": ("demand_limit", 48, real(0.0201)),
    "setpoint_nan": ("non_finite", 88, real(math.nan)),
    "faulted_enable": ("fault_mask", 56, word(1)),
    "commit_ahead": ("commit", 132, word(AT + 1)),
    "commit_behind": ("stale", 132, word(AT - 1)),
}


def loaded(name, elf="plant.elf"):
    """An armed plant in motion with torque on every axis, stopped just before tick AT."""
    session = Session(name, WORK, elf=elf)
    try:
        arm(session)
        session.step(command=command(core.ANGLE, 4, 4000, angle=(0.4, -0.5, 0.9)))
        while session.tick < AT - 1:
            session.step(disturbance=(0.001, 0.001, 0.001))
        require(all(abs(v) > 1e-4 for v in session.last["demand"]), True, "torque on every axis")
    except BaseException:
        session.close()
        raise
    return session


def truth(session):
    return session.plant_steps, [(joint.angle, joint.rate) for joint in session.joints]


def corrupt(name, reason, inject, elf="plant.elf"):
    """inject(session) spoils tick AT and returns a tamper function or None."""
    session = loaded("bad-" + name, elf)
    try:
        before, old = truth(session), session.raw
        tamper = inject(session, old)
        try:
            session.step(tamper=tamper)
        except ExchangeError as error:
            require((error.reason, error.tick), (reason, AT), f"{name} diagnosis")
            first = str(error)
        else:
            raise AssertionError(f"{name} was accepted")
        require(truth(session), before, f"{name} froze the plant")
        # The run stays aborted even if good data follows.
        for _ in range(2):
            try:
                session.step()
            except ExchangeError as error:
                require(str(error), first, f"{name} keeps the first failure")
            else:
                raise AssertionError(f"{name} resumed after a bad exchange")
        require(truth(session), before, f"{name} plant still frozen")
    finally:
        session.save()
        session.close()
    return dict(failure=first, plant_steps=before[0])


def patch(offset, data):
    return lambda session, old: session.ask("patch", f"{offset}:{data}") and None


def masked(session, old):
    session.ask("mask")


def replayed(session, old):
    # The firmware misses its tick and the previous response is committed again on the bus.
    session.ask("mask")
    return lambda commits: commits + session.ask("recommit", old.hex())


def untouched(session, old):
    """The image itself misbehaves at tick AT, see MUTANTS in run.py."""


def reference():
    """The same run without corruption, so each failure above is due to its one change."""
    session = loaded("good")
    try:
        before = truth(session)
        for _ in range(100):
            session.step()
        require(truth(session)[0], before[0] + 100, "plant steps once per tick")
    finally:
        path = session.save()
        session.close()
    require(replay_native(path)[0], None, "reference native replay")
    return dict(plant_steps=session.plant_steps)


def disabled_demand():
    """Torque reported on a disabled axis must not reach the plant."""
    session = Session("disabled-demand", WORK, pose=(0.1, 0.1, 0.1))
    try:
        session.joints[0].rate = 0.5
        session.ask("patch", f"44:{real(0.02)}")
        response = session.step()
        require((response["enabled_axes"], response["demand"][0] > 0.019), (0, True), "disabled demand injected")
        rate = 0.5 * (1 - 0.0004 / 0.00012 * 0.001)  # free decay from damping and inertia alone
        require(abs(session.joints[0].rate - rate) < 1e-12, True, "free decay")
    finally:
        session.save()
        session.close()
    return dict(rate_rads=session.joints[0].rate)


def reset_mid_run():
    """A new epoch refuses the old response. A clean reset starts from nothing."""
    session = loaded("reset-stale")
    try:
        old = session.raw
        session.reset(boot=2)
        before = truth(session)
        try:
            # The host finds the old response in the mailbox before the new one.
            session.step(tamper=lambda commits: session.ask("recommit", old.hex()) + commits)
        except ExchangeError as error:
            require((error.reason, error.tick), ("epoch", 1), "old epoch")
            refused = str(error)
        else:
            raise AssertionError("the previous epoch was accepted")
        require(truth(session), before, "no plant step across the reset")
    finally:
        session.save()
        session.close()
    session = loaded("reset-clean")
    try:
        before = truth(session)[0]
        epochs = [session.exchange.epoch]
        session.save("-before")
        session.reset(boot=2)
        epochs.append(session.exchange.epoch)
        require(epochs, [257, 514], "a new epoch")
        for _ in range(20):
            require(session.step()["enabled_axes"], 0, "no drive before a new arm")
        session.step(events=["arm"])
        session.step(command=command(core.ANGLE, session.tick + 1, 4000, angle=(0.1, 0.1, 0.1)))
        for _ in range(100):
            session.step()
        require(truth(session)[0], before + 122, "one plant step per accepted tick")
    finally:
        path = session.save()
        session.close()
    # A fresh native controller agrees, so no integral, lease or setpoint crossed the reset.
    require(replay_native(path)[0], None, "native replay after reset")
    return dict(refused=refused, epochs=epochs)


def wrong_images():
    """Neither a diagnostic image nor another protocol may run against the plant."""
    image = (WORK / "plant.elf").read_bytes()
    at, result = image.index(b"GMCU-ID\0"), {}
    for name, offset, value in (("profile", 12, b"siyi_a8_diag\0\0"), ("protocol", 8, b"\2")):
        path = WORK / f"wrong-{name}.elf"
        path.write_bytes(image[:at + offset] + value + image[at + offset + len(value):])
        try:
            Session(f"wrong-{name}", WORK, elf=path.name)
        except ValueError as error:
            require((WORK / f"wrong-{name}.log").exists(), False, "refused before Renode starts")
            result[name] = str(error)
        else:
            raise AssertionError(f"image with the wrong {name} accepted")
    verify_identity(WORK / "plant.elf", PLANT)
    return result


def corrupt_exchanges(report):
    cases = {name: (reason, patch(offset, data)) for name, (reason, offset, data) in PATCHES.items()}
    cases.update(missing=("missing", masked), replayed=("stale", replayed))
    jobs = {name: lambda n=name, r=reason, i=inject: corrupt(n, r, i) for name, (reason, inject) in cases.items()}
    jobs["duplicate"] = lambda: corrupt("duplicate", "duplicate", untouched, "mutant-twice.elf")
    jobs["uncommitted"] = lambda: corrupt("uncommitted", "missing", untouched, "mutant-partial.elf")
    jobs.update(reference=reference, disabled_demand=disabled_demand, reset=reset_mid_run, images=wrong_images)
    report["observed"].update(parallel(jobs))
    require(len(report["observed"]), len(PATCHES) + 8, "every case ran")


def check_plant(scenario):
    report = dict(artifacts=[], observed={}, status="fail")
    before = set(WORK.iterdir())
    try:
        globals()[scenario](report)
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = str(exc)
        raise
    finally:
        report["artifacts"] = sorted(p.name for p in set(WORK.iterdir()) - before if p.suffix in (".ndjson", ".log"))
        (WORK / (scenario + ".json")).write_text(json.dumps(report, indent=2))
