"""Offline tests of the built SIYI A8 image. Run through `make gimbal-mcu-port-test`.

Every case is independent and runs in its own process. A case named not-X rebuilds the
firmware with one deliberate defect and passes only if the named check then fails.
The factory firmware is read from A8_DUMP and never copied into the build directory.
Exit status: 0 all passed, 1 a case failed, 2 nothing failed but a case was blocked.
"""
import argparse
import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import traceback
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UcError
from unicorn.arm_const import UC_ARM_REG_BASEPRI, UC_ARM_REG_PC, UC_ARM_REG_PRIMASK, UC_ARM_REG_R0, UC_ARM_REG_SP

import bus_cases
import whole_path
from machine import APP, ARM, COMPARES, FF, FLASH, MARKS, PHASES, READY, RETAINED, SETTINGS, STATE, Machine, PowerCut, \
    flash_image, symbols

ROOT = Path(__file__).resolve().parents[4]
SOURCE = ROOT / "gimbal_mcu"
BUILD = ROOT / "build/siyi_a8"
DUMP = Path(os.environ.get("A8_DUMP", Path.home() /
                           "gimble/firmware/share/SIYI-A8-mini-V3-N32G4FR-full-512KiB.bin"))
COLD, WARM, HEALTHY = 0xA5C3965A, 0x5A3CA569, 0x3C5A69C3
COOKIE, FAULTED = 0x6B1D0C3E, 0x0FA17ED5
ENDING, STATUS, FAULT_COUNT, FAULT = (RETAINED + n for n in (8, 12, 24, 28))
CRASH_LIMIT, UNFINISHED_LIMIT, UNPROVEN_LIMIT = 3, 32, 8
# Driver functions that nothing calls until a protocol is linked
KEEP = " ".join("-Wl,-u," + n for n in (
    "_ZN7Siyi_A89uart_readENS_4PortEPhj", "_ZN7Siyi_A810uart_writeENS_4PortEPKhj",
    "_ZN7Siyi_A813uart_countersENS_4PortE", "_ZN7Siyi_A811uart_healthENS_4PortE", "_ZN7Siyi_A810adc_latestEv"))
TEST = "-DSIYI_A8_TEST_UPDATE_ENTRY=1 -DSIYI_A8_USB_LOADER_ENTRY=1"  # stands in for the USB driver
VARIANTS = {
    "locked": "-DSIYI_A8_USB_LOADER_ENTRY=0",
    "heater": "-DSIYI_A8_USB_LOADER_ENTRY=0 -DSIYI_A8_HEATER=1",
    "usb": TEST,
    "path": f"{TEST} -DSIYI_A8_HEATER=1 {KEEP}",
    "unlocked": f"{TEST} -DSIYI_A8_MOTOR_UNLOCK=1 -DSIYI_A8_HEATER=1",
    "flight": f"{TEST} -DSIYI_A8_MOTOR_UNLOCK=1 -DSIYI_A8_HEATER=1 {KEEP}",
    "bench": "-DSIYI_A8_MOTOR_UNLOCK=1",  # the target gimbal-mcu-port-bench-motors
    "flightrules": f"{TEST} -DSIYI_A8_MOTOR_UNLOCK=1 -DSIYI_A8_FLIGHT_RULES=1 {KEEP}",
    "sleep": f"{TEST} -DSIYI_A8_MOTOR_UNLOCK=1 -DSIYI_A8_HEATER=1 -DSIYI_A8_OFF_DRIVES_PA9_LOW=1",
}
OUTPUT_STATE = 64         # offset of Output::state, which faults follow
IMU_RECORD, IMU_VALID = 28, 852  # offsets in Calibration
PREFIX = ""  # a mutant's directory while its check runs
CHECKED = SOURCE  # the sources that host-logic compiles


class Blocked(Exception):
    """A prerequisite is missing. Never a pass."""


def need(condition, message):
    if not condition:
        raise AssertionError(message)


def build(name, source=SOURCE, variant=None):
    return subprocess.run(
        ["make", "-s", "-f", str(source / "boards/siyi_a8/build.mk"), f"SRC={source}", f"OUT={BUILD / name}",
         f"DEFINES={VARIANTS[variant or name]}", f"CORE={SOURCE}"], cwd=ROOT, capture_output=True, text=True)


def files(variant):
    folder = BUILD / (PREFIX + variant)
    return (folder / "app.bin").read_bytes(), symbols(folder / "app.elf")


def identity(variant):
    app, names = files(variant)
    return 0x69000000 | int.from_bytes(app[names["_build_id"] - APP:][:3], "big")


def machine(variant="locked", loader=False, seed=1, **options):
    app, names = files(variant)
    factory = DUMP.read_bytes()[:0x3800] if loader else None
    m = Machine(flash_image(app, factory, **options), names, seed)
    m.factory = loader
    m.original = m.flash
    return m


def clean(m):
    """Conditions that hold in every run of every build."""
    flash = bytes(m.uc.mem_read(FLASH, 0x80000))
    need(not m.violations, m.violations[:3])
    need(flash[:0x7C000] == m.original[:0x7C000] and flash[0x7D800:0x7F800] == m.original[0x7D800:0x7F800],
         "flash outside the image's own pages changed")


def warm(m, ending=0):
    """RAM as the previous boot left it: still running, or ended by a recorded fault."""
    for i, value in enumerate((COOKIE, COOKIE ^ FF, ending)):
        m.w32(RETAINED + 4 * i, value)


def undefined(m):
    m.w32(0x2000F000, 0xDE00DE00)
    m.uc.reg_write(UC_ARM_REG_PC, 0x2000F001)


def wild_read(m):
    m.w32(0x2000F000, 0x68006800)  # ldr r0, [r0]
    m.uc.reg_write(UC_ARM_REG_R0, 0x90000000)
    m.uc.reg_write(UC_ARM_REG_PC, 0x2000F001)


def hang(m):
    m.w32(0x2000F000, 0xE7FEE7FE)
    m.uc.reg_write(UC_ARM_REG_PC, 0x2000F001)


# Boot guard

def loader_ignores_marks():
    """The factory loader decides on word 0 alone and keeps off the retained RAM."""
    rng = random.Random(5)
    for trial in range(40):
        marks = [rng.choice((COLD, WARM, HEALTHY, 0, READY, rng.getrandbits(32))) for _ in range(511)]
        ready = READY if trial % 2 else rng.choice((FF, 0, READY ^ 1 << rng.randrange(32)))
        m = machine(loader=True, extra=marks, ready=ready, seed=trial)
        m.reset(power_loss=True)
        written = []
        m.uc.hook_add(UC_HOOK_MEM_WRITE, lambda u, t, a, n, v, d: written.append(a), begin=0x20000000,
                      end=0x20023FFF)
        result = m.run_loader()
        need(result == ("application" if ready == READY else "loader"), f"{ready:#x} {result}")
        need(max(written) < 0x200026C0, f"loader wrote RAM at {max(written):#x}")
        need(bytes(m.uc.mem_read(FLASH, 0x80000)) == m.original, "loader changed flash")


def stack_margin():
    """The loader pops 16 bytes above our stack vector. Show the hazard and our margin."""
    m = machine("locked", loader=True)
    need(m.boot(loader=True, power_loss=True) == "application", "no boot")
    vector = m.r32(APP)
    need(m.uc.reg_read(UC_ARM_REG_SP) == vector + 16, "entry stack pointer")
    need(vector + 16 + 0x400 <= 0x200107C8, "margin")
    m.w32(APP, 0x20024000)  # the end of the modelled RAM
    m.original = bytes(m.uc.mem_read(FLASH, 0x80000))
    try:
        result = m.boot(loader=True, power_loss=True)
    except (UcError, AssertionError):
        result = "fault"
    need(result == "fault", "the control with a stack vector at the end of RAM did not fault")
    folder = BUILD / "mutant-stack-vector"
    source = mutate(folder, "boards/siyi_a8/siyi_a8.ld", "_stack_size = 0x4000;", "_stack_size = 0x103F0;")
    need("initial stack pointer too close" in build("mutant-stack-vector/locked", source, "locked").stderr,
         "the linker accepted a stack at the end of RAM")


def crash_until_loader(m, limit):
    boots = 0
    while m.boot(loader=m.factory, power_loss=boots == 0) == "application":
        need(m.run(8), "no reset after the crash")
        if m.r32(STATE) != READY:
            continue  # the guard sent this boot back to the loader
        boots += 1
        need(boots <= limit, f"still booting after {boots} boots")
        need(m.reset_cause != "software" or m.motors() == "released" and m.heater_on() == 0,
             "outputs not off at reset")
    clean(m)
    need(m.marks()[-1] & 0xFF000000 == 0x69000000, "count not reset before entering the loader")
    return boots


def early_crash(place, how):
    """A crash or hang at one place must reach the factory loader after exactly three boots."""
    m = machine("path", loader=True)
    m.at(place, undefined if how == "crash" else hang)
    boots = crash_until_loader(m, 3)
    need(boots == 3, f"{boots} boots")


def install(m, app):
    """Put an image in place and let the real loader code commit it. The transfer itself
    is covered by the Renode suite of the evidence repository."""
    need(m.boot(loader=True) == "loader", "not in the loader")
    m.uc.mem_write(APP, app)
    context = m.call(0x08002474)
    m.call(m.r32(m.r32(context) + 8), READY)
    need(m.r32(STATE) == READY, "loader did not commit")
    m.original = bytes(m.uc.mem_read(FLASH, 0x80000))


def good_image_after_failures():
    """Three failures, loader, an image, healthy. Nothing left in flash by any image or by
    stock firmware may count against the new one, even if it is the same image again."""
    good, _ = files("path")
    for first in ("unlocked", "path"):
        m = machine(first, loader=True)
        m.at("startup", undefined)
        need(crash_until_loader(m, 3) == 3, "three failures")
        m.hooks_at.clear()
        install(m, good)
        m.names = files("path")[1]
        m.__dict__.pop("_wfi_cache", None)
        need(m.boot(loader=True, power_loss=True) == "application" and m.run(6.5) is None, "good image failed")
        need(m.marks()[-3:] == [identity("path"), COLD, HEALTHY], "not healthy")
        clean(m)

    mine, other = identity("path"), identity("unlocked")
    rng = random.Random(9)
    leftovers = {
        "another image's failures": [other, COLD, WARM, WARM],
        "two images": [mine, COLD, WARM, WARM, other, COLD, WARM],
        "marks without identity": [COLD, WARM, WARM, WARM] * 4,
        "stock words": [rng.getrandbits(32) for _ in range(40)],
        "a full page of stock words": [rng.getrandbits(31) for _ in range(512)],
        "zeros": [0] * 512,
    }
    for label, marks in leftovers.items():
        m = machine("path", loader=True, marks=marks, extra=marks[:511], ready=FF)
        m.reset(power_loss=True)
        install(m, good)
        need(m.r32(STATE + 4) == marks[0], "the loader no longer keeps other words")
        need(guard_boot(m, True), f"good image sent back to the loader: {label}")
        m.at("startup", undefined)
        need(crash_until_loader(m, 3) == 3, f"not guarded after {label}")


def no_usb_fallback():
    """Without the USB path only the guard leads back to the loader. So such an image runs
    normally, never marks itself healthy and returns after eight starts."""
    m = machine("locked", loader=True)
    boots = 0
    while m.boot(loader=True, power_loss=True) == "application":
        if m.run(0.02) == "software":
            continue
        boots += 1
        need(boots < 12, "no return to the loader")
    need(boots == UNPROVEN_LIMIT, f"loader after {boots} power-ups")
    clean(m)
    m = machine("locked")
    m.boot(power_loss=True)
    need(m.run(6.5) is None and HEALTHY not in m.marks(), "marked healthy")
    need(len(m.feeds) > 250, "not fed while running normally")
    need(not m.compare_log and m.motors() == "released" and m.pin("A", 9)[0] == 4, "locked outputs moved")


def usb_build_healthy():
    """With the USB path a normally running locked image is trusted and never drifts into
    the loader, once a host has reached it. A missing IMU does not matter, a dead USB path does."""
    for imu in (0x3D, 0xFF):
        m = machine("usb", loader=True)
        m.imu = {0x75: imu}
        need(m.boot(loader=True, power_loss=True) == "application", "no boot")
        need(m.run(5.2) is None and m.marks() == [identity("usb"), COLD], "early mark")
        need(m.run(1.2) is None and m.marks()[1:] == [COLD, HEALTHY], f"no mark with IMU {imu:#x}")
        need(len(m.feeds) > 200 and m.motors() == "released" and m.heater_on() == 0, "not normal running")
        clean(m)
    for _ in range(3 * UNFINISHED_LIMIT):
        need(guard_boot(m, True), "drifted into the loader")
        m.call("boot_guard_mark_healthy", 1)


