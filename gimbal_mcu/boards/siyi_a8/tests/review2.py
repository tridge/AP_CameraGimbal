"""Adversarial cases from the independent review of the combined A8 image (see REVIEW2.md).

    ~/gimble/.venv/bin/python -B gimbal_mcu/boards/siyi_a8/tests/review2.py [name ...]

Each case states what the image should do. A failing case reproduces a defect. Exits non-zero
if any case fails or nothing ran.
"""
import random
import struct
import sys
import traceback
import zlib

import suite
import whole_path as path
from machine import COMPARES, FF, FLASH, READY as READY_WORD, SETTINGS, STATE, Machine
from trials import forked
from suite import COLD, HEALTHY, clean, identity, need
from unicorn import UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_R12
from whole_path import ACTIVE, CAMERA, CONTROLLER, DISARM, EXTERNAL, FAULT, HEALTH, PARAM_READ, PARAM_WRITE, READY, Flight, \
    board, start, state

PROGRAM_US = 50  # assumed time of one flash word. The model itself takes none


class Timed(Machine):
    """Flash words take time, and every flash operation notes what the motors did."""
    def __init__(self, *args):
        super().__init__(*args)
        self.during = []  # (kind, address, motors)
        self.erase_states = []

    def _flash_write(self, u, access, a, size, value, _):
        super()._flash_write(u, access, a, size, value, _)
        self.during.append(("program", a, self.motors()))
        self.time += PROGRAM_US

    def _erase(self):
        self.during.append(("erase", self.r32(0x40022014), self.motors()))
        if self.next_tick is not None:
            self.erase_states.append(state(self))
        super()._erase()


suite.Machine = Timed


def no_failures(found):
    bad = {k: v for k, v in found.items() if v.startswith("!")}
    need(not bad, f"{len(bad)} of {len(found)} failed, first: {next(iter(bad.items()), None)}")


def ready(variant, **options):
    """READY, camera answered, permits open, nothing asked for."""
    m = board(variant, **options)
    flight = Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    flight.until(lambda: state(m) == READY, 2.5, "READY")
    flight.answer()
    if "motor_bench_permits" in m.names:
        m.put("motor_bench_permits", 15)
    need(m.run(0.35) is None and m.motors() == "released", "motors on without a request")  # sensors judged
    m.flight = flight
    return m


def healthy_mark_erase_while_driven():
    """The guard tidies its page only with the controller at rest, whenever the request comes. That does not
    lean on the 500 ms at 0 V after arming: an erase in ACTIVE fails here, whatever the voltage."""
    marks = [identity("unlocked")] + [COLD, HEALTHY] * 243
    m = ready("unlocked", marks=marks)
    reached = []
    m.at("boot_guard_mark_healthy", lambda x: reached.append(x.time))
    look = forked(m, [("when", lambda x: (x.run(6, until=lambda _: reached), reached[0])[1])])["when"]
    need(look and not look.startswith("!"), f"healthy mark not reached: {look}")
    at = float(look)
    need(m.run((at - m.time - 6000) / 1e6) is None, "reset")
    m.chunk = 100

    def asks(early, longer):
        def run(x):
            # A pass of the main loop takes longer with traffic, which moves the look within the tick.
            passes = []

            def slower(y):
                if not passes and y.time > at - 250:
                    passes.append(1)  # a delay loop in RAM that interrupts can cut into
                    y.uc.mem_write(0x2000F000, bytes.fromhex("bcf1010c fcd1 00bf dff800f0") +
                                   struct.pack("<I", y.names["adc_poll"] | 1))
                    y.uc.reg_write(UC_ARM_REG_R12, longer * 72 + 1)
                    y.uc.reg_write(UC_ARM_REG_PC, 0x2000F001)
            x.at("adc_poll", slower)
            x.during, x.erase_states = [], []
            x.run((at - early - x.time) / 1e6)
            x.put("motor_bench_request", CONTROLLER)
            x.run(0.03)
            need(x.reset_cause is None and x.time > at + 1000 and reached and passes, "mark not reached")
            erases = [d for d in x.during if d[0] == "erase"]
            words = {d[2] for d in x.during}
            need("driven" not in words, f"flash written with motors {words}")
            need(ACTIVE not in x.erase_states, "erased after arming")
            x.flight.until(lambda: state(x) == ACTIVE, 0.4, "ACTIVE after the mark")
            return erases[0][2] if erases else "no erase"  # right, when the motors were on in time
        return run
    found = forked(m, [((d, n), asks(d, n)) for d in range(0, 4000, 1000) for n in range(0, 1000, 20)])
    no_failures(found)
    need(set(found.values()) == {"released", "no erase"}, f"the race was not hit: {set(found.values())}")
    return f"{list(found.values()).count('released')} of {len(found)} trials erased, all before arming"


