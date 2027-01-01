"""Adversarial cases from an independent review of the A8 port. Run with the suite's Python:

    ~/gimble/.venv/bin/python -B gimbal_mcu/boards/siyi_a8/tests/review.py [name ...]

Each case states what the port promises. A failing case is a reproducer for a defect.
"""
import math
import struct
import subprocess
import sys
import traceback

import suite
from machine import APP, ARM, COMPARES, FF, GPIO, READY, SPI, STATE, TICK, Machine
from suite import BUILD, COLD, HEALTHY, active, clean, identity, machine, need, request, undefined
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_PRIMASK


class Bus(Machine):
    """Adds chip select conflicts, and a receive register that keeps an unread byte."""
    def __init__(self, *args):
        super().__init__(*args)
        self.conflicts = []
        self.stale = bytearray()
        self.bad_word = None  # index of a mark word that accepts no programming

    def _low(self):
        b, c = self.r32(GPIO["B"] + 12), self.r32(GPIO["C"] + 12)
        return [n for n, x in (("imu", c >> 10), ("yaw", b >> 3), ("roll", b >> 4), ("pitch", b >> 5)) if not x & 1]

    def _spi_byte(self, out):
        low = self._low()
        if len(low) > 1:
            self.conflicts.append((tuple(low), out))
        super()._spi_byte(out)
        self.stale.append(self.spi_rx)
        self.spi_rx = self.stale.pop(0)

    def _read(self, u, access, a, size, value, _):
        super()._read(u, access, a, size, value, _)
        if a == 0x4000380C:
            self.stale.clear()

    def _flash_write(self, u, access, a, size, value, _):
        refuse = self.bad_word is not None and a == 0x0807D000 + 4 * self.bad_word
        before, self.flash_refuses = self.flash_refuses, self.flash_refuses or refuse
        super()._flash_write(u, access, a, size, value, _)
        self.flash_refuses = before


suite.Machine = Bus


def code_of(name, variant):
    """Instruction addresses of a function, without the insides of IT blocks."""
    text = subprocess.run([ARM + "objdump", "-dC", BUILD / variant / "app.elf"], capture_output=True, text=True,
                          check=True).stdout
    found, inside, skip = [], False, 0
    for line in text.splitlines():
        if line.endswith(">:"):
            inside = name in line
        elif inside and "\t" in line:
            parts = line.split("\t")
            if len(parts) < 3 or parts[2].startswith(".word"):
                continue
            if skip:
                skip -= 1
                continue
            found.append(int(parts[0].strip(" :"), 16))
            if parts[2].startswith("it"):
                skip = len(parts[2].strip()) - 1
    return found


def tick_preempts_sensor_interrupt():
    """The tick may interrupt the sensor interrupt at any instruction, because it is never
    masked. Whatever it does there, only one chip may be selected at a time and encoders
    may receive zeros only."""
    places = code_of("spi_dma_irq", "unlocked") + code_of("transfer(unsigned char)", "unlocked")
    bad = {}
    for device in range(4):
        m = active()
        saved = m.get("timeouts")
        need(saved == 0, "late transfers before the test")
        for place in places:
            m.conflicts.clear()
            done = []

            def strike(x):
                busy = x.stack and x.stack[-1][0] == SPI
                if done or not busy or x.uc.mem_read(x.names["active"], 1)[0] != device:
                    return
                done.append(1)
                x.next_tick = x.time  # the next tick is due now
                x.uc.emu_stop()
            m.at(place, strike)
            need(m.run(0.002) is None, f"reset {m.reset_cause}")
            m.hooks_at[place] = lambda x: None
            if m.conflicts:
                bad.setdefault(device, {})[hex(place)] = sorted(set(m.conflicts))[:4]
            need(m.run(0.002) is None, "reset")
    if bad:
        sample = {d: list(v.items())[:2] for d, v in bad.items()}
        raise AssertionError(f"{sum(map(len, bad.values()))} of {4 * len(places)} instants select two chips: {sample}")


def stale_spi_byte():
    """One byte left over by an aborted transfer must not shift every later reading. The
    emulated abort leaves one byte in flight, which the real part may or may not do."""
    m = active()
    m.spi_hang = True
    m.run(0.0006)
    m.spi_hang = False
    need(m.motors() == "off", "late transfer ignored")
    m.run(0.002)
    m.stale[:] = b"\x5a"  # after the last abort, which is the last time anything is flushed
    m.run(0.5)
    request(m)
    m.run(0.02)
    frame = m.names["frames"] + 40 * m.uc.mem_read(m.names["newest"], 1)[0]
    raw = struct.unpack("<3H", m.uc.mem_read(frame + 8, 6))
    valid = bytes(m.uc.mem_read(frame + 14, 3))
    need(raw == (1000, 1200, 1400) or m.motors() != "driven",
         f"motors driven on encoder counts {raw}, valid {list(valid)}; true counts (1000, 1200, 1400)")