def usb_faults():
    """A dead USB path blocks trust in an image that never proved it, and nothing else. Once
    an image has proved its USB path, a later USB fault no longer counts against it."""
    m = machine("usb")
    m.boot(power_loss=True)
    need(m.run(1) is None, "reset")
    m.put("test_usb_fault", 1)
    need(m.run(6) is None and m.marks()[1:] == [COLD], "marked healthy without a working USB path")
    need(len(m.feeds) > 250, "a USB fault must not stop a flying unit")
    m = machine("usb", marks=[identity("usb"), COLD, HEALTHY, COLD])
    m.boot(power_loss=True)
    need(m.run(1) is None, "reset")
    m.put("test_usb_fault", 1)
    need(m.run(6) is None and m.marks()[-1] == HEALTHY, "a USB fault counts against a proven image")
    clean(m)


def usb_capability():
    """An image can contain the healthy mark only together with the USB loader entry."""
    for variant in VARIANTS:
        names = files(variant)[1]
        marks = "boot_guard_mark_healthy" in names
        path = "usb_loader_entry" in names and any("request_loader" in name for name in names)
        need(path or not marks, f"{variant} can trust itself without USB")
        need(marks == ("USB_LOADER_ENTRY=0" not in VARIANTS[variant]), f"{variant}: healthy mark linked: {marks}")
    folder = f"no-driver-{os.getpid()}"
    try:
        VARIANTS[folder] = "-DSIYI_A8_USB_LOADER_ENTRY=1"
        source = BUILD / folder / "source"
        shutil.copytree(CHECKED, source, ignore=shutil.ignore_patterns("tests", "__pycache__"))
        driver = source / "boards/siyi_a8/usb.cpp"
        entry = 'extern "C" void usb_loader_entry('
        need(driver.read_text().count(entry) == 1, "the driver has no single entry to remove")
        driver.write_text(driver.read_text().replace(entry, 'extern "C" void usb_entry_removed('))
        result = build(folder, source)
        need(result.returncode != 0 and "usb_loader_entry" in result.stderr,
             "an image that claims the USB path links without a USB driver")
    finally:
        del VARIANTS[folder]
        shutil.rmtree(BUILD / folder, ignore_errors=True)


WORKING, RECOVERING, FAILED = 0, 1, 2


def same_flight(faults, seconds):
    """Fly the same motion with and without each fault. Control ticks and every motor output
    must stay identical, with no reset, no crash mark and no gap in watchdog feeding."""
    m = active("flight")

    def fly(x, duration):
        def turn(y):
            t = y.get("ticks")
            y.encoders = [(1000 + 7 * t) % 4096, (1200 + 3 * t) % 4096, (1400 + 5 * t) % 4096]
        x.at("tick_irq", turn)
        x.put("motor_bench_deadline", x.get("ticks") + 400000)
        x.compare_log, x.feeds, x.began = [], [], x.time
        first = x.get("control_ticks")
        end = x.time + duration * 1e6
        while x.time < end and x.reset_cause is None:
            x.run(min(0.05, (end - x.time) / 1e6))
            for port in getattr(x, "keep_writing", ()):
                service(x, "uart_write", port, 0x2000E000, 40)
        need(x.reset_cause is None, f"reset: {x.reset_cause}, fault {x.r32(FAULT):#x}")
        need(x.motors() == "driven", f"{x.motors()}, trips {x.get('motor_trip_reasons'):#x}")
        need(max(b - a for a, b in zip(x.feeds, x.feeds[1:])) < 30000, "gap in watchdog feeding")
        need(WARM not in x.marks(), "crash mark")
        return x.get("control_ticks") - first, [e[1:] for e in x.compare_log]
    baseline = BUILD / f"flight-{os.getpid()}.json"

    def record(x):
        ticks, log = fly(x, seconds)
        need(len(log) > 8 * ticks and len(set(log)) > 500, "motion too simple to compare")
        baseline.write_text(json.dumps([ticks, log]))

    def faulty(change, check, duration):
        def run(x):
            change(x)
            ticks, log = fly(x, duration)
            reference_ticks, reference_log = json.loads(baseline.read_text())
            expected = duration / seconds * reference_ticks
            need(abs(ticks - expected) <= 2, f"{ticks} control ticks, not {expected}")
            shared = min(len(log), len(reference_log))
            need(shared >= 9 * (min(ticks, reference_ticks) - 2), "motor writes missing")
            need([list(e) for e in log[:shared]] == reference_log[:shared], "motor output changed")
            check(x)
        return run
    try:
        return each_forked(m, [("no fault", record)] + [(n, faulty(*f)) for n, f in faults.items()])
    finally:
        baseline.unlink(missing_ok=True)


def service(x, name, *args):
    """Call a driver function from main-loop context."""
    need(x.run(0.01, until=lambda y: not y.stack) is None and not x.stack, "no main-loop context")
    state = x.uc.context_save()
    result = x.call(name, *args)
    x.uc.context_restore(state)
    return result


def probe(x):
    """The 40 bytes that checks write to a port. The protocol layer sends there as well."""
    return bytes(x.uc.mem_read(0x2000E000, 40))


def serial_faults(ports):
    """Any fault of one or both serial links stays in that link."""
    index = {3: 0, 5: 1}
    chatter = random.Random(4)

    def health(states):
        def check(x):
            for port in (3, 5):
                want = states if port in ports else (WORKING,)
                got = service(x, "uart_health", index[port])
                need(got in want, f"port {port}: health {got}, not {want}")
                x.transmit_hang, sent = set(), len(x.transmitted[port])
                accepted = service(x, "uart_write", index[port], 0x2000E000, 40)
                # a failed port accepts data only during one of its slow retries
                need(accepted == 40 or FAILED in want and accepted == 0, f"port {port} took {accepted} bytes")
                x.run(0.02)
                need(not accepted or probe(x) in x.transmitted[port][sent:], f"port {port} did not send")
        return check

    def busy(x, lines):
        """Bytes at full rate on the given ports, drained by the main loop."""
        x.at("uarts_poll", lambda y: [y.receive(p, data()) for p, data in lines.items()
                                      if y.r32({3: 0x40020030, 5: 0x40020094}[p]) & 1])

    def traffic(data, flags):
        def change(x):
            busy(x, {p: data for p in ports})
            x.serial_error = {p: flags for p in ports}
        return change

    def dma_off(x):
        for p in ports:
            x.w32({3: 0x40020030, 5: 0x40020094}[p], 0)

    def dma_dead(x):
        x.receive_dead = set(ports)
        dma_off(x)

    def receive_stuck(x):
        x.serial_error = {p: 8 for p in ports}

    def transmit_stuck(seconds):
        def change(x):
            x.transmit_hang = set(ports)
            began = x.time

            def send(y):  # keep the queue filled, as a protocol would
                if y.time - began > seconds * 1e6:
                    y.transmit_hang = set()
            x.at("adc_poll", send)
            for p in ports:
                need(service(x, "uart_write", index[p], 0x2000E000, 900) == 900, "write refused")
        return change

    def refill(x):
        """Transmission hangs for good while a protocol keeps writing."""
        x.transmit_hang = set(ports)
        x.keep_writing = [index[p] for p in ports]
    zeros, noise = (lambda: bytes(6)), (lambda: chatter.randbytes(6))
    return same_flight({
        "receive DMA off once": (dma_off, health((WORKING,)), 1.2),
        "transmit stuck once": (transmit_stuck(0.15), health((WORKING,)), 1.6),
        "overrun storm": (traffic(noise, 8), health((WORKING,)), 0.4),
        "line held low, one break": (lambda x: [x.receive(p, b"\0") for p in ports]
                                     and x.__setattr__("serial_error", {p: 2 for p in ports}), health((WORKING,)), 0.4),
        "line held low, stream of breaks": (traffic(zeros, 2), health((WORKING,)), 0.4),
        "noise": (traffic(noise, 6), health((WORKING,)), 0.4),
        "receive DMA cannot be enabled": (dma_dead, health((FAILED,)), 2.5),
        "receiver stuck in overrun": (receive_stuck, health((FAILED,)), 2.5),
        "transmitter stuck": (refill, health((FAILED,)), 2.5)}, 2.5)


def long_serial_fault():
    """Both links dead for 10 s: reported as failed, retried slowly, then working again."""
    states = []

    def break_links(x):
        x.receive_dead = x.transmit_hang = {3, 5}
        for a in (0x40020030, 0x40020094):
            x.w32(a, 0)
        x.keep_writing = [0, 1]
        began = x.time

        def mend(y):
            if y.time - began > 10e6:
                y.receive_dead = y.transmit_hang = set()
        x.at("adc_poll", mend)
        x.at("leds_set", lambda y: states.append((y.time - began, y.status())))

    def check(x):
        during = [s for t, s in states if 2e6 < t < 9.9e6]
        need(during and all(s == (2, 3, 3, 1, 1) for s in during), f"status during the fault {set(during)}")
        need(x.status() == (1, 1, 1, 1, 1), f"status after the fault {x.status()}")
        restarts = [x.r32(service(x, "uart_counters", i) + 12) for i in (0, 1)]
        need(all(12 <= n <= 17 for n in restarts), f"{restarts} restarts")
        for i, port in ((0, 3), (1, 5)):
            x.keep_writing, sent = [], len(x.transmitted[port])
            x.run(0.05)
            sent = len(x.transmitted[port])
            need(service(x, "uart_write", i, 0x2000E000, 40) == 40, "write refused")
            x.run(0.02)
            need(probe(x) in x.transmitted[port][sent:], "does not send")
    return same_flight({"both links": (break_links, check, 12.5)}, 12.5)


def link_status():
    """Health on the scale of the STATUS message: 0 unknown, 1 ok, 2 degraded, 3 failed."""
    for variant, usb in (("locked", 0), ("usb", 1)):
        m = machine(variant)
        m.boot(power_loss=True)
        need(m.run(1.2) is None and m.status() == (1, 1, 1, 1, usb), f"{variant}: {m.status()}")
    m.put("test_usb_fault", 1)
    need(m.run(0.3) is None and m.status() == (2, 1, 1, 1, 3), f"USB dead: {m.status()}")
    m.put("test_usb_fault", 0)
    m.adc_hang = True
    need(m.run(2.5) is None and m.status() == (2, 1, 1, 3, 1), f"ADC dead: {m.status()}")
    m.adc_hang = False
    need(m.run(2.5) is None and m.status() == (1, 1, 1, 1, 1), f"ADC back: {m.status()}")


def service_faults():
    """ADC, heater and USB faults do not reach the axes either. Supply and current readings
    that stay away do stop the motors, without a reset, because nothing guards them then."""
    def adc_pause(x):
        """The converters hang until they are set up again."""
        x.adc_hang = True
        x.at("start_bank", lambda y: setattr(y, "adc_hang", False))

    def readings(x):
        need(x.get("frame") and x.call("adc_health") == WORKING, "converter not back")

    def adc_dead(x):
        x.adc_hang = True
        began = x.time
        need(x.run(1, until=lambda y: y.motors() == "off") is None and x.motors() == "off", "no inhibit")
        need(0.15e6 < x.time - began < 0.25e6 and x.get("motor_trip_reasons") == 16, "inhibit timing")
        need(x.run(2.5) is None and x.call("adc_health") == FAILED and WARM not in x.marks(), "reset")
    each_forked(active("flight"), [("ADC dead", adc_dead)])
    return same_flight({
        "ADC hangs once": (adc_pause, readings, 1.3),
        "heater over temperature": (lambda x: setattr(x, "temperature", 75.0),
                                    lambda x: need(x.heater_on() == 0, "heater on"), 0.5),
        "USB dead": (lambda x: x.put("test_usb_fault", 1), lambda x: None, 0.5)}, 1.3)


def late_transfers():
    """Single late sensor transfers, however often, are no reason for a reset."""
    m = machine("path")
    m.boot(power_loss=True)
    need(m.run(1.0) is None and m.feeds, "not running")
    m.at("tick_irq", lambda x: setattr(x, "spi_hang", x.get("ticks") % 60 == 0))
    need(m.run(1.0) is None and m.get("timeouts") > 50, f"reset: {m.reset_cause}")
    clean(m)


