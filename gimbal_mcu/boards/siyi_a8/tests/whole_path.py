"""The whole path through the built image: sensors in, stabiliser, motor registers out, and
both serial links. suite.py runs these cases. The plant is synthetic, so they prove wiring,
signs, rules and timing behaviour, never how well a real A8 would point."""
import ctypes
import math
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path

from unicorn import UC_HOOK_BLOCK, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_BASEPRI, UC_ARM_REG_PC, UC_ARM_REG_R12

from machine import ARM, COMPARES, FF, FLASH, PENDSV, PRIORITY, SETTINGS, SPI, TICK, PowerCut, calibration, flash_image

sys.path.insert(0, str(Path(__file__).resolve().parents[4]))
from gimbal_mcu.tests.count_instructions import cycles  # noqa: E402
from sitl.gimbal_sim import A8_CAMERA_CPU, GIMBAL_MCU, a8_private_frame, parse_a8_private, parse_siyi, siyi_frame  # noqa: E402

S = None  # the running suite, set by it
DEG = math.pi / 180
EXTERNAL, CAMERA = 3, 5  # serial ports
BOOT, CHECKS, ACTIVE, FAULT, READY = 0, 1, 3, 4, 2
STATUS, PARAM_READ, PARAM_WRITE, DISARM, HEALTH = 0x60, 0x61, 0x62, 0x63, 0x64
NEUTRAL = re.search(r"NEUTRAL\[3\] = \{(\d+), (\d+), (\d+)\}", (Path(__file__).parents[3] / "sim/gimbal_plant.h").read_text())
PLANT_NEUTRAL = tuple(float(NEUTRAL[i]) for i in (3, 1, 2))     # yaw, roll, pitch; the plant has roll, pitch, yaw
# Accepted worst cases of one 250 us tick when every fetch waits for flash. A rise needs a decision.
CONTROL_BUDGET_US, TICK_BUDGET_US = 138.5, 203.5
CONTROLLER = 2                            # motor_bench_request


def need(condition, message):
    S.need(condition, message)


def plant_library():
    target = S.BUILD / "plant_abi.so"
    sources = [S.SOURCE / p for p in ("boards/siyi_a8/tests/plant_abi.cpp", "sim/gimbal_plant.cpp", "drivers/commutation.cpp")]
    sources += [p for p in (S.SOURCE / "core").glob("*.cpp") if p.name != "servo_min.cpp"]
    temporary = target.with_suffix(f".{S.os.getpid()}")
    subprocess.run(["g++", "-std=c++17", "-O2", "-shared", "-fPIC", "-ffp-contract=off", "-DGIMBAL_ALGORITHM_PID_VOLTAGE",
                    "-I", S.SOURCE, "-o", temporary, *sources, "-x", "c", S.SOURCE / "axis_pid.c"], check=True, stderr=subprocess.DEVNULL)
    temporary.replace(target)


class Flight:
    """Joins a machine to the plant and to a camera and a ground station."""

    def __init__(self, m, seed=3):
        self.m = m
        self.library = ctypes.CDLL(str(S.BUILD / "plant_abi.so"))
        self.library.plant_new.restype = ctypes.c_void_p
        self.library.plant_q.restype = ctypes.c_float
        self.plant = ctypes.c_void_p(self.library.plant_new(seed))
        self.base = lambda t: (0.0, 0.0, 0.0)
        self.camera = (ctypes.c_double * 3)()
        self.q = (ctypes.c_float * 3)()
        self.encoders = (ctypes.c_uint16 * 3)(*map(int, PLANT_NEUTRAL))
        self.began = m.time
        self.seen = {EXTERNAL: 0, CAMERA: 0}
        self.replies = []  # (port, command, payload)
        self.sequence = 0
        self.boot_id = None
        m.sense = self.sense

    def sense(self, m):
        compares = [m.r32(a) & 0xFFFF for a in COMPARES]
        driven = m.motors() == "driven"
        for board, core in enumerate((2, 0, 1)):  # yaw, roll, pitch
            self.q[core] = self.library.plant_q(self.encoders[board], *compares[3 * board:3 * board + 3]) if driven else 0.0
        imu = (ctypes.c_int16 * 6)()
        base = (ctypes.c_double * 3)(*(x * DEG for x in self.base((m.time - self.began) / 1e6)))
        self.library.plant_step(self.plant, self.q, base, imu, self.encoders, self.camera)
        m.encoders = list(self.encoders)
        m.imu_raw = tuple(imu)

    def degrees(self):
        return [x / DEG for x in self.camera]

    # Links
    def siyi(self, opcode, payload):
        self.sequence += 1
        self.m.receive(EXTERNAL, siyi_frame(1, self.sequence & 0xFFFF, opcode, payload))

    def private(self, command, payload, flags=9):
        self.sequence += 1
        self.m.receive(CAMERA, a8_private_frame(flags, self.sequence & 0xFFFF, command, payload, source=A8_CAMERA_CPU,
                                                destination=GIMBAL_MCU))

    def read(self):
        for port in (EXTERNAL, CAMERA):
            data = self.m.transmitted[port]
            at = self.seen[port]
            while at < len(data) - 12:
                try:
                    if port == CAMERA:
                        size = data[at + 3] + 13
                        if len(data) < at + size:
                            break
                        fields = parse_a8_private(data[at:at + size])
                        self.replies.append((port, fields[5] if fields[4] == 0x6B else None, fields[6]))
                    else:
                        size = struct.unpack_from("<H", data, at + 3)[0] + 10
                        fields = parse_siyi(data[at:at + size])
                        self.replies.append((port, fields[2], fields[3]))
                    at += size
                except ValueError:
                    at += 1
            self.seen[port] = at
        found, self.replies = self.replies, []
        return found

    def status(self, seconds=0.25):
        """The newest 6B/60 that Linux would see."""
        self.read()
        need(self.m.run(seconds) is None, f"reset {self.m.reset_cause}")
        frames = self.read()
        found = [p for port, command, p in frames if port == CAMERA and command == STATUS]
        health = [p for port, command, p in frames if port == CAMERA and command == HEALTH]
        need(found and health, "no STATUS or HEALTH on the camera link")
        need(len(found[-1]) == 44, f"STATUS of {len(found[-1])} bytes, older Linux builds refuse it")
        v = struct.unpack("<8B3I24s", found[-1])
        h = struct.unpack("<7BI", health[-1])
        need(h[0] == 1 and h[7] == v[9], f"HEALTH {h}")
        keys = "layout state mode owner health params stop flags faults boot_id uptime build".split()
        result = dict(zip(keys, v[:12]), links=h[1:5], uncalibrated=h[5], horizon=h[6])
        self.boot_id = result["boot_id"]
        return result

    def answer(self, seconds=0.25):
        """What a camera does that knows 6B/64. No motion before it."""
        self.status(seconds)
        self.private(HEALTH, struct.pack("<I", self.boot_id))
        need(self.m.run(0.005) is None, "reset")

    def until(self, test, seconds, what):
        need(self.m.run(seconds, until=lambda _: test()) is None and test(),
             f"{what} not within {seconds} s: reset {self.m.reset_cause}, state {state(self.m)}, "
             f"faults {faults(self.m):#x}, trips {trips(self.m):#x}")


