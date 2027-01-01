"""Sensor bus, interrupt and register cases that came from the independent review of the port
(gimbal-mcu-port-review, tests/REVIEW.md). suite.py runs them."""
import math
import re
import struct
import subprocess

from unicorn import UC_HOOK_BLOCK, UC_HOOK_CODE, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_PRIMASK, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_SP

from machine import ARM, COMPARES, SPI, TICK

S = None  # the running suite, set by it
LATE_OR_DAMAGED = 1024  # motor trip
PHASE_OFF = 600  # compare for no voltage


def need(condition, message):
    S.need(condition, message)


def code_of(names, variant="unlocked"):
    """Instruction addresses of functions, without the insides of IT blocks."""
    text = subprocess.run([ARM + "objdump", "-dC", S.BUILD / (S.PREFIX + variant) / "app.elf"], capture_output=True,
                          text=True, check=True).stdout
    found, inside, skip = [], False, 0
    for line in text.splitlines():
        if line.endswith(">:"):
            function = line.split("<", 1)[1].replace("(anonymous namespace)::", "").split("(")[0].split("::")[-1]
            inside = function.rstrip(">:") in names
        elif inside and "\t" in line:
            parts = line.split("\t")
            if len(parts) < 3 or parts[2].startswith((".word", ".short")):
                continue
            if skip:
                skip -= 1
                continue
            found.append(int(parts[0].strip(" :"), 16))
            if parts[2].startswith("it"):
                skip = len(parts[2].split()[0]) - 1
    return found


def watch_counts(m):
    """Every motor update must use the true encoder counts."""
    m.used = m.wrong = 0

    def check(x):
        counts = struct.unpack("<3H", x.uc.mem_read(x.uc.reg_read(UC_ARM_REG_R0) + 8, 6))
        x.used += 1
        if list(counts) != x.encoders:
            x.wrong += 1
            x.sample = counts
    m.at("motor_tick", check)


def damaged_frames():
    """One byte too many, a transfer that never ends and a spurious interrupt, in every
    transfer of a round: no motor update ever uses a wrong count, the bench stops with a
    named reason, and the bus works again by itself."""
    def struck(device, action, hidden=False):
        def run(x):
            watch_counts(x)
            x.hide_extra = hidden
            left = [1]

            def strike(y):
                if left[0] and y.uc.mem_read(y.names["active"], 1)[0] == device and \
                        not y.uc.mem_read(y.names["round_wanted"], 1)[0]:
                    left[0] = 0
                    action(y)
            x.at("spi_dma_irq", strike)
            rejected = x.get("rejected")
            need(x.run(0.01) is None and not left[0], "instant not reached")
            need(x.get("rejected") > rejected, "damaged round accepted")
            need(x.motors() == "off" and x.get("motor_trip_reasons") == LATE_OR_DAMAGED,
                 f"{x.motors()}, {x.get('motor_trip_reasons'):#x}")
            S.request(x)
            need(x.motors() == "driven", f"no restart, {x.get('motor_trip_reasons'):#x}")
            need(x.used > 40 and not x.wrong, f"motors driven on {x.sample if x.wrong else None}")
        return run

    def extra(y):
        y.extra[:] = b"\x5a"
        y.spi_full = True

    def between_rounds(x):
        """The start of each round empties the receiver, so this one is not even lost."""
        watch_counts(x)

        def strike(y):
            if y.get("ticks") % 4 == 0:
                extra(y)
        x.at("tick_irq", strike)
        rejected = x.get("rejected")
        need(x.run(0.05) is None and x.motors() == "driven", f"{x.motors()}, {x.get('motor_trip_reasons'):#x}")
        need(x.get("rejected") == rejected and not x.wrong and x.used > 190, "round lost")

    def every_round(x):
        """A bus that never recovers stops the motors. It is not worth a reset."""
        watch_counts(x)
        x.at("spi_dma_irq", lambda y: extra(y) if y.uc.mem_read(y.names["active"], 1)[0] == 2 else None)
        need(x.run(1.0) is None, f"reset {x.reset_cause}")
        need(x.motors() == "off" and not x.wrong and x.get("motor_trip_reasons") == LATE_OR_DAMAGED, "not stopped")
        S.request(x)
        need(x.motors() != "driven", "driven without frames")
        need(x.run(0.5) is None and x.motors() != "driven", "driven without frames")

    def never_ends(device):
        """Cut off by the next round, whichever chip was selected."""
        def run(x):
            watch_counts(x)
            left = [1]

            def strike(y):
                chip = (None, 0, 1, 2, 3, 0)[device] if device else 0
                if left[0]:
                    y.hang_step = chip, y.names["receive"] + 16 * device
                if y.get("timeouts") > before:
                    left[0], y.hang_step = 0, None
            before = x.get("timeouts")
            x.at("tick_irq", strike)
            need(x.run(0.01) is None and not left[0], "nothing hung")
            need(x.motors() == "off" and x.get("motor_trip_reasons") == LATE_OR_DAMAGED, "not stopped")
            accepted = x.get("accepted")
            S.request(x)
            need(x.motors() == "driven" and x.get("accepted") > accepted + 60, "bus does not recover")
            need(not x.wrong, "wrong counts")
        return run

    def spurious(x):
        """An interrupt in the middle of a transfer, as an aborted one may leave behind."""
        watch_counts(x)

        def strike(y):
            if y.uc.mem_read(y.names["active"], 1)[0] == 0:  # the IMU sample, the longest, comes next
                y.events.append((y.time + 0.3, lambda: y.pending.add(SPI), "late"))
        x.at("spi_dma_irq", strike)
        x.chunk = 100
        need(x.run(0.05) is None and x.motors() == "driven", f"{x.motors()}, {x.get('motor_trip_reasons'):#x}")
        need(not x.wrong and x.used > 190, "round lost")
    cases = [(f"extra byte after transfer {d}", struck(d, extra)) for d in range(6)]
    cases += [(f"unreported extra byte after transfer {d}", struck(d, extra, True)) for d in range(5)]
    cases += [(f"transfer {d} never ends", never_ends(d)) for d in range(6)]
    cases += [("between rounds", between_rounds), ("every round", every_round), ("spurious interrupt", spurious)]
    m = S.active()
    m.encoders = [1000, 1200, 1400]
    return S.each_forked(m, cases)