def reset_in_flight():
    """What the axes do through a reset, with the factory loader in the path."""
    def reset(cause, fail):
        def run(x):
            fail(x)
            began = x.time
            x.run(1, until=lambda y: y.motors() == "off")
            off = x.time - began
            need(cause == "watchdog" or x.motors() == "off", "no braking before the reset")
            need(x.run(1) == cause, f"reset cause {x.reset_cause}")
            down = x.time
            x.hooks_at.clear()
            need(x.boot(loader=True) == "application" and x.motors() == "released", "axes not free")
            started = []
            x.at("control_irq", lambda y: started.append(y.time))
            need(x.run(2, until=lambda _: started) is None and started, "control did not start")
            ready = (started[0] - down) / 1000
            need(ready < 800, f"control back after {ready:.0f} ms")
            need(x.run(0.5) is None and x.motors() == "released", "motors on without a new request")
            need(x.marks()[-1] == WARM, "not counted")
            x.put("motor_bench_permits", 15)  # the bench gate also forgets everything
            x.put("motor_bench_demand_v", 2.0)
            request(x)
            need(x.motors() == "driven", f"no restart, trips {x.get('motor_trip_reasons'):#x}")
            print(f"reset in flight, {cause}: off after {off / 1000:.2f} ms, control runs again "
                  f"{ready:.0f} ms after the reset", file=sys.stderr)
        return run

    def masked(x):
        x.uc.reg_write(UC_ARM_REG_PRIMASK, 1)
        hang(x)
    return each_forked(active("flight", loader=True), [
        ("stall", reset("software", lambda x: x.at("motor_tick", hang))), ("masked hang", reset("watchdog", masked))])


def command_expiry():
    """With both links dead the last command still expires on time, without a reset."""
    def run(x):
        x.transmit_hang = x.receive_dead = {3, 5}
        for a in (0x40020030, 0x40020094):
            x.w32(a, 0)
        left = (x.get("motor_bench_deadline") - x.get("ticks")) * 250
        began = x.time
        need(x.run(2, until=lambda y: y.motors() == "off") is None and x.motors() == "off", "not expired")
        need(abs(x.time - began - left) < 1000 and x.get("motor_trip_reasons") == 128, "expiry moved")
        need(x.run(3) is None and WARM not in x.marks(), "reset")
    return each_forked(active("flight"), [("both links dead", run)])


def update_request():
    """Only a USB request, with motors off, reaches the loader."""
    m = machine("path", loader=True)
    need(m.boot(loader=True, power_loss=True) == "application" and m.run(1) is None, "no boot")
    for link in (2, 3):  # the two serial links, where the loader does not listen
        m.put("test_update_request", link)
        need(m.run(0.1) is None and m.get("test_update_answer") == 1 and m.r32(STATE) == READY,
             "serial request not refused")
    m.put("test_update_request", 1)
    need(m.run(1) == "software" and m.r32(STATE) == FF, "update request failed")
    clean(m)
    need(m.boot(loader=True) == "loader", "loader did not keep control")


# Marks after this image's identity word
HISTORIES = {
    "new": [],
    "healthy": [COLD, HEALTHY] * 4,
    "one-dip": [COLD, HEALTHY, COLD],
    "two-crashes": [COLD, HEALTHY, COLD, WARM, WARM],
    "nearly-full": [COLD, HEALTHY] * 243,
    "full": [COLD, HEALTHY] * 255 + [COLD],
}


def guard_boot(m, power_loss):
    """One boot as far as the end of the guard. True if the application starts."""
    if m.boot(power_loss=power_loss) == "loader":
        return False
    done = []
    m.at("startup", lambda x: (done.append(1), x.uc.emu_stop()))
    m.run(4, until=lambda _: done)
    return bool(done)


def power_cuts(history, step):
    """Cut power before, during and after every flash operation of one guard step."""
    marks = [identity("path"), *HISTORIES[history]]

    def start(seed, cut):
        m = machine("path", marks=marks, seed=seed)
        if step == "healthy":
            def action():
                need(guard_boot(m, True), "no boot before the mark")
                m.flash_ops, m.flash_log, m.cut = 0, [], cut
                m.call("boot_guard_mark_healthy", 1)
            return m, action
        m.cut = cut
        if step == "boot":
            return m, lambda: guard_boot(m, True)
        m.reset()
        warm(m, FAULTED)
        return m, lambda: guard_boot(m, False)

    m, action = start(0, None)
    action()
    clean(m)
    log = list(m.flash_log)
    need(log, "no flash operation to cut")
    leaves = (step, history) == ("crash-boot", "two-crashes")
    need(("erase-ready" in log) == leaves, f"ready page touched: {log}")
    in_loader = 0
    for operation in range(1, len(log) + 1):
        for mode in ("before", "torn", "after"):
            for seed in range(12 if mode == "torn" else 1):
                m, action = start(seed, (operation, mode))
                try:
                    action()
                except PowerCut:
                    pass
                else:
                    raise AssertionError(f"cut {operation} {mode} did not happen")
                m.cut = None
                clean(m)
                if guard_boot(m, True):
                    need(m.marks()[-1] == COLD, "restart after the cut was not recorded")
                else:
                    in_loader += 1
                    need(leaves, f"healthy unit left in the loader: operation {operation} {mode} seed {seed}")
    return f"operations {log}, {in_loader} cuts end in the loader"


def reference(events):
    """Plain restatement of the guard's rule, to compare the firmware with."""
    crashes, unfinished, limit = 0, 0, UNPROVEN_LIMIT
    for event in events:
        if event == "healthy":
            crashes, unfinished, limit = 0, 0, UNFINISHED_LIMIT
            continue
        crashes += event == "crash" and unfinished > 0
        if crashes >= CRASH_LIMIT or unfinished >= limit:
            return True
        unfinished += 1
    return False


def dips_and_crashes(part, variant="path"):
    """Long random runs of supply dips, crashes and healthy flights. Only three crashes or
    the limit of unfinished starts in a row may end in the loader."""
    rng = random.Random(100 + part)
    starts = loader = longest = 0
    for trial in range(12):
        m = machine(variant, seed=trial)
        events, run = ["dip"], 1
        need(guard_boot(m, True), "first boot")
        crash_rate = (0, 0, 0.05, 0.2)[trial % 4]
        healthy_rate = (0.1, 0.3, 0.1, 0.02)[trial % 4] if variant == "path" else 0
        for _ in range(400):
            starts += 1
            if rng.random() < healthy_rate:
                m.call("boot_guard_mark_healthy", 1)
                events.append("healthy")
                run = 0
            m.reset_cause = None
            if rng.random() < crash_rate:  # a fault leaves a record, a hang only the cause flags
                recorded = rng.random() < 0.5
                warm(m, FAULTED if recorded else 0)
                m.reset_cause = "software" if recorded else "watchdog"
                events.append("crash")
            else:
                events.append("dip")
                warm(m)
                if rng.random() < 0.3:  # a short dip that leaves part of RAM changed
                    m.uc.mem_write(RETAINED + rng.randrange(28), rng.randbytes(1))
            run += 1
            longest = max(longest, run)
            running = guard_boot(m, events[-1] == "dip" and rng.random() < 0.5)
            need(running != reference(events), f"guard and rule differ after {events[-40:]}")
            if not running:
                loader += 1
                m.flash = bytes(flash_image(files(variant)[0], marks=m.marks()))
                m.uc, events, run = None, ["dip"], 1
                need(guard_boot(m, True), "reinstalled image")
        clean(m)
    return f"{starts} starts, {loader} loader entries, longest unfinished run {longest}"


def brownouts():
    """The worst pure case: 32 short starts in a row, RAM kept or lost, then a healthy one.
    Without any record of a crash the number of starts is still bounded."""
    for trial in range(20):
        m = machine("path", marks=[identity("path")] + [COLD, HEALTHY] * 3, seed=trial)
        for start in range(UNFINISHED_LIMIT):
            m.reset_cause = None
            need(guard_boot(m, trial % 2 == 0 or start == 0), f"stranded at start {start + 1}")
            m.run(m.random.random() * 0.02)
        m.call("boot_guard_mark_healthy", 1)
        need(m.marks()[-1] == HEALTHY, "not marked")
    for variant in ("path", "locked"):
        m = machine(variant)
        for _ in range(UNPROVEN_LIMIT):
            need(guard_boot(m, True), "early")
        need(not guard_boot(m, True), "starts without a record are not bounded")


def page_wear():
    """600 healthy boots never touch the ready page at all."""
    m = machine("path")
    for boot in range(600):
        need(guard_boot(m, True), f"lost at boot {boot}")
        m.call("boot_guard_mark_healthy", int(boot % 7 != 0))  # refused while motors run
        need(m.r32(STATE) == READY, "ready word lost")
    clean(m)
    need("erase-ready" not in m.flash_log, "ready page erased in normal use")
    need(m.marks()[:2] == [identity("path"), HEALTHY], "proof of the USB path lost with the old marks")
    need(m.flash_log.count("erase-marks") == 2, f"{m.flash_log.count('erase-marks')} erases")


def flash_refuses():
    """If flash cannot be written, or stays busy, the application still starts in time."""
    for busy in (False, True):
        for marks, status in (([], 2), ([COLD, WARM, WARM], 3)):
            m = machine("path", marks=[identity("path"), *marks])
            m.flash_refuses, m.flash_busy = True, busy
            m.reset()
            warm(m, FAULTED)
            began = m.time
            need(guard_boot(m, False), "did not start")
            need(m.r32(STATUS) == status, f"status {m.r32(STATUS)}")
            need(m.time - began < 3.3e6, f"took {(m.time - began) / 1e6:.1f} s, a fast watchdog fires after 3.3 s")


def boots_to_loader(m, crash):
    """Starts of a crashing image, or of one that only ever loses power, before the loader keeps the unit."""
    if crash:
        m.at("startup", undefined)
    for boot in range(40):
        if m.boot(power_loss=boot == 0 or not crash) == "loader":
            return boot
        m.run(0.2 if crash else 0.05)
        if m.r32(STATE) != READY:
            return boot
    raise AssertionError(f"still not in the loader after 40 starts, marks {[hex(w) for w in m.marks()][:12]}")


def bad_mark_words():
    """A mark word that refuses never stops the count. If nothing can be recorded, the loader it is."""
    words = {"none": (), "identity": (0,), "first mark": (1,), "second mark": (2,), "several": (0, 1, 2, 4, 7),
             "a block": range(2, 30), "a long block": range(3, 400), "almost all": range(12, 512),
             "all but the identity": range(1, 512), "all": range(512)}
    for label, bad in words.items():
        hopeless = label.startswith("all")
        for variant, crash, limit in (("path", True, CRASH_LIMIT), ("path", False, UNPROVEN_LIMIT),
                                      ("locked", False, UNPROVEN_LIMIT)):
            m = machine(variant)
            m.bad_words = bad
            count = boots_to_loader(m, crash)
            # Too few words to hold the count: the loader comes early, never late.
            expected = count if label == "a long block" and 0 < count <= limit else 0 if hopeless else limit
            need(count == expected, f"{label}, {variant}, crash {crash}: {count} starts")
            clean(m)
        m = machine("path")
        m.bad_words = bad
        for start in range(0 if hopeless else 2 * UNFINISHED_LIMIT):
            need(guard_boot(m, True), f"{label}: a healthy unit in the loader at start {start}")
            m.call("boot_guard_mark_healthy", 1)
            m.hooks_at.pop(m.names["startup"], None)
    few = machine("path")
    few.bad_words = range(5, 512)       # room for four marks: the count cannot reach eight
    need(0 < boots_to_loader(few, False) <= UNPROVEN_LIMIT, "few good words")


def erase_refused():
    """A full page that cannot be erased takes no mark, so the unit goes to the loader."""
    for history in ("full", "nearly-full"):
        m = machine("path", marks=[identity("path"), *HISTORIES[history]])
        m.erase_refuses = MARKS
        for start in range(600):
            if not guard_boot(m, True):
                break
            m.call("boot_guard_mark_healthy", 1)
        need(start < 30 and m.r32(STATE) != READY, f"{history}: {start} starts without a record")


