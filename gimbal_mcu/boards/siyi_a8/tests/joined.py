"""The gaps that the second review named: USB traffic during control and saves, interrupts at every
instruction of the stop path, and stops that begin with the controller really driving the motors.

    ~/gimble/.venv/bin/python -B gimbal_mcu/boards/siyi_a8/tests/joined.py [name ...]
"""
import struct
import sys
import traceback

import usb_suite as us
import suite
import whole_path as path
import bus_cases
from machine import COMPARES, SPI
from suite import need
from trials import forked
from unicorn.arm_const import UC_ARM_REG_PRIMASK
from whole_path import ACTIVE, DISARM, FAULT, PARAM_WRITE, READY, Flight, state

FLIGHT = "-DSIYI_A8_MOTOR_UNLOCK=1 -DSIYI_A8_FLIGHT_RULES=1"
us.suite.VARIANTS = dict(us.suite.VARIANTS, flightrules=FLIGHT)


def spread(m):
    """Largest difference between the phases of one motor, in counts of 1200."""
    c = [m.r32(a) & 0xFFFF for a in COMPARES]
    return max(max(c[i:i + 3]) - min(c[i:i + 3]) for i in (0, 3, 6))


def flying(host=False, moving=True):
    """Controller drives under load: the base turns and the gimbal works against it."""
    m = us.board("flightrules", records=path.records())
    m.bench = False
    m.boot(power_loss=True)
    flight = m.flight = Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    flight.until(lambda: state(m) == READY, 2.5, "READY")
    flight.answer()
    m.put("motor_bench_permits", 15)
    if host:
        m.host.enumerate()
    if not moving:
        return m
    need(m.run(0.35) is None, "reset")
    command(m)
    flight.until(lambda: m.motors() == "driven", 0.9, "drive")
    for _ in range(6):
        command(m)
        m.run(0.15)
    need(state(m) == ACTIVE and m.motors() == "driven" and spread(m) > 20, f"hardly driven: {spread(m)} counts")
    return m


def command(m, tilt=-200):
    m.flight.siyi(0x0E, struct.pack("<2h", 0, tilt))


def usb_during_control():
    """A host that asks without pause changes nothing for the control loop."""
    m = flying(host=True)
    missed, asked, spreads = m.get("overruns"), 0, []
    for i in range(60):
        command(m)
        for request in (us.IDENTIFY, us.STATUS, us.MEASURE):
            us.ask(m, request, quiet=1)
            asked += 1
        need(m.reset_cause is None and m.motors() == "driven" and state(m) == ACTIVE,
             f"{m.motors()}, state {state(m)}, reset {m.reset_cause}")
        spreads.append(spread(m))
    got = us.replies(us.ask(m, us.IDENTIFY))
    need(got and got[0][0] == us.IDENTIFY, f"no answer while driven: {got}")
    need(m.get("overruns") == missed and max(spreads) > 20, "control late")
    need(abs(m.flight.degrees()[1] + 20) < 3, f"pitch {m.flight.degrees()[1]:.1f}")
    suite.clean(m)
    return f"{asked} requests"


def usb_during_saves():
    """Saves and USB requests together: all answered, all values kept over a restart."""
    m = flying(host=True, moving=False)
    values = []
    for i in range(12):
        value = 30.0 + i
        m.flight.private(PARAM_WRITE, path.parameter(i + 1, "pitch_rate_max", value))
        for request in (us.IDENTIFY, us.STATUS) * 2:
            got = us.replies(us.ask(m, request, quiet=2))
            need(got and got[0][0] == request, f"USB answer {got} at save {i}")
        answers = [p for _, c, p in m.flight.read() if c == PARAM_WRITE]
        need(len(answers) == 1, f"save {i}: {answers}")
        values.append(value)
    need(m.flash_log.count("program") >= 9 * 12, f"saves did not reach flash: {m.flash_log.count('program')}")
    need(path.read_parameter(m.flight, "pitch_rate_max") == values[-1], "value lost")
    m.reset()
    m.boot()
    again = Flight(m)
    again.until(lambda: m.next_tick is not None, 1.5, "start")
    m.run(0.3)
    need(path.read_parameter(again, "pitch_rate_max") == values[-1], "value lost over a restart")
    suite.clean(m)
    return f"{len(values)} saves"