def strike_everywhere(m, places, ready, action, after):
    """Run action once at each place when ready holds, then check."""
    reached = 0
    for place in places:
        done = []

        def strike(x):
            if not done and ready(x):
                done.append(1)
                action(x)
        m.at(place, strike)
        m.run(0.0015)
        m.hooks_at[place] = lambda x: None
        need(m.reset_cause is None, f"reset at {place:#x}")
        if done:
            reached += 1
            after(place)
    return reached


def tick_preempts():
    """The tick may cut into the sensor interrupt at any instruction. Only one chip may be
    selected at a time, and no motor update may use a wrong count."""
    places = code_of(("spi_dma_irq", "transfer", "begin_round", "finish"))
    total = 0
    for device in range(6):
        m = S.active()
        watch_counts(m)

        def now(x):
            x.next_tick = x.time
            x.uc.emu_stop()

        def after(place):
            need(not m.violations and not m.wrong, f"transfer {device}, {place:#x}: {m.violations[:2]}, {m.wrong} wrong counts")
        total += strike_everywhere(m, places, lambda x: x.stack and x.stack[-1][0] == SPI and
                                   x.uc.mem_read(x.names["active"], 1)[0] == device, now, after)
    need(total > 300, f"only {total} instants")
    return f"{total} instants"