def fixed_request_during_save():
    """Settings are written only with motors at rest. A debugger's FIXED request passes no reservation."""
    m = ready("unlocked")
    m.put("motor_bench_deadline", m.get("ticks") + 40000)
    for axis in range(3):
        m.put("motor_bench_demand_v", 1.0, axis)
    m.chunk = 200

    def asks(mode):
        def run(x):
            hit = []

            def begin(y):
                if not hit:
                    hit.append(1)
                    y.put("motor_bench_request", mode)
            x.at("settings_flash_save", begin)
            x.flight.private(PARAM_WRITE, path.parameter(1, "pitch_rate_max", 30.0))
            x.during = []
            x.run(0.05)
            need(hit and len([d for d in x.during if d[0] == "program"]) == 9, f"no save: {x.during}")
            need(x.run(1.2) is None and x.motors() == "driven", "the request itself does nothing")
            count = sum(d[2] == "driven" for d in x.during)
            need(count == 0, f"{count} of 9 words written with motors driven")
        return run
    found = forked(m, [("controller", asks(CONTROLLER)), ("fixed", asks(1))])
    no_failures(found)


def record(number, *values):
    data = struct.pack("<2I6f", number, 1, *values)
    return data + struct.pack("<I", zlib.crc32(data))


SLOW = (20.0, 20.0, 21.0, 21.0, 22.0, 22.0)


def with_settings(pages, variant="locked", **faults):
    m = suite.machine(variant, records=path.records())
    m.bench = True
    image = bytearray(m.flash)
    image[SETTINGS - FLASH:SETTINGS - FLASH + 4096] = pages
    m.flash = m.original = bytes(image)
    for k, v in faults.items():
        setattr(m, k, v)
    m.boot(power_loss=True)
    flight = Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    flight.until(lambda: state(m) == READY, 2.5, "READY")
    return m, flight


def last_record_number():
    """A save that is confirmed survives a restart, whatever number the newest record has."""
    lost = []
    for number in (7, 0x7FFFFFFF, 0xFFFFFFFD, 0xFFFFFFFE):
        m, flight = with_settings((record(number, *SLOW)).ljust(4096, b"\xff"))
        need(path.read_parameter(flight, "pitch_rate_max") in SLOW, f"{number:#x}: record not used")
        answer = path.write_parameter(flight, "yaw_rate_max", 33.0)
        need(answer == (0, 33.0), f"{number:#x}: {answer}")
        m.reset()
        m.boot()
        again = Flight(m)
        again.until(lambda: m.next_tick is not None, 1.5, "start")
        m.run(0.3)
        if path.read_parameter(again, "yaw_rate_max") != 33.0:
            lost.append(hex(number))
    need(not lost, f"confirmed save lost after newest record number {lost}")


def stuck_settings_page():
    """One settings page that no longer erases must not stop saving while the other has room, nor be
    erased again at every start."""
    filled = b"".join(record(n, *SLOW) for n in range(1, 46)).ljust(2048, b"\xff")  # 11 of 56 slots free
    junk = b"\0" * 2048
    results = []
    for name, pages, stuck in (("second page stuck", filled + junk, SETTINGS + 0x800),
                               ("first page stuck", junk + b"\xff" * 2048, SETTINGS)):
        m, flight = with_settings(pages, erase_refuses=stuck)
        answer = path.write_parameter(flight, "yaw_rate_max", 33.0)
        for _ in range(3):
            m.reset()
            m.boot()
            last = Flight(m)
            last.until(lambda: m.next_tick is not None, 1.5, "start")
        last.until(lambda: state(m) == READY, 2.5, "READY")
        m.run(1.2)
        need(last.status()["health"] == 2, f"{name}: a worn page is not reported")
        erases = m.flash_log.count("erase-settings")
        need(erases > 0, "no erase tried")
        if answer is None or answer[0] != 0 or erases > 1:
            results.append(f"{name}: save answered {answer}, {erases} erases in 4 starts")
    need(not results, "; ".join(results))