def bad_proof_word():
    """The USB proof has the same fault: it goes to another word, or it is missing and says so."""
    for bad, recorded in (((2,), True), (range(2, 20), True), (range(2, 512), True), (range(1, 512), None)):
        m = machine("usb")
        m.bad_words = bad
        m.boot(power_loss=True)
        m.run(6.5)
        if recorded is None:
            need(m.r32(STATE) != READY, "an image that cannot be counted runs")
            continue
        need(m.marks().count(HEALTHY) == 1, f"{bad}: {m.marks()}")
        if len(bad) == 510:     # room for the proof, but not for one start after it
            need(not guard_boot(m, True) and m.r32(STATE) != READY, "a start without a record runs")
            continue
        for start in range(2 * UNPROVEN_LIMIT):
            need(guard_boot(m, True), f"{bad}: the proof does not count at start {start}")
    m = machine("path", marks=[identity("path")])
    m.bad_words = range(2, 512)
    need(guard_boot(m, True), "first start")
    m.call("boot_guard_mark_healthy", 0)    # motors run, so no erase and no proof
    need("erase-marks" not in m.flash_log and m.marks() == [identity("path"), COLD], "erased, or proof invented")
    need(not guard_boot(m, True) and m.r32(STATE) != READY, "a start without a record runs")


def refused_loader_entry():
    """request_loader() returns Loader_Refusal::FLASH when flash refuses, and the board runs on."""
    m = machine("path")
    m.boot(power_loss=True)
    need(m.run(1.0) is None, "not running")
    m.flash_refuses = True
    m.put("test_update_request", 1)
    need(m.run(1.0) is None, f"a refused request ends in a {m.reset_cause} reset")
    need(m.get("test_update_answer") == 3 and not m.uc.reg_read(UC_ARM_REG_PRIMASK), "interrupts stay masked")
    m.flash_refuses = False
    m.put("test_update_request", 1)
    need(m.run(1.0) == "software" and m.r32(STATE) != READY, "a later request is refused too")


def guard_details():
    """Small rules of the guard that no longer history covers."""
    m = machine("path")                     # the loader's page cannot be erased, but overwritten
    need(guard_boot(m, True), "no start")
    m.erase_refuses = STATE
    m.hooks_at.clear()
    m.run(1.0)
    m.put("test_update_request", 1)
    need(m.run(1.0) == "software" and m.r32(STATE) == 0, "the ready word was not overwritten")
    need(m.r32(RETAINED) != COOKIE, "the next image would take this entry for a crash")

    m = machine("path", marks=[identity("path"), COLD])     # a watchdog bit that the loader left
    m.reset(False)
    warm(m)
    m.flags = 1 << 29
    m.handoff()
    done = []
    m.at("startup", lambda x: (done.append(1), x.uc.emu_stop()))
    m.run(2, until=lambda _: done)
    need(m.marks()[-1] == WARM, "a watchdog reset was not recorded as a crash")

    marks = [identity("path"), *HISTORIES["nearly-full"]]
    for allowed in (0, 1):
        m = machine("path", marks=marks + [COLD, HEALTHY] * 3)
        need(guard_boot(m, True), "no start")
        m.call("boot_guard_mark_healthy", allowed)
        need(("erase-marks" in m.flash_log) == bool(allowed), f"erase with motors {'off' if allowed else 'on'}")

    m = machine("path", marks=[identity("path"), *HISTORIES["full"]])
    need(guard_boot(m, True) and m.marks() == [identity("path"), HEALTHY, COLD, COLD],
         f"a full page lost the proof or the count: {m.marks()[:5]}")
    m = machine("path", marks=[identity("path")] + [COLD, HEALTHY] * 254 + [COLD, WARM, WARM])
    m.reset()
    warm(m, FAULTED)
    need(not guard_boot(m, False), "a full page lost the crashes")


def guard_minimal():
    """What runs before the boot is recorded, on every state the loader can leave."""
    names = files("path")[1]
    listing = subprocess.run([ARM + "objdump", "-d", BUILD / (PREFIX + "path") / "app.elf"], capture_output=True,
                             text=True, check=True).stdout
    text = {int(a, 16): t.strip() for a, t in re.findall(r"^ ([0-9a-f]+):\t[0-9a-f ]+\t(.*)$", listing, re.M)}
    allowed = (range(names["_stack_top"] - 0x100, names["_stack_top"] + 16), range(RETAINED, RETAINED + 12), range(STATE, STATE + 4),
               range(MARKS, MARKS + 2048), range(APP, APP + 0x1000), range(0x40021024, 0x40021028),
               range(0x40022004, 0x40022018))
    risky, ran = {}, set()
    states = 0
    for crystal in (True, False):
        for cause in (None, "software", "watchdog"):
            for history in ("new", "healthy", "one-dip"):
                m = machine("path", loader=True, marks=[identity("path"), *HISTORIES[history]])
                m.crystal = crystal
                m.reset(power_loss=True)
                warm(m)
                m.reset_cause = cause
                need(m.boot(loader=True, power_loss=cause is None) == "application", "loader")
                before, seen = len(m.marks()), []

                def access(u, kind, address, size, value, _):
                    if not m.flash_log:
                        pc = u.reg_read(UC_ARM_REG_PC) & ~1
                        risky[pc] = text.get(pc, "?")
                        if not any(address in area and address + size - 1 in area for area in allowed):
                            seen.append((hex(pc), text.get(pc), hex(address)))
                m.uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, access)
                m.uc.hook_add(UC_HOOK_CODE, lambda u, pc, n, _: ran.add(pc) if not m.flash_log else None)
                done = []
                m.at("startup", lambda x: (done.append(1), x.uc.emu_stop()))
                m.run(2, until=lambda _: done)
                need(done and len(m.marks()) == before + 1, f"not recorded: {crystal} {cause} {history}")
                need(m.marks()[-1] == (WARM if cause == "watchdog" else COLD), f"mark for {cause}")
                need(not seen, f"unexpected access before the record: {seen[:3]}")
                states += 1
                clean(m)
    guard = re.search(r"^ *\d+ \.guard +(\w+) +(\w+)", subprocess.run(
        [ARM + "objdump", "-h", BUILD / (PREFIX + "path") / "app.elf"], capture_output=True, text=True, check=True).stdout, re.M)
    start, size = int(guard[2], 16), int(guard[1], 16)
    need(all(start <= pc < start + size for pc in ran), "code outside the guard section runs before the record")
    # Each is a chance to fail uncounted. All are in the guard and touch only what is allowed above.
    need(len(ran) <= 180, f"{len(ran)} instructions before the record")
    need(not any(text[pc].startswith(("v", "svc", "bkpt", "udf")) for pc in ran), "unexpected instruction")
    (BUILD / "guard-risk.txt").write_text("".join(f"{a:08x}  {t}\n" for a, t in sorted(risky.items())))
    return f"{states} states, {len(ran)} distinct instructions, {len(risky)} touch memory (guard-risk.txt)"


# Faults, stalls and watchdog

def active(variant="unlocked", demand=(2.0, -1.5, 1.0), loader=False):
    """A bench build with its gate opened and motors commanded."""
    m = machine(variant, loader)
    m.boot(loader=loader, power_loss=True)
    need(m.run(1.3) is None, f"reset while starting: {m.reset_cause}")
    need(m.motors() == "released", "motors connected before the gate opened")
    m.put("motor_bench_permits", 15)
    for i, volts in enumerate(demand):
        m.put("motor_bench_demand_v", volts, i)
    request(m)
    need(m.motors() == "driven", f"gate did not open, trips {m.get('motor_trip_reasons'):#x}")
    return m


def request(m):
    m.put("motor_bench_request", 0)
    m.run(0.01)
    m.put("motor_bench_deadline", m.get("ticks") + 4000)
    m.put("motor_bench_request", 1)
    m.run(0.01)


def each_forked(m, actions):
    """Run each action on a private copy of a warmed-up machine."""
    for label, action in actions:
        sys.stderr.flush()
        pid = os.fork()
        if pid == 0:
            code = 1
            try:
                action(m)
                clean(m)
                code = 0
            except BaseException:
                print(f"at {label}\n{traceback.format_exc(limit=-3)}", file=sys.stderr, flush=True)
            finally:
                os._exit(code)
        need(os.waitpid(pid, 0)[1] == 0, f"failed: {label}")
    return f"{len(actions)} injections"


def faulted(m, cause, seconds=0.5):
    need(m.run(seconds) == "software", f"reset cause {m.reset_cause}")
    need(m.motors() in ("off", "released"), f"motors {m.motors()} at reset")
    need(m.heater_on() == 0, "heater on at reset")
    need(m.r32(FAULT) == cause, f"recorded cause {m.r32(FAULT):#x}")
    check = 0x4641554C
    for i in range(12):
        check ^= m.r32(FAULT + 4 * i)
    need(check == 0, "fault record checksum")
    need(m.r32(FAULT_COUNT) == 1, "fault count")


def injected_faults():
    """Every vector except the three in use, with motors commanded and heater on."""
    m = active()
    need(m.heater_on() > 0, "heater not running")

    def vector(number):
        return lambda x: (x.raise_exception(number), faulted(x, number))

    def at(place, how):
        return lambda x: (x.at(place, how), faulted(x, 3))

    actions = [(f"vector {v}", vector(v)) for v in range(2, 128) if v not in (14, 15, 30)]
    for place in ("control_irq", "tick_irq", "spi_dma_irq", "uarts_poll", "commutate"):
        actions += [(f"undefined in {place}", at(place, undefined)), (f"wild read in {place}", at(place, wild_read))]
    actions.append(("stack", lambda x: (x.w32(x.names["_stack_limit"], 0), faulted(x, 0x1004))))
    return each_forked(m, actions)


def stalls():
    """Anything that stops control, sensors or the main loop turns the motors off fast."""
    def stall(place, cause, limit_ms):
        def run(x):
            x.at(place, hang)
            began = x.time
            faulted(x, cause)
            need(x.time - began < limit_ms * 1000, f"took {(x.time - began) / 1000} ms")
        return run

    def bus(x):
        x.spi_hang = True
        began = x.time
        x.run(0.1, until=lambda y: y.motors() == "off")
        need(x.motors() == "off" and x.time - began < 1000, f"{x.motors()} after {x.time - began} us")
        x.spi_hang = False
        x.run(0.02)
        need(x.motors() == "off", "restarted by itself after a bus timeout")
        request(x)
        need(x.motors() == "driven", "no restart on a new request")
        x.spi_hang = True
        faulted(x, 0x1003)

    def masked(register, value, expected, limit_ms):
        def run(x):
            x.uc.reg_write(register, value)
            hang(x)
            began = x.time
            need(x.run(3) == expected, f"reset cause {x.reset_cause}")
            need(x.time - began < limit_ms * 1000, f"took {(x.time - began) / 1000:.1f} ms")
            need(expected == "watchdog" or x.motors() == "off", "motors not off")
        return run

    return each_forked(active(), [
        ("control loop", stall("motor_tick", 0x1001, 3)),
        ("main loop", stall("uarts_poll", 0x1002, 80)),
        ("sensor interrupt", stall("spi_dma_irq", 0x1001, 3)),
        ("sensor bus", bus),
        ("the widest mask the firmware uses", masked(UC_ARM_REG_BASEPRI, 0x40, "software", 3)),
        ("all interrupts masked", masked(UC_ARM_REG_PRIMASK, 1, "watchdog", 130))])


def masked_sections():
    """Running code masks the tick only for the writes of a motor update or stop, and briefly."""
    listing = subprocess.run([ARM + "objdump", "-dC", BUILD / (PREFIX + "unlocked") / "app.elf"], capture_output=True,
                             text=True, check=True).stdout
    found, function = set(), ""
    for line in listing.splitlines():
        if line.endswith(">:"):
            function = line.split("<")[1].replace("(anonymous namespace)::", "").split("(")[0].split("::")[-1].rstrip(">:")
        elif re.search(r"cpsid|msr\s+(PRIMASK|FAULTMASK)", line):
            found.add(function)
    need(found <= {"reset_handler", "fault_entry", "fault_raise", "fault_common", "enter_loader",
                   "motor_commit", "motor_off"}, f"masked in {found}")
    m = active()
    section = {"now": 0, "longest": 0}
    tick_held = {"now": 0, "longest": 0}

    def code(u, pc, size, _):
        section["now"] = section["now"] + 1 if u.reg_read(UC_ARM_REG_BASEPRI) else 0
        section["longest"] = max(section.values())
        tick_held["now"] = tick_held["now"] + 1 if u.reg_read(UC_ARM_REG_PRIMASK) & 1 else 0
        tick_held["longest"] = max(tick_held.values())
    m.uc.hook_add(UC_HOOK_CODE, code)
    need(m.run(0.05) is None, "reset")
    need(0 < section["longest"] < 400, f"{section['longest']} instructions")
    need(0 < tick_held["longest"] < 60, f"tick held back for {tick_held['longest']} instructions")
    return f"longest section {section['longest']} instructions, {tick_held['longest']} with the tick held back"