def blank_mark_word(variant, healthy):
    """A mark word that stays blank must not disable the way back to the loader."""
    m = machine(variant, marks=[identity(variant), COLD])
    m.bad_word = 2
    if not healthy:
        m.at("startup", undefined)
    for boot in range(40):
        if m.boot(power_loss=boot == 0 or healthy) == "loader":
            return f"loader after {boot} boots"
        m.run(0.2 if not healthy else 0.05)
        if m.r32(STATE) != READY:
            return f"loader after {boot} boots"
    raise AssertionError(f"still not in the loader after 40 {'dips' if healthy else 'crashes'}, marks {[hex(w) for w in m.marks()]}")


def refused_loader_entry():
    """request_loader() returns Loader_Refusal::FLASH when flash refuses, and the board runs on."""
    m = machine("path")
    m.boot(power_loss=True)
    need(m.run(1.0) is None, "not running")
    m.flash_refuses = True
    m.put("test_update_request", 1)
    cause = m.run(1.0)
    need(cause is None, f"refused request ends in a {cause} reset, answer {m.get('test_update_answer')}, "
         f"PRIMASK {m.uc.reg_read(UC_ARM_REG_PRIMASK)}")


def heater_sample_newer_than_now():
    """A sensor read that completes between the loop's clock reading and its copy of the
    frame is good data, not a sensor failure."""
    m = machine("heater")
    m.boot(power_loss=True)
    need(m.run(1.0) is None and m.heater_on() > 0, "heater not running")
    armed = []

    def strike(x):
        # copy_frame() is also used by the control interrupt. Only the main loop counts.
        if x.stack or armed and x.get("completed") > armed[0]:
            return
        if not armed:
            armed.append(x.get("completed"))
        x.time += 2  # stay here until one sensor read has completed
        x.uc.emu_stop()
    m.at("copy_frame", strike)
    m.run(0.03)
    need(armed, "instant not reached")
    need(m.run(1.0) is None, "reset")
    need(m.heater_on() > 0, "heater off for seconds after one ordinary interleaving")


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
    m = active()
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
    """Settings no other case looks at. Values are from stock (board-check) or, for the
    priorities and the watchdog, from the port's own documentation."""
    m = active("flight")
    sclk = m.r32(0x40021004)
    want = {"flash wait states": (m.r32(0x40022000), 0x94), "RCC_CFG": (sclk & ~0xF, 0x08052500),
            "RCC_CFG2": (m.r32(0x4002102C), 0x23804), "SPI2": (m.r32(0x40003800), 0x347),
            "USART3 divider": (m.r32(0x40004808), 313), "UART5 divider": (m.r32(0x40005008), 156),
            "SysTick and PendSV priority": (m.r32(0xE000ED20), 0x00C00000),
            "sensor interrupt priority": (m.uc.mem_read(0xE000E40E, 1)[0], 0x40),
            "interrupts enabled": (m.r32(0xE000E100), 1 << 14),
            "watchdog": ((m.r32(0x40003004), m.r32(0x40003008)), (4, 62))}
    wrong = {k: v for k, v in want.items() if v[0] != v[1]}
    need(not wrong, f"{wrong}")


CASES = {f.__name__.replace("_", "-"): (f,) for f in (
    tick_preempts_sensor_interrupt, stale_spi_byte, refused_loader_entry, heater_sample_newer_than_now,
    independent_commutation, registers_as_stock)}
CASES["blank-mark-word-crashes"] = (blank_mark_word, "path", False)
CASES["blank-mark-word-no-usb"] = (blank_mark_word, "locked", True)


def main():
    chosen = suite.select(list(CASES), sys.argv[1:])
    for variant in suite.VARIANTS:
        result = suite.build(variant)
        need(result.returncode == 0, result.stderr)
    failed = 0
    for name, (function, *arguments) in CASES.items():
        if name not in chosen:
            continue
        try:
            print("passed", name, function(*arguments) or "", flush=True)
        except AssertionError as error:
            failed += 1
            print("FAILED", name, str(error)[:900], flush=True)
        except Exception:
            failed += 1
            print("ERROR", name, traceback.format_exc(limit=-3), flush=True)
    suite.ran(len(chosen), CASES)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