def state(m):
    return m.uc.mem_read(m.names["output"] + S.OUTPUT_STATE, 1)[0]


def trips(m):
    return m.get("motor_trip_reasons") if "motor_trip_reasons" in m.names else 0


def faults(m):
    return m.r32(m.names["output"] + S.OUTPUT_STATE + 4)


def records(**changes):
    return calibration(aims=PLANT_NEUTRAL, **changes)


def board(variant="unlocked", **options):
    m = S.machine(variant, records=options.pop("records", records()), **options)
    m.bench = variant != "flightrules"
    m.boot(power_loss=True)
    return m


def start(m, flight=None):
    """From power-up to motors that follow the controller."""
    flight = flight or Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    flight.until(lambda: state(m) == READY, 2.5, "READY")
    need(m.motors() == "released", "motors on without a request")
    flight.answer()
    m.put("motor_bench_permits", 15)
    if m.bench:
        m.put("motor_bench_request", CONTROLLER)
        flight.until(lambda: m.motors() == "driven", 0.6, "drive")
    return flight


def steady(flight, seconds, limit_deg, pitch=0.0):
    """Largest error of camera roll and pitch over a while."""
    worst = [0.0, 0.0]
    began = flight.m.time

    def watch(_):
        if flight.m.time > began:
            roll, tilt, _yaw = flight.degrees()
            worst[:] = max(worst[0], abs(roll)), max(worst[1], abs(tilt - pitch))
        return False
    need(flight.m.run(seconds, until=watch) is None, f"reset {flight.m.reset_cause}")
    need(max(worst) < limit_deg, f"camera {worst[0]:.2f} and {worst[1]:.2f} deg from its target")
    return max(worst)


def levels_and_points():
    """Motor registers keep the camera level on a tilting base and follow both links."""
    m = board()
    flight = start(m)
    need(m.run(1.0) is None and state(m) == ACTIVE and m.motors() == "driven",
         f"state {state(m)}, faults {faults(m):#x}, trips {m.get('motor_trip_reasons'):#x}")
    began = (m.time - flight.began) / 1e6

    def tilting(t):
        s = min(t - began, 1.0)
        return 8 * s, -10 * s, 0
    flight.base = tilting
    m.run(0.4)
    level = steady(flight, 1.0, 1.5)

    flight.siyi(0x0E, struct.pack("<2h", 200, -300))  # yaw 20, pitch -30 degrees
    m.run(1.2)
    need(any(p == EXTERNAL and c == 0x0E for p, c, _ in flight.read()), "no reply to the angle request")
    pointed = steady(flight, 0.3, 2.0, pitch=-30)
    angles = flight.degrees()
    need(abs(abs(angles[2]) - 20) < 3, f"yaw {angles[2]:.1f} deg")

    before = angles[1]
    for _ in range(4):
        flight.siyi(0x07, struct.pack("<2b", 0, 50))  # pitch up
        m.run(0.1)
    need(flight.degrees()[1] > before + 3, f"pitch rate ignored: {before:.1f} to {flight.degrees()[1]:.1f}")
    need(m.run(1.0) is None and m.motors() == "driven", "stopped after the last request ran out")
    status = flight.status()
    need((status["layout"], status["state"], status["faults"]) == (1, ACTIVE, 0), status)
    need(m.get("overruns") == 0 and not m.violations, f"{m.get('overruns')} overruns")
    S.clean(m)
    bottom, top = m.names["_stack_limit"], m.names["_stack_top"]  # random at power-up
    now, then = bytes(m.uc.mem_read(bottom, top - bottom)), m.ram[bottom - 0x20000000:top - 0x20000000]
    free = next(i for i in range(4, len(now)) if now[i] != then[i])
    need(free > 3000, f"{free} bytes of stack left")
    return f"{free} bytes of stack never used, {level:.2f} deg off level on a tilting base, {pointed:.2f} deg from a commanded -30"


def locked_never_arms():
    """The default image runs the same controller and links, and no request arms it."""
    m = board("locked")
    flight = Flight(m)
    flight.until(lambda: state(m) == READY, 3, "READY")
    for _ in range(5):
        flight.siyi(0x0E, struct.pack("<2h", 200, -300))
        m.run(0.1)
        need(state(m) == READY and m.motors() == "released", f"state {state(m)}")
    m.sense, m.encoders = None, None  # a fault while idle goes away with its cause
    m.run(0.5)
    need(state(m) == FAULT, "dead encoders not a fault")
    m.sense = flight.sense
    flight.until(lambda: state(m) == READY, 1.6, "READY again")
    status = flight.status()
    need(status["state"] == READY and status["links"] == (1, 1, 1, 0), status)
    need(m.heater_on() == 0, "heater")
    S.clean(m)