def watchdog_alone():
    """With the fast stall checks out of reach the watchdog still catches each stall."""
    m = machine("path")
    m.boot(power_loss=True)
    need(m.run(1.0) is None and m.feeds, "not running")

    def starve(name):
        def run(x):
            x.at("tick_irq", lambda y: [y.put(n, 0) for n in
                                        ("control_quiet_us", "main_quiet_us", "sensor_quiet_us")])
            if name == "sensors":
                x.spi_hang = True
            else:
                x.at({"control": "motor_tick", "main": "uarts_poll"}[name], hang)
            began = x.time
            need(x.run(3) == "watchdog" and x.time - began < 0.2e6, f"{x.reset_cause} {x.time - began}")
        return run
    return each_forked(m, [(n, starve(n)) for n in ("sensors", "control", "main")])


# Heater and sensors

def heater_overrun():
    """Over-temperature, frozen, missing and hung sensors all end with the heater off."""
    m = machine("path")
    m.boot(power_loss=True)
    seen = []
    m.at("sensors_init", lambda x: seen.append(x.heater_on()))
    need(m.run(1.0) is None and m.heater_on() == 1200, f"heater {m.heater_on()} at 30 degC")
    need(seen == [0], "heater on during startup")

    def hot(x):
        x.temperature = 62.5
        x.run(0.1)
        need(x.heater_on() == 0 and not x.get("killed") & 0xFF, "regulation")
        x.temperature = 63.5
        x.run(0.1)
        x.temperature = 20.0
        x.run(0.5)
        need(x.heater_on() == 0, "cut-off did not latch")

    def ramp(x):
        for t in range(30, 90, 5):
            x.temperature = float(t)
            x.run(0.05)
            need(t < 55 or x.heater_on() < 1200, f"full power at {t}")
            need(t < 64 or x.heater_on() == 0, f"on at {t}")

    def frozen(x):
        x.imu_noise = False
        x.run(0.9)
        need(x.heater_on() == 1200, "cut too early")
        x.run(0.3)
        need(x.heater_on() == 0, "frozen reading ignored")

    def stuck(x):
        x.at("uarts_poll", hang)
        need(x.run(0.4) == "software" and x.heater_on() == 0, "main loop hang")

    return each_forked(m, [("hot", hot), ("ramp", ramp), ("frozen", frozen), ("stuck", stuck)])


def heater_default_off():
    """Without the build option the heater pin is held low and never becomes a PWM output."""
    for variant, on in (("locked", 0), ("heater", 1200)):
        m = machine(variant)
        m.boot(power_loss=True)
        need(m.run(1.5) is None and len(m.feeds) > 20, "reset")
        need(m.heater_on() == on, f"{variant}: heater {m.heater_on()}")
        need(on or m.pin("B", 6) == (3, 0) and not m.r32(0x40000800) & 1, "pin or timer state")
        clean(m)


def imu_faults():
    """No IMU or no valid record keeps the heater off and the unit alive. A sensor that
    drops its power setting is switched on again, and its data is refused until then."""
    for imu, records in (({0x75: 0xFF}, None), ({0x75: 0x3D}, b"\0" * 0x2000), ({0x75: 0x3D}, b"\xff" * 0x2000)):
        m = machine("path", records=records)
        m.imu = dict(imu)
        m.boot(power_loss=True)
        for _ in range(15):
            need(m.run(0.1) is None and m.heater_on() == 0, "heater on without valid data")
        need(len(m.feeds) > 20, "not running")
        clean(m)
    m = machine("path")
    m.boot(power_loss=True)
    need(m.run(1.0) is None and m.imu[0x4E] == 0x0F, "setup")

    def valid():
        return m.uc.mem_read(m.call("sensors_latest") + 32, 1)[0]
    m.imu[0x4E] = 0
    state = m.uc.context_save()
    m.run(0.0003)
    state = m.uc.context_save()
    need(not valid(), "data used from a sensor that is off")
    m.uc.context_restore(state)
    m.run(0.002)
    need(m.imu[0x4E] == 0x0F, "not repaired")
    need(valid(), "not valid after the repair")
    clean(m)


def no_crystal():
    """Without the crystal the board stays alive on 8 MHz with heater and motors inhibited."""
    for variant in ("path", "unlocked"):
        m = machine(variant)
        m.crystal = False
        m.boot(power_loss=True)
        need(m.run(1.0) is None, "reset")
        if variant == "unlocked":
            m.put("motor_bench_permits", 15)
            request(m)
            need(m.get("motor_trip_reasons") & 2, "clock not among the trips")
        need(m.run(0.5) is None and len(m.feeds) > 20, "not running")
        need(m.motors() != "driven" and m.heater_on() == 0, "outputs active")
        need(m.r32(0x40004808) == 69 and m.r32(0x40005008) == 35, "baud divisors")
        clean(m)


def serial_and_adc():
    m = machine("path")
    m.boot(power_loss=True)
    need(m.run(1.0) is None, "reset")
    need(m.r32(0x40004808) in (312, 313) and m.r32(0x40005008) in (156, 157), "baud divisors")
    data = bytes(range(256)) * 3
    buffer = 0x2000E000
    for index, port in ((0, 3), (1, 5)):
        m.receive(port, data)
        need(m.call("uart_read", index, buffer, 2000) == len(data), "receive length")
        need(bytes(m.uc.mem_read(buffer, len(data))) == data, "receive data")
        need(m.call("uart_write", index, buffer, len(data)) == len(data), "transmit refused")
        need(m.call("uart_write", index, buffer, 300) == 0, "overfull queue accepted data")
        for _ in range(8):
            m.call("uarts_poll")
        need(data in m.transmitted[port], "transmit data")
        m.time += 400000  # longer than a whole receive ring
        m.next_tick = None
        m.uc.mem_write(m.names["base_us"], struct.pack("<Q", int(m.time)))
        m.receive(port, data)
        m.call("uarts_poll")
        need(m.call("uart_read", index, buffer, 2000) == 0, "data after a gap was not dropped")
        counters = struct.unpack("<3I", m.uc.mem_read(m.call("uart_counters", index), 12))
        need(counters[1:] == (1, 0) and counters[0] >= 1, f"counters {counters}")
    frame = m.call("adc_latest")
    raw = struct.unpack("<10H", m.uc.mem_read(frame + 8, 20))
    volts, = struct.unpack("<f", m.uc.mem_read(frame + 28, 4))
    need(raw == (2048,) * 9 + (1400,) and abs(volts - 1400 * 3.3 / 4096 * 11) < 0.01, f"{raw} {volts}")
    need(m.call("record_read", 1, 0x30, buffer, 5) & 0xFF == 0, "record read past its end")
    need(m.call("record_read", 1, 0x30, buffer, 4) & 0xFF == 1, "record read")
    clean(m)


def image_contract():
    """Marker, vectors, size, and no motor code in the default build."""
    app, names = files("locked")
    need(app[0x200:0x202] == b"\x2e\x73" and 516 <= len(app) <= 0x7A000, "marker or size")
    stack, *vectors = struct.unpack("<128I", app[:0x200])
    need(stack == names["_stack_top"], "stack")
    need(vectors[0] == names["reset_handler"] | 1, "reset vector")
    need(all(v & 1 and APP <= v < APP + len(app) for v in vectors), "vector outside image")
    need(names["_image_end"] == APP + len(app), "image end")
    banned = [n for n in names if n in ("commutate", "motor_write_compares", "connect_pins", "timer_setup")
              or n.startswith("motor_bench")]
    need(not banned, f"motor code in the locked build: {banned}")
    need(struct.pack("<I", 0x40000400) not in app, "locked build refers to TIM3")
    for variant in ("path", "unlocked", "bench", "flightrules", "sleep"):
        need(files(variant)[0][0x200:0x202] == b"\0\0", f"{variant} build is installable")
    flash_users = sorted(p.name for p in (SOURCE / "boards/siyi_a8").glob("*.cpp") if "FLASH_CTRL" in p.read_text())
    need(flash_users == ["boot_guard.cpp", "settings_flash.cpp"], f"flash writers {flash_users}")
    return f"{len(app)} bytes"


def image_end():
    """One limit for the linker, the firmware, the package maker and the installer. An image that
    ends at it passes each of them, and one byte more is refused by each."""
    sys.path.insert(0, str(SOURCE / "tools"))
    import a8_loader_protocol as proto
    import a8_package
    import a8_update as up
    from a8_sim_unit import replacement
    need(proto.IMAGE_END == SETTINGS and SETTINGS + 0x1000 == MARKS, "limit")
    for variant in VARIANTS:
        need(files(variant)[1]["IMAGE_END"] == SETTINGS, f"{variant} is linked with another limit")
    for path in [*(SOURCE / "boards/siyi_a8").glob("*.*"), *(SOURCE / "tools").glob("*.py")]:
        code = re.sub(r"(?s)/\*.*?\*/|//[^\n]*|#[^\n]*", "", path.read_text()) if path.suffix != ".md" else ""
        need(len(re.findall("(?i)0x0*807c000", code)) == (path.name == "a8_loader_protocol.py"), f"{path.name} has its own limit")

    folder = BUILD / f"image-end-{os.getpid()}"
    try:
        shutil.copytree(BUILD / "locked", folder)
        real = files("locked")[1]["_image_end"]
        for limit in (real, real - 1):
            for name in ("app.elf", "app.bin"):
                (folder / name).unlink(missing_ok=True)
            made = subprocess.run(["make", "-s", "-f", str(SOURCE / "boards/siyi_a8/build.mk"), f"SRC={SOURCE}", f"CORE={SOURCE}",
                                   f"OUT={folder}", f"DEFINES={VARIANTS['locked']}", f"LINK_IMAGE_END={limit:#x}"],
                                  cwd=ROOT, capture_output=True, text=True)
            need((made.returncode == 0) == (limit == real), f"linker at {limit - real}: {made.stderr[-300:]}")
            need(limit == real or "the image reaches its saved settings" in made.stderr, made.stderr[-300:])

        size = proto.IMAGE_END - proto.APP_LINK_ADDR
        up.load_package(a8_package.make(replacement(size=size), str(folder / "fits")))
        try:
            a8_package.make(replacement(size=size + 1), str(folder / "long"))
            raise AssertionError("the package maker takes one byte too many")
        except SystemExit as error:
            need("1 bytes too long" in str(error), error)
        proto.IMAGE_END += 1  # a package from another maker
        try:
            long = a8_package.make(replacement(size=size + 1), str(folder / "long"))
        finally:
            proto.IMAGE_END -= 1
        try:
            up.load_package(long)
            raise AssertionError("the installer takes one byte too many")
        except up.Refused as error:
            need("settings" in str(error), error)
    finally:
        shutil.rmtree(folder, ignore_errors=True)
    return f"{real - APP} of {size} bytes used"


# Motor drive

def stock_machine():
    """The captured application after its own section initializers, outputs enabled."""
    dump = DUMP.read_bytes()
    m = Machine(dump, {"delay_us": 0x080037F0, "main_loop": APP})
    m._wfi_cache = []
    m.reset()
    for table in (0x415A8, 0x415B8):
        source, target, size, function = struct.unpack_from("<4I", dump, table)
        m.call(function, source, target, size)
    m.uc.mem_write(0x20001C08, b"\1")
    return m