def stop_path_at_every_instruction():
    """A motor update, or the tick, at any instruction of the way from DISARM to the switched-off drives
    neither loses the stop nor drives after it."""
    m = flying()
    m.chunk = 100

    def disarm(x):
        x.flight.private(DISARM, struct.pack("<2I", 7, x.flight.boot_id))
    places = bus_cases.code_of(("control_disarm", "integration_tick", "motor_demand", "motor_off", "motor_tick",
                                "motor_commit", "motor_stop"), "flightrules")

    def strike(place, update):
        def run(x):
            hit = []

            def now(y):
                if hit and hit[-1] is None or y.r32(y.names["retained"] + 4 * LATCH_WORD) != LATCH_KEY and place not in EARLY:
                    return
                if not hit:
                    hit.append(y.get("accepted"))
                if update and y.get("accepted") == hit[0] and not any(s[0] == SPI for s in y.stack) and len(hit) < 400:
                    hit.append(1)
                    y.time += 2       # wait here until one motor update has run
                    y.uc.emu_stop()
                    return
                hit.append(None)
                if not update:
                    y.next_tick = y.time
                    if not y.uc.reg_read(UC_ARM_REG_PRIMASK) & 1:
                        y.uc.emu_stop()
            disarm(x)
            x.at(place, now)
            began, on = x.time, []
            x.run(0.003, until=lambda y: on.append(y.time) if y.motors() == "driven" else None)
            need(x.reset_cause is None, f"reset {x.reset_cause}")
            need(x.motors() == "off" and on and on[-1] - began < 1500, f"{x.motors()}, {on[-1] - began} us after the disarm")
            x.run(0.02, until=lambda y: need(y.motors() != "driven", "driven again"))
            return (f"HIT {int(bool(hit))} {on[-1] - began:.0f}")
        return run
    EARLY = set(bus_cases.code_of(("control_disarm",), "flightrules"))
    found = forked(m, [((hex(p), u), strike(p, u)) for p in places for u in (False, True)])
    bad = {k: v for k, v in found.items() if not v.startswith("HIT")}
    need(not bad, f"{len(bad)} of {len(found)}: {next(iter(bad.items()), None)}")
    reached = [v for v in found.values() if v.startswith("HIT 1")]
    worst = max(float(v.split()[2]) for v in found.values())
    need(len(reached) > 300, f"only {len(reached)} instants")
    return f"{len(reached)} instants, off at most {worst:.0f} us after the last byte of DISARM"


def stops_from_real_drive():
    """Each failure begins with the controller driving, and ends with the motors off in time."""
    m = flying()

    def until_off(x, limit_ms):
        need(x.motors() == "driven" and spread(x) > 20, "not driven before the fault")
        began = x.time
        x.run(0.6, until=lambda y: y.motors() != "driven")
        need(x.motors() != "driven" and x.time - began < limit_ms * 1000, f"{x.motors()} after {(x.time - began) / 1000:.1f} ms")
        return (x.time - began) / 1000

    def stays_off(x):
        x.run(0.3, until=lambda y: need(y.reset_cause or y.motors() != "driven", "driven again"))

    def hard(x):
        x.at("uarts_poll", suite.wild_read)
        until_off(x, 1)
        suite.faulted(x, 3)

    def watchdog(x):
        suite.hang(x)
        x.uc.reg_write(UC_ARM_REG_PRIMASK, 1)
        need(x.motors() == "driven" and spread(x) > 20, "not driven before the fault")
        began = x.time
        need(x.run(3) == "watchdog", f"reset {x.reset_cause}")
        need(x.time - began < 130000, f"{(x.time - began) / 1000:.0f} ms")
        x.boot()
        need(x.motors() == "released", "pins on after the reset")
        need(x.run(0.5) is None and x.motors() == "released", "driven without a command")

    def sensor(change, limit_ms):
        def run(x):
            plain = x.sense

            def sense(y):
                plain(y)
                change(y)
            x.sense = sense
            need(x.motors() == "driven" and spread(x) > 20, "not driven before the fault")
            x.flight.until(lambda: state(x) == FAULT and x.motors() != "driven", limit_ms / 1000, "off and in fault")
            stays_off(x)
            need(x.reset_cause is None and state(x) == FAULT, f"reset {x.reset_cause}, state {state(x)}")
        return run

    def no_encoders(y):
        y.encoders = None

    def frozen(y):
        y.imu_raw, y.imu_noise = (0, 4096, 0, 0, 0, 0), False

    def rail(y):
        y.imu_raw = (*y.imu_raw[:4], 32767, y.imu_raw[5])

    return suite.each_forked(m, [
        ("hard fault", hard), ("watchdog", watchdog), ("encoders gone", sensor(no_encoders, 10)),
        ("IMU frozen", sensor(frozen, 60)), ("gyro at its rail", sensor(rail, 270))])