def calibrated_axes():
    """An axis counts as calibrated only if its own stored record passes, and the controller
    waits in CHECKS and names the axes that do not. Without the IMU record none does. Stock
    stores no checksum and nothing that ties a record to an encoder, so neither can be checked."""
    def page(changes):
        data = bytearray(records())
        for at, value in changes:
            data[at:at + len(value)] = value
        return bytes(data)
    cases = [("good", [], 0)]
    for name, board_index, bit in (("yaw", 0, 4), ("roll", 1, 1), ("pitch", 2, 2)):
        at = 0x80C + 16 * board_index
        cases += [(f"{name} missing", [(at, b"\xff" * 5)], bit), (f"{name} mark wrong", [(at + 4, b"\x00")], bit),
                  (f"{name} not a number", [(at, struct.pack("<f", float("nan")))], bit),
                  (f"{name} negative", [(at, struct.pack("<f", -1))], bit),
                  (f"{name} too large", [(at, struct.pack("<f", 4096))], bit)]
    cases += [("motor page blank", [(0x800, b"\xff" * 0x800)], 7), ("motor version wrong", [(0x800, b"\x06")], 7),
              ("IMU page blank", [(0x1000, b"\xff" * 0x800)], 7), ("IMU scale zero", [(0x1028, bytes(4))], 7),
              ("IMU offset not a number", [(0x1004, struct.pack("<f", float("nan")))], 7)]
    for name, changes, missing in cases:
        m = board(records=page(changes))
        flight = Flight(m)
        flight.until(lambda: m.next_tick is not None, 1.5, "start")
        m.run(0.05)
        m.put("motor_bench_permits", 15)
        m.put("motor_bench_request", CONTROLLER)
        status = flight.status(0.4)
        need(status["uncalibrated"] == missing, f"{name}: reported {status['uncalibrated']:#x}")
        need(status["state"] == (CHECKS if missing else ACTIVE), f"{name}: state {status['state']}")
        need(missing == 0 or m.motors() == "released", f"{name}: motors {m.motors()}")
        S.clean(m)
    return f"{len(cases)} records"


def disarm():
    """DISARM stops the motors at once, before another control step can drive them, for good."""
    def run(x):
        flight = x.flight
        x.at("integration_tick", lambda y: y.__setattr__("steps", y.steps + 1))
        x.steps = 0
        sent = x.time
        flight.private(DISARM, struct.pack("<2I", 77, flight.boot_id))
        flight.until(lambda: x.motors() == "off", 0.01, "motors off")
        took = x.time - sent
        need(x.steps <= 4, f"{x.steps} control steps before the motors were off")
        need(x.run(0.05) is None, "reset")
        replies = [p for port, c, p in flight.read() if c == DISARM]
        need(replies and struct.unpack("<2IB", replies[0]) == (77, flight.boot_id, 0), f"replies {replies}")
        for _ in range(4):
            flight.siyi(0x0E, struct.pack("<2h", 200, -300))
            need(x.run(0.05) is None and x.motors() == "off", "motors back after a disarm")
        need(flight.status()["state"] == READY, "not disarmed")
        x.put("motor_bench_request", 0)
        x.run(0.01)
        x.put("motor_bench_request", CONTROLLER)
        flight.until(lambda: x.motors() == "driven", 0.6, "drive after a new request")
        print(f"disarm: off after {took:.0f} us", file=sys.stderr)

    def order(x):
        """A disarm during a control step must act before the next one."""
        flight = x.flight
        disarmed = []
        x.at("integration_tick", lambda y: disarmed.append(
            (y.uc.mem_read(y.names["disarm_wanted"], 1)[0], y.uc.mem_read(y.names["latest"] + 12, 1)[0])))
        flight.private(DISARM, struct.pack("<2I", 78, flight.boot_id))
        flight.until(lambda: any(w for w, _ in disarmed), 0.01, "disarm handed over")
        at = next(i for i, (w, _) in enumerate(disarmed) if w)
        flight.until(lambda: len(disarmed) > at + 1, 0.01, "another step")
        need(disarmed[at][1] == 1 and disarmed[at + 1] == (0, 0), f"around the disarm: {disarmed[at:at + 2]}")

    def other_boot(x):
        x.flight.private(DISARM, struct.pack("<2I", 79, x.flight.boot_id ^ 1))
        need(x.run(0.05) is None and x.motors() == "driven", "obeyed a disarm for another boot")
    m = board()
    m.flight = start(m)
    m.flight.status()
    return S.each_forked(m, [("disarm", run), ("disarm before the step", order), ("another boot", other_boot)])


def overrun():
    """Slow control: counted, motors keep commutating, and go off when it gets too late."""
    def slow(us, seconds, every=1):
        def run(x):
            # A delay loop in RAM, entered in place of the function that control calls last
            entry = x.names["motor_demand"]
            x.uc.mem_write(0x2000F000, bytes.fromhex("bcf1010c fcd1 00bf dff800f0") + struct.pack("<I", entry | 1))
            x.waited, x.calls = False, 0

            def wait(y):
                y.waited, y.calls = not y.waited, y.calls + 1
                if y.waited and y.calls // 2 % every == 0:
                    y.uc.reg_write(UC_ARM_REG_R12, us * 72)
                    y.uc.reg_write(UC_ARM_REG_PC, 0x2000F001)
                elif y.waited:
                    y.waited = False  # no second entry without the detour
                    y.calls += 1
            x.at("motor_demand", wait)
            x.compare_log, before = [], x.get("control_ticks")
            began, count = x.time, x.get("overruns")
            x.run(seconds)
            return (x.get("overruns") - count, x.get("control_ticks") - before, len(x.compare_log) / 9,
                    (x.time - began) / 250)
        return run

    def rare(x):
        overruns, steps, drives, ticks = slow(300, 0.5, 20)(x)
        need(x.reset_cause is None and x.motors() == "driven", f"motors {x.motors()}, {trips(x):#x}, {faults(x):#x}")
        need(80 < overruns < 130 and abs(steps + overruns - ticks) < 4, f"{overruns} overruns, {steps} steps, {ticks:.0f} ticks")
        need(drives > ticks - 3, f"motors updated {drives:.0f} times in {ticks:.0f} ticks")
        need(x.flight.status()["health"] == 2, "overruns not reported as degraded")

    def constant(x):
        """Half the steps missing: the controller sees its deadlines pass and stops."""
        slow(300, 0.05)(x)
        need(x.reset_cause is None and x.motors() == "off" and faults(x) & 8, f"{x.motors()}, faults {faults(x):#x}")

    def severe(x):
        slow(1400, 0.05)(x)
        need(x.reset_cause is None, "reset")
        need(x.motors() == "off" and x.get("motor_trip_reasons") & 256, f"{x.motors()}, {x.get('motor_trip_reasons'):#x}")

    def hung(x):
        x.at("integration_tick", S.hang)
        began = x.time
        x.run(0.1, until=lambda y: y.motors() == "off")
        need(x.motors() == "off" and x.time - began < 1600, f"off after {x.time - began:.0f} us")
        need(x.run(0.1) == "software", "no reset")
    m = board()
    m.flight = start(m)
    m.run(0.3)
    return S.each_forked(m, [("sometimes late", rare), ("always late", constant), ("1400 us late", severe), ("hung", hung)])