def motor_config():
    """Timer and GPIO registers match the state left by the stock initializers."""
    stock = stock_machine()
    for function in (0x0801E1E8, 0x0801232C, 0x0801E860):
        stock.call(function)
    m = active()
    for base in (0x40000000, 0x40000400, 0x40000800):
        for offset in (0, 4, 8, 0xC, 0x18, 0x1C, 0x20, 0x28, 0x2C):
            a, b = stock.r32(base + offset), m.r32(base + offset)
            need(a == b, f"timer {base + offset:#x}: stock {a:#x}, port {b:#x}")
    need(stock.r32(0x40000440) == m.r32(0x40000440) == 9, "PC9 compare")
    for port, pin in [(p, n) for _, p, n in PHASES] + [("A", 9), ("C", 9)]:
        need(stock.pin(port, pin)[0] == m.pin(port, pin)[0], f"P{port}{pin} mode")
    need(m.pin("A", 9) == stock.pin("A", 9) == (3, 1), "NSLEEP")
    a, b = stock.r32(0x40010004), m.r32(0x40010004)
    need(a ^ b == 0x0D000000, f"AFIO stock {a:#x}, port {b:#x}")  # bits 24, 26 and 27, see motor.cpp
    writes = []
    again = stock_machine()
    again.uc.hook_add(UC_HOOK_MEM_WRITE, lambda u, t, at, n, v, d: writes.append(v & FF), begin=0x40010004,
                      end=0x40010007)
    for function in (0x08011DA8, 0x0801E1E8, 0x0801232C):
        again.call(function)
    need(0x02000000 in writes and writes[-1] == 0x0F000C00, f"stock AFIO writes {[hex(w) for w in writes]}")
    return f"intended differences: start compare 600 for 36, AFIO {b:#x} for {a:#x}"


DEMANDS = sorted({i / 2 for i in range(-20, 21)} | {
    s * v for s in (1, -1) for v in (5.04, 5.0402675, 5.0402679443359375, 5.0402684, 5.05, 4.9999995, 0.001,
                                     1e-6, 0.0375, 1.2345, 3.3333333, 9.999)})
SPLIT = 10


def motor_equal(part):
    """Original 0x0800E0F8 against this driver: every count, all axes, exact compares."""
    stock = stock_machine()
    m = active("bench")
    m.next_tick = None
    frame = 0x2000E000
    compared = 0
    for demand in DEMANDS[part::SPLIT]:
        for axis, word in enumerate((0x20001C14, 0x20001C10, 0x20001C0C)):
            stock.uc.mem_write(word, struct.pack("<f", demand))
            m.put("motor_bench_demand_v", float(demand), axis)
        for count in range(4096):
            raw = struct.pack("<3H", count, count + 1365 & 4095, count + 2730 & 4095)
            stock.uc.mem_write(0x20002770, raw)
            stock.compare_log.clear()
            stock.call(0x0800E0F8)
            m.uc.mem_write(frame + 8, raw + b"\1\1\1")
            m.compare_log.clear()
            m.call("motor_tick", frame, 1)
            a, b = [x[1:] for x in stock.compare_log], [x[1:] for x in m.compare_log]
            need(len(b) == 9, f"{len(b)} writes, trips {m.get('motor_trip_reasons'):#x}")
            need(a == b, f"demand {demand} count {count}: stock {a}, port {b}")
            need([m.r32(c) & 0xFFFF for c in COMPARES] == [x[1] for x in b], "register contents")
            compared += 9
    return f"{compared} compares identical in value, order and width"


def motor_one_writer():
    """Exactly one function writes motor compares, through start, drive, stop and fault."""
    m = active()
    m.put("motor_bench_request", 0)
    m.run(0.01)
    need(m.motors() == "off", "stop")
    request(m)
    need(m.motors() == "driven", "restart")
    m.raise_exception(5)
    need(m.run(0.1) == "software", "fault")
    table = subprocess.run([ARM + "nm", "-CS", BUILD / (PREFIX + "unlocked") / "app.elf"], capture_output=True,
                           text=True, check=True).stdout
    size = int(next(x.split()[1] for x in table.splitlines() if "motor_write_compares" in x), 16)
    start = m.names["motor_write_compares"]
    writers = {pc for pc, *_ in m.compare_log}
    need(writers and all(start <= pc < start + size for pc in writers), f"writers {[hex(w) for w in writers]}")
    clean(m)


def motor_trips():
    """Each inhibit stops the motors, holds them off, and needs a new request."""
    def trip(reason, change, undo=None, seconds=0.4):
        def run(x):
            change(x)
            x.run(seconds)
            need(x.motors() == "off", f"motors {x.motors()}")
            need(x.get("motor_trip_reasons") & reason, f"reasons {x.get('motor_trip_reasons'):#x}")
            if undo:
                undo(x)
                x.run(0.4)
                need(x.motors() == "off", "restarted without a request")
                request(x)
                need(x.motors() == "driven", f"no restart, {x.get('motor_trip_reasons'):#x}")
        return run

    def adc(bank, channel, value):
        return lambda x: x.adc.__setitem__((bank, channel), value)

    def encoders(value):
        return lambda x: setattr(x, "encoders", value)
    good = [1000, 1200, 1400]
    def update(x):
        x.put("test_update_request", 1)
        need(x.run(0.05) is None and x.motors() == "driven", "loader request accepted while driving")
        need(x.get("test_update_answer") == 2, "no refusal")
        x.put("motor_bench_request", 0)
        x.run(0.01)
        x.put("test_update_request", 1)
        need(x.run(0.5) == "software" and x.r32(STATE) == FF, "refused with motors off")


    def low_supply(x):
        adc(2, 13, 1127)(x)
        need(x.run(0.9) is None and x.motors() == "driven", f"{x.motors()}, {x.get('motor_trip_reasons'):#x}")

    def spread(x):
        c = [x.r32(a) & 0xFFFF for a in COMPARES]
        return max(max(c[i:i + 3]) - min(c[i:i + 3]) for i in (0, 3, 6))

    def current(code, limited):
        """Stock: 10 s in 30 s at the limit reduce every axis to 2 V, and nothing goes off."""
        def run(x):
            x.put("motor_bench_deadline", x.get("ticks") + 400000)
            for axis in range(3):
                x.put("motor_bench_demand_v", 4.0, axis)
            x.run(0.05)
            full = spread(x)
            adc(1, 7, code)(x)
            x.run(9.9)
            need(x.motors() == "driven" and spread(x) == full, f"reduced too early, {spread(x)} of {full}")
            x.run(0.3)
            need(x.motors() == "driven" and x.reset_cause is None, x.motors())
            need(abs(spread(x) / full - (0.5 if limited else 1)) < 0.02, f"{spread(x)} of {full}")
            if limited:
                need(x.status()[0] == 2, "not reported")
                adc(1, 7, 0x800)(x)
                x.put("current_checks", 29990)
                x.run(0.05)
                need(spread(x) == full, "still reduced after a good window")
        return run

    return each_forked(active(), [
        ("loader request", update),
        ("supply 9.99 V, as stock", low_supply),
        ("supply zero", trip(16, adc(2, 13, 0), adc(2, 13, 1400))),
        ("supply saturated", trip(16, adc(2, 13, 4095), adc(2, 13, 1400))),
        ("supply readings stop", trip(16, lambda x: setattr(x, "adc_hang", True))),
        ("current", current(2823, True)), ("current below the limit", current(2822, False)),
        ("encoder line low", trip(8, encoders([0, 0, 0]), encoders(good))),
        ("encoder line high", trip(8, encoders(None), encoders(good))),
        ("not a number", trip(64, lambda x: x.put("motor_bench_demand_v", float("nan"), 1),
                              lambda x: x.put("motor_bench_demand_v", 1.0, 1))),
        ("demand over 10 V", trip(64, lambda x: x.put("motor_bench_demand_v", 10.5, 2))),
        ("permit withdrawn", trip(1, lambda x: x.put("motor_bench_permits", 7),
                                  lambda x: x.put("motor_bench_permits", 15))),
        ("demand expired", trip(128, lambda x: None, None, 1.1))])


LIMITS = Path(os.environ.get("A8_LIMITS", Path.home() / "gimble-re-control/firmware/evidence/motor-hardware/limits.json"))


def stock_limits():
    """Our motor limits are stock's, as its evidence has them. Only a bench differs, by half the time under load."""
    if not LIMITS.is_file():
        raise Blocked(f"no {LIMITS}")
    stock = json.loads(LIMITS.read_text())["limits"]
    board = CHECKED / "boards/siyi_a8"
    lines = [line for line in (board / "limits.h").read_text().split("namespace Stock {")[1].split("}")[0].splitlines() if line]
    for line in lines:
        found = re.fullmatch(r"constexpr \w+ (\w+) = ([\d.]+)f?;\s+// (\w+) (0x\w+)", line)
        need(found, f"no source: {line}")
        name, value, key, address = found.groups()
        need(abs(float(value) - stock[key]["value"]) < 1e-6 and address.lower() == stock[key]["address"].lower(),
             f"{name} is {value}, stock {stock[key]['value']} at {stock[key]['address']}")
    vector = float(re.search(r"VECTOR_MAX = ([\d.]+)f", (CHECKED / "drivers/commutation.cpp").read_text()).group(1))
    need(vector == stock["vector_max"]["value"], f"vector {vector}")

    folder = Path(tempfile.mkdtemp(dir=BUILD))
    (folder / "print.cpp").write_text("""
#include <cstdio>
#include "boards/siyi_a8/board_profile.h"
int main()
{
    for (const auto &a : Siyi_A8::board_profile.axis) {
        printf("%.9g %.9g %.9g %.9g %.9g %u %u\\n", a.voltage_max_v, a.overspeed_rads, a.protection.degraded_demand * a.voltage_max_v,
               a.protection.startup_demand * a.voltage_max_v, a.protection.sustained_demand * a.voltage_max_v,
               unsigned(a.protection.held_max_us), unsigned(a.protection.sustained_us));
    }
}
""")
    value = lambda key: stock[key]["value"]
    for flight, share in ((0, 2), (1, 1)):
        subprocess.run(["g++", "-std=c++17", f"-DSIYI_A8_FLIGHT_RULES={flight}", "-DGIMBAL_ALGORITHM_PID_VOLTAGE", "-I", CHECKED, "-I", SOURCE,
                        "-I", board, "-o", folder / "print", folder / "print.cpp", board / "board_profile.cpp"], check=True)
        rows = subprocess.run([folder / "print"], capture_output=True, text=True, check=True).stdout.splitlines()
        want = (value("state0_output_max"), value("state0_rate_demand_max"), value("state1_output_max"), value("state2_output_max"),
                value("sustained_leak"), value("state1_stall_time") * 250, value("sustained_off_at_2V") * 1000 / share)
        for row in rows:
            need(all(abs(float(a) - b) <= 1e-6 * b for a, b in zip(row.split(), want)), f"flight {flight}: {row}, stock {want}")
        need(len(rows) == 3, rows)
    shutil.rmtree(folder)
    return f"{len(lines)} constants and both profiles"


def motor_sleep_option():
    """PA9 stays high when motors go off, unless the documented option is built."""
    for variant, level in (("unlocked", 1), ("sleep", 0)):
        m = active(variant)
        m.raise_exception(5)
        faulted(m, 5)
        need(m.pin("A", 9) == (3, level), f"{variant} PA9 {m.pin('A', 9)}")


def blocked_is_not_passed():
    """Missing prerequisites give status "blocked" and a nonzero exit, never a pass."""
    for change in ({"A8_DUMP": "/nonexistent"}, {"A8_ARM": "/nonexistent/arm-"}):
        out = subprocess.run([sys.executable, "-B", __file__, "--results", os.devnull, "loader-ignores-marks"],
                             env={**os.environ, **change}, capture_output=True, text=True)
        need(out.returncode == 2 and "BLOCKED" in out.stdout and out.stdout.splitlines()[-2].startswith("0 passed")
             and out.stdout.splitlines()[-1].startswith("Ran 0 of "),
             f"{change}: exit {out.returncode}, {out.stdout[-200:]}{out.stderr[-200:]}")
    for program in ("suite", "usb_suite", "bench_suite", "usb_review", "review"):
        out = subprocess.run([sys.executable, "-B", Path(__file__).with_name(program + ".py"), "host-logic-that-is-not-there"],
                             capture_output=True, text=True)
        need(out.returncode == 2 and "No case matches" in out.stdout, f"{program}: an unknown name passes")


def host_logic():
    binary = BUILD / f"test_drivers_{os.getpid()}"
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-o", binary,
                    SOURCE / "boards/siyi_a8/tests/test_drivers.cpp", "-I", CHECKED, CHECKED / "drivers/heater_control.cpp",
                    CHECKED / "drivers/supervisor.cpp"], check=True)
    try:
        need(subprocess.run([binary]).returncode == 0, "driver logic")
    finally:
        binary.unlink()