def off_wins():
    """Wherever a stop by the tick cuts into a motor update, that update drives no phase any more."""
    places = code_of(("motor_tick", "motor_commit", "motor_write_compares"))
    longest = [0]

    def sweep(starting):
        m = S.active()
        state = {"asked": None, "stopped": False, "drives": 0, "wait": 0}

        def code(u, *_):
            if state["asked"] is None:
                return
            state["wait"] += not state["stopped"]
            # The tick comes in as soon as it is not masked.
            if TICK in m.pending and not u.reg_read(UC_ARM_REG_PRIMASK) & 1:
                u.emu_stop()

        def stop(u, access, address, size, value, _):
            if m.stack and m.stack[-1][0] == TICK:
                state["stopped"] = True

        def write(u, access, address, size, value, _):
            if state["asked"] is None or not state["stopped"] or address not in COMPARES:
                return
            if m.stack and m.stack[-1][0] == TICK:
                longest[0] = max(longest[0], state["wait"])
            if value != PHASE_OFF and len(m.stack) <= state["asked"]:
                state["drives"] += 1

        def leave():
            """The update ends with its interrupt. A later one may start released motors."""
            if state["asked"] is not None and len(m.stack) < state["asked"]:
                state["asked"] = None
        m.uc.hook_add(UC_HOOK_CODE, code)
        m.uc.hook_add(UC_HOOK_MEM_WRITE, stop, begin=m.names["off_calls"], end=m.names["off_calls"] + 3)
        m.uc.hook_add(UC_HOOK_MEM_WRITE, write, begin=min(COMPARES), end=max(COMPARES) + 3)
        m.uc.ctl_flush_tb()
        plain_leave = m._leave

        def left():
            plain_leave()
            leave()
        m._leave = left

        def lost(x):
            x.put("seen_frames", x.get("accepted"))  # as if no frame had come
            state.update(asked=len(x.stack), stopped=False, wait=0)
            x.next_tick = x.time
            x.pending.add(TICK)
            x.next_tick += x._tick_us()
            if not x.uc.reg_read(UC_ARM_REG_PRIMASK) & 1:
                x.uc.emu_stop()

        def after(place):
            need(state["stopped"], f"no stop at {place:#x}")
            need(not state["drives"], f"driven after the stop at {place:#x}")
            state.update(asked=None, stopped=False)
            need(starting or m.motors() != "driven", f"still driven after {place:#x}")
            S.request(m)
            if starting:
                release()
            else:
                need(m.motors() == "driven", f"no restart after {place:#x}")

        def release():
            m.put("motor_bench_request", 0)
            m.run(0.001)
            m.put("motor_bench_request", 1)
        if starting:
            release()
        return strike_everywhere(m, places, lambda x: x.stack and x.stack[-1][0] == SPI, lost, after)
    counts = sweep(False), sweep(True)
    need(min(counts) > 60, f"only {counts} instants")
    need(longest[0] < 250, f"{longest[0]} instructions from the tick to the first phase off")
    return f"{counts} instants, off begins at most {longest[0]} instructions after the tick is due"


def heater_sample():
    """A frame that arrives between two looks at the clock is good data, not a failure."""
    m = S.machine("heater")
    m.boot(power_loss=True)
    need(m.run(1.0) is None and m.heater_on() > 0, "heater not running")
    armed = []

    def strike(x):
        if x.stack or armed and x.get("accepted") > armed[0]:
            return
        if not armed:
            armed.append(x.get("accepted"))
        x.time += 2  # stay here until one sensor read has completed
        x.uc.emu_stop()
    m.at("copy_frame", strike)
    m.run(0.03)
    need(armed, "instant not reached")
    need(m.run(1.0) is None and m.heater_on() > 0, "heater off after one ordinary interleaving")


def clock_reading():
    """Wherever the tick cuts into reading the time, the answer lies between call and return."""
    places = code_of(("time_us",))
    m = S.active()
    listing = subprocess.run(
        [ARM + "objdump", "-d", f"--start-address={places[0]}", f"--stop-address={places[-1] + 4}",
         S.BUILD / (S.PREFIX + "unlocked") / "app.elf"], capture_output=True, text=True, check=True).stdout
    returns = [int(line.split(":")[0], 16) for line in listing.splitlines()
               if re.search(r"\tbx\tlr|\tpop.*pc|\tldmia.*sp!.*pc", line)]
    need(returns, "no return found")
    began, wrong, offsets = {}, [], []
    steps = 30  # the emulator's clock moves in steps of 21 us

    def compare(x):
        value = x.uc.reg_read(UC_ARM_REG_R0) | x.uc.reg_read(UC_ARM_REG_R1) << 32
        if len(x.stack) not in began:
            return
        if len(offsets) < 50:
            offsets.append(value - x.time)
        elif not began[len(x.stack)] - steps <= value - offsets[25] <= x.time + steps:
            wrong.append((began[len(x.stack)], value - offsets[25], x.time))
    late = [False]

    def enter(x):
        if late[0] and not x.stack:  # late in the tick, where a mix of two ticks is far off
            x.time = max(x.time, x.next_tick - 50)
        began[len(x.stack)] = x.time
    m.at(places[0], enter)
    for place in returns:
        m.at(place, compare)
    m.run(0.01)
    offsets.sort()
    need(offsets[-1] - offsets[0] < 2 * steps, f"clock drifts {offsets[0]} {offsets[-1]}")

    def now(x):
        late[0] = False
        x.time = x.next_tick  # as if the core had slept until just then
        x.uc.emu_stop()

    def ready(x):
        late[0] = True
        return not x.stack and x.next_tick - x.time < 60

    def after(place):
        need(not wrong, f"tick at {place:#x}: call, answer, return at {wrong} us")
    reached = strike_everywhere(m, [p for p in places[1:] if p not in returns], ready, now, after)
    need(reached > 15, f"only {reached} instants")
    return f"{reached} instants"