def pause():
    """Control stands still, everything else goes on. The bench stops for good. Flight rides through
    up to 50 ms, with the drives off after 5, and gives up when pauses add up."""
    def hold(x, us):
        """Let control spend so long in its next step. Returns when and how often the motors changed."""
        entry = x.names["motor_demand"]
        x.uc.mem_write(0x2000F000, bytes.fromhex("bcf1010c fcd1 00bf dff800f0") + struct.pack("<I", entry | 1))
        x.held = 0

        def wait(y):
            y.held += 1
            if y.held == 1:
                y.began = y.time
                y.uc.reg_write(UC_ARM_REG_R12, us * 72)
                y.uc.reg_write(UC_ARM_REG_PC, 0x2000F001)
        x.at("motor_demand", wait)
        began, changes, last = x.time, [], [x.motors()]

        def look(y):
            if y.motors() != last[0]:
                last[0] = y.motors()
                changes.append((last[0], (y.time - y.began) / 1000))
            return False
        reset = x.run(us / 1e6 + 0.06, until=look)
        need(x.time > began, "no time passed")
        return reset, changes

    def bench(us):
        def run(x):
            reset, changes = hold(x, us)
            need(changes and changes[0][0] != "driven" and changes[0][1] < 2.2 and all(c[0] != "driven" for c in changes), changes)
            need(us < 2000 or reset == "software", f"reset {reset}")
        return run

    def flight(us, off, back):
        def run(x):
            reset, changes = hold(x, us)
            need(reset is None and state(x) == ACTIVE and not faults(x), f"{reset}, state {state(x)}, {faults(x):#x}")
            if not off:
                need(not changes, changes)
                return
            need([c[0] for c in changes] == ["off", "driven"], changes)
            need(4.9 < changes[0][1] < 5.6 and us / 1000 + 15 < changes[1][1] < us / 1000 + back, changes)
            print(f"{us} us: off after {changes[0][1]:.1f} ms, driven after {changes[1][1]:.1f} ms")
        return run

    def too_long(x):
        reset, changes = hold(x, 55000)
        need(reset is None and changes and changes[-1][0] == "off" and faults(x) & 8, f"{reset}, {changes}, {faults(x):#x}")

    def hung(x):
        reset, changes = hold(x, 500000)
        need(reset == "software" and changes[0][0] == "off" and changes[0][1] < 5.6, f"{reset}, {changes}")

    def added_up(x):
        for n in range(12):
            reset, _changes = hold(x, 11000)
            need(reset is None, f"reset after {n} pauses")
            if faults(x) & 8:
                need(8 <= n <= 10 and x.motors() == "off", f"gave up after {n + 1} pauses, {x.motors()}")
                return
        need(False, "pauses never add up")
    m = board()
    m.flight = start(m)
    m.run(0.3)
    done = [S.each_forked(m, [("1.5 ms", bench(1500)), ("11 ms", bench(11000))])]
    m = board("flightrules")
    m.flight = start(m)
    m.run(0.35)
    m.flight.siyi(0x0E, struct.pack("<2h", 0, 0))
    m.flight.until(lambda: m.motors() == "driven", 0.6, "drive")
    m.run(0.5)
    done.append(S.each_forked(m, [("3 ms", flight(3000, False, 0)), ("11 ms", flight(11000, True, 27)), ("40 ms", flight(40000, True, 27)),
                                  ("55 ms", too_long), ("hung", hung), ("added up", added_up)]))
    return " and ".join(done)


# Shared records and the interrupt priority of each side. A word that one side writes and the
# other only reads whole is not listed: control_wanted, overruns, motor_trip_reasons, stage.
MAIN, CONTROL, SENSOR = 256, PENDSV, SPI
SHARED = {"command": CONTROL, "vehicle": CONTROL, "has_command": CONTROL, "disarm_wanted": CONTROL, "reserved": CONTROL,
          "published": CONTROL, "output": CONTROL, "pointing_memory": CONTROL, "latest": SENSOR, "frames": SENSOR}


def sizes(variant):
    table = subprocess.run([ARM + "nm", "-CS", S.BUILD / (S.PREFIX + variant) / "app.elf"], capture_output=True, text=True,
                           check=True).stdout
    found = {}
    for line in table.splitlines():
        m = re.match(r"([0-9a-f]{8}) ([0-9a-f]{8}) [bBdD] (.*)", line)
        if m:
            found[m[3].replace("(anonymous namespace)::", "").split("::")[-1]] = (int(m[1], 16), int(m[2], 16))
    return found


def shared_data():
    """Every access to a shared record happens with its most urgent user held off, so no
    interleaving can show half a record. Checked on each access, not by timing luck."""
    m = board()
    flight = start(m)
    flight.status()
    where = sizes("unlocked")
    seen, wrong = {}, {}

    def access(u, kind, a, size, _value, name):
        number = m.stack[-1][0] if m.stack else 0
        level = min((PRIORITY.get(s[0], -1) for s in m.stack), default=MAIN)
        level = min(level, u.reg_read(UC_ARM_REG_BASEPRI) or MAIN)
        seen.setdefault(name, set()).add((number, kind == UC_MEM_WRITE))
        if level > PRIORITY[SHARED[name]]:
            wrong.setdefault((name, number), hex(u.reg_read(UC_ARM_REG_PC)))
    for name in SHARED:
        start_, size = where[name]
        m.uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, access, name, begin=start_, end=start_ + size - 1)
    m.uc.ctl_flush_tb()  # code translated earlier has no hook
    flight.siyi(0x0E, struct.pack("<2h", 100, -100))
    m.run(0.1)
    flight.private(PARAM_WRITE, parameter(1, "pitch_rate_max", 40.0))
    m.run(0.02)
    flight.private(DISARM, struct.pack("<2I", 5, flight.boot_id))
    m.run(0.05)
    flight.private(PARAM_WRITE, parameter(2, "pitch_rate_max", 40.0))
    m.run(0.05)
    tripped = m.get("motor_trip_reasons")
    flight.siyi(0x22, struct.pack("<I6f", 1, 0, 0, 0, 0, 0, 0))
    m.put("motor_bench_request", 0)
    m.run(0.01)
    m.put("motor_bench_request", CONTROLLER)
    m.run(0.01)
    need(tripped == 512, "disarm not exercised")
    need(not wrong, f"unguarded: {wrong}")
    missing = [n for n in SHARED if len({number for number, _ in seen.get(n, ())}) < 2]
    need(not missing, f"not used from two sides: {missing}")
    return f"{len(SHARED)} shared records"