CASES = {f.__name__.replace("_", "-"): (f,) for f in (
    loader_ignores_marks, stack_margin, good_image_after_failures, no_usb_fallback, command_expiry, long_serial_fault,
    link_status,
    usb_build_healthy, usb_faults, service_faults, late_transfers, reset_in_flight, usb_capability, update_request, brownouts,
    bad_mark_words, erase_refused, bad_proof_word, refused_loader_entry, guard_details, guard_minimal, masked_sections,
    heater_default_off, blocked_is_not_passed, page_wear, flash_refuses, injected_faults, stalls, watchdog_alone, heater_overrun, imu_faults, no_crystal,
    serial_and_adc, image_contract, image_end, motor_config, motor_one_writer, motor_trips, stock_limits,
    motor_sleep_option, host_logic)}
CASES.update({name: (function,) for part in (whole_path, bus_cases) for name, function in part.CASES.items()})
whole_path.S = bus_cases.S = sys.modules[__name__]
for _place in ("startup", "clock_init", "sensors_init", "tick_irq", "control_irq", "uarts_poll"):
    for _how in ("crash", "hang"):
        CASES[f"early-{_how}-{_place}"] = (early_crash, _place, _how)
for _history in HISTORIES:
    for _step in ("boot", "crash-boot", "healthy"):
        CASES[f"power-cuts-{_step}-{_history}"] = (power_cuts, _history, _step)
for _name, _ports in {"external": (3,), "camera": (5,), "both": (3, 5)}.items():
    CASES[f"serial-faults-{_name}"] = (serial_faults, _ports)
for _part in range(8):
    CASES[f"dips-and-crashes-{_part}"] = (dips_and_crashes, _part, "path" if _part < 6 else "locked")
for _part in range(SPLIT):
    CASES[f"motor-equal-{_part}"] = (motor_equal, _part)

B, D = "boards/siyi_a8/", "drivers/"
OFF = "    motor_off();\n    heater_output_kill();"
PHASE_BC = "+ 4) = compares.axis[i].{};\n        reg16(FIRST[i] + 8) = compares.axis[i].{};"
# name: (check that must fail, its variant, file, original text, defect)
MUTANTS = {
    "flight-timing-not-passed-on": ("path-pause", "flightrules", B + "board_profile.cpp", "    TIMING,\n", ""),
    "flight-drives-blind": ("path-pause", "flightrules", B + "rules.h", "Gimbal::FLIGHT_LATE_MAX_US,", "1000000,"),
    "flight-resets-early": ("path-pause", "flightrules", B + "rules.h", "Gimbal::FLIGHT_PAUSE_MAX_US + 20000", "2000"),
    "slower-control": ("path-timing", "unlocked", B + "control.cpp", "    const uint32_t tick = tick_count();\n",
                       "    const uint32_t tick = tick_count();\n    for (uint32_t i = 0; i < 300; i++) {\n        __asm volatile(\"nop\");\n    }\n"),
    "old-camera-moves": ("path-old-camera", "flightrules", B + "integration.cpp", "config.camera_must_answer = true;", "config.camera_must_answer = false;"),
    "damaged-settings-used": ("path-settings-damaged", "unlocked", B + "settings_flash.cpp",
                              "if (word(p, slot, SLOT_WORDS - 1) != checksum(number, data)) {", "if (false) {"),
    "bad-word-ends-it": ("bad-mark-words", "path", B + "boot_guard.cpp", "        failed++;\n", "        return false;\n"),
    "uncounted-start-runs": ("bad-mark-words", "path", B + "boot_guard.cpp", "        enter_loader();  // a start that", "        // a start that"),
    "erase-forgets-starts": ("bad-mark-words", "path", B + "boot_guard.cpp", "for (uint32_t i = 0; ok && i <", "for (uint32_t i = 0; ok && !ok && i <"),
    "erase-forgets-proof": ("guard-details", "path", B + "boot_guard.cpp", "(!scan.proven || append(next, MARK_HEALTHY));\n    for", "(!scan.proven || next != 0);\n    for"),
    "proof-not-retried": ("bad-proof-word", "usb", B + "boot_guard.cpp", "(!ok || PAGE_WORDS", "(PAGE_WORDS"),
    "erase-while-driving": ("guard-details", "path", B + "boot_guard.cpp", "if (erase_allowed && (", "if ((erase_allowed || true) && ("),
    "entry-stays-masked": ("refused-loader-entry", "path", B + "boot_guard.cpp", "msr primask, %0", "@ %0"),
    "no-overwrite": ("guard-details", "path", B + "boot_guard.cpp", "        program(STATE_PAGE, 0, 0);\n", ""),
    "cookie-kept": ("guard-details", "path", B + "boot_guard.cpp", "        retained.cookie = 0;\n", ""),
    "watchdog-bit-ignored": ("guard-details", "path", B + "boot_guard.cpp", "causes == 0 || (causes & RESET_BY_WATCHDOG) != 0;", "causes == 0;"),
    "no-crash-limit": ("early-crash-startup", "path", B + "boot_guard.h", "CRASH_LIMIT = 3", "CRASH_LIMIT = 300"),
    "foreign-marks-count": ("good-image-after-failures", "path", B + "boot_guard.cpp",
                            "        if (!own) {\n            continue;\n        }\n", ""),
    "every-dip-counts": ("brownouts", "path", B + "boot_guard.h", "UNFINISHED_LIMIT = 32", "UNFINISHED_LIMIT = 8"),
    "fallback-weakened": ("no-usb-fallback", "locked", B + "boot_guard.h", "UNPROVEN_LIMIT = 8", "UNPROVEN_LIMIT = 32"),
    "warm-means-crash": ("dips-and-crashes-0", "path", B + "boot_guard.cpp", "kept && (", "kept && (true || "),
    "hangs-not-counted": ("dips-and-crashes-3", "path", B + "boot_guard.cpp", "|| watchdog)", "|| (watchdog && false))"),
    "boot-not-recorded": ("power-cuts-boot-healthy", "path", B + "boot_guard.cpp",
                          "if (((scan.own || append(next, identity_word())) && append(next, mark)) ||", "if (next <= PAGE_WORDS ||"),
    "count-survives-loader": ("good-image-after-failures", "path", B + "boot_guard.cpp",
                              "const bool ended = append(next, identity_word());", "const bool ended = next <= PAGE_WORDS;"),
    "loader-from-serial": ("update-request", "path", B + "integration.cpp", "link != Request_Link::USB", "link == static_cast<Request_Link>(99)"),
    "loader-while-driving": ("motor-trips", "unlocked", B + "integration.cpp", "    if (motor_active()) {", "    if (false) {"),
    "usb-fault-ignored": ("usb-faults", "usb", B + "main.cpp", "(usb_entry_alive() && usb_host_served())", "usb_host_served()"),
    "usb-fault-counts": ("usb-faults", "usb", B + "boot_guard.cpp", "            proven = true;\n", ""),
    "proof-lost": ("page-wear", "path", B + "boot_guard.cpp", "append(next, identity_word()) && append(next, MARK_HEALTHY);", "append(next, identity_word());"),
    "late-transfer-resets": ("late-transfers", "path", B + "main.cpp", "seen.disturbed = true;", "seen.main_steps = 0;"),
    "adc-not-restarted": ("service-faults", "flight", B + "adc.cpp", "usable = start_banks();  // again", "usable = false;"),
    "trusted-without-usb": ("usb-capability", "locked", B + "main.cpp", "#if SIYI_A8_USB_LOADER_ENTRY", "#if 1"),
    "link-fault-resets": ("serial-faults-camera", "flight", B + "main.cpp", "        steps |= STEP_UARTS;\n",
                          "        steps |= uart_health(PORT_CAMERA) == Link_Health::WORKING ? uint32_t{STEP_UARTS} : 0U;\n"),
    "no-slow-retry": ("long-serial-fault", "flight", D + "recovery.h", "        restarts_++;\n        return true;",
                      "        restarts_++;\n        return health_ != Link_Health::FAILED;"),
    "link-not-restarted": ("serial-faults-camera", "flight", B + "uart.cpp", "            start(i);  // again\n", ""),
    "tick-masked": ("masked-sections", "unlocked", B + "main.cpp", "const uint32_t mask = mask_shared();",
                    "const uint32_t mask = mask_shared();\n    __asm volatile(\"cpsid i\\n cpsie i\");"),
    "slow-watchdog": ("stalls", "unlocked", B + "main.cpp", "    watchdog_tighten();\n", ""),
    "heater-by-default": ("heater-default-off", "locked", B + "board.h", "#define SIYI_A8_HEATER 0", "#define SIYI_A8_HEATER 1"),
    "fault-keeps-vector": ("injected-faults", "unlocked", B + "startup.cpp", OFF, "    heater_output_kill();"),
    "fault-keeps-heater": ("injected-faults", "unlocked", B + "startup.cpp", OFF, "    motor_off();"),
    "fault-loops": ("injected-faults", "unlocked", B + "startup.cpp", "    reg32(SCB_AIRCR) = AIRCR_RESET;", ""),
    "bus-timeout-ignored": ("stalls", "unlocked", B + "main.cpp", "            motor_frame_lost();\n", ""),
    "no-stall-check": ("stalls", "unlocked", B + "rules.h", "1000, 2000, true", "1000, 900000000, true"),
    "always-feed": ("watchdog-alone", "path", B + "main.cpp", "if (verdict.feed)", "if (true)"),
    "stock-heater-cut-off": ("heater-overrun", "path", D + "heater_control.cpp",
                             "degc < limits_.absolute_degc &&\n                  degc < limits_.setpoint_degc + limits_.over_setpoint_degc",
                             "degc < limits_.setpoint_degc * 100.0f + 10.0f"),
    "heater-ignores-frozen": ("host-logic", "path", D + "heater_control.cpp",
                              "now_us - changed_us_ <= limits_.unchanged_us", "true"),
    "limit-raised": ("stock-limits", "locked", B + "limits.h", "OUTPUT_MAX_V = 5.0f", "OUTPUT_MAX_V = 5.04f"),
    "flight-times-halved": ("stock-limits", "locked", B + "limits.h", "Timing_Rule::BENCH ? 2 : 1", "Timing_Rule::BENCH ? 2 : 2"),
    "start-demand-raised": ("stock-limits", "locked", B + "board_profile.cpp", "FIRST_DEMAND = START_V / OUTPUT_MAX_V", "FIRST_DEMAND = 0.5f"),
    "current-not-limited": ("motor-trips", "unlocked", B + "motor.cpp", "current_limited = true;", "current_limited = false;"),
    "no-supply-check": ("motor-trips", "unlocked", B + "motor.cpp", "trips |= TRIP_SUPPLY;", ""),
    "pwm-mode-1": ("motor-config", "unlocked", B + "motor.cpp", "timer_setup(TIM3, 0, 0x7878", "timer_setup(TIM3, 0, 0x6868"),
    "swapped-phase": ("motor-equal-0", "bench", B + "motor.cpp", PHASE_BC.format("b", "c"), PHASE_BC.format("c", "b")),
    "rounded-compare": ("motor-equal-0", "bench", D + "commutation.cpp", "four_counts / 4.0f)", "four_counts / 4.0f + 0.5f)"),
    "axis-order": ("path-levels-and-points", "unlocked", B + "control.cpp", "{ENCODER_ROLL, ENCODER_PITCH, ENCODER_YAW}", "{ENCODER_PITCH, ENCODER_ROLL, ENCODER_YAW}"),
    "voltage-sign": ("path-levels-and-points", "unlocked", B + "control.cpp", "Pointing::q_voltage(i, output.axis[i].voltage_v)", "-Pointing::q_voltage(i, output.axis[i].voltage_v)"),
    "small-stack": ("path-levels-and-points", "unlocked", B + "siyi_a8.ld", "_stack_size = 0x4000", "_stack_size = 0x2800"),
    "disarm-after-step": ("path-disarm", "unlocked", B + "control.cpp", "    if (disarm_wanted) {\n        pointing.disarm();\n", "    if (disarm_wanted) {\n"),
    "disarm-not-at-once": ("path-disarm", "unlocked", B + "integration.cpp", "        control_disarm();\n", ""),
    "overrun-not-counted": ("path-overrun", "unlocked", B + "main.cpp", "        overruns = overruns + 1;\n", ""),
    "late-control-drives-on": ("path-overrun", "unlocked", B + "rules.h", "1000, 2000, true", "1000000, 2000, true"),
    "demand-torn": ("path-shared-data", "unlocked", B + "motor.cpp", "    const uint32_t mask = mask_shared();\n    latest = demand;", "    const uint32_t mask = hold_control();\n    latest = demand;"),
    "hold-too-weak": ("path-shared-data", "unlocked", B + "board.h", "\"r\"(CONTROL_PRIORITY)", "\"r\"(0xC0)"),
    "frame-torn": ("path-shared-data", "unlocked", B + "main.cpp", "const uint32_t mask = mask_shared();", "const uint32_t mask = hold_control();"),
    "save-while-driving": ("path-settings", "unlocked", B + "control.cpp", "    reserved = idle;\n    return idle;", "    reserved = idle;\n    return true;"),
    "save-not-verified": ("path-settings-power-cuts", "unlocked", B + "settings_flash.cpp", "!= checksum(number, data)", "== 0xFFFFFFFF"),
    "settings-overwrite": ("path-settings-power-cuts", "unlocked", B + "settings_flash.cpp", "    next_slot = first_free(page);\n    if (!worn", "    next_slot = newest_number;\n    if (!worn"),
    "link-health-lost": ("path-reports", "path", B + "integration.cpp", "link_health(board.external_link)", "link_health(board.usb)"),
    "boot-id-constant": ("path-reports", "path", B + "integration.cpp", "    config.boot_id = boot_id();", "    config.boot_id = boot_id() & 0;"),
    "bench-rides-through": ("path-rules", "unlocked", B + "rules.h", '{"bench", 0, 200000', '{"bench", 1, 200000'),
    "bench-without-readings": ("path-rules", "unlocked", B + "rules.h", '{"bench", 0, 200000', '{"bench", 0, UINT32_MAX'),
    "bench-rules-in-flight": ("path-rules", "flightrules", B + "rules.h", "TIMING == Gimbal::Timing_Rule::FLIGHT ? FLIGHT_RULES : BENCH_RULES", "false ? FLIGHT_RULES : BENCH_RULES"),
    "axes-assumed-calibrated": ("calibrated-axes", "unlocked", B + "control.cpp", "calibrated_axes &= static_cast<uint8_t>(~axis_bit(i));", "(void)joint;"),
    "imu-assumed-calibrated": ("calibrated-axes", "unlocked", B + "control.cpp", "imu.valid ? ALL_AXES : uint8_t{0}", "ALL_AXES"),
    "uncalibrated-not-reported": ("calibrated-axes", "unlocked", B + "control.cpp", "    published.uncalibrated_axes = output.uncalibrated_axes;\n", ""),
    "idle-fault-sticks": ("path-locked", "locked", B + "control.cpp", "++idle_fault_ms >= 1000", "false"),
    "fault-clears-itself": ("path-rules", "flightrules", B + "control.cpp", "worked = worked || output.state == State::ACTIVE;", "worked = false;"),
    "gyro-delta-dropped": ("imu-calibration-equal", "locked", B + "storage.cpp", "(table ? 0x2CC : 0x04)", "(table ? 0x04 : 0x04)"),
    "identity-not-checked": ("damaged-frames", "unlocked", B + "sensors.cpp", "!intact || receive[IDENTITY][1] != IMU_ID", "!intact"),
    "extra-byte-not-checked": ("damaged-frames", "unlocked", B + "sensors.cpp", "!intact || receive[IDENTITY][1] != IMU_ID", "receive[IDENTITY][1] != IMU_ID"),
    "round-not-flushed": ("damaged-frames", "unlocked", B + "sensors.cpp", "    reg_touch(SPI2_DAT);\n    receive", "    receive"),
    "round-not-resynchronised": ("damaged-frames", "unlocked", B + "sensors.cpp", "    reg32(SPI2_CTRL1) = SPI_RUN & ~0x40U;\n    reg32(SPI2_CTRL1) = SPI_RUN;\n    reg_touch(SPI2_DAT);\n    receive", "    reg_touch(SPI2_DAT);\n    receive"),
    "abort-keeps-select": ("damaged-frames", "unlocked", B + "sensors.cpp", "        deselect_all();\n        timeouts", "        timeouts"),
    "abort-keeps-dma": ("damaged-frames", "unlocked", B + "sensors.cpp", "void begin_round()\n{\n    reg32(RX + DMA_CTRL) = 0;\n", "void begin_round()\n{\n"),
    "spurious-not-refused": ("damaged-frames", "unlocked", B + "sensors.cpp", "active == IDLE || reg32(RX + DMA_COUNT) != 0", "active == IDLE"),
    "sensor-flags-kept": ("damaged-frames", "unlocked", B + "sensors.cpp", "    }\n    reg32(DMA1 + DMA_CLEAR) = dma_flags(4) | dma_flags(5);\n    if (active == IDLE", "    }\n    if (active == IDLE"),
    "tick-drives-the-bus": ("tick-preempts", "unlocked", B + "sensors.cpp", "    round_wanted = true;\n    reg32(NVIC_SET_PENDING) = 1U << IRQ_SPI_DMA;", "    begin_round();"),
    # Not here: dropping the look before the writes. The look after them switches off again, and the tick
    # can come between two writes anyway, so the first look only makes the brief pulse rarer.
    # Dropping the rollover check in time_us() changes nothing either: no code masks the tick.
    "no-look-after": ("off-wins", "unlocked", B + "motor.cpp", "const bool wanted = off_calls == off_before;", "const bool wanted = off_calls == off_before || true;"),
    "look-not-masked": ("off-wins", "unlocked", B + "motor.cpp", "    const uint32_t mask = mask_tick();\n    const bool wanted", "    const uint32_t mask = 0;\n    const bool wanted"),
    "early-stop-lost": ("off-wins", "unlocked", B + "motor.cpp", "if (stopped && stage == Stage::RELEASED) {", "if (stopped && false) {"),
    "late-first-look": ("off-wins", "unlocked", B + "motor.cpp", "    Compares compares;\n", "    const_cast<uint32_t &>(off_before) = off_calls;\n    Compares compares;\n"),
    "heater-sample-newer": ("heater-sample", "heater", B + "main.cpp", "void heater_step()\n{\n    const Sensor_Frame frame = copy_frame();\n    const uint64_t now = time_us();", "void heater_step()\n{\n    const uint64_t now = time_us();\n    const Sensor_Frame frame = copy_frame();"),
    "time-no-retry": ("clock-reading", "unlocked", B + "clock.cpp", "while (seen != ticks);", "while (seen != seen + 0 * ticks);"),
    "raise-on-same-stack": ("fault-stack", "unlocked", B + "startup.cpp", "\"mov r6, #0\\n\"\n        \"ldr sp, =_fault_stack_top\\n\"", "\"mov r6, #0\\n\""),
    "fault-on-same-stack": ("fault-stack", "unlocked", B + "startup.cpp", "\"mrs r5, ipsr\\n\"\n        \"ldr sp, =_fault_stack_top\\n\"", "\"mrs r5, ipsr\\n\""),
    "no-carrier-wait": ("fault-stack", "unlocked", B + "startup.cpp", "i < 3000", "i < 1"),
    "tick-low-priority": ("registers-as-stock", "flight", B + "clock.cpp", "(0x00U << 24)", "(0xC0U << 24)"),
    "control-high-priority": ("registers-as-stock", "flight", B + "clock.cpp", "(CONTROL_PRIORITY << 16)", "(0x00U << 16)"),
    "sensor-priority-zero": ("registers-as-stock", "flight", B + "sensors.cpp", "IRQ_SPI_DMA) = 0x40;", "IRQ_SPI_DMA) = 0x00;"),
    "apb1-too-fast": ("registers-as-stock", "flight", B + "registers.h", "0x08052500", "0x08052400"),
    "adc-divider": ("registers-as-stock", "flight", B + "registers.h", "0x00023804", "0x00023800"),
    "no-wait-states": ("registers-as-stock", "flight", B + "registers.h", "FLASH_AC_144MHZ = 0x94", "FLASH_AC_144MHZ = 0x90"),
    "spi-too-fast": ("registers-as-stock", "flight", B + "registers.h", "SPI_RUN = 0x347", "SPI_RUN = 0x367"),
    "second-writer": ("motor-one-writer", "unlocked", B + "motor.cpp", "    reg32(TIM3 + TIM_CC4) = 9;",
                      "    reg32(TIM3 + TIM_CC4) = 9;\n    reg32(TIM3 + TIM_CC1) = PHASE_OFF;"),
}


