#!/usr/bin/env python3
"""The owner's first installation, followed from the written text, and done wrong on purpose.

    A8_MCU_IMAGE=full-512KiB.bin test_a8_walkthrough.py [CASE ...]

Uses the package in build/a8-mcu-bench (make -f tools/dev.mk gimbal-mcu-bench-package). The commands
run as real processes from the unpacked zip, on pseudo-terminals. The sweeps run the same tool on
an in-memory bus. No real serial or USB port is opened. The loader and stock are the original code. The
replacement is a8_sim_unit's stand-in, except in the cases named real-*, which run the built image.

Cases named fixed-* fail if a problem described in docs/WALKTHROUGH-REVIEW.md comes back.

Exit status: 0 all passed, 1 a case failed, 2 nothing or not everything could be run.
"""
import ast
import json
import os
import pty
import re
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import threading
import time
import traceback
import zipfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOLS, TESTS = ROOT / "gimbal_mcu/tools", ROOT / "gimbal_mcu/boards/siyi_a8/tests"
WORK = ROOT / "build/a8-walkthrough"
if not Path(os.environ.get("A8_MCU_IMAGE", "")).is_file():
    print("test_a8_walkthrough: BLOCKED, nothing was run: A8_MCU_IMAGE does not name the captured image")
    sys.exit(2)
os.environ["A8_DUMP"] = os.environ["A8_MCU_IMAGE"]
sys.path[:0] = [str(TOOLS), str(TESTS)]
try:
    import a8_original as original
    import a8_sim_unit as sim
except ImportError as error:
    print(f"test_a8_walkthrough: BLOCKED, nothing was run: {error}")
    sys.exit(2)
import a8_update as up  # noqa: E402

SAVED = slice(0x7D800, 0x7F800)             # the four calibration pages
MAY_CHANGE = {0x7C000, 0x7C800, 0x7D000, 0x7F800}   # settings, start marks, ready word

# Runs the packaged tool with one change: the list of ports comes from a file, never from /sys.
SHIM = """
import json, runpy, sys
tools, ports, name = sys.argv[1:4]
sys.path.insert(0, tools)
import a8_update, a8_usb_serial
def listed():
    for p in json.load(open(ports)):
        assert p[0].startswith("/dev/pts/")
        yield a8_update.Port(*p)
a8_usb_serial._linux_ports = listed
a8_update.Updater.VERIFY_S = 240.0      # the emulated chip is slower than real time
sys.argv = [name] + sys.argv[4:]
sys.exit(__import__(name).main())
"""


def need(condition, message="unexpected"):
    if not condition:
        raise AssertionError(message)


def package():
    found = sorted((ROOT / "build/a8-mcu-bench").glob("a8-gimbal-mcu-*.zip"), key=lambda p: p.stat().st_mtime)
    return found[-1] if found else None


def folder(name):
    path = WORK / name
    shutil.rmtree(path, ignore_errors=True)
    path.mkdir(parents=True)
    return path


def unpacked(name):
    """The package in an empty folder, and both stock images next to it."""
    base = folder(name)
    with zipfile.ZipFile(package()) as archive:
        archive.extractall(base)
    (base / package().stem).rename(base / "package")
    (base / "stock-0.4.9.bin").write_bytes(sim.stock_049())
    (base / "stock-0.4.12.bin").write_bytes(sim.vendor_image())
    return base


def environment(base):
    """Nothing of the developer's environment, and the lock file in the work folder."""
    (base / "tmp").mkdir(exist_ok=True)
    return {"PATH": "/usr/bin:/bin", "HOME": "/nonexistent", "LC_ALL": "C.UTF-8", "TMPDIR": str(base / "tmp")}


def command(base, line, cwd="package"):
    """A documented command that needs no gimbal, as it is written."""
    r = subprocess.run(["sh", "-c", line], cwd=base / cwd, env=environment(base), capture_output=True, text=True, timeout=120)
    return r.returncode, r.stdout + r.stderr