def parameter(request, name, value):
    return struct.pack("<I16sf", request, name.encode(), value)


def write_parameter(flight, name, value, seconds=0.05):
    flight.read()
    request = flight.sequence + 1000
    flight.private(PARAM_WRITE, parameter(request, name, value))
    need(flight.m.run(seconds) is None, "reset")
    for port, command, p in flight.read():
        if command == PARAM_WRITE and struct.unpack_from("<I", p)[0] == request:
            return struct.unpack_from("<Bf", p, 20)
    return None


def read_parameter(flight, name):
    flight.read()
    flight.private(PARAM_READ, struct.pack("<B16s", 255, name.encode()))
    flight.m.run(0.05)
    found = [p for _, command, p in flight.read() if command == PARAM_READ]
    need(found, "no reply to a parameter read")
    return struct.unpack_from("<f", found[-1], 19)[0]


def settings():
    """Saved values survive a reset, are refused while active, and touch only their pages."""
    def page(x):
        return bytes(x.uc.mem_read(SETTINGS, 0x1000))

    def active(x):
        before = page(x)
        need(write_parameter(x.flight, "pitch_rate_max", 30.0) == (3, 75.0), "not refused as busy")
        need(page(x) == before and x.motors() == "driven", "flash touched while driving")

    def tripped(x):
        """Motors at rest, but the controller is still active: also refused."""
        x.put("motor_bench_request", 1)
        x.put("motor_bench_deadline", x.get("ticks") + 4000)
        x.put("motor_bench_demand_v", 1.0)
        x.run(0.02)
        need(x.motors() == "driven", "fixed voltage")
        before = page(x)
        answer = write_parameter(x.flight, "pitch_rate_max", 30.0)
        need(answer and answer[0] == 3 and page(x) == before, f"saved while a debugger drives: {answer}")

    def saved(x):
        x.put("motor_bench_request", 0)
        x.run(0.02)
        for value in (30.0, 31.0, 31.0):
            need(write_parameter(x.flight, "pitch_rate_max", value) == (0, value), "not stored")
        need("erase-settings" not in x.flash_log[x.before:], "erased at run time")
        x.reset()
        x.boot()
        again = Flight(x)
        again.until(lambda: x.next_tick is not None, 1.5, "start")
        x.run(0.3)
        need(read_parameter(again, "pitch_rate_max") == 31.0, "value lost")
        need(not x.violations, x.violations)

    def many(x):
        """A start has room for a bounded number of saves, and the next start makes more."""
        x.put("motor_bench_request", 0)
        x.run(0.02)
        good = 0
        for i in range(70):
            answer = write_parameter(x.flight, "yaw_rate_max", 20.0 + i / 4, 0.01)
            need(answer is not None, "no answer")
            if answer[0] != 0:
                need(answer == (4, 20.0 + (good - 1) / 4), f"when full: {answer}")
                break
            good += 1
        need(40 <= good <= 60, f"{good} saves")
        x.reset()
        x.boot()
        again = Flight(x)
        again.until(lambda: x.next_tick is not None, 1.5, "start")
        x.run(0.3)
        need(read_parameter(again, "yaw_rate_max") == 20.0 + (good - 1) / 4, "last value lost")
        need(write_parameter(again, "yaw_rate_max", 22.0) == (0, 22.0), "still full")
    m = board()
    m.flight = start(m)
    m.before = len(m.flash_log)
    return S.each_forked(m, [("active", active), ("debugger drives", tripped), ("saved", saved), ("many", many)])


def settings_power_cuts():
    """Power lost at any flash operation of a save or a tidy-up leaves the old or new record."""
    m = board()
    load, save = m.names["settings_flash_load"], m.names["settings_flash_save"]
    buffer = 0x2000F800
    trials = 0

    def record(n):
        return struct.pack("<7I", 1, *(n * 0x01010101 + k & FF for k in range(6)))

    def prepare(image):
        m.uc, m.flash = None, bytes(image)
        m.reset(power_loss=True)
        first, last = m.names["_bss_start"], m.names["_bss_end"]
        m.uc.mem_write(first, bytes(last - first))  # as startup does
        m.unlocked = 2
        m.w32(0x40022010, 0)
        m.cut, m.flash_ops, m.violations = None, 0, []

    def stored():
        found = m.call(load, buffer) & 0xFF
        return bytes(m.uc.mem_read(buffer, 28)) if found else None

    def image():
        m._settle()
        return bytes(m.uc.mem_read(FLASH, 0x80000))

    def attempt(before, action, allowed):
        nonlocal trials
        prepare(before)
        action()
        total = m.flash_ops
        need(total > 0, "no flash operation to cut")
        for operation in range(1, total + 1):
            for mode in ("before", "torn", "after"):
                prepare(before)
                m.cut = (operation, mode)
                try:
                    action()
                except PowerCut:
                    pass
                need(m.cutting, "not cut")
                m.cutting = False
                prepare(image())
                found = stored()
                need(found in allowed, f"cut {mode} {operation} of {total}: {found and found.hex()}")
                m.uc.mem_write(buffer, record(99))
                need(m.call(save, buffer) & 0xFF == 1, f"cannot save after a cut {mode} {operation}")
                need(stored() == record(99) and not m.violations, f"lost after a cut, {m.violations}")
                trials += 1

    def saving(n):
        def action():
            stored()
            m.uc.mem_write(buffer, record(n))
            m.call(save, buffer)
        return action
    prepare(m.original)
    empty = image()
    attempt(empty, saving(1), (None, record(1)))
    prepare(empty)
    for n in range(1, 42):
        saving(n)()
    full = image()
    attempt(full, stored, (record(41),))  # the next start moves it to the other page
    prepare(full)
    need(stored() == record(41), "record lost in the move")
    moved = image()
    attempt(moved, saving(42), (record(41), record(42)))
    prepare(moved)
    need(stored() == record(41), "unexpected start")
    saving(42)()
    at = SETTINGS + 0x800 if m.r32(m.names["page"]) else SETTINGS
    newest = at + 36 * (m.r32(m.names["next_slot"]) - 1)
    m.w32(newest + 8, m.r32(newest + 8) ^ 16)
    need(stored() == record(41), "a damaged record was used")
    return f"{trials} cuts"