def keep_alive_arms():
    """README: after a reset, motors arm when somebody commands motion. Traffic alone must not."""
    m = ready("flightrules")

    def plain(x):
        x.run(1.0)
        need(x.motors() == "released", "motors on with no traffic")

    def reads(x):
        for _ in range(5):
            x.flight.private(PARAM_READ, struct.pack("<B16s", 0, b""))
            x.run(0.2)
        need(x.motors() == "released", f"a settings read started the motors, state {state(x)}")

    def motion(x):
        x.flight.siyi(0x0E, struct.pack("<2h", 0, 0))
        x.flight.until(lambda: x.motors() == "driven", 0.6, "drive")
    found = forked(m, [("no traffic", plain), ("motion", motion), ("settings read", reads)])
    no_failures(found)


def sensors_dead_before_request():
    """A request while the IMU is already known to be dead does not arm. A look at the voltage alone would pass
    without that gate, thanks to the 500 ms at 0 V after arming."""
    def still(x):
        x.imu_raw, x.imu_noise = (0, 4096, 0, 0, 0, 0), False

    def railed(x):
        x.imu_raw = (x.random.randrange(-9, 9), 4096 + x.random.randrange(-9, 9), x.random.randrange(-9, 9),
                     x.random.randrange(-9, 9), 32767, x.random.randrange(-9, 9))

    def word_stuck(x):
        x.imu_raw = (*x.imu_raw[:5], 7)

    worst = []
    for variant in ("unlocked", "flightrules"):
        m = ready(variant)

        def run(kind):
            def action(x):
                plain, noise = x.sense, x._imu_sample

                def sense(y):
                    plain(y)
                    kind(y)
                x.sense = sense
                if kind is word_stuck:  # the model's noise must not free the word
                    x._imu_sample = lambda: (noise(), x.imu.update({0x29: 0, 0x2A: 7}))[0]
                x.run(0.6)
                seen = [state(x)]
                need(x.motors() == "released" and path.faults(x) != 0, f"fault not seen first: state {seen}")
                on, last, volts, states = [0.0], [x.time], [0], set()

                def watch(y):
                    states.add(state(y))
                    if y.motors() == "driven":
                        on[0] += y.time - last[0]
                        c = [y.r32(a) & 0xFFFF for a in COMPARES]
                        volts[0] = max(volts[0], *(max(c[i:i + 3]) - min(c[i:i + 3]) for i in (0, 3, 6)))
                    last[0] = y.time
                    return False
                if x.bench:
                    x.put("motor_bench_request", CONTROLLER)
                else:
                    x.flight.siyi(0x0E, struct.pack("<2h", 300, -300))
                x.run(2.5, until=watch)
                need(x.reset_cause is None and FAULT in states and ACTIVE not in states, f"armed: {states}")
                need(on[0] == 0, f"driven for {on[0] / 1000:.1f} ms, up to {volts[0]} of 1200 counts between phases")
            return action
        kinds = {"IMU frozen": still, "one gyro word stuck": word_stuck, "gyro at its rail": railed}
        found = forked(m, [(k, run(v)) for k, v in kinds.items()])
        worst += [f"{variant}, {k}: {v[2:]}" for k, v in found.items() if v.startswith("!")]
    need(not worst, "; ".join(worst))


def old_motion_arms_later():
    """A motion request during an idle sensor fault, long expired when the sensors come back, neither
    starts the gimbal nor makes the fault permanent."""
    m = ready("flightrules")

    def run(request):
        def action(x):
            sense = x.sense
            x.sense, x.encoders = None, None
            x.run(0.3)
            need(state(x) == FAULT and x.motors() == "released", f"dead encoders: state {state(x)}")
            if request:
                x.flight.siyi(0x0E, struct.pack("<2h", 200, 0))
            x.run(10)
            need(x.reset_cause is None and x.motors() == "released", "driven without encoders")
            x.sense, back, driven, seen = sense, x.time, [], set()
            x.run(3, until=lambda y: (seen.add(state(y)), driven.append(y.time) if y.motors() == "driven" else None)[1])
            need(READY in seen, f"after the encoders came back the fault stayed, states seen {seen}, "
                 f"trips {path.trips(x):#x}")
            need(not driven, f"motors driven {((driven or [0])[0] - back) / 1e6:.2f} s after the encoders came back, "
                             "10 s after the only request, which had expired")
        return action
    no_failures(forked(m, [("no request", run(False)), ("one request", run(True))]))