# --- a gimbal behind a pseudo-terminal, and an owner at the keyboard ----------------

sim.ReplacementModel.run = lambda self, seconds: time.sleep(0.001)     # serial_pty gives it time


class Desk:
    """One simulated gimbal, its cable, and processes that run the packaged tools."""

    def __init__(self, base, unit):
        import serial_pty
        self.base, self.bus = base, serial_pty.PtyBus(unit)
        self.unit, self.ports, self.extra = unit, base / "ports.json", []
        self.pinned = None

    def publish(self):
        ports = self.pinned if self.pinned is not None else [
            [p.path, p.location, p.vid, p.pid, p.product] for p in self.bus.list()] + self.extra
        temporary = self.ports.with_suffix(".new")
        temporary.write_text(json.dumps(ports))
        temporary.replace(self.ports)

    def start(self, tool, *arguments):
        end = time.monotonic() + 30             # the last restart may still be going on
        while (self.bus.cable or not self.bus.terminal) and time.monotonic() < end:
            time.sleep(0.05)
        self.publish()
        # -I and -S: neither the developer's packages nor the distribution's. -u: as on a terminal
        return subprocess.Popen([sys.executable, "-I", "-S", "-B", "-u", "-c", SHIM, "tools", str(self.ports), tool, *map(str, arguments)],
                                cwd=self.base / "package", env=environment(self.base), stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def run(self, tool, *arguments, on=None, answer=None, limit=400):
        """Do what the screen says. on(text, process) may interfere, and returns True when done."""
        process, text, typed, cycles, end = self.start(tool, *arguments), "", 0, 0, time.monotonic() + limit
        while True:
            self.publish()
            need(time.monotonic() < end, f"timeout\n{text}")
            if select.select([process.stdout], [], [], 0.02)[0]:
                data = os.read(process.stdout.fileno(), 65536)
                if not data:
                    break
                text += data.decode()
            if on and on(text, process):
                on = None
            questions = re.findall(r"type exactly: (.*)\n", text)
            if len(questions) > typed:
                typed += 1
                process.stdin.write((answer or questions[-1]).encode() + b"\n")
                process.stdin.flush()
            if text.count("DO THIS NOW") > cycles:
                cycles += 1
                self.bus.power_cycle()
        return process.wait(30), text

    def finish(self):
        self.bus.finish()


def real_suite():
    import suite
    import usb_suite as usb
    suite.BUILD = WORK / "image"
    target = suite.BUILD / "locked"
    target.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(package()) as archive:
        app = archive.read(f"{package().stem}/gimbal.bin")
    for name, data in (("app.bin", app), ("app.elf", package().with_suffix(".elf").read_bytes())):
        temporary = target / f"{name}.{os.getpid()}"
        temporary.write_bytes(data)
        temporary.replace(target / name)
    return usb


def same_as_start(start, end, what):
    changed = {p for p in range(0, len(start), 0x800) if start[p:p + 0x800] != end[p:p + 0x800]}
    need(changed <= MAY_CHANGE, f"{what}: pages changed {[hex(p) for p in changed]}")
    need(start[SAVED] == end[SAVED], f"{what}: calibration")
    return sorted(hex(p) for p in changed)


# --- the text, step by step -----------------------------------------------------------

def steps_without_gimbal():
    """first-bench-test.md step 1 as written, and the package's own text about itself."""
    base = unpacked("files")
    code, text = command(base, "sha256sum -c SHA256SUMS")
    need(code == 0 and text.count(": OK") == len(list((base / "package").rglob("*"))) - 2, text)
    code, text = command(base, "python3 tools/a8_update.py check . --allow-diagnostic")
    need(code == 0 and "All file checks passed" in text and "motors disabled" in text, text)
    for stock in ("stock-0.4.9.bin", "stock-0.4.12.bin"):
        code, text = command(base, f"python3 tools/a8_update.py check ../{stock}")
        need(code == 0 and "All file checks passed" in text, text)
    (base / "chip.bin").write_bytes(original.load_image())
    need(command(base, "python3 tools/a8_update.py check ../chip.bin")[0] == 0, "a chip capture as stock")
    need(command(base, "sha256sum -c SHA256SUMS")[0] == 0, "running the tools changed the package")
    for name in ("a8_update", "a8_usb_serial", "a8_loader_protocol", "a8_status"):
        ast.parse((base / f"package/tools/{name}.py").read_text(), feature_version=(3, 9))
    return "checksums, 4 checks, Python 3.9 grammar"


def real_bench_test():
    """first-bench-test.md steps 2 to 9 with the packaged tools and the built image, by USB packets."""
    usb = real_suite()
    base = unpacked("bench")
    start = original.load_image()
    desk = Desk(base, usb.RealUnit(start, uid=usb.UID))
    stock = "../stock-0.4.9.bin"

    def step(code, words, *run, **options):
        got, text = desk.run(*run, **options)
        need(got == code and all(w in text for w in words), f"{run}: {got}\n{text}\n{desk.bus.problem}")
        return text
    step(0, ["Found: A8 mini, stock 0.4.9"], "a8_update", "identify")
    step(0, ["Dry run. Nothing was written."], "a8_update", "install", ".", "--stock", stock, "--allow-diagnostic")
    step(0, ["100%", "DO THIS NOW", "SUCCESS"], "a8_update", "install", ".", "--stock", stock, "--allow-diagnostic", "--write")
    step(0, ["Saved 100 samples"], "a8_status", "measure", "--out", "my-gimbal-PRIVATE.json", "--interval", "0.01")
    step(0, ["healthy", "board: ok", "crashes: 0"], "a8_status", "status")
    last = None
    for number in range(10):            # step 8
        desk.bus.power_cycle()
        text, end = "", time.monotonic() + 300
        while int((re.findall(r"uptime_ms: (\d+)", text) or [0])[0]) < 10000:       # ten seconds of its own time
            need(time.monotonic() < end, f"restart {number + 1}: too slow\n{text}")
            text = step(0, ["board: ok", "crashes: 0"], "a8_status", "status")
        need("healthy" in text and re.search(r"unfinished_boots: [01]\n", text), f"restart {number + 1}\n{text}")
        boots = int(re.search(r"  boots: (\d+)", text)[1])
        need(not number or boots == last + 1, f"restart {number + 1}: {boots} starts after {last}")
        last = boots
    step(0, ["HEALTHY", "motors are locked"], "a8_update", "identify")
    step(0, ["SUCCESS. The gimbal runs stock"], "a8_update", "restore", stock, "--write")
    desk.finish()
    return f"pages changed: {same_as_start(start, desk.unit.flash(), 'restore')}"


# --- wrong on purpose -----------------------------------------------------------------

def wrong_files():
    """Every wrong file is refused before a port is looked for, and nothing says that it is good."""
    base = unpacked("wrong")
    good = package().read_bytes()
    for name, data in (("cut.zip", good[:len(good) // 2]), ("text.bin", b"<html>404</html>"), ("empty.bin", b"")):
        (base / name).write_bytes(data)
    image = bytearray((base / "package/gimbal.bin").read_bytes())
    image[5000] ^= 1
    shutil.copytree(base / "package", base / "damaged")
    (base / "damaged/gimbal.bin").write_bytes(image)
    with zipfile.ZipFile(base / "vendor.zip", "w") as archive:
        archive.writestr("A8 mini Gimbal Firmware v0.4.12.bin", sim.vendor_image())
    tool, zipped, seen = "python3 tools/a8_update.py", f"'{package()}'", 0
    big = "larger than any valid file"
    for line, words in (
            (f"install ../stock-0.4.9.bin --stock ../stock-0.4.9.bin --allow-diagnostic --write", "is not a package"),
            (f"install . --stock {zipped} --allow-diagnostic --write", big),
            (f"install . --stock gimbal.bin --allow-diagnostic --write", "is not a stock gimbal image"),
            (f"install . --stock ../vendor.zip --allow-diagnostic --write", "is not a stock gimbal image"),
            (f"install . --allow-diagnostic --write", "needs --stock"),
            (f"install . --stock ../missing.bin --allow-diagnostic --write", "No such file"),
            (f"install . --stock ../stock-0.4.9.bin --write", "motors are locked"),
            (f"install ../cut.zip --stock ../stock-0.4.9.bin --allow-diagnostic --write", "is not a package"),
            (f"install ../text.bin --stock ../stock-0.4.9.bin --allow-diagnostic --write", "is not a package"),
            (f"install ../damaged --stock ../stock-0.4.9.bin --allow-diagnostic --write", "does not match its SHA-256"),
            (f"restore {zipped} --write", big), (f"restore ../empty.bin --write", "is not a stock"),
            (f"restore ../cut.zip --write", "is not a stock gimbal image")):
        code, text = command(base, f"{tool} {line}")
        need(code == 2 and words in text and "STATE: No gimbal was contacted." in text, f"{line}: {code}\n{text}")
        seen += 1
    changed = 0                     # one damaged byte anywhere in the download
    for at in range(50, len(good), len(good) // 40):
        data = bytearray(good)
        data[at] ^= 0x10
        (base / "bit.zip").write_bytes(data)
        try:
            firmware = up.load_package(str(base / "bit.zip"), ["diagnostic"])
            need(firmware.image == (base / "package/gimbal.bin").read_bytes(), f"byte {at}: another image was accepted")
        except up.Refused:
            changed += 1
    return f"{seen} wrong commands, 41 damaged downloads ({changed} refused, the others hold the right image)"


def desk_mistakes():
    """Mistakes at the keyboard and the port, with real processes and signals."""
    base = unpacked("desk")
    start = original.patch(original.load_image(), original.READY, original.READY_WORD.to_bytes(4, "little"))
    desk = Desk(base, sim.Unit(start))
    stock, done = "../stock-0.4.9.bin", []
    install = ("a8_update", "install", ".", "--stock", stock, "--allow-diagnostic", "--write")
    restore = ("a8_update", "restore", stock, "--write")

    def expect(what, code, words, *run, **options):
        got, text = desk.run(*run, **options)
        need(got == code and all(w in text for w in words), f"{what}: {got}\n{text}\n{desk.bus.problem}")
        done.append(what)
        return text

    def send(number, when):
        def act(text, process):
            if when in text:
                process.send_signal(number)
                return True
        return act
    desk.pinned = []
    expect("no gimbal", 2, ["No A8 mini was found", "NEXT"], "a8_update", "identify")
    desk.pinned = None
    desk.extra = [["/dev/pts/0", "9-9", *up.USB_ID, "STM32 Virtual ComPort"]]
    expect("another ST device", 0, ["stock 0.4.9"], "a8_update", "identify")
    desk.extra = [["/dev/pts/0", "9-9", *up.USB_ID, "N32G4FR Port"]]
    expect("two gimbals", 2, ["2 gimbals are connected"], *install)
    desk.extra = []
    path = desk.bus.terminal.path
    os.chmod(path, 0)
    if os.geteuid():
        expect("no permission", 2, ["No permission to open", "was not changed"], *install)
    os.chmod(path, 0o600)
    expect("wrong answer typed", 2, ["did not match", "was not changed"], *install, answer="yes")
    first = desk.start(*install)
    time.sleep(1.5)
    expect("twice at once", 2, ["Another run of this tool is active"], *install)
    first.stdin.close()
    first.wait(30)
    need(desk.unit.flash() == start, "flash changed before any write")
    for number, name in ((signal.SIGINT, "Ctrl-C"), (signal.SIGHUP, "terminal closed")):
        expect(f"{name} at 30%", 3, ["Stopped by you", "factory loader"], *install, on=send(number, "  30%"))
        expect("the same command again", 0, ["DO THIS NOW: The loader must be restarted", "SUCCESS"], *install)
        expect(f"{name} when written", 4, ["Stopped by you", "Do not fly"], *install, on=send(number, "image is written"))
        expect("then restore", 0, ["SUCCESS. The gimbal runs stock"], *restore)
        same_as_start(start, desk.unit.flash(), name)

    def kill(text, process):
        if "  50%" in text:
            process.kill()
            return True
    expect("program killed at 50%", -9, [], *install, on=kill)
    desk.bus.power_cycle()      # the pseudo-terminal keeps its exclusive flag, a closed real port does not
    time.sleep(0.2)
    expect("then restore", 0, ["SUCCESS. The gimbal runs stock"], *restore)
    desk.finish()
    same_as_start(start, desk.unit.flash(), "all")
    return ", ".join(done)


def tool(bus, *arguments, **options):
    owner = sim.Owner(bus)
    for name, value in options.items():
        setattr(owner, name, value)
    return up.run(up.parser().parse_args([str(a) for a in arguments]), lambda: bus, owner), owner


def dangerous(unit, allowed):
    """Whether a power-up now would start anything but a complete known image. Only SWD repairs that."""
    flash = unit.flash()
    if flash[0x7F800:0x7F804] != original.READY_WORD.to_bytes(4, "little"):
        return False
    return not any(flash[0x3800:0x3800 + len(image)] == image for image in allowed)


def interrupted(what, direction, share):
    """Something happens after share of all writes. Then the owner does what NEXT says, or restores."""
    base = WORK / "sweep"
    zipped, stock = str(package()), str(base / "stock.bin")
    image, old = up.load_package(zipped, ["diagnostic"]).image, sim.stock_049()
    first = original.patch(original.load_image(), original.READY, original.READY_WORD.to_bytes(4, "little"))
    install = ("install", zipped, "--stock", stock, "--allow-diagnostic", "--write")
    restore = ("restore", stock, "--write")
    unit = sim.Unit(first)
    bus = sim.Bus(unit)
    wanted = install
    if direction == "restore":
        need(tool(bus, *install)[0] == 0, "first install")
        wanted = restore
    total = 801 if direction == "install" else 2052
    at, count = max(1, int(total * share)), [0]
    back = None if what == "never-returns" else 2.0

    def disturb(data):
        count[0] += 1
        need(not dangerous(unit, (image, old)), f"a power cut at write {count[0]} leaves an SWD-only unit")
        if what == "noise" and count[0] % 50 == 0:
            return b"ATE0\r\n~\x00x\xf0~" + data
        if count[0] == at:
            if what in ("cable", "power", "never-returns"):
                bus.unplug(unit, power=what != "cable", back=back)
            elif what == "sleep-4h":
                bus.clock += 4 * 3600
            elif what == "program-dies":
                raise KeyboardInterrupt
        return data
    bus.on_write = disturb
    code, owner = tool(bus, *wanted)
    bus.on_write = lambda data: data
    need(code in (0, 2, 3, 4), code)
    if code:
        need(all(w in owner.text for w in ("STOPPED: ", "STATE: ", "NEXT: ")), owner.text)
    unit.present, unit.returns = True, None
    unit.boot()
    need(not dangerous(unit, (image, old)) and unit.mode in ("loader", "replacement", "0.4.9"), f"after a start: {unit.mode}")
    outcome = f"{code}:{unit.mode}"
    saved = unit.flash()
    if code:                        # NEXT: the same command again
        again, text = tool(bus, *wanted)
        need(again == 0, f"{outcome}: the same command again gave {again}\n{text.text}")
    unit.boot(saved)                # or back to stock from that state
    again, text = tool(bus, *restore)
    need(again == 0 and unit.mode == "0.4.9", f"{outcome}: restore gave {again}\n{text.text}")
    same_as_start(first, unit.flash(), outcome)
    return outcome


SHARES = (0.0, 0.004, 0.01, 0.1, 0.25, 0.5, 0.75, 0.9, 0.98, 0.99, 0.995, 1.0)


def sweep(what, direction):
    return " ".join(interrupted(what, direction, s) for s in (SHARES if what != "noise" else (0,)))


def last_writes(direction):
    """Power lost at each of the last 14 writes, where the image becomes ready."""
    total = 801 if direction == "install" else 2052
    return " ".join(interrupted("power", direction, (total - n + 0.5) / total) for n in range(14))


def skipped_restart():
    """The owner pulls only USB, or nothing, when asked to cut the power."""
    base, zipped = WORK / "sweep", str(package())
    unit = sim.Unit()
    bus, first = sim.Bus(unit), unit.flash()
    install = ("install", zipped, "--stock", base / "stock.bin", "--allow-diagnostic", "--write")
    code, owner = tool(bus, *install, on_power_cycle=lambda: bus.unplug(unit, power=False))
    need(code == up.NOT_CONFIRMED and "kept its power" in owner.text and unit.mode == "loader", owner.text)
    unit.present, unit.returns = True, None
    code, owner = tool(bus, *install, on_power_cycle=lambda: None)
    need(code == up.IN_LOADER and "not unplugged in time" in owner.text, owner.text)
    unit.boot()
    need(unit.mode == "replacement", unit.mode)
    need(tool(bus, "restore", base / "stock.bin", "--write")[0] == 0, "restore")
    return f"pages changed: {same_as_start(first, unit.flash(), 'restore')}"


# --- problems that were found in the review and must not come back ------------------------

def documents(base):
    """Both texts with single spaces, and the commands in their code blocks and sentences."""
    for name in ("install.md", "first-bench-test.md"):
        text = (base / "package" / name).read_text()
        yield name, " ".join(text.split()), re.findall(r"(?:^ *|`)((?:python3 tools/a8_|sha256sum )[^`\n]*)", text, re.M)


def fixed_texts():
    """Every printed command runs in the package as it stands. Both texts give the same rules."""
    import a8_status
    base, count = unpacked("texts"), 0
    code, _ = command(base, "ls gimbal_mcu")
    need(code, "the package has a second tools folder")
    for name, text, commands in documents(base):
        need(len(commands) >= 6, f"{name}: {commands}")
        for line in commands:
            words = line.replace("STOCK_FILE", "../stock-0.4.9.bin").split()
            if words[0] == "sha256sum" or words[2] == "check":
                code, out = command(base, " ".join(words))
                need(code == 0, f"{name}: {line}\n{out}")
            else:
                (up if "update" in words[1] else a8_status).parser().parse_args(words[2:])
                need((base / "package" / words[1]).is_file(), line)
            count += 1
        need("33 times in a row" in text and not re.search(r"\b(9|nine) times", text), f"{name}: number of starts")
        need("read by SWD" in text and "`HEALTHY`" in text and "A8 mini Gimbal Firmware ... .bin" in text, name)
        need("where `manifest.json` is" in text and "a8_update.py" in text, f"{name}: folder")
    install = (base / "package/install.md").read_text()
    for word in ("MT11_VERSION=vX.Y.Z", "mkfs.jffs2", "mtd-utils", "SIYI_4K_MINI_UpgradeSD.bin", "motors disabled",
                 "not run on a camera", "camera v0.3.7 and gimbal 0.4.9"):
        need(word in " ".join(install.split()), word)
    card = " ".join((ROOT / "packaging/release/A8.md").read_text().split())
    need("**v0.3.7** and gimbal firmware **v0.4.9**" in card and "accepts gimbal 0.4.12" in card, "A8.md names other versions")
    with zipfile.ZipFile(package()) as archive:
        need({n.split("/")[0] for n in archive.namelist()} == {package().stem}, "the zip has no top folder")
    return f"{count} commands"


def fixed_calibration_in_package():
    """No calibration of the captured unit in the package, and the builder would refuse it."""
    import a8_bench_package as builder
    dump = original.load_image()
    neutrals = [struct.unpack_from("<f", dump, a)[0] for a in (0x7E00C, 0x7E01C, 0x7E02C)]
    words = builder.unit_words(dump)
    need(all(struct.pack("<f", v) in words for v in neutrals) and len(words) > 100, f"{len(words)} words")
    with zipfile.ZipFile(package()) as archive:
        files = {n.partition("/")[2]: archive.read(n) for n in archive.namelist()}
    need(b"no calibration value of the gimbal that was studied" in files["LICENSES.txt"], "claim")
    builder.check_no_unit_data(files)
    tensor = next(v for a in range(0x7E804, 0x7F000, 4) if dump[a:a + 4] in words
                  for v in struct.unpack_from("<f", dump, a) if 1e-3 < abs(v) < 1e3)
    for planted in (*(b"= %d;" % v for v in neutrals), *(b"{%.1ff}" % v for v in neutrals), b"x = %.5g" % tensor,
                    b"%.9g" % tensor, b"0x" + struct.pack(">f", tensor).hex().upper().encode(),
                    b"\0\0\0" + struct.pack("<f", tensor), b"\0" + struct.pack("<d", neutrals[0])):
        need(builder.unit_data({"source/gimbal_mcu/a.h": planted}, dump), "a planted value was not found")
    need(builder.unit_data({"source/include/a.h": b"%d %d" % tuple(neutrals[:2])}, dump), "two in a camera header")
    need(not builder.unit_data({"a.h": b"0 1 1.5 3.14159 4096 0x08003800"}, dump), "ordinary numbers")
    return f"{len(files)} files and the sources, {len(words)} words"


def fixed_late_owner():
    """SUCCESS missed by a slow restart. identify says whether all is well."""
    base = WORK / "sweep"
    unit = sim.Unit()
    bus = sim.Bus(unit)
    code, owner = tool(bus, "install", package(), "--stock", base / "stock.bin", "--allow-diagnostic", "--write",
                       on_power_cycle=lambda: None)
    need(code == up.NOT_CONFIRMED and "33 times in a row" in owner.text and " 9 times" not in owner.text, owner.text)
    unit.boot()
    code, owner = tool(bus, "identify")
    need(code == 0 and "health 1, faults 0x00000000" in owner.text and "the installation worked" in owner.text
         and "NEXT" not in owner.text, owner.text)
    build = (b"", 2, 0, 0, 0, bytes(16), 0)
    for health, faults, word, more in ((0, 0, "NOT READY", True), (2, 0, "NOT READY", True), (1, 4, "NOT WELL", True),
                                       (3, 0, "NOT WELL", True), (1, 0, "HEALTHY", False)):
        info = up.Info("replacement", "0.0.1", "", (*build[:3], health, build[4], build[5], faults))
        text, step = up.verdict(info)
        need(text.startswith(word) and bool(step) == more, (health, faults, text))
    return owner.lines[-1]


def fixed_next_commands():
    """A command in NEXT runs as it is printed, from where the owner started the tool."""
    base = unpacked("next")
    done = []
    for folder, start in (("package", "tools/a8_update.py"), ("package/tools", "a8_update.py"), (".", "package/tools/a8_update.py")):
        for key, (_, _, step) in up.STATES.items():
            script = ("import sys; sys.path.insert(0, sys.argv[1]); import a8_update as up; stock = sys.argv[2]; "
                      "key = sys.argv[3]; sys.argv[0] = sys.argv[4]; print(up.runnable(up.STATES[key][2], stock))")
            r = subprocess.run([sys.executable, "-c", script, str(base / "package/tools"), "my stock.bin", key, start],
                               capture_output=True, text=True, check=True)
            for line in re.findall(r"python3 (?:(?! If |\n).)*", r.stdout):
                words = shlex.split(line)
                need((base / folder / words[1]).is_file(), line)
                up.parser().parse_args(words[2:])
                done.append(line)
            need(r.stdout.count("a8_update.py") == r.stdout.count("python3 "), r.stdout)
    code, text = command(base, "python3 tools/a8_status.py measure --out install.md")
    need(code == 2 and "NEXT: " in text, text)
    return f"{len(done)} commands"


def fixed_held_back_output():
    """DO THIS NOW reaches a pipe at once, without python3 -u."""
    script = "import sys, time; sys.path.insert(0, sys.argv[1]); import a8_update as up; up.Console().power_cycle('x'); time.sleep(20)"
    process = subprocess.Popen([sys.executable, "-c", script, str(TOOLS)], stdout=subprocess.PIPE,
                               env={k: v for k, v in os.environ.items() if k != "PYTHONUNBUFFERED"})
    try:
        need(select.select([process.stdout], [], [], 10)[0], "held back")
        return process.stdout.readline().decode().strip()
    finally:
        process.kill()
        process.wait()


def fixed_lost_request():
    """USB goes away just as the restart is requested. The state must not claim the loader."""
    unit = sim.Unit()
    bus, first = sim.Bus(unit), unit.flash()
    request = up.Updater.request_loader

    def gone(self, size):
        bus.unplug(unit, power=False, back=None)
        request(self, size)
    up.Updater.request_loader = gone
    try:
        code, owner = tool(bus, "restore", WORK / "sweep/stock.bin", "--write")
    finally:
        up.Updater.request_loader = request
    need(code == up.IN_LOADER and "runs its old firmware or waits in the loader" in owner.text, owner.text)
    need(unit.flash() == first and unit.mode != "loader", unit.mode)
    return "old firmware or loader"


def real_fixed_number_of_starts():
    """33 short starts reach the loader, whether or not a computer ever had a reply. Nine do not always."""
    usb = real_suite()
    results = []
    for answered in (False, True):
        m = usb.board("locked", loader=True)
        m.boot(power_loss=True)
        m.run(0.7)
        if answered:
            usb.proven(m)           # one reply to the version question, as identify asks it
        for starts in range(1, 34):
            need(m.boot(power_loss=True, loader=True) == "application", "already in the loader")
            if m.run(0.05) == "software":       # the guard cleared the ready word and restarted
                need(m.boot(loader=True) != "application", "not in the loader")
                break
        else:
            need(False, "33 short starts did not reach the loader")
        for _ in range(starts, 33):             # the owner goes on counting: it stays in the loader
            need(m.boot(power_loss=True, loader=True) != "application", "left the loader")
        results.append(starts)
    need(results == [8, 33], results)
    return f"in the loader after {results[0]} and {results[1]} short starts"


CASES = {f.__name__.replace("_", "-"): (f,) for f in (
    steps_without_gimbal, real_bench_test, wrong_files, desk_mistakes, skipped_restart, fixed_texts,
    fixed_calibration_in_package, fixed_late_owner, fixed_next_commands, fixed_held_back_output, fixed_lost_request,
    real_fixed_number_of_starts)}
CASES.update({f"{w}-{d}": (sweep, w, d) for d in ("install", "restore") for w in (
    "cable", "power", "never-returns", "sleep-4h", "program-dies", "noise")})
CASES.update({f"last-writes-{d}": (last_writes, d) for d in ("install", "restore")})


def run(name):
    try:
        function, *arguments = CASES[name]
        return name, True, function(*arguments)
    except BaseException:  # shown by the caller
        return name, False, traceback.format_exc()


def main(arguments):
    if package() is None:
        print("test_a8_walkthrough: BLOCKED, nothing was run: make -f tools/dev.mk gimbal-mcu-bench-package")
        return 2
    names = [n for n in CASES if not arguments or any(a in n for a in arguments)]
    if not names:
        print("test_a8_walkthrough: nothing was run, no such case")
        return 2
    (folder("sweep") / "stock.bin").write_bytes(sim.stock_049())
    failed = []
    with ProcessPoolExecutor(int(os.environ.get("A8_JOBS", "3"))) as pool:
        for name, good, detail in pool.map(run, names):
            print(f"{'ok  ' if good else 'FAIL'} {name}: {detail}", flush=True)
            failed += [] if good else [name]
    print(f"{len(names) - len(failed)} passed, {len(failed)} failed {failed}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