def doubtful_horizon():
    """A long sideways force reaches 6B/60 as degraded health and 6B/64 as the reason, and clears."""
    m = board()
    flight = start(m)
    m.run(1.5)
    first = flight.status()
    need(first["health"] == 1 and first["horizon"] == 0, first)
    plain, push = m.sense, [0.0]

    def pushed(x):
        plain(x)
        x.imu_raw = (round(x.imu_raw[0] + push[0]), *x.imu_raw[1:])
    m.sense = pushed
    push[0] = 0.3 * 4096
    for _ in range(3):  # somebody has to hold the control
        flight.siyi(0x0E, struct.pack("<2h", 0, 0))
        m.run(1.0)
    during = flight.status()
    need(during["health"] == 2 and during["horizon"] == 1 and m.motors() == "driven", f"{during}, {m.motors()}")
    push[0] = 0.0
    m.run(3.0)
    after = flight.status()
    need(after["health"] == 1 and after["horizon"] == 0, after)


def settings_damaged():
    """Whatever a power cut or worn flash leaves in the settings pages, the board starts with the
    built-in values, motors off, and can save again."""
    random = S.random.Random(5)

    def record(number, *fields, crc=0):
        data = struct.pack("<2I6f", number, 1, *fields)
        return data + struct.pack("<I", zlib.crc32(data) ^ crc)
    slow = (20.0, 20.0, 21.0, 21.0, 22.0, 22.0)
    page = lambda data: data + b"\xff" * (2048 - len(data))  # noqa: E731
    one = record(1, *slow)
    images = {"never used": page(b"") * 2, "junk": random.randbytes(4096), "zeros": bytes(4096),
              "wrong checksum": page(record(1, *slow, crc=1)) + page(b""),
              "no checksum": page(one[:32]) + page(b""), "half a word": page(one[:-2] + b"\xff\xff") + page(b""),
              "no number": page(b"\xff" * 4 + one[4:]) + page(b""),
              "too fast": page(record(1, 2000.0, 20.0, 21.0, 21.0, 22.0, 22.0)) + page(b""),
              "not a number": page(record(1, math.nan, 20.0, 21.0, 21.0, 22.0, 22.0)) + page(b""),
              "old layout": page(one[:4] + b"\7\0\0\0" + one[8:-4] + struct.pack("<I", zlib.crc32(one[:4] + b"\7\0\0\0" + one[8:-4]))) + page(b"")}
    for name, pages in {"good": page(one) + page(b""), **images}.items():
        m = S.machine("unlocked", records=records())
        m.bench = True
        image = bytearray(m.flash)
        image[SETTINGS - FLASH:SETTINGS - FLASH + 4096] = pages
        m.flash = m.original = bytes(image)
        m.boot(power_loss=True)
        flight = Flight(m)
        flight.until(lambda: m.next_tick is not None, 1.5, "start")
        flight.until(lambda: state(m) == READY, 2.5, "READY")
        need(m.run(0.3) is None and m.motors() == "released", f"{name}: motors {m.motors()}")
        value = read_parameter(flight, "pitch_rate_max")
        need(value == (20.0 if name == "good" else 75.0) or name == "good" and value in slow, f"{name}: {value}")
        need(write_parameter(flight, "yaw_rate_max", 33.0)[0] == 0, f"{name}: cannot save")
        S.clean(m)
    return f"{len(images)} kinds of damage"


def reports():
    """STATUS says which link failed, which image runs, and that a reset happened."""
    m = board("path")
    flight = Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    m.run(1.0)
    first = flight.status()
    app, names = S.files("path")
    want = "0.0.1-diag-" + app[names["_build_id"] - S.APP:][:6].hex()
    need(first["build"].rstrip(b"\0").decode() == want and first["links"] == (1, 1, 1, 1) and first["health"] == 1, first)

    def external(x):
        x.receive_dead = {EXTERNAL}
        x.w32(0x40020030, 0)
        x.run(2.5)
        s = x.flight.status()
        need(s["links"] == (3, 1, 1, 1) and s["health"] == 2, s)

    def adc(x):
        x.adc_hang = True
        x.run(2.5)
        s = x.flight.status()
        need(s["links"] == (1, 1, 3, 1) and s["health"] == 2, s)

    def boots(x):
        ids = {first["boot_id"]}
        for i in range(6):  # the guard allows eight starts without a USB host
            x.reset(power_loss=i % 3 == 2)
            x.boot()
            again = Flight(x)
            again.until(lambda: x.next_tick is not None, 1.5, "start")
            ids.add(again.status(0.45)["boot_id"])
            need(len(ids) == i + 2, "boot ID used twice")
    m.flight = flight
    return S.each_forked(m, [("external link dead", external), ("ADC dead", adc), ("7 boots", boots)])