def stops_at_every_phase():
    """A disarm that arrives at any moment of the 1 ms control cycle stops within 1 ms and stays."""
    done = []
    for variant in ("unlocked", "flightrules"):
        m = ready(variant)
        if variant == "unlocked":
            m.put("motor_bench_request", CONTROLLER)
        else:
            m.flight.siyi(0x0E, struct.pack("<2h", 0, 0))
        m.flight.until(lambda: m.motors() == "driven", 0.6, "drive")
        m.run(0.2)
        m.chunk = 100

        def at(us):
            def run(x):
                x.run(us / 1e6)
                need(x.motors() == "driven", "not driven before the stop")
                x.flight.siyi(0x0E, struct.pack("<2h", 300, 0))  # just before: must be dropped
                sent = x.time
                x.flight.private(DISARM, struct.pack("<2I", 7, x.flight.boot_id))
                x.flight.until(lambda: x.motors() != "driven", 0.01, "off")
                took, again = x.time - sent, []
                x.run(0.1, until=lambda y: again.append(1) if y.motors() == "driven" else None)
                need(not again and x.reset_cause is None, "driven again after the disarm")
                replies = [p for port, c, p in x.flight.read() if c == DISARM]
                need(len(replies) == 1 and replies[0][8] == 0, f"replies {replies}")
                clean(x)
                return f"{took:.0f}"
            return run
        found = forked(m, [(us, at(us)) for us in range(0, 1000, 20)])
        no_failures(found)
        worst = max(float(v) for v in found.values())
        need(worst < 1000, f"off after {worst} us")
        done.append(f"{variant}: {len(found)} phases, off within {worst:.0f} us")
    return ", ".join(done)


def starts_near(ticks, base_us, variant="unlocked"):
    m = board(variant)

    def jump(x):
        x.put("ticks", ticks & FF)
        x.uc.mem_write(x.names["base_us"], struct.pack("<Q", base_us))
    m.at("tick_start", jump)
    return m