# "Motors off" lasts until the power is cycled

LATCHED = 2  # bit in the flags of 6B/64


def mavlink(m, message, extra, payload):
    """From the autopilot, system 1."""
    m.flight.sequence += 1
    body = bytes((len(payload), 0, 0, m.flight.sequence & 0xFF, 1, 1)) + message.to_bytes(3, "little") + payload
    crc = 0xFFFF
    for byte in body + bytes((extra,)):
        byte ^= crc & 0xFF
        byte = (byte ^ byte << 4) & 0xFF
        crc = crc >> 8 ^ byte << 8 ^ byte << 3 ^ byte >> 4
    m.receive(path.EXTERNAL, b"\xfd" + body + struct.pack("<H", crc & 0xFFFF))


def by_mavlink(m, i):
    if i % 50 == 0:
        mavlink(m, 0, 50, bytes((0, 0, 0, 0, 2, 3, 0, 4, 3)))
        m.run(0.003)
    mavlink(m, 284, 99, struct.pack("<7fH2B", 1, 0, 0, 0, *[float("nan")] * 3, 0, 1, 0))


def by_siyi(m, i):
    command(m, -200 - i % 7)


def by_camera(m, i):
    m.flight.private(0x16, path.siyi_frame(1, m.flight.sequence & 0xFFFF, 0x0E, struct.pack("<2h", 0, -200 - i % 7)))


def stream(m, send, seconds, moves=False):
    """50 requests per second. Nothing may be driven unless moves is set, and then it must be."""
    seen, began = [], m.time
    for i in range(int(seconds * 50)):
        send(m, i)
        m.run(0.02, until=lambda y: seen.append((y.time - began) / 1e6) if y.motors() == "driven" else None)
        need(m.reset_cause is None, f"reset {m.reset_cause}")
        if seen and not moves:
            need(False, f"motors driven again {seen[0]:.2f} s after the stream began, state {state(m)}")
        if seen:
            return
    need(not moves, f"{send.__name__} never starts the motors, state {state(m)}")


def disarm(m):
    m.flight.read()
    m.flight.private(DISARM, struct.pack("<2I", 7, m.flight.boot_id))
    m.flight.until(lambda: m.motors() != "driven", 0.01, "off")
    m.run(0.01)
    got = [p for _, c, p in m.flight.read() if c == DISARM]
    need(len(got) == 1 and got[0][8] == 0, f"disarm not confirmed: {got}")


def again(m, power_loss=False):
    """A new start, up to READY with an answering camera."""
    m.reset_cause = m.reset_cause or "software"
    if power_loss:
        m.boot(power_loss=True)
    else:
        m.reset()
        m.boot()
    flight = m.flight = Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    flight.until(lambda: state(m) == READY, 3, "READY")
    flight.answer()
    m.put("motor_bench_permits", 15)
    need(m.run(0.35) is None, "reset")


def reported(m, latched=True):
    m.run(0.3)
    status = m.flight.status()
    need(bool(status["horizon"] & LATCHED) == latched, f"reported as {status}")


def disarm_lasts():
    """One DISARM, then 10 s of requests from each link."""
    m = flying()

    def run(send):
        def action(x):
            disarm(x)
            stream(x, send, 10)
            reported(x)
            need(path.write_parameter(x.flight, "pitch_rate_max", 31.0) == (0, 31.0), "no save while latched")
        return action

    def works(send):
        """Without the DISARM the same stream does start the motors."""
        def action(x):
            again(x, power_loss=True)
            stream(x, send, 7, moves=True)  # a vehicle is listened to for a while first
        return action
    links = (by_mavlink, by_siyi, by_camera)
    return suite.each_forked(m, [(f"{f.__name__} starts", works(f)) for f in links] + [(f.__name__, run(f)) for f in links])