def rules():
    """Bench stops for a single late transfer and for lost readings. Flight rides through
    them, and comes back after a reset without a debugger."""
    def skip(x, count):
        """Lose the next transfers."""
        left = [count]

        def tick(y):
            y.spi_hang = left[0] > 0
            left[0] -= 1
        x.at("sensors_start", tick)

    def late(count, stops):
        def run(x):
            skip(x, count)
            x.run(0.1)
            need((x.motors() != "driven") == stops, f"{count} late: {x.motors()}, {x.get('motor_trip_reasons'):#x}")
            need(x.reset_cause is None, "reset")
        return run

    def recovers(x):
        late(2, True)(x)
        flight = x.flight
        flight.siyi(0x0E, struct.pack("<2h", 0, 0))
        need(x.run(1.5) is None and x.motors() == "off", "fault forgotten without a disarm")
        flight.status()
        flight.private(DISARM, struct.pack("<2I", 8, flight.boot_id))
        need(x.run(1.5) is None and x.motors() == "off", "driven after a disarm")
        after_reset(x, True)

    def readings(stops):
        def run(x):
            x.adc_hang = True
            x.run(1.0)
            need((x.motors() != "driven") == stops, f"no ADC: {x.motors()}, {x.get('motor_trip_reasons'):#x}")
            status = x.flight.status()
            need(status["health"] in (2, 3) and status["links"][2] != 1, f"not reported: {status}")
        return run

    def after_reset(x, power_loss=False):
        if not power_loss:
            x.reset()
        x.boot(power_loss=power_loss)
        flight = Flight(x)
        flight.until(lambda: x.next_tick is not None, 1.5, "start")
        flight.until(lambda: state(x) == READY, 3, "READY")
        flight.answer(0.11)
        x.put("motor_bench_permits", 15)
        for _ in range(2):  # too early: the sensors are judged for 300 ms first
            flight.siyi(0x0E, struct.pack("<2h", 0, 0))
            need(x.run(0.06) is None and x.motors() == "released" and state(x) == READY, "armed too early")
        need(x.run(0.35) is None and x.motors() == "released", "motors on by themselves")
        flight.siyi(0x0E, struct.pack("<2h", 0, 0))
        flight.until(lambda: x.motors() == "driven", 0.6, "drive after a command")
        flight.status()
        flight.private(DISARM, struct.pack("<2I", 9, flight.boot_id))
        for _ in range(20):
            flight.siyi(0x0E, struct.pack("<2h", 0, 0))
            need(x.run(0.05) is None and x.motors() == "off", "disarm did not last")
    done = []
    for variant, cases in (("unlocked", [("one late", late(1, True)), ("no readings", readings(True))]),
                           ("flightrules", [("one late", late(1, False)), ("two late", late(2, True)), ("recovery", recovers),
                                            ("no readings", readings(False)), ("reset", after_reset)])):
        m = board(variant)
        m.flight = start(m)
        if variant == "flightrules":
            need(m.run(0.35) is None and m.motors() == "released", "flight motors on before a command")
            m.flight.siyi(0x0E, struct.pack("<2h", 0, 0))
            m.flight.until(lambda: m.motors() == "driven", 0.6, "drive")
        m.run(0.2)
        done.append(S.each_forked(m, cases))
    return " and ".join(done)


def old_camera():
    """A camera that never answers 6B/64, such as an older build: the flight rules and open
    permits are not enough, and no request from any link moves anything."""
    m = board("flightrules")
    flight = Flight(m)
    flight.until(lambda: m.next_tick is not None, 1.5, "start")
    flight.until(lambda: state(m) == READY, 2.5, "READY")
    m.put("motor_bench_permits", 15)

    def ask():
        rate, angle, centre = b"\x32\x32", struct.pack("<2h", 300, -300), b"\x01"
        for opcode, payload in ((0x07, rate), (0x0E, angle), (0x08, centre)):
            flight.siyi(opcode, payload)
            flight.private(0x16, siyi_frame(1, flight.sequence & 0xFFFF, opcode, payload))
        for command, payload in ((1, rate), (2, centre), (3, centre), (4, centre), (0x0D, b"")):
            flight.private(command, payload, 8)
        need(m.run(0.3) is None, f"reset {m.reset_cause}")

    def still(what):
        for _ in range(4):
            ask()
            need(m.motors() == "released" and state(m) == READY, f"{what}: {m.motors()}, state {state(m)}, faults {faults(m):#x}, trips {trips(m):#x}")
    still("no answer")
    boot = flight.status()["boot_id"]
    for what, command, payload, flags in (("other boot", HEALTH, struct.pack("<I", boot ^ 1), 9), ("short", HEALTH, b"\0", 9),
                                          ("plain", HEALTH, struct.pack("<I", boot), 8), ("read", 0x61, b"\0" * 17, 9)):
        flight.private(command, payload, flags)
        still(what)
    flight.answer()
    need(m.run(0.3) is None and m.motors() == "released", "the answer itself moved something")
    flight.siyi(0x0E, struct.pack("<2h", 0, 0))
    flight.until(lambda: m.motors() == "driven", 0.6, "drive once the camera has answered")
    need(not m.violations, m.violations)


def calibration_equal():
    """Gyro and accelerometer corrections against the stock code at 0x0801126C, with random
    records, and gyro table and rotation against the recovered layout."""
    stock = S.stock_machine()
    rng = S.random.Random(8)
    m = board("locked")
    target = m.names["calibration"]
    checked = 0
    for trial in range(40):
        page = bytearray(records())
        rows = [[rng.uniform(-60, 60) for _ in range(65)] for _ in range(3)]
        for axis in range(3):
            struct.pack_into("<55f", page, 0x1038 + 220 * axis, *rows[axis][:55])
            struct.pack_into("<10f", page, 0x12D8 + 40 * axis, *rows[axis][55:])
            for at, low, high in ((0x1004, -60, 60), (0x12CC, -9, 9), (0x101C, -99, 99), (0x1028, 0.9, 1.1)):
                struct.pack_into("<f", page, at + 4 * axis, rng.uniform(low, high))
            for at, low, high in ((0x1810, -9, 9), (0x1838, -9, 9), (0x1844, -0.05, 0.05)):
                struct.pack_into("<f", page, at + 4 * axis, rng.uniform(low, high))
        table, hot = trial % 4 != 3, trial % 3 != 2
        page[0x1034], page[0x1350] = 0x7C if table else 0, 0xA5 if hot else 0
        page[0x1801], page[0x1802] = 0x8C if trial & 1 else 0, 0x9C if trial & 2 else 0
        m.uc.mem_write(0x0807D800, bytes(page))
        m.call("calibration_load", target)
        need(m.uc.mem_read(target + S.IMU_VALID, 1)[0] == 1, "record refused")
        values = struct.unpack("<206f", m.uc.mem_read(target + S.IMU_RECORD, 824))
        # Stock keeps its copies here and uses table entry 0 until the first reading.
        stock.uc.mem_write(0x20006CE8, bytes(page[0x1000:0x1360]))
        stock.uc.mem_write(0x20007048, bytes(page[0x1800:0x1850]))
        stock.call(0x0801126C)
        want = struct.unpack("<12f", stock.uc.mem_read(0x20009520, 48))
        gyro = [values[a] + values[195 + a] for a in range(3)]
        mine = gyro + list(values[198:201]) + list(values[201:204])
        theirs = list(want[0:3]) + list(want[6:9]) + list(want[9:12])
        need(all(abs(a - b) < 2e-5 * max(1, abs(b)) for a, b in zip(mine, theirs)), f"trial {trial}: {mine} {theirs}")
        for degree in range(65):
            for axis in range(3):
                entry = rows[axis][degree if hot else min(degree, 54)] if table else 0.0
                need(abs(values[3 * degree + axis] - entry) < 1e-5, f"table {degree} {axis}")
                checked += 1
    for at, value in ((0x1028, 0.0), (0x1028, float("nan")), (0x12CC, 1e9), (0x1354, 90.0)):
        page = bytearray(records())
        page[0x1034] = 0x7C
        struct.pack_into("<f", page, at, value)
        m.uc.mem_write(0x0807D800, bytes(page))
        m.call("calibration_load", target)
        need(m.uc.mem_read(target + S.IMU_VALID, 1)[0] == 0, f"{value} at {at:#x} accepted")
    return f"40 records, {checked} table entries"