def mutate(folder, path, old, new):
    """A copy of the board sources with one deliberate defect."""
    shutil.rmtree(folder, ignore_errors=True)
    source = folder / "source"
    for part in ("boards/siyi_a8", "drivers"):
        shutil.copytree(SOURCE / part, source / part, ignore=shutil.ignore_patterns("tests"))
    text = (source / path).read_text()
    need(text.count(old) == 1 or old.startswith("#if"), f"defect no longer applies to {path}")
    (source / path).write_text(text.replace(old, new))
    return source


def negative(name):
    global PREFIX, CHECKED
    check, variant, path, old, new = MUTANTS[name]
    source = mutate(BUILD / f"mutant-{name}", path, old, new)
    result = build(f"mutant-{name}/{variant}", source, variant)
    if result.returncode:
        raise RuntimeError(result.stderr)
    for other in VARIANTS:  # a check may also use unchanged builds
        target = BUILD / f"mutant-{name}" / other
        if not target.exists():
            target.symlink_to(BUILD / other)
    PREFIX = f"mutant-{name}/"
    CHECKED = source
    sys.stderr = open(os.devnull, "w")
    function, *arguments = CASES[check]
    try:
        function(*arguments)
    except AssertionError as error:
        return f"{check} fails: {str(error)[:100]}"
    raise RuntimeError(f"{check} did not notice the defect")


def run(name):
    began = time.time()
    try:
        if name.startswith("not-"):
            detail = negative(name[4:])
        else:
            function, *arguments = CASES[name]
            detail = function(*arguments)
        return name, "passed", detail or "", time.time() - began
    except Blocked as reason:
        return name, "blocked", str(reason), time.time() - began
    except BaseException:
        return name, "failed", traceback.format_exc(limit=-3), time.time() - began


def select(names, wanted):
    """The names that contain any of the wanted texts, or all. Ends the program with status 2 if a
    text matches nothing, so that a renamed case never looks like a pass."""
    unknown = [w for w in wanted if not any(w in n for n in names)]
    if unknown or not names:
        print(f"{Path(sys.argv[0]).name}: BLOCKED, nothing was run. No case matches: {' '.join(unknown)}")
        sys.exit(2)
    return [n for n in names if not wanted or any(w in n for w in wanted)]


def ran(count, names):
    print(f"Ran {count} of {len(names)} cases")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="*", help="substrings of the cases to run")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("A8_JOBS", "4")))
    parser.add_argument("--results", type=Path, default=BUILD / "results.json")
    parser.add_argument("--list", action="store_true")
    options = parser.parse_args()
    known = [*("not-" + n for n in MUTANTS), *CASES]
    names = select(known, options.names)
    if options.list:
        print("\n".join(names))
        return 0
    missing = [f"{what} not found: {path}" for what, path in (
        ("factory image (A8_DUMP)", DUMP), ("Arm compiler (A8_ARM)", Path(ARM + "g++")),
        ("portable controller", SOURCE / "core/controller.h")) if not path.is_file()]
    results = []

    def report(name, status, detail, seconds):
        results.append(dict(case=name, status=status, detail=detail, seconds=round(seconds, 1)))
        print(f"{status if status == 'passed' else status.upper()} {name} {seconds:.1f}s {detail}", flush=True)
    if missing:
        for name in names:
            report(name, "blocked", "; ".join(missing), 0)
    else:
        for variant in VARIANTS:
            result = build(variant)
            need(result.returncode == 0, result.stderr)
        whole_path.plant_library()
        with ProcessPoolExecutor(options.jobs, max_tasks_per_child=1) as pool:
            for future in as_completed([pool.submit(run, n) for n in names]):
                report(*future.result())
    count = {s: [r["case"] for r in results if r["status"] == s] for s in ("passed", "failed", "blocked")}
    options.results.write_text(json.dumps(sorted(results, key=lambda r: r["case"]), indent=1) + "\n")
    print(f"{len(count['passed'])} passed, {len(count['failed'])} failed {count['failed']}, "
          f"{len(count['blocked'])} blocked {count['blocked']}")
    ran(len(results) - len(count["blocked"]), known)
    return 1 if count["failed"] else 2 if count["blocked"] else 0


if __name__ == "__main__":
    sys.exit(main())