def fault_stack():
    """A fault leaves the broken stack before it does anything, and lets the off vector reach
    the pins for a PWM period before the reset."""
    def run(begin):
        def check(x):
            seen = []
            x.at("fault_outputs_off", lambda y: seen.append(y.uc.reg_read(UC_ARM_REG_SP)))
            begin(x)
            spent = [0]
            x.uc.hook_add(UC_HOOK_BLOCK, lambda u, a, n, _: spent.__setitem__(0, spent[0] + (n + 2) // 4) if seen else None)
            x.uc.ctl_flush_tb()
            need(x.run(0.1) == "software", "no reset")
            need(seen == [x.names["_fault_stack_top"]], f"stack {seen}")
            need(spent[0] > 2400 * 2, f"reset after {spent[0]} instructions")
        return check

    def overflow(x):
        x.w32(x.names["_stack_limit"], 0)
    return S.each_forked(S.active(), [("exception", run(S.undefined)), ("stack overflow", run(overflow))])


def svpwm(count, volts):
    """Compares from the written description of the motor drive only (motor.md)."""
    angle = (4095 - count) * 4 % 4096 * 2 * math.pi / 4096
    size = min(abs(volts), 5.0402679) * (1 if volts >= 0 else -1)
    alpha, beta = -size * math.sin(angle), size * math.cos(angle)
    phase = [alpha, -alpha / 2 + math.sqrt(3) / 2 * beta, -alpha / 2 - math.sqrt(3) / 2 * beta]
    centre = (max(phase) + min(phase)) / 2
    return [1200 * (1 - (0.5 + (v - centre) / 9.0)) for v in phase]


def independent_commutation():
    """Registers per axis, phase order, direction and size, derived without stock code."""
    m = S.active()
    m.next_tick = None
    registers = [(0x40000838, 0x4000083C, 0x40000840), (0x40000434, 0x40000438, 0x4000043C),
                 (0x40000038, 0x4000003C, 0x40000040)]
    worst = 0
    for demand in (-10.0, -5.0, -1.7, -0.05, 0.0, 0.3, 2.0, 4.9, 7.0):
        for axis in range(3):
            m.put("motor_bench_demand_v", demand if axis != 1 else -demand, axis)
        for count in range(0, 4096, 7):
            counts = (count, (count + 911) % 4096, (count + 3001) % 4096)
            m.uc.mem_write(0x2000E008, struct.pack("<3H", *counts) + b"\1\1\1")
            m.call("motor_tick", 0x2000E000, 1)
            for axis in range(3):
                want = svpwm(counts[axis], demand if axis != 1 else -demand)
                got = [m.r32(r) & 0xFFFF for r in registers[axis]]
                error = max(abs(a - b) for a, b in zip(want, got))
                worst = max(worst, error)
                need(error < 1.6, f"axis {axis} count {counts[axis]} demand {demand}: {got}, expected {want}")
    return f"largest difference {worst:.2f} counts"


def registers_as_stock():
    """Values from stock (board-check) or, for priorities and watchdog, from the README."""
    m = S.active("flight")
    sclk = m.r32(0x40021004)
    want = {"flash wait states": (m.r32(0x40022000), 0x94), "RCC_CFG": (sclk & ~0xF, 0x08052500),
            "RCC_CFG2": (m.r32(0x4002102C), 0x23804), "SPI2": (m.r32(0x40003800), 0x347),
            "USART3 divider": (m.r32(0x40004808), 313), "UART5 divider": (m.r32(0x40005008), 156),
            "SysTick and PendSV priority": (m.r32(0xE000ED20), 0x00800000),
            "sensor interrupt priority": (m.uc.mem_read(0xE000E40E, 1)[0], 0x40),
            "interrupts enabled": (m.r32(0xE000E100), 1 << 14),
            "watchdog": ((m.r32(0x40003004), m.r32(0x40003008)), (4, 62))}
    wrong = {k: v for k, v in want.items() if v[0] != v[1]}
    need(not wrong, f"{wrong}")


CASES = {"damaged-frames": damaged_frames, "tick-preempts": tick_preempts, "off-wins": off_wins,
         "heater-sample": heater_sample, "clock-reading": clock_reading, "fault-stack": fault_stack,
         "independent-commutation": independent_commutation, "registers-as-stock": registers_as_stock}