def timing():
    """ESTIMATED time of each interrupt in the real image, with every tick active and moving.
    Cycle counts are from the Cortex-M4 manual. The slow figure adds the flash wait states to
    every 8 bytes fetched and every literal load, as if there were no cache or prefetch."""
    m = board()
    flight = start(m)
    zero = (m.time - flight.began) / 1e6
    flight.base = lambda t: (4 * math.sin(6 * (t - zero)), 5 * math.sin(5 * (t - zero)), 0)
    flight.siyi(0x0E, struct.pack("<2h", 200, -300))
    need(m.run(0.3) is None, "reset")
    listing = subprocess.run([ARM + "objdump", "-d", "--no-show-raw-insn", S.BUILD / (S.PREFIX + "unlocked") / "app.elf"],
                             capture_output=True, text=True, check=True).stdout
    cost = {int(x[1], 16): (cycles(x[2]), "[pc" in x[2]) for x in re.finditer(r"^\s*([0-9a-f]+):\t(.+)$", listing, re.M)}
    waits = m.r32(0x40022000) & 7
    need(waits == 4, f"{waits} wait states")
    blocks, running, done = {}, {}, {}

    def each(_u, a, size, _):
        if (a, size) not in blocks:
            inside = [cost[x] for x in range(a, a + size, 2) if x in cost]
            ideal = sum(c for c, _ in inside)
            blocks[a, size] = len(inside), ideal, ideal + waits * (
                (a + size - 1) // 8 - a // 8 + 1 + sum(p for _, p in inside))
        instructions, *spent = blocks[a, size]
        total[1] += spent[1]
        if not m.stack:
            return
        frame = m.stack[-1]
        if id(frame) not in running:
            running[id(frame)] = frame, [24, 24]  # entry and return, FPU registers stacked lazily
            done.setdefault(frame[0], []).append(running[id(frame)][1])
            if frame[0] == PENDSV:
                phases.append((m.get("steps") + 1 & 3, running[id(frame)][1]))
            if frame[0] == TICK:
                slots.append([0, 0])
        for k in (0, 1):
            running[id(frame)][1][k] += spent[k]
            slots[-1][k] += spent[k]
    total, slots, phases = [0, 0], [[0, 0]], []
    m.uc.hook_add(UC_HOOK_BLOCK, each)
    m.uc.ctl_flush_tb()  # code translated earlier has no hook
    began, before = m.time, m.get("overruns")
    for i in range(20):  # commands and their answers belong to the worst case
        flight.siyi(0x0E, struct.pack("<2h", 200 - i, -300))
        flight.private(HEALTH, struct.pack("<I", flight.boot_id))
        need(m.run(0.05 + i * 0.0003) is None and m.motors() == "driven", f"{m.motors()}, {trips(m):#x}, {faults(m):#x}")
    need(m.get("overruns") == before, "overruns")

    def figures(runs):
        low, high = ([x[k] / 144 for x in runs] for k in (0, 1))
        return f"{sum(low) / len(low):.0f} mean {max(low):.0f} worst (slow {sum(high) / len(high):.0f} and {max(high):.0f})"
    slots = slots[1:-1]
    need(len(slots) > 3990, f"{len(slots)} ticks")
    need(max(x[0] for x in slots) < 0.8 * 36000, "a tick does not fit")
    need(sum(x[1] for x in slots) / len(slots) < 0.8 * 36000, "ticks do not fit on average without a cache")
    long = sum(x[1] > 36000 for x in slots)
    need(long == 0, f"{long} ticks do not fit without a cache")

    worst_control, worst_tick = (max(x[1] for x in runs) / 144 for runs in (done[PENDSV], slots))
    need(worst_control <= CONTROL_BUDGET_US and worst_tick <= TICK_BUDGET_US,
         f"over the budget without a cache: control {worst_control:.1f} us, one tick {worst_tick:.1f} us, "
         + ", ".join(f"{n} {figures(runs)}" for n, runs in done.items()) +
         ". Control by step: " + ", ".join(f"{k} {figures([x for p, x in phases if p == k])}" for k in range(4)))

    text = (f"us of 250: control {figures(done[PENDSV])}, all interrupts {figures(slots)}, {long} of {len(slots)} slow "
            "ticks too long")

    # The same with time passing at the slow figure, and worse, so that interrupts pile up
    m.chunk = 200
    for part in (1.0, 1.7):
        last = [total[1]]

        def elapsed():
            passed, last[0] = total[1] - last[0], total[1]
            return part * passed / 144
        m.elapsed = elapsed
        before = m.get("overruns")
        m.run(0.5)
        need(m.reset_cause is None, f"{text}; reset at {part} times the slow figure")
        need(part > 1 or m.motors() == "driven", f"{text}; slow core: {m.motors()}, {trips(m):#x}, {faults(m):#x}")
        need(part == 1 or m.get("overruns") > before and m.motors() == "off", f"{text}; a core that is too slow keeps driving")
        text += f", {m.get('overruns') - before} overruns in 0.5 s at {part} times the slow figure, motors {m.motors()}"
    return text


CASES = {"calibrated-axes": calibrated_axes, "path-levels-and-points": levels_and_points, "path-locked": locked_never_arms, "path-disarm": disarm,
         "path-overrun": overrun, "path-pause": pause, "path-shared-data": shared_data, "path-settings": settings,
         "path-settings-power-cuts": settings_power_cuts, "path-settings-damaged": settings_damaged, "path-horizon": doubtful_horizon, "path-reports": reports, "path-rules": rules, "path-old-camera": old_camera, "path-timing": timing,
         "imu-calibration-equal": calibration_equal}