def disarm_outlives_resets():
    """Watchdog, fault, loader entry and damage keep it. Only a power cycle clears it."""
    m = flying(host=True)
    disarm(m)

    def check(x, latched):
        reported(x, latched)
        for send in (by_siyi, by_camera):
            stream(x, send, 1.5, moves=not latched)

    def watchdog(x):
        suite.hang(x)
        x.uc.reg_write(UC_ARM_REG_PRIMASK, 1)
        need(x.run(3) == "watchdog", f"reset {x.reset_cause}")
        again(x)
        check(x, True)
        again(x)  # and once more
        check(x, True)

    def fault(x):
        x.at("uarts_poll", suite.wild_read)
        suite.faulted(x, 3)
        x.at("uarts_poll", lambda _: None)
        again(x)
        check(x, True)

    def loader(x):
        need(us.replies(us.ask(x, us.IDENTIFY)), "no USB answer while latched")
        x.host.send(us.proto.begin_frame(us.OK_SIZE))
        need(x.run(1.5) == "software", "no loader entry while latched")
        x.flash = bytes(x.uc.mem_read(0x08000000, 0x80000))
        x.uc.mem_write(0x0807F800, struct.pack("<I", us.READY))  # the loader has finished and starts the image
        again(x)
        check(x, True)

    def damaged(word):
        def action(x):
            at = x.names["retained"] + 4 * word
            x.w32(at, x.r32(at) ^ 0x100)
            again(x)
            check(x, True)
        return action

    def power(x):
        for seed in range(6):
            x.random.seed(seed)
            again(x, power_loss=True)
            reported(x, False)
        check(x, False)
    return suite.each_forked(m, [("watchdog", watchdog), ("fault", fault), ("loader", loader), ("power", power),
                                 ("damaged first word", damaged(LATCH_WORD)), ("damaged second word", damaged(LATCH_WORD + 1))])


LATCH_WORD, LATCH_KEY = 20, 0xC5D2094B  # in Retained


def disarm_at_any_time():
    """Before READY and in a fault it lasts as well."""
    m = us.board("flightrules", records=path.records())
    m.bench = False
    m.boot(power_loss=True)
    m.flight = Flight(m)
    m.flight.until(lambda: m.next_tick is not None, 1.5, "start")
    # READY comes 1.5 ms after the first tick, before any STATUS. A copy finds out the boot_id.
    m.flight.boot_id = int(forked(m, [("id", lambda x: x.flight.status()["boot_id"])])["id"])
    need(state(m) < READY, f"already {state(m)}")
    disarm(m)
    m.flight.until(lambda: state(m) == READY, 3, "READY")
    m.flight.answer()
    m.put("motor_bench_permits", 15)
    reported(m)
    stream(m, by_siyi, 2)
    m = flying()
    plain = m.sense

    def dead(y):
        plain(y)
        y.encoders = None
    m.sense = dead
    m.flight.until(lambda: state(m) == FAULT, 0.3, "FAULT")
    disarm(m)
    m.sense = plain
    m.flight.until(lambda: state(m) == READY, 3, "READY")
    reported(m)
    stream(m, by_siyi, 3)


CASES = {f.__name__.replace("_", "-"): f for f in (usb_during_control, usb_during_saves, stops_from_real_drive, disarm_lasts,
                                                   disarm_outlives_resets, disarm_at_any_time,
                                                   stop_path_at_every_instruction)}


MUTANTS = {"no-latch": (("disarm-lasts", "disarm-at-any-time", "disarm-outlives-resets"), "integration.cpp",
                        "        motors_record(MOTORS_LATCHED);\n", ""),
           "forgotten-by-reset": (("disarm-outlives-resets",), "startup.cpp", "    motors_latch_start();\n",
                                  "    motors_record(MOTORS_ALLOWED);\n"),
           "random-words-latch": (("disarm-outlives-resets",), "retained.h", "retained.warm_boot != 0 && motors_latched()", "motors_latched()")}


def mutant(name):
    cases, file, old, new = MUTANTS[name]
    source = suite.mutate(suite.BUILD / f"mutant-{name}", f"boards/siyi_a8/{file}", old, new)
    result = suite.build(f"mutant-{name}/flightrules", source, "flightrules")
    need(result.returncode == 0, result.stderr)
    suite.PREFIX = f"mutant-{name}/"
    try:
        for case in cases:
            try:
                CASES[case]()
            except AssertionError:
                continue
            raise RuntimeError(f"{case} did not notice")
    finally:
        suite.PREFIX = ""
    return f"noticed by {', '.join(cases)}"


CASES.update({f"not-{n}": (lambda n=n: mutant(n)) for n in MUTANTS})


def main():
    chosen = sys.argv[1:] or list(CASES)
    unknown = [n for n in chosen if n not in CASES]
    if unknown:
        print("unknown case", unknown)
        return 2
    suite.BUILD.mkdir(parents=True, exist_ok=True)
    result = suite.build("flightrules")
    need(result.returncode == 0, result.stderr)
    path.plant_library()
    failed = 0
    for name in chosen:
        try:
            print("passed", name, CASES[name]() or "", flush=True)
        except Exception:
            failed += 1
            print("FAILED", name, traceback.format_exc(limit=-3)[-1500:], flush=True)
    print(f"{len(chosen) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
