"""Offline test of the motor-locked A8 bench package. Run by `make gimbal-mcu-bench-test`.

Builds the package from the committed sources, then tests those exact bytes with the real tools, the
original loader and both stock applications in Unicorn. Serial code runs on pseudo-terminals only.
No real serial or USB port is opened.

Exit status: 1 a case failed. 2 everything that ran passed, but something was not run. What only
hardware can show is always listed, so this never returns 0.
"""
import argparse
import hashlib
import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib
from pathlib import Path

import usb_suite as usb       # exits with 2 if Unicorn is missing
import suite
from machine import ARM, GPIO, READY, STATE
from suite import need
from usb_suite import RealBus, RealUnit, UID, a8_status, original, proto, sim, up

from unicorn import UC_HOOK_MEM_WRITE

sys.path.insert(0, str(suite.ROOT / "sitl"))
import gimbal_sim as wire  # noqa: E402

OUTPUT = suite.ROOT / "build/a8-mcu-bench"
suite.BUILD = suite.ROOT / "build/a8-mcu-bench-test"
RAM = 0x20000000
SAVED = slice(0x7D800, 0x7F800)
POWER_UPS, PARTS = 1000, 100
POWER_UP_RESULT = suite.BUILD / "power-ups.json"
PAGES = slice(0x7C000, 0x7D000)  # settings of a replacement
TIMERS = ((0x40000000, 0x40001800), (0x40012C00, 0x40013000), (0x40013400, 0x40013800))
BIT_BAND = (0x42000000, 0x44000000)
NOT_SHOWN = (
    "anything on a gimbal: this image has never run on one",
    "SPI, encoder register reads, ADC scale, PA9 level and timing on the real chip",
    "that the camera accepts the real UART signal, and what the camera does with a limp gimbal",
    "real flash timing, and power loss during an erase",
)


def package():
    found = sorted(OUTPUT.glob("a8-gimbal-mcu-*.zip"), key=lambda p: p.stat().st_mtime)
    return found[-1]


# The package