def long_uptime():
    """Motors keep following through every counter wrap."""
    day = 86400 * 10**6
    wraps = {"32-bit microseconds, 71.6 min": (0x100000000 // 250, 1 << 32),
             "32-bit ticks, 12.4 days": (1 << 32, (1 << 32) * 250),
             "31-bit milliseconds, 24.9 days": ((1 << 31) * 4, (1 << 31) * 1000),
             "32-bit milliseconds, 49.7 days": ((1 << 32) * 4, (1 << 32) * 1000), "100 days": (100 * day // 250, 100 * day)}
    for name, (ticks, us) in wraps.items():
        before = 3_500_000  # the wrap comes that long after the first tick
        m = starts_near(ticks - before // 250, us - before)
        flight = start(m)
        now = lambda: struct.unpack("<Q", m.uc.mem_read(m.names["base_us"], 8))[0]  # noqa: E731
        need(now() < us, f"{name}: started after the wrap")
        while now() < us + 1_500_000:
            flight.siyi(0x0E, struct.pack("<2h", 200, -200))
            need(m.run(0.2) is None and m.motors() == "driven",
                 f"{name}: {m.motors()} {(now() - us) / 1e6:+.2f} s from the wrap, reset {m.reset_cause}, "
                 f"faults {path.faults(m):#x}, trips {path.trips(m):#x}")
        status = flight.status()
        need(status["health"] == 1 and status["owner"] != 0 and m.get("overruns") == 0, f"{name}: {status}")
        need(abs(flight.degrees()[1] + 20) < 3, f"{name}: pitch {flight.degrees()[1]:.1f}")
        flight.private(DISARM, struct.pack("<2I", 7, flight.boot_id))
        flight.until(lambda: m.motors() == "off", 0.01, "off")
        clean(m)
    return f"{len(wraps)} wraps"


def loader_entry_during_save():
    """enter_loader() from the USB priority at any flash step of a save ends in the loader, with the old or
    new settings, and only the two pages and the ready word touched."""
    m = ready("locked")
    need(path.write_parameter(m.flight, "pitch_rate_max", 40.0) == (0, 40.0), "first save")
    m.chunk = 20
    span = range(m.names["settings_flash_load"] - 0x200, m.names["settings_flash_save"] + 0x40)

    def enters(words, pieces):
        """After so many words and then so many pieces of 20 instructions of the main loop."""
        def run(x):
            hit, left = [], [pieces]
            x.at("settings_flash_save", lambda y: hit.append(y.time))
            x.during = []
            x.flight.private(PARAM_WRITE, path.parameter(9, "pitch_rate_max", 30.0))

            def there(y):
                if not hit or y.stack or len([d for d in y.during if d[0] == "program"]) < words:
                    return False
                left[0] -= 1
                return left[0] < 0
            x.run(0.05, until=there)
            need(hit and left[0] < 0, "not reached")
            pc = x.uc.reg_read(UC_ARM_REG_PC)
            inside = pc in span
            x._enter(16 + 20)
            x.uc.reg_write(UC_ARM_REG_PC, x.names["enter_loader"] | 1)
            x.pending.clear()
            need(x.run(0.5) == "software", f"no reset: {x.reset_cause}")
            need(x.r32(STATE) != READY_WORD, "ready word left")
            need(not x.violations, x.violations)
            x.flash = bytes(x.uc.mem_read(FLASH, 0x80000))
            need(x.boot() == "loader", "application started")
            image = bytearray(x.flash)
            image[0x7F800:0x7F804] = struct.pack("<I", READY_WORD)
            x.uc.mem_write(FLASH, bytes(image))
            x.boot()
            again = Flight(x)
            again.until(lambda: x.next_tick is not None, 1.5, "start")
            x.run(0.3)
            value = path.read_parameter(again, "pitch_rate_max")
            need(value in (30.0, 40.0), f"settings {value}")
            return f"{words} words, {'inside' if inside else 'after'}, {value:.0f}"
        return run
    PLACES = [(w, p) for w in range(10) for p in (0, 1, 2, 3, 6, 12)]
    found = forked(m, [(n, enters(*n)) for n in PLACES])
    no_failures(found)
    inside = {v.split(" ")[0] for v in found.values() if "inside" in v}
    need(len(inside) >= 9 and any(v.endswith(" 30") for v in found.values()), f"too few different words hit: {found}")
    return f"{len(found)} entries, at {len(inside)} different words of the save"


def locked_image_is_inert():
    """No input to the default image writes a motor register or connects a motor pin."""
    m = ready("locked")
    need(not [n for n in m.names if n in ("motor_write_compares", "connect_pins", "commutate")], "motor code linked")
    wrong, sent, rng = [], 0, random.Random(11)

    def write(u, _k, a, size, value, _):
        wrong.append((hex(a), hex(value), hex(u.reg_read(UC_ARM_REG_PC))))
    for base in (0x40000000, 0x40000400, 0x40000800):
        m.uc.hook_add(UC_HOOK_MEM_WRITE, write, begin=base, end=base + 0x3FF)
    m.uc.ctl_flush_tb()
    flight = m.flight
    for _ in range(600):
        kind = rng.randrange(4)
        size = rng.choice((0, 1, 2, 4, 8, 16, 17, 24, 30))
        data = rng.randbytes(size)
        if kind == 0:
            flight.siyi(rng.randrange(256), data)
        elif kind == 1:
            flight.private(rng.randrange(256), data, rng.choice((8, 9, 10)))
        elif kind == 2:
            flight.private(DISARM, struct.pack("<2I", 1, flight.boot_id))
            flight.private(HEALTH, struct.pack("<I", flight.boot_id))
            flight.private(PARAM_WRITE, path.parameter(sent, "pitch_rate_max", rng.choice((30.0, 31.0, float("nan"), 1e9))))
        else:
            m.receive(rng.choice((EXTERNAL, CAMERA)), rng.randbytes(40))
        sent += 1
        need(m.run(0.004) is None and m.motors() == "released", f"{m.motors()}, reset {m.reset_cause}")
    need(flight.status()["state"] in (READY, 1) and "program" in m.flash_log, "no input had an effect")
    suite.hang(m)
    need(m.run(0.5) is not None and m.motors() == "released", "hang")
    need(not wrong, f"timer writes: {wrong[:3]}")
    clean(m)
    return f"{sent} inputs"


def stack_in_the_worst_nesting():
    """Stack left after saves at every phase while control, sensors and tick nest, with the 72 bytes of
    floating-point state that the model does not push for each of four levels."""
    m = ready("unlocked")
    bottom, top = m.names["_stack_limit"], m.names["_stack_top"]
    for i in range(40):
        need(path.write_parameter(m.flight, "pitch_rate_max", 30.0 + i, 0.0101) is not None, "no answer")
    need(m.flash_log.count("program") >= 360, "too few saves")
    now, then = bytes(m.uc.mem_read(bottom, top - bottom)), m.ram[bottom - 0x20000000:top - 0x20000000]
    free = next(i for i in range(4, len(now)) if now[i] != then[i]) - 4 * 72
    need(free > 1024, f"{free} bytes left")
    return f"{free} of {top - bottom} bytes left"


def two_links_command():
    """Both links ask for different angles at 20 Hz: the gimbal follows one and does not hunt."""
    m = ready("unlocked")
    m.put("motor_bench_request", CONTROLLER)
    flight = m.flight
    flight.until(lambda: m.motors() == "driven", 0.6, "drive")
    m.run(0.3)
    owners, tilts = [], []
    for i in range(80):
        flight.siyi(0x0E, struct.pack("<2h", 0, -300))
        flight.private(0x16, path.siyi_frame(1, flight.sequence & 0xFFFF, 0x0E, struct.pack("<2h", 0, 150)))
        need(m.run(0.05) is None and m.motors() == "driven", f"{m.motors()}, faults {path.faults(m):#x}")
        owners += [p[3] for port, c, p in flight.read() if port == CAMERA and c == path.STATUS]
        tilts.append(flight.degrees()[1])
    late = tilts[50:]
    owners = [o for o in owners if o]  # nobody until the gimbal is levelled
    changes = sum(a != b for a, b in zip(owners, owners[1:]))
    need(len(owners) > 8 and changes <= 1, f"owners {owners}")  # the vehicle may take over once
    need(max(late) - min(late) < 2, f"hunts between {min(late):.1f} and {max(late):.1f} deg")
    need(abs(late[-1] + 30) < 3 or abs(late[-1] - 15) < 3, f"follows neither: {late[-1]:.1f}")
    clean(m)
    return f"owner {owners[-1]}, pitch {late[-1]:.1f} deg"


CASES = {f.__name__.replace("_", "-"): f for f in (
    healthy_mark_erase_while_driven, fixed_request_during_save, last_record_number, stuck_settings_page, keep_alive_arms,
    sensors_dead_before_request,     old_motion_arms_later, stops_at_every_phase, long_uptime, loader_entry_during_save, locked_image_is_inert,
    stack_in_the_worst_nesting, two_links_command)}


# A removed gate must be noticed: (case, file, text, replacement)
GATES = {"sensors-not-judged": ("sensors-dead-before-request", "control.cpp", "ready_ms >= JUDGED_MS;", "ready_ms >= 1;"),
         "erase-not-held-apart": ("healthy-mark-erase-while-driven", "main.cpp", "control_reserve(true);", "true;"),
         "request-kept": ("old-motion-arms-later", "control.cpp",
                          "    if (follow == Motor_Follow::ON_COMMAND && has_command && !in_flight && command.mode != Mode::KEEP_ALIVE &&\n"
                          "        command.mode != Mode::HOLD && may_arm) {",
                          "    static bool kept;\n    kept = kept || (follow == Motor_Follow::ON_COMMAND && has_command && !in_flight);\n"
                          "    if (kept && output.state == State::READY) {\n        kept = false;"),
         "flash-not-held-apart": ("fixed-request-during-save", "motor.cpp", "    if (held) {\n", "    if (held && false) {\n")}


def gate(name):
    case, file, old, new = GATES[name]
    path_ = suite.SOURCE / "boards/siyi_a8" / file
    source = suite.mutate(suite.BUILD / f"mutant-{name}", path_.relative_to(suite.SOURCE), old, new)
    for variant in ("unlocked", "flightrules"):
        result = suite.build(f"mutant-{name}/{variant}", source, variant)
        need(result.returncode == 0, result.stderr)
    suite.PREFIX = f"mutant-{name}/"
    try:
        CASES[case]()
    except AssertionError as error:
        return f"{case} fails: {str(error)[:150]}"
    finally:
        suite.PREFIX = ""
    raise AssertionError(f"{case} did not notice")


CASES.update({f"not-{n}": (lambda n=n: gate(n)) for n in GATES})


def main():
    chosen = sys.argv[1:] or list(CASES)
    unknown = [n for n in chosen if n not in CASES]
    if unknown:
        print("unknown case", unknown)
        return 2
    suite.BUILD.mkdir(parents=True, exist_ok=True)
    for variant in ("locked", "unlocked", "flightrules"):
        result = suite.build(variant)
        need(result.returncode == 0, result.stderr)
    path.plant_library()
    failed = ran = 0
    for name in chosen:
        ran += 1
        try:
            print("passed", name, CASES[name]() or "", flush=True)
        except AssertionError as error:
            failed += 1
            print("FAILED", name, str(error)[:900], flush=True)
        except Exception:
            failed += 1
            print("ERROR", name, traceback.format_exc(limit=-3), flush=True)
    print(f"{ran - failed} passed, {failed} failed")
    return 1 if failed or not ran else 0


if __name__ == "__main__":
    sys.exit(main())