def package_contents():
    """Complete, consistent, equal to the tree under test, and free of vendor and unit data."""
    path = package()
    with zipfile.ZipFile(path) as archive:
        files = {name.removeprefix(path.stem + "/"): archive.read(name) for name in archive.namelist()}
        need(all(name.startswith(path.stem + "/") for name in archive.namelist()), "one top folder")
    sums = dict(reversed(line.split("  ")) for line in files["SHA256SUMS"].decode().splitlines())
    need(sums == {n: hashlib.sha256(d).hexdigest() for n, d in files.items() if n != "SHA256SUMS"}, "checksums")
    folder = path.with_suffix("")
    need({str(p.relative_to(folder)): p.read_bytes() for p in folder.rglob("*") if p.is_file()} == files, "folder differs")
    for name in files:
        if name.startswith("tools/"):
            need(files[name] == (suite.SOURCE / name).read_bytes(), f"{name}: commit before testing")
    manifest = json.loads(files["manifest.json"])
    need(not manifest["motors_enabled"] and manifest["kind"] == "diagnostic", manifest)
    need(manifest["build_id"] in files["build-info.json"].decode() and len(manifest["source_revision"]) == 40, "revision")
    dump, vendor = original.load_image(), usb.VENDOR.read_bytes()

    def windows(data, size, step=1):
        return {data[i:i + size] for i in range(0, len(data) - size + 1, step) if len(set(data[i:i + size])) > size // 3}
    image = files["gimbal.bin"]
    shared = windows(image, 32) & (windows(dump[:0x7D000], 32) | windows(vendor, 32))
    # The USB descriptor that every CDC serial device has. It must equal stock, so that hosts see the same port.
    descriptor = image.index(bytes((9, 2, 67, 0, 2, 1, 0)))
    shared -= windows(image[descriptor:descriptor + 67], 32)
    need(not shared, f"{len(shared)} runs of 32 bytes are also in vendor firmware: {[s.hex() for s in shared][:2]}")
    private = windows(dump[SAVED], 12)
    for name, data in files.items():
        need(not private & windows(data, 12), f"{name} contains calibration of a unit")
    return f"{path.name}, {len(files)} files"


def stores(elf):
    """Addresses of the stores whose base register holds a constant, found by following constants
    down each function, and every constant a register was seen to hold. Stores through a pointer
    or a computed index are not resolved. no_motor_code() watches those while the image runs."""
    listing = subprocess.run([ARM + "objdump", "-d", str(elf)], capture_output=True, text=True, check=True).stdout
    words = {int(m[1], 16): int(m[2], 16) for m in re.finditer(r"^ *([0-9a-f]+):.*\.word\s+0x([0-9a-f]{8})", listing, re.M)}
    found, held, known = {}, set(), {}
    for line in listing.splitlines():
        if line.endswith(">:"):
            known = {}
        m = re.match(r" *([0-9a-f]+):\t[0-9a-f ]+\t(\S+)(?:\t([^;]*))?(?:; \((?:0x)?([0-9a-f]+))?", line)
        if not m or m[2] == ".word":
            continue
        place, name, rest = int(m[1], 16), m[2].split(".")[0], (m[3] or "").strip()
        part = re.match(r"(\w+)(?:, (\w+))?(?:, #(-?\d+))?$", rest)
        if name.startswith("st"):
            a = re.search(r"\[(\w+)(?:, #(-?\d+))?\](?:, #-?\d+)?!?$", rest)
            if a and a[1] in known:
                found.setdefault(known[a[1]] + int(a[2] or 0) & 0xFFFFFFFF, place)
        elif name in ("bl", "blx"):
            known = {r: v for r, v in known.items() if r not in ("r0", "r1", "r2", "r3", "ip", "lr")}
        elif target := re.match(r"(\w+)", rest):
            value, register = None, target[1]
            if name == "ldr" and "[pc" in rest and m[4]:
                value = words.get(int(m[4], 16))
            elif part and name in ("mov", "movs", "movw") and part[3]:
                value = int(part[3])
            elif part and name == "mov" and part[2] in known:
                value = known[part[2]]
            elif part and name == "movt" and part[3]:
                value = known.get(register, 0) & 0xFFFF | int(part[3]) << 16
            elif part and name in ("add", "adds", "addw", "sub", "subs", "subw") and part[3]:
                base = known.get(part[2] or register)
                value = None if base is None else base + (-1 if name[0] == "s" else 1) * int(part[3])
            if name.startswith(("cmp", "cmn", "tst", "b", "cb", "it", "push", "v", "dsb", "msr")):
                continue
            if value is None:
                known.pop(register, None)
            else:
                known[register] = value & 0xFFFFFFFF
                held.add(value & 0xFFFFFFFF)
    return found, held


def of_timers(addresses):
    return sorted(hex(x) for x in addresses if any(a <= x < b for a, b in (*TIMERS, BIT_BAND)))


def no_motor_code():
    """No store in the code has a timer as its address, and none in a whole run goes to one."""
    app, names = suite.files("locked")
    elf = suite.BUILD / (suite.PREFIX + "locked") / "app.elf"
    found, held = stores(elf)
    need({0x40003804, 0x40003000, 0x40022010} <= set(found), "the scan misses known stores, so it proves nothing")
    need(not of_timers(found), f"stores to a timer: {of_timers(found)}")
    need(not {0x40000000, 0x40000400, 0x40000800, 0x40012C00, 0x40013400} & held, "a timer's address is loaded")
    motor = [n for n in names if re.search("motor_write|motor_drive|commutat|motor_bench", n)]
    need(not motor, f"motor functions linked: {motor}")
    need(len(of_timers(stores(suite.BUILD / "armed/app.elf")[0])) > 5, "the scan finds nothing in the bench build")

    m = usb.board("locked", loader=True)
    seen, bad = set(), []

    def watch(uc, _access, address, size, value, _data):
        seen.add(address)
        if any(a <= address < b for a, b in (*TIMERS, BIT_BAND)):
            bad.append(("timer", hex(address)))
        if address == 0x4002101C and value & 0x3F:
            bad.append(("timer clock APB1", hex(value)))
        if address == 0x40021018 and value & 0x2800:
            bad.append(("timer clock APB2", hex(value)))
        for port, pins in (("A", (1, 2, 3, 9)), ("B", (7, 8, 9)), ("C", (6, 7, 8, 9))):
            for pin in pins:
                if address == GPIO[port] + 4 * (pin >> 3) and value >> 4 * (pin & 7) & 15 != 4:
                    bad.append((f"P{port}{pin} is not a floating input", hex(value)))

    def boot():
        need(m.boot(loader=True, power_loss=True) == "application", "not started")
        m.uc.hook_add(UC_HOOK_MEM_WRITE, watch, begin=0x40000000, end=0x43FFFFFF)
    boot()
    m.run(0.7)
    usb.proven(m)
    for command in (usb.IDENTIFY, usb.STATUS, usb.MEASURE, usb.ENCODERS, usb.BUILD):
        usb.ask(m, command)
    for port in (3, 5):
        m.receive(port, motion_requests(port))
        m.run(0.05)
    need(m.motors() == "released", m.motors())
    suite.clean(m)
    m.host.send(proto.begin_frame(usb.OK_SIZE))
    usb.entered(m)
    boot_again = usb.board("locked", loader=True)
    m = boot_again
    boot()
    m.run(0.7)
    m.raise_exception(5)            # the fault path writes too
    m.run(0.1)
    need(not bad, sorted(set(bad))[:5])
    need(len(seen) > 40, "the watch saw too little")
    return f"{len(found)} store addresses in the code, {len(seen)} register addresses written, none of a timer"


# The links

def camera(command, payload=b"", flags=1, sequence=7):
    return wire.a8_private_frame(flags, sequence, command, payload, source=0x2C, destination=0x2E)


def motion_requests(port):
    """Rate, centre, angle and an update request, as each link would carry them."""
    sdk = [wire.siyi_frame(1, 9, 0x07, bytes((50, 50))), wire.siyi_frame(1, 10, 0x08, b"\x01"),
           wire.siyi_frame(1, 11, 0x0E, struct.pack("<hh", 300, -300))]
    update = proto.begin_frame(usb.OK_SIZE)
    if port == 3:
        return b"".join(sdk) + update
    private = [camera(c, p) for c, p in ((0x01, bytes((50, 50))), (0x02, b"\x01"), (0x03, b"\x01"), (0x04, b"\x01"),
                                         (0x20, usb.OK_SIZE.to_bytes(4, "little")), (0x70, b""), (0x71, b""))]
    private += [camera(c, usb.OK_SIZE.to_bytes(4, "little")) for c in range(0x20, 0x60) if c not in (0x20,)]
    return b"".join(private) + update


def private_frames(data):
    found, i = [], 0
    while i + 13 <= len(data):
        size = 13 + data[i + 3]
        try:
            wire.parse_a8_private(data[i:i + size])
            found.append((data[i + 10], data[i + 11:i + size - 2]))
            i += size
        except (ValueError, struct.error):
            i += 1
    return found


def link_status(m, seconds=1.2):
    """The newest 6B/60 of the next seconds, decoded as include/apcam/gimbal_mcu_link.h says."""
    before = len(m.transmitted[5])
    need(m.run(seconds) is None, f"reset: {m.reset_cause}")
    p = [p for c, p in private_frames(m.transmitted[5][before:]) if c == 0x60][-1]
    need(p[0] == 1, "layout")
    return dict(state=p[1], mode=p[2], owner=p[3], health=p[4], settings=p[5], faults=p[8:12], boot_id=p[12:16],
                version=p[20:44].rstrip(b"\0").decode())


def camera_link():
    """6B/60 tells the truth, and the USB status says which part failed."""
    m = usb.connected(loader=True)
    build = suite.files("locked")[0][m.names["_build_id"] - 0x08003800:][:6].hex()
    s = link_status(m)
    need(s["version"] == f"0.0.1-diag-{build}", s)
    need((s["state"], s["mode"], s["health"], s["settings"], s["faults"]) == (2, 255, 1, 24, bytes(4)), s)
    m.receive(5, camera(0x7E))
    m.run(0.05)
    details = usb.alive(m)
    need([details[n] for n in a8_status.LINKS] == ["ok"] * 5 and details["camera_frames"] == 1, details)

    def external(x):
        x.receive_dead.add(3)
        x.w32(0x40020030, 0)
        x.run(2.5)
        need(link_status(x)["health"] == 2, "a dead external link is not reported as degraded")
        d = usb.alive(x)
        need((d["board"], d["external_link"], d["camera_link"], d["adc"], d["usb"]) ==
             ("degraded", "failed", "ok", "ok", "ok"), d)

    def adc(x):
        x.adc_hang = True
        x.run(2.5)
        need(link_status(x)["health"] == 2 and usb.alive(x)["adc"] != "ok", "ADC")

    def encoder(x):
        x.encoders = None
        x.run(2.2)
        need(link_status(x)["health"] == 3, "dead encoders are not reported as failed")

    def crash(x):
        x.raise_exception(5)
        need(x.run(0.1) == "software", "no fault")
        x.boot()
        x.run(0.7)
        t = link_status(x)
        need(t["health"] == 3 and t["boot_id"] != s["boot_id"], t)
    usb.forked(m, [("external link", external), ("ADC", adc), ("encoders", encoder), ("after a crash", crash)])
    return s["version"]


def links_refuse():
    """Motion, updates and junk on both serial links: nothing moves, nothing resets."""
    m = usb.connected()
    m.receive(5, camera(0x64, link_status(m)["boot_id"], flags=9))  # as a camera that knows this firmware
    m.run(0.05)
    for port in (3, 5):
        for _ in range(3):
            m.receive(port, motion_requests(port))
            need(m.run(0.2) is None, f"reset by port {port}")
    sent = m.transmitted[3]
    answers = [wire.parse_siyi(sent[i:i + 11]) for i in range(len(sent)) if sent[i:i + 2] == b"\x55\x66" and sent[i + 3] == 1]
    need(answers and all(a[-1] in (b"\0", 0) for a in answers), f"motion acknowledged: {answers}")
    rng = random.Random(4)
    for port in (3, 5):
        for _ in range(20):
            m.receive(port, rng.randbytes(400))
            need(m.run(0.05) is None, "reset by junk")
    usb.alive(m)
    need(m.motors() == "released" and m.heater_on() == 0 and m.r32(STATE) == READY, "changed")
    # RAM was random at power-up, so the stack reached down to the first word that changed.
    bottom = m.names["_stack_limit"]
    free = next(i for i in range(4, 0x2000, 4) if bytes(m.uc.mem_read(bottom + i, 4)) != m.ram[bottom + i - RAM:][:4])
    need(free > 0x1000, f"only {free} bytes of the stack are free")
    return f"{len(answers)} requests answered with refused, {free} of 8192 stack bytes never used"


# Measurements

def owner_tool(bus, *arguments):
    owner = sim.Owner(bus)
    return a8_status.run(a8_status.parser().parse_args([str(a) for a in arguments]), bus, owner), owner


def measurements():
    """a8_status.py saves what the modelled chip holds. Nothing is ever written to an encoder."""
    unit = RealUnit(original.patch(original.load_image(), 0x08003800, suite.files("locked")[0]), uid=UID)
    bus, cpu = RealBus(unit), unit.cpu
    need(unit.mode == "replacement", unit.mode)
    cpu.w32(GPIO["A"] + 8, 1 << 9)
    bus.sleep(5.5)
    with tempfile.TemporaryDirectory() as folder:
        out = Path(folder) / "unit.json"
        code, owner = owner_tool(bus, "measure", "--out", out, "--samples", "5")
        need(code == up.OK and "DO NOT PUBLISH" in owner.text and "PROBLEM" not in owner.text, owner.text)
        need(out.stat().st_mode & 0o777 == 0o600, "others can read the file")
        r = json.loads(out.read_text())
        need(owner_tool(bus, "measure", "--out", out, "--samples", "2")[0] == up.REFUSED
             and json.loads(out.read_text()) == r, "an older file was overwritten")
    for e, axis in enumerate(a8_status.AXES):
        entry = r["encoder_registers"]["axes"][axis]
        need(entry["values"] == cpu.encoder_registers[e] and entry["reads_that_differed"] == [], entry)
    s = r["samples"][-1]
    need(list(s["encoder_counts"].values()) == cpu.encoders and s["imu_id"] == 0x3D, s)
    need(abs(s["temperature_c"] - 30) < 0.1 and abs(s["accel_g"][1] - 1) < 0.01 and s["pa9_level"] == 1 and s["pa9_pin_setup"] == 4, s)
    need(s["supply_raw"] == 1400 and s["supply_v"] > 10 and s["current_raw"] == [2048] * 9 and s["adc_age_ms"] < 50, s)
    need(s["tick_us"] == 250 and s["core_mhz"] == 144 and s["late_reads"] == 0 and s["main_gap_us_max"] < 50000, s)
    need(s["tick_late_cycles_max"] < 36000 and 0 < s["control_done_us_max"] < 1000, s)
    need("healthy" in r["status"]["health"] and "power" in a8_status.reset_cause(r["status"]["reset_flags"]), r["status"])
    words = cpu.encoder_words
    need(words == {(e, w) for e in range(3) for w in (0, *(0x4000 | x << 8 for x in range(32)))}, "encoder words")
    suite.clean(cpu) if hasattr(cpu, "original") else need(not cpu.violations, cpu.violations)

    # One register that changes between the two reads, and a bus that never answers
    m = usb.board("locked")
    table, reads = m.encoder_registers[1], []

    class Loose(list):
        def __getitem__(self, r):
            reads.append(r)
            return super().__getitem__(r) ^ (len(reads) & 1 if r == 1 else 0)
    m.encoder_registers[1] = Loose(table)
    m.boot(power_loss=True)
    m.run(0.7)
    m.host.enumerate()
    got = a8_status.registers(usb.replies(usb.ask(m, usb.ENCODERS))[0][1])["axes"]["roll"]
    need(got["reads_that_differed"] == [1], got)
    return f"{len(words)} different words sent to the encoders, all reads"


# The whole chain

def chain(stock_version):
    """Stock 0.4.9, this package, status, three restarts, then stock again, with the owner's tools."""
    back = str(usb.VENDOR) if stock_version == "0.4.12" else None
    with tempfile.TemporaryDirectory() as folder:
        if back is None:
            back = str(Path(folder) / "stock-0.4.9.bin")
            Path(back).write_bytes(sim.stock_049())
        zipped = str(package())
        # The pages that a replacement keeps its settings in hold the factory's zero filling on the
        # captured unit, like all flash between stock and the calibration. So stock never wrote them. No
        # stock image reaches them or holds an address in them, and nothing below changes them.
        dump = original.load_image()
        need(dump[PAGES] == bytes(0x1000), "the captured unit uses the settings pages")
        for stock in (sim.stock_049(), usb.VENDOR.read_bytes()):
            need(0x3800 + len(stock) < PAGES.start, "stock reaches the settings pages")
            found = [i for i in range(len(stock) - 3) if stock[i + 1:i + 4] in (b"\xc0\x07\x08", b"\xc8\x07\x08")
                     or 0x0807C000 <= int.from_bytes(stock[i:i + 4], "little") < 0x0807D000]
            need(not found, f"stock holds an address in the settings pages: {found[:3]}")
        record = struct.pack("<2I6f", 1, 1, 20, 20, 21, 21, 22, 22)
        settings = (record + struct.pack("<I", zlib.crc32(record))).ljust(0x1000, b"\xff")
        unit = RealUnit(original.patch(dump, 0x0807C000, settings), uid=UID)
        bus, saved = RealBus(unit), dump[SAVED]
        boots, plain = [], unit.boot

        def boot(flash=None):
            need(unit.flash()[SAVED] == saved, "calibration changed")
            need(unit.flash()[PAGES] == settings, "saved settings changed")
            plain(flash)
            boots.append(unit.mode)
        unit.boot = boot

        def step(code, words, run):
            got, owner = run
            need(got == code and words in owner.text, f"{got}\n{owner.text}")
            need(unit.cpu.usb.violations == [] and unit.flash()[SAVED] == saved, "violation or calibration")
        install = ("install", zipped, "--stock", back)
        step(up.OK, "stock 0.4.9", usb.tool(bus, "identify"))
        step(up.REFUSED, "motors are locked", usb.tool(bus, *install, "--write"))
        step(up.OK, "Dry run", usb.tool(bus, *install, "--allow-diagnostic"))
        need(not boots, "a dry run restarted the gimbal")
        step(up.OK, "SUCCESS", usb.tool(bus, *install, "--allow-diagnostic", "--write"))
        need(unit.mode == "replacement", unit.mode)
        for turn in range(3):
            step(up.OK, "board: ok", owner_tool(bus, "status"))
            step(up.OK, "Saved", owner_tool(bus, "measure", "--out", Path(folder) / f"{turn}.json", "--samples", "2"))
            bus.sleep(6)
            bus.unplug(unit)
            bus.sleep(3)
        step(up.OK, f"SUCCESS. The gimbal runs stock {stock_version}", usb.tool(bus, "restore", back, "--write"))
        step(up.OK, f"stock {stock_version}", usb.tool(bus, "identify"))
        want = Path(back).read_bytes()
        need(unit.flash()[0x3800:0x3800 + len(want)] == want, "stock differs")
        need(unit.flash()[PAGES] == settings, "saved settings changed")
        need(unit.flash()[:0x3800] == original.load_image()[:0x3800], "loader changed")
    return f"{len(boots)} starts: {' '.join(boots)}"


def power_ups():
    """1,000 full power-ups in a row, run on the cluster by --power-ups, for exactly this image."""
    image = hashlib.sha256(suite.files("locked")[0]).hexdigest()
    try:
        results = json.loads(POWER_UP_RESULT.read_text())
    except OSError:
        raise suite.Blocked("run bench_suite.py --power-ups first: about 7 CPU hours") from None
    if any(r["image"] != image for r in results):
        raise suite.Blocked("the saved power-ups are of another image. Run bench_suite.py --power-ups")
    need([r["part"] for r in results] == list(range(PARTS)), "parts missing")
    need(all(a["end"] == b["begin"] for a, b in zip(results, results[1:])), "the chain is broken")
    total = sum(r["starts"] for r in results)
    need(total == POWER_UPS, total)
    return f"{total} power-ups, {sum(r['erases'] for r in results)} erases of the guard's page, never in the loader"


RUN_PARTS = """#!/bin/bash
# Two parts of the chain of power-ups at once: bash run.sh N M. Everything goes to the job's log.
set -e; exec 2>&1
python3 -c 'import unicorn' || { python3 -m pip install --quiet --break-system-packages --target lib unicorn==2.1.4
    export PYTHONPATH=$PWD/lib; }
python3 -B power_ups.py part . "$1" PARTS STARTS & a=$!
python3 -B power_ups.py part . "$2" PARTS STARTS & b=$!
wait $a; wait $b
"""


def power_up_input():
    import power_ups as chain_
    folder = suite.BUILD / "power-ups"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    app, names = suite.files("locked")
    (folder / "app.bin").write_bytes(app)
    (folder / "names.json").write_text(json.dumps({k: v for k, v in names.items() if len(k) < 60}))
    (folder / "loader.bin").write_bytes(suite.DUMP.read_bytes()[:0x3800])
    chain_.plan(folder, POWER_UPS, PARTS)
    for name in ("power_ups.py", "machine.py", "usb_machine.py", "usb_model.py"):
        shutil.copy(Path(__file__).with_name(name), folder)
    (folder / "run.sh").write_text(RUN_PARTS.replace("PARTS", str(PARTS)).replace("STARTS", str(POWER_UPS)))
    return folder


# The serial code

def serial(name):
    import serial_pty
    if name == "port-list":
        with tempfile.TemporaryDirectory() as folder:
            return serial_pty.port_list(Path(folder))
    return getattr(serial_pty, name.replace("-", "_"))()


def serial_install():
    """Install, measure and restore through the code that will open the real port, in real time."""
    import serial_pty
    unit = RealUnit(original.load_image(), uid=UID)
    bus = serial_pty.PtyBus(unit)
    saved, vendor = original.load_image()[SAVED], str(usb.VENDOR)

    def tool(run, parser, *arguments):
        owner = sim.Owner(bus)
        owner.on_power_cycle = bus.power_cycle
        return run(parser.parse_args([str(a) for a in arguments]), owner), owner.text
    up.Updater.VERIFY_S = 240.0         # the emulated chip runs slower than real time
    with tempfile.TemporaryDirectory() as folder:
        for words, arguments in (("SUCCESS", ("install", package(), "--stock", vendor, "--allow-diagnostic", "--write")),
                                 ("Saved", ("measure", "--out", Path(folder) / "m.json", "--samples", "3")),
                                 ("SUCCESS. The gimbal runs stock 0.4.12", ("restore", vendor, "--write"))):
            if arguments[0] == "measure":
                code, text = tool(lambda a, o: a8_status.run(a, bus, o), a8_status.parser(), *arguments)
            else:
                code, text = tool(lambda a, o: up.run(a, lambda: bus, o), up.parser(), *arguments)
            need(code == up.OK and words in text, f"{arguments[0]}: {code}\n{text}\n{bus.problem}")
    bus.finish()
    need(unit.mode == "stock" and unit.flash()[SAVED] == saved, "end state")
    need(all(name.startswith("/dev/pts/") for name in bus.names), bus.names)
    return f"{len(bus.names)} connections, only pseudo-terminals"


CASES = {
    "package-contents": (package_contents,), "no-motor-code": (no_motor_code,), "camera-link": (camera_link,),
    "links-refuse": (links_refuse,), "measurements": (measurements,), "power-ups": (power_ups,),
    "chain-0.4.9": (chain, "0.4.9"), "chain-0.4.12": (chain, "0.4.12"), "serial-install": (serial_install,),
    **{f"serial-{n}": (serial, n) for n in ("transport", "slow-far-end", "port-list")}}
S, I = "boards/siyi_a8/sensors.cpp", "boards/siyi_a8/integration.cpp"
MUTANTS = {
    "encoder-write": ("measurements", "locked", S, "static_cast<uint8_t>(0x40 | r)", "static_cast<uint8_t>(0x80 | r)"),
    "one-read": ("measurements", "locked", S, "registers.same[i] |= (first == second ? 1U : 0U) << r;", "registers.same[i] |= 1U << r;"),
    "timer-store": ("no-motor-code", "locked", "boards/siyi_a8/board.h", "#define SIYI_A8_TIM4 (SIYI_A8_HEATER || SIYI_A8_MOTOR_UNLOCK)",
                    "#define SIYI_A8_TIM4 1"),
    "motion-accepted": ("links-refuse", "locked", I, "config.accept_motion = SIYI_A8_MOTOR_UNLOCK != 0;", "config.accept_motion = true;"),
    "health-constant": ("camera-link", "locked", I, "!clock_state.crystal_ok || unit_faults() != 0",
                        "!clock_state.crystal_ok"),
}


def run(name):
    usb.CASES, usb.MUTANTS = CASES, MUTANTS
    return usb.run(name)


def prepare():
    """Build the package, and the same folders that usb_suite uses, from the package's own bytes."""
    made = subprocess.run([sys.executable, "-B", str(suite.SOURCE / "tools/a8_bench_package.py"), str(OUTPUT)],
                          capture_output=True, text=True)
    print(made.stdout + made.stderr, end="")
    if made.returncode:
        return False
    folder = suite.BUILD / "locked"
    folder.mkdir(parents=True, exist_ok=True)
    shutil.copy(package().with_suffix("") / "gimbal.bin", folder / "app.bin")
    shutil.copy(package().with_suffix(".elf"), folder / "app.elf")
    result = suite.build("armed")
    print(result.stderr, end="")
    return result.returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="*", help="substrings of the cases to run")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("A8_JOBS", "4")))
    parser.add_argument("--power-ups", action="store_true", help="prepare the input of the 1,000 power-ups and stop")
    parser.add_argument("--collect", help="file with the JSON lines of all parts")
    options = parser.parse_args()
    names = [*CASES, *("not-" + n for n in MUTANTS)]
    chosen = suite.select(names, options.names)
    missing = [str(p) for p in (suite.DUMP, usb.VENDOR) if not p.is_file()]
    if missing or not prepare():
        print(f"gimbal-mcu-bench-test: BLOCKED, nothing was tested. Missing: {missing or 'the package'}")
        return 2
    if options.power_ups:
        print(f"Input: {power_up_input()}")
        return 2
    if options.collect:
        lines = [json.loads(x) for x in Path(options.collect).read_text().splitlines() if x.startswith('{"part"')]
        POWER_UP_RESULT.write_text(json.dumps(sorted(lines, key=lambda r: r["part"]), indent=1))
    results = usb.verdicts(chosen, options.jobs, run)
    blocked = [r for r in results if "Blocked: " in r["detail"] and r["state"] != "ok"]
    failed = [r["case"] for r in results if r["state"] != "ok" and r not in blocked]
    (suite.BUILD / "results.json").write_text(json.dumps(sorted(results, key=lambda r: r["case"]), indent=1) + "\n")
    print(f"{len(results) - len(failed) - len(blocked)} passed, {len(failed)} failed {failed}")
    suite.ran(len(results) - len(blocked), names)
    print("gimbal-mcu-bench-test: BLOCKED. Not run or not shown:")
    import serial_pty
    for text in (*(f"{r['case']}: {r['detail'].strip().splitlines()[-1]}" for r in blocked),
                 *(f"{len(names) - len(chosen)} cases that were not chosen" for _ in range(len(names) > len(chosen))),
                 *NOT_SHOWN, *serial_pty.UNPROVEN):
        print("  " + text)
    return 1 if failed else 2


if __name__ == "__main__":
    sys.exit(main())
