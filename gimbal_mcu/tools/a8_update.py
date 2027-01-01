#!/usr/bin/env python3
"""Install replacement gimbal firmware on a SIYI A8 mini over USB, or put stock firmware back.

    a8_update.py check FILE                      no device needed
    a8_update.py identify                        read only
    a8_update.py install PACKAGE --stock FILE    dry run; add --write to install
    a8_update.py restore STOCK                   dry run; add --write to restore

NEVER TRIED ON HARDWARE. See gimbal_mcu/docs/install.md.

This file opens no port itself. The serial code is in a8_usb_serial.py, which is loaded only
by main() when a command needs a device. Tests pass in a simulated bus instead.

Two facts about the factory loader shape this program:

* It does not limit the number of blocks. Extra blocks erase the calibration pages, so
  a8_loader_protocol.Transfer bounds them.
* It does not clear its ready word when a new transfer starts. If a finished image is
  overwritten before the unit restarts, a power cut leaves a broken image marked ready, and
  only SWD recovers it. A loader that has just started cannot have the word set, or it would
  have started the image. So Session.begin(), which every block depends on, demands two proofs:
  this run saw the loader start, right before this connection was opened, and the loader
  answers as one without a transfer.

  The loader never reports its ready word. What stays unproven: a transfer that other software
  finished and then closed with a refused begin looks like no transfer, and the loader has no
  unit ID. The first proof covers both, unless someone exchanges the gimbal for another one in
  that exact state during a restart.
"""

from __future__ import annotations
import argparse
from dataclasses import dataclass
import hashlib
import json
import os
import re
import shlex
import signal
import struct
import sys
import time
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import a8_loader_protocol as proto  # noqa: E402
import a8_status  # noqa: E402

USB_ID = (0x0483, 0x5740)       # generic ST serial port: many other devices use it too
USB_PRODUCT = "N32G4FR"         # start of the product text in both the loader and stock firmware
PRODUCT_CODE = 0x73             # A8 mini, top byte of every version word
CAPTURE_SIZE = 0x80000

LOADER_VERSION = 0x73000201     # the only factory loader that has been studied
NO_UNIT_ID = b"7302231970"      # the loader reports this text on every unit
CMD_VERSION, CMD_BUILD = proto.CMD_VERSION, 0xB0

# The identity block the replacement image must contain once. All numbers are little-endian:
# magic, schema, kind, motors, no USB, version word, build ID, own address in flash.
BLOCK_MAGIC = b"A8GMFWID"
BLOCK = struct.Struct("<8sBBBBI16sI")
# Payload of the replacement's reply to CMD_BUILD:
# schema, kind, motors, health, version word, build ID, fault bits.
BUILD_REPLY = struct.Struct("<BBBBI16sI")
HEALTH_PENDING, HEALTH_OK = 0, 1
HEALTH_UNPROVEN = 2     # healthy, but its boot guard has no record that USB reached it
KINDS = {"release": 1, "diagnostic": 2, "simulation": 3, "bench": 4}

NOT_RELEASES = {
    "diagnostic": "Its motors are locked: the gimbal stays limp and does not hold the camera. It "
                  "only reads the sensors and tests the links, on a bench.",
    "simulation": "It is for the simulator and must not go on a gimbal.",
    "bench": "It can drive the motors with unproven settings.",
}

# SHA-256 of the exact application images known to boot with the original loader.
STOCK_IMAGES = {
    "82a7f80bb92a4d493da3599da4d9e613b4fd9915cbe6f0b2104131863a609ebb": ("0.4.9", 258048),
    "190a2a6c59328313b90772fd78214f2d36d420f753a79bceb07d42d2514b6cb9": ("0.4.12", 256552),
}

# Completes any half-received data frame, which then fails its end marker. The loader only frees
# its receive buffer at a start byte or an error: 160 bytes without either, such as zeros,
# block it until the power is cycled. So every sixteenth byte here is a start byte.
FLUSH = (b"\xaa" + bytes(15)) * 10

OK, REFUSED, IN_LOADER, NOT_CONFIRMED = 0, 2, 3, 4


def version_word(text: str) -> int:
    parts = text.split(".") if isinstance(text, str) else []
    if len(parts) != 3 or not all(re.fullmatch(r"[0-9]{1,3}", p) and int(p) < 256 for p in parts):
        raise Refused(f"version {text!r} is not three numbers below 256")
    major, minor, patch = map(int, parts)
    return PRODUCT_CODE << 24 | major << 16 | minor << 8 | patch


def version_text(word: int) -> str:
    return f"{word >> 16 & 255}.{word >> 8 & 255}.{word & 255}"


class Refused(Exception):
    """A file or request was refused. Nothing has been sent to a gimbal."""


class LinkLost(Exception):
    """The USB connection went away. Raised by the transport."""


class PortUnavailable(Exception):
    """The port exists and cannot be opened. Raised by the transport."""


class Stop(Exception):
    """The run ends here. The caller prints the state the gimbal is in and the next step."""

    def __init__(self, why, step=None):
        super().__init__(why)
        self.step = step


# --- files -------------------------------------------------------------------
@dataclass
class Firmware:
    image: bytes
    version: str
    stock: bool
    kind: str = "stock"
    motors: bool = True
    build_id: bytes = b""
    bases: tuple = ()

    @property
    def name(self):
        return f"{'stock' if self.stock else 'replacement'} {self.version}"


def read_limited(path, limit):
    try:
        with open(path, "rb") as handle:
            data = handle.read(limit + 1)
    except OSError as error:
        raise Refused(f"cannot read {os.path.basename(path)}: {error.strerror}") from None
    if len(data) > limit:
        raise Refused(f"{os.path.basename(path)} is larger than any valid file of this kind")
    return data


def check_vectors(image):
    """Checks for the loader's rules, the stack pointer limit and every exception vector."""
    result = proto.validate_image(image)
    if not result.ok:
        raise Refused("; ".join(result.reasons))
    vectors = struct.unpack_from("<16I", image)
    for index in (1, 2, 3, 4, 5, 6, 11, 12, 14, 15):
        offset = (vectors[index] & ~1) - proto.APP_LINK_ADDR
        if index > 1 and vectors[index] == 0:
            continue
        if not vectors[index] & 1 or not 0x40 <= offset <= len(image) - 2:
            raise Refused(f"exception vector {index} (0x{vectors[index]:08x}) is outside the image")
        if image[offset:offset + 2] in (b"\xff\xff", b"\0\0"):
            raise Refused(f"exception vector {index} points at empty space")


def load_stock(path) -> Firmware:
    data = read_limited(path, CAPTURE_SIZE)
    images = [data]
    if len(data) == CAPTURE_SIZE:       # a full chip capture: use only the application part
        start = proto.APP_LINK_ADDR - 0x08000000
        images = [data[start:start + size] for _, size in STOCK_IMAGES.values()]
    for image in images:
        known = STOCK_IMAGES.get(hashlib.sha256(image).hexdigest())
        if known:
            check_vectors(image)
            return Firmware(image, known[0], True)
    versions = " and ".join(version for version, _ in STOCK_IMAGES.values())
    raise Refused(f"{os.path.basename(path)} is not a stock gimbal image this tool knows. "
                  f"It knows {versions}, and a 512 KiB chip capture holding one of them")


def _unique(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise Refused("the manifest repeats a key")
    return result


def read_package(path):
    """Return the manifest and a function that reads one named file from the package."""
    if os.path.isdir(path):
        def member(name, limit):
            return read_limited(os.path.join(path, name), limit)
    else:
        try:
            archive = zipfile.ZipFile(path)
        except (OSError, zipfile.BadZipFile):
            raise Refused(f"{os.path.basename(path)} is not a package (a zip file or folder "
                          "with manifest.json)") from None

        def member(name, limit):
            found = [item for item in archive.infolist() if name in (item.filename, item.filename.partition("/")[2])]
            if len(found) != 1:
                raise Refused(f"the package must contain {name} exactly once")
            try:
                with archive.open(found[0]) as handle:
                    data = handle.read(limit + 1)
            except (OSError, RuntimeError, NotImplementedError, EOFError, zipfile.BadZipFile,
                    zipfile.zlib.error):
                raise Refused(f"{name} in the package is damaged") from None
            if len(data) > limit:
                raise Refused(f"{name} is larger than any valid file of this kind")
            return data
    try:
        manifest = json.loads(member("manifest.json", 65536).decode("utf-8"),
                              object_pairs_hook=_unique)
    except (ValueError, RecursionError):
        raise Refused("manifest.json is not valid JSON") from None
    return manifest, member


MANIFEST = {"schema": int, "product": str, "mcu": str, "kind": str, "motors_enabled": bool,
            "version": str, "build_id": str, "link_address": str, "bases": list,
            "file": str, "size": int, "sha256": str}
OPTIONAL = {"source_revision": str}


def load_package(path, allowed=()) -> Firmware:
    manifest, member = read_package(path)
    if not isinstance(manifest, dict) or set(manifest) - set(OPTIONAL) != set(MANIFEST):
        raise Refused("manifest.json must contain exactly: " + ", ".join(MANIFEST))
    for key, kind in {**MANIFEST, **OPTIONAL}.items():
        if key in manifest and type(manifest[key]) is not kind:
            raise Refused(f"manifest: {key} has the wrong type")
    if manifest["schema"] != 1:
        raise Refused("this package needs a newer version of this tool")
    if (manifest["product"], manifest["mcu"]) != ("SIYI A8 mini", "N32G4FR"):
        raise Refused("this package is for a different board")
    if manifest["link_address"].lower() != f"0x{proto.APP_LINK_ADDR:08x}":
        raise Refused(f"link address must be 0x{proto.APP_LINK_ADDR:08x}")
    kind, motors = manifest["kind"], manifest["motors_enabled"]
    if kind not in KINDS:
        raise Refused(f"unknown image kind {kind!r}")
    if motors and kind in ("diagnostic", "simulation"):
        raise Refused(f"a {kind} image must not enable the motors")
    word = version_word(manifest["version"])
    if manifest["version"] in {version for version, _ in STOCK_IMAGES.values()}:
        raise Refused("a replacement must not use a stock version number")
    if not re.fullmatch(r"[0-9a-f]{32}", manifest["build_id"]) or not int(manifest["build_id"], 16):
        raise Refused("build_id must be 32 hexadecimal digits and not zero")
    if not manifest["bases"] or not all(isinstance(base, str) for base in manifest["bases"]):
        raise Refused("the manifest names no firmware it may replace")
    name = manifest["file"]
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", name):
        raise Refused("the image name in the manifest is not a plain file name")
    image = member(name, proto.FLASH_WINDOW_MAX)
    if len(image) != manifest["size"]:
        raise Refused(f"the image has {len(image)} bytes, the manifest says {manifest['size']}")
    if hashlib.sha256(image).hexdigest() != manifest["sha256"]:
        raise Refused("the image does not match its SHA-256. Download the package again")
    check_vectors(image)
    build = bytes.fromhex(manifest["build_id"])
    offset = image.find(BLOCK_MAGIC)
    if offset < 0 or image.count(BLOCK_MAGIC) != 1 or offset + BLOCK.size > len(image):
        raise Refused("the image must contain one complete identity block")
    if image[offset + 11]:
        raise Refused("this image has no USB support. Once installed, USB could not replace it")
    if proto.APP_LINK_ADDR + len(image) > proto.IMAGE_END:
        raise Refused("the image reaches into the pages where it keeps its settings and start marks")
    expected = (BLOCK_MAGIC, 1, KINDS[kind], motors, 0, word, build, proto.APP_LINK_ADDR + offset)
    if BLOCK.unpack_from(image, offset) != expected:
        raise Refused("the identity inside the image does not match the manifest")
    if kind != "release" and kind not in allowed:
        raise Refused(f"this is a {kind} image, not a release. {NOT_RELEASES[kind]} "
                      f"It is refused without --allow-{kind}")
    return Firmware(image, manifest["version"], False, kind, motors, build,
                    tuple(manifest["bases"]))


# --- talking to the gimbal -----------------------------------------------------
@dataclass
class Port:
    """One USB serial port. location is the physical socket and survives a restart."""
    path: str
    location: str
    vid: int
    pid: int
    product: str


def is_candidate(port):
    return (port.vid, port.pid) == USB_ID and port.product.startswith(USB_PRODUCT)


@dataclass
class Info:
    mode: str                   # "stock", "replacement", "loader" or "unknown"
    version: str = ""
    unit_id: str = ""
    build: tuple = ()

    def describe(self):
        unit = f", unit ...{self.unit_id[-4:]}" if self.unit_id else ", unit unknown"
        name = "factory loader" if self.mode == "loader" else self.mode
        return f"A8 mini, {name} {self.version}{unit}"


class Link:
    """Request and reply frames over one open port."""

    STATUSES = {proto.ST_OK, proto.ST_DATA_DUP, proto.ST_BEGIN_TOO_BIG, proto.ST_DATA_BAD,
                proto.ST_MARKER_FAIL, proto.ST_FINISH_LEN, proto.ST_FINISH_SUM}

    def __init__(self, bus, handle):
        self.bus, self.handle, self.buffer = bus, handle, bytearray()

    def clear(self):
        """Finish any half-received frame at the far end, then discard late replies."""
        self.handle.write(FLUSH)
        for _ in range(64):
            if not self.handle.read(0.02):
                break
        self.buffer.clear()

    def frames(self):
        data, i = self.buffer, 0
        while i + 12 <= len(data):
            end = i + 11 + data[i + 3]
            if data[i] == proto.FRAME_START and data[i + 2] == 2 and data[i + 4] == 0x55:
                if end >= len(data):
                    if data[i + 3] > 0x70:      # no reply is this long: a damaged length
                        i += 1
                        continue
                    break
                if data[end] == proto.FRAME_END:
                    if bytes(data[i + 7:i + 10]) == bytes((proto.DEVICE_GIMBAL_MCU, proto.HOST,
                                                           proto.FLAG_F0)):
                        yield data[i + 10], bytes(data[i + 11:end])
                    i = end + 1
                    continue
            i += 1
        del data[:i]

    def wait(self, command, accept, timeout):
        """Return the first reply to command that accept() recognises, or None."""
        deadline = self.bus.now() + timeout
        while True:
            for cmd, payload in list(self.frames()):
                if cmd == command and accept(payload):
                    return payload
            left = deadline - self.bus.now()
            if left <= 0:
                return None
            self.buffer += self.handle.read(min(left, 0.25))

    def ask(self, frame, command, accept, timeout=0.5, attempts=3):
        for attempt in range(attempts):
            if attempt:
                self.clear()
            self.handle.write(frame)
            reply = self.wait(command, accept, timeout)
            if reply is not None:
                return reply
        return None

    def status(self, frame, command, **kw):
        reply = self.ask(frame, command, lambda p: p and p[0] in self.STATUSES, **kw)
        return None if reply is None else reply[0]

    def identify(self):
        """Ask what runs. Read only: this changes no flash and no open transfer.

        The loader and stock firmware answer the same version question. The loader reports
        application version 0. Returns None if nothing answers.
        """
        reply = self.ask(proto.build_frame(CMD_VERSION), CMD_VERSION, lambda p: len(p) == 20)
        if reply is None:
            return None
        application, loader = struct.unpack_from("<II", reply)
        codes = {word >> 24 for word in (application, loader) if word}
        if codes != {PRODUCT_CODE}:
            return Info("unknown", "it reports a different product")
        if loader != LOADER_VERSION:
            return Info("unknown", f"its factory loader is {version_text(loader)}, and only "
                        f"{version_text(LOADER_VERSION)} has been tested")
        unit = reply[8:20].rstrip(b"\0")
        known = re.fullmatch(rb"[0-9A-Za-z]{4,12}", unit) and unit != NO_UNIT_ID
        unit = unit.decode("ascii") if known else ""
        if not application:
            return Info("loader", version_text(loader), unit)
        build = self.ask(proto.build_frame(CMD_BUILD), CMD_BUILD,
                         lambda p: len(p) == BUILD_REPLY.size and p[0] == 1)
        if build is not None:
            return Info("replacement", version_text(application), unit, BUILD_REPLY.unpack(build))
        version = version_text(application)
        if version not in {known for known, _ in STOCK_IMAGES.values()}:
            return Info("unknown", f"it runs version {version} and did not say which build that is")
        return Info("stock", version, unit)

    def session_open(self):
        """Whether the loader holds a transfer, begun or finished. None if it does not show.

        With one, it refuses an empty finish request. Without one it is silent, and silence only
        counts between two answers to the version question. Through its own USB driver the loader
        can lose the second of two quick replies, so every question is also asked alone.
        """
        version, finish = proto.build_frame(CMD_VERSION), proto.finish_frame(0, 0)
        self.clear()
        answers = []
        for question in (version + finish + version, finish, version, finish, version):
            self.handle.write(question)
            answers.append(self.collect())
            if any(command == proto.CMD_FINISH for command, _ in answers[-1]):
                return True
        for replies in (answers[0], answers[2], answers[4]):
            if not replies or any(command != CMD_VERSION or len(p) != 20 or
                                  struct.unpack_from("<II", p) != (0, LOADER_VERSION)
                                  for command, p in replies):
                return None
        return None if answers[1] or answers[3] else False

    def collect(self, quiet=0.3):
        """Every reply until nothing has come for a while."""
        self.buffer.clear()
        found = []
        while data := self.handle.read(quiet):
            self.buffer += data
            found += self.frames()
        return found


class NoReply(Exception):
    pass


class Unproven(Exception):
    """The loader may hold a finished image, so nothing may be written yet."""


class Session(proto.Transfer):
    """The bounded transfer, with replies matched to the block they answer.

    started is the connection that was opened right after this run saw the loader start, or None.
    """

    def __init__(self, image, link, progress, started=None):
        super().__init__(image, None)
        self.link, self.progress, self.finish_sent = link, progress, False
        self.started, self.proved = started, False

    def begin(self):
        """The one way to the first block. Nothing may come between these checks and the blocks."""
        self.proved = False
        if self.started is None or self.started is not self.link:
            raise Unproven("this run did not see the loader start")
        if self.link.session_open() is not False:
            raise Unproven("the loader may hold an earlier transfer")
        super().begin()
        self.proved = True

    def send_block(self):
        if not self.proved:
            raise Unproven("no proof for this transfer")
        super().send_block()

    def _ask(self, frame, cmd, accepted):
        number = frame[11:13] if cmd == proto.CMD_DATA else b""

        def mine(reply):
            return reply and reply[0] in Link.STATUSES and reply[1:1 + len(number)] == number
        timeout = 5.0 if cmd == proto.CMD_FINISH else 1.0
        self.finish_sent |= cmd == proto.CMD_FINISH
        reply = self.link.ask(frame, cmd, mine, timeout, self.ATTEMPTS)
        if reply is None:
            raise NoReply
        if reply[0] not in accepted:
            raise proto.TransferError(f"the loader refused command 0x{cmd:02x} "
                                      f"(status 0x{reply[0]:02x})")
        if cmd == proto.CMD_DATA:
            self.progress(self.next_block + 1, self.blocks)


# --- what to tell the owner ------------------------------------------------------
STATES = {
    "unchanged": (REFUSED, "The firmware on the gimbal was not changed.",
                  "Fix the problem above, then run the same command again."),
    "asked": (IN_LOADER, "Nothing was written. The gimbal was asked to restart into its factory loader, and "
              "has not been seen since. It runs its old firmware or waits in the loader. It is not damaged.",
              "Unplug USB and power. Wait 5 seconds. Connect power, then USB in the same socket. Run "
              "the same command again."),
    "loader": (IN_LOADER, "The gimbal is waiting in its factory loader. It does not stabilize. "
               "It is not damaged, and its calibration was not touched.",
               "Unplug USB and power. Wait 5 seconds. Connect power, then USB in the same socket. Run "
               "the same command again. To go back to stock instead, run: a8_update.py restore STOCK_FILE --write"),
    "finishing": (NOT_CONFIRMED, "The connection was lost while the gimbal was accepting the "
                  "image. It is either in its factory loader or has the complete new firmware.",
                  "Unplug USB and power. Wait 5 seconds. Connect power, then USB. Run: "
                  "a8_update.py identify\nIt says whether the gimbal is well. If it shows the factory "
                  "loader, run the same command again."),
    "written": (NOT_CONFIRMED, "The whole image was written, but the gimbal has not confirmed that "
                "it works. Do not fly with it.",
                "Unplug USB and power. Wait 5 seconds. Connect power, then USB. Run: "
                "a8_update.py identify\nIf it shows the new version and HEALTHY, or the stock version you "
                "asked for, the installation worked. If not, go back to stock: a8_update.py restore STOCK_FILE "
                "--write\nIf it finds nothing, try a second USB cable. If a replacement was written, then switch "
                "the power on for two seconds and off again, 33 times in a row, and run identify once more. The "
                "gimbal should then wait in its loader, where restore works. Only if it still finds nothing "
                "is an SWD probe needed."),
}
NO_ANSWER = "no answer"
POWER_CYCLE = ("Unplug USB and power from the gimbal. Wait 5 seconds. Connect power first, then "
               "USB in the same socket.")


def runnable(text, stock=None):
    """Name this tool and the stock file so that a printed command runs as it stands."""
    started = sys.argv[0] if os.path.basename(sys.argv[0]).startswith("a8_") else "tools/a8_update.py"

    def command(match):
        return "python3 " + shlex.quote(os.path.join(os.path.dirname(started), match[0]))
    text = re.sub(r"\ba8_(update|status)\.py", command, text)
    return text.replace("STOCK_FILE", shlex.quote(str(stock))) if stock else text


def verdict(info):
    """What identify means, and what to do if all is not well."""
    if info.mode == "loader":
        return ("The gimbal does not stabilize in this state. Install or restore to continue.", None)
    if not info.build:
        return ("Stock firmware answers. If you were going back to stock, that worked. Check that the "
                "gimbal stabilizes.", None)
    health, faults = info.build[3], info.build[6]
    if faults or health not in (HEALTH_PENDING, HEALTH_OK, HEALTH_UNPROVEN):
        return ("NOT WELL. The firmware reports a fault. Do not fly.",
                "For details, run: a8_status.py status\nTo go back to stock, run: a8_update.py restore STOCK_FILE --write")
    if health == HEALTH_OK:
        return ("HEALTHY. If this is the version and build that you installed, the installation worked." +
                ("" if info.build[2] else " Its motors are locked, so the camera stays limp."), None)
    return ("NOT READY. " + ("The self-test is not finished." if health == HEALTH_PENDING else
                             "The gimbal has not recorded yet that USB can reach it."),
            "Wait ten seconds, then run: a8_update.py identify\nIf it still says NOT READY, go back to stock: "
            "a8_update.py restore STOCK_FILE --write")


class Updater:
    TRANSFERS = REQUESTS = RESTARTS = 3
    ANSWER_S, RETURN_S, OWNER_S, VERIFY_S = 10.0, 30.0, 300.0, 60.0

    def __init__(self, bus, ui):
        self.bus, self.ui = bus, ui
        self.state, self.location, self.unit_id, self.link = "unchanged", None, "", None
        self.started = None         # the Link opened right after the loader was seen to start

    # finding the unit
    def candidates(self):
        found = [port for port in self.bus.list() if is_candidate(port)]
        if len(found) > 1:
            raise Stop(f"{len(found)} gimbals are connected. Unplug all but one.")
        return found

    def close(self):
        if self.link:
            self.link.handle.close()
            self.link = None

    def connect(self, timeout):
        """Open the one unit, and only in the USB socket where this run first saw it."""
        self.close()
        deadline, problem = self.bus.now() + timeout, None
        while True:
            for port in self.candidates():
                if self.location not in (None, port.location):
                    raise Stop("A gimbal appeared in a different USB socket. It may not be the "
                               "same unit. Plug it into the original socket.")
                try:
                    self.link = Link(self.bus, self.bus.open(port))
                    self.location = port.location
                    return
                except PortUnavailable as error:
                    problem = str(error)
                except LinkLost:
                    problem = None
            if self.bus.now() >= deadline:
                raise Stop(problem or "No A8 mini was found on USB. Check that the gimbal has "
                           "power, and that the cable carries data.")
            self.bus.sleep(0.25)

    def same_unit(self, info):
        if info and info.unit_id and self.unit_id and info.unit_id != self.unit_id:
            raise Stop("A different gimbal is connected now. Connect the original one.")
        return info

    def identify(self, timeout=0.0):
        """Say what runs now. A unit that has just started gets time to answer."""
        for _ in range(self.RESTARTS):
            self.connect(timeout)
            deadline = self.bus.now() + self.ANSWER_S
            try:
                while True:
                    self.link.clear()
                    info = self.same_unit(self.link.identify())
                    if info or self.bus.now() >= deadline:
                        return info or Info("unknown", NO_ANSWER)
            except LinkLost:
                timeout = self.RETURN_S
        raise Stop("The USB connection keeps dropping. Try another cable or socket.")

    def recheck(self, before):
        """Ask again after a question to the owner. Anything may have happened meanwhile."""
        info = self.identify()
        if (info.mode, info.version, info.unit_id, info.build[1:3], info.build[4:6]) != \
                (before.mode, before.version, before.unit_id, before.build[1:3], before.build[4:6]):
            raise Stop("The gimbal changed while the question was open. It is now: " + info.describe())
        return info

    # proving that the loader restarted
    def restart_loader(self, size):
        """Have the owner restart the loader, and prove that it restarted. Changes no flash.

        A begin command opens a transfer in the loader's RAM, and the loader is then seen to report
        it. Only after that does a loader without one prove a restart, which Session.begin() checks.
        Returns what runs now: an image that was already complete starts by itself.
        """
        self.started, marked = None, False
        try:
            self.link.clear()
            marked = self.link.status(proto.begin_frame(size), proto.CMD_BEGIN) == proto.ST_OK \
                and self.link.session_open() is True
        except LinkLost:
            self.connect(self.RETURN_S)
        self.ui.power_cycle("The loader must be restarted before it is safe to write. " + POWER_CYCLE)
        self.wait_until_gone(self.OWNER_S)
        info = self.identify(self.OWNER_S)
        if info.mode == "loader" and marked:
            if self.link.session_open() is False:
                self.started = self.link
            else:
                self.ui.say("The gimbal kept its power, so it did not restart.")
        return info

    def motors_on(self, info):
        """Whether the running replacement drives its motors. None means it did not say.

        The firmware does not refuse an update while motors run. It turns them off and restarts
        into the loader, so the owner must be asked before the request is sent.
        """
        if info.mode != "replacement" or not info.build[2]:
            return False                        # locked motors, or stock, which always goes limp
        reply = self.link.ask(proto.build_frame(a8_status.COMMAND), a8_status.COMMAND,
                              lambda p: len(p) == a8_status.LAYOUT.size)
        return None if reply is None else "motors_active" in a8_status.unpack(reply)["health"]

    def wait_until_gone(self, timeout):
        deadline = self.bus.now() + timeout
        try:
            while self.bus.now() < deadline:
                self.link.handle.read(0.25)
        except LinkLost:
            return
        raise Stop("The gimbal was not unplugged in time.")

    # writing
    def request_loader(self, size):
        """Ask the running firmware to restart into the loader. Success has no reply."""
        # From here the request may have been taken even if the connection drops.
        before, self.state = self.state, "asked"
        try:
            self.link.clear()
            self.link.handle.write(proto.begin_frame(size))
            reply = self.link.wait(proto.CMD_BEGIN, lambda p: p and p[0] in Link.STATUSES, 3.0)
        except LinkLost:
            return
        if reply is not None and reply[0] != proto.ST_OK:
            self.state = before
            raise Stop(f"The gimbal refused to start an update (status 0x{reply[0]:02x}).")

    def write(self, firmware, info):
        """Transfer the image. Every loop is bounded. Only Session.begin() permits a block."""
        image, requests, transfers, restarts = firmware.image, 0, 0, 0
        if info.mode == "loader":
            self.state = "loader"
        while True:
            self.unit_id = self.unit_id or info.unit_id
            if info.mode in ("stock", "replacement"):
                if transfers:
                    self.state = "written"      # only a complete image starts
                    return
                if requests or restarts:
                    self.state = "unchanged"    # it still runs its old firmware
                    self.ui.say(f"The gimbal now runs {info.mode} {info.version}.")
                if requests == self.REQUESTS:
                    raise Stop("The gimbal did not enter its loader.")
                requests += 1
                self.ui.say("Asking the gimbal to restart into its loader.")
                self.request_loader(len(image))
                info = self.identify(self.RETURN_S)
                self.started = self.link if info.mode == "loader" else None
                continue
            if info.mode != "loader" and info.version != NO_ANSWER:
                raise Stop("The gimbal does not answer in a way this tool understands.")
            if restarts > self.RESTARTS:
                raise Stop("The gimbal could not be restarted safely.")
            if info.mode != "loader":
                # Bytes from other software, or damaged ones, block the loader until it restarts.
                restarts += 1
                self.started = None
                self.ui.power_cycle("The gimbal stopped answering. " + POWER_CYCLE)
                self.wait_until_gone(self.OWNER_S)
                info = self.identify(self.OWNER_S)
                continue
            self.state = "loader"
            if transfers == self.TRANSFERS:
                raise Stop("The transfer failed three times.")
            session = Session(image, self.link, self.ui.progress, self.started)
            try:
                session.begin()
                transfers, restarts = transfers + 1, 0
                self.ui.say(f"Writing {firmware.name}. Do not unplug anything.")
                while session.next_block < session.blocks:
                    session.send_block()
                self.state = "finishing"
                session.finish()
                self.state = "written"
                return
            except Unproven:
                restarts += 1
                if restarts > self.RESTARTS:
                    raise Stop("The gimbal could not be restarted safely.") from None
                info = self.restart_loader(len(image))
                continue
            except proto.TransferError as error:
                self.state = "loader"           # a refused image is never marked ready
                raise Stop(f"{error}. The image was not accepted.") from None
            except (LinkLost, NoReply):
                self.started = None
                self.ui.say("The connection was interrupted. If you unplugged USB, plug it "
                            "back into the same socket. Looking for the same gimbal.")
            if not transfers:
                restarts += 1
            if session.finish_sent:
                # The loader may have marked the image ready.
                self.connect(self.RETURN_S)
                try:
                    self.link.clear()
                    info = self.same_unit(self.link.identify())
                    if info and info.mode in ("stock", "replacement") or self.link.status(
                            proto.finish_frame(len(image), sum(image)), proto.CMD_FINISH) == proto.ST_OK:
                        self.state = "written"
                        return
                except LinkLost:
                    pass
            info = self.identify(self.RETURN_S)

    # confirming
    def verify(self, firmware):
        """Success needs three matching, healthy answers in a row from the new firmware."""
        self.ui.power_cycle("The image is written. " + POWER_CYCLE)
        deadline, restarted, good, last = self.bus.now() + self.OWNER_S, False, 0, NO_ANSWER
        while self.bus.now() < deadline:
            try:
                info = self.same_unit(self.link.identify())
                if info is None or info.mode == "loader":
                    good = 0
                    if not info or not restarted:
                        pass                    # starting, or not unplugged yet
                    elif (still := self.link.session_open()):
                        restarted = False       # the loader still has this transfer in RAM
                        self.ui.power_cycle("The gimbal kept its power. " + POWER_CYCLE)
                    elif still is False:
                        self.state = "loader"
                        raise Stop("The new firmware did not start. The gimbal returned to its "
                                   "loader.", "Restart it and run the same command again." if firmware.stock else
                                   "Do not install this file again. Go back to stock: "
                                   "a8_update.py restore STOCK_FILE --write")
                    self.bus.sleep(0.5)
                    continue
                if not good:
                    deadline = min(deadline, self.bus.now() + self.VERIFY_S)
                problem, pending = self.judge(firmware, info)
                if problem:
                    raise Stop(problem)
                last = pending or NO_ANSWER
                good = 0 if pending else good + 1
                if good == 3:
                    return info
                self.bus.sleep(1.0)
            except LinkLost:
                restarted, good = True, 0
                self.connect(max(1.0, deadline - self.bus.now()))
        raise Stop(f"The new firmware was not confirmed in time: {last}.")

    @staticmethod
    def judge(firmware, info):
        """Return (problem, what it still waits for)."""
        if info.mode == "unknown":
            return f"This is not the expected gimbal: {info.version}.", None
        wanted = "stock" if firmware.stock else "replacement"
        if (info.mode, info.version) != (wanted, firmware.version):
            return f"The gimbal runs {info.mode} {info.version}, not {firmware.name}.", None
        if firmware.stock:
            return None, None
        _, kind, motors, health, word, build, faults = info.build
        if (kind, motors, word, build) != (KINDS[firmware.kind], firmware.motors,
                                           version_word(firmware.version), firmware.build_id):
            return "The gimbal runs a different build from the one in the package.", None
        if health not in (HEALTH_PENDING, HEALTH_OK, HEALTH_UNPROVEN) or faults:
            return f"The new firmware reports a fault (health {health}, 0x{faults:08x}).", None
        return None, {HEALTH_PENDING: "its self-test is not finished",
                      HEALTH_UNPROVEN: "it did not record that USB can reach it, so it will return to "
                                       "its loader after 8 starts"}.get(health)


def show(text):
    print(text, flush=True)     # a pipe or a file would otherwise hold "DO THIS NOW" back


# --- console and log ---------------------------------------------------------------
class Console:
    """Prints to the screen and the log. The unit's identifier stays out of the log."""

    def __init__(self, log=None, log_unit_id=False, out=show, read=input):
        self.log, self.log_unit_id, self.out, self.read = log, log_unit_id, out, read
        self.secrets, self.tenth = [], -1

    def hide(self, unit_id):
        if unit_id:
            self.secrets += [unit_id, unit_id[-4:]]

    def say(self, text, screen=True):
        # A full disk or closed terminal must not interrupt a transfer.
        if screen:
            try:
                self.out(text)
            except (OSError, ValueError):
                pass
        if self.log:
            if not self.log_unit_id:
                for secret in self.secrets:
                    text = text.replace(secret, "[not recorded]")
            try:
                self.log.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')} {text}\n")
                self.log.flush()
            except (OSError, ValueError):
                pass

    def progress(self, done, total):
        tenth = done * 10 // total
        if tenth != self.tenth:
            self.tenth = tenth
            self.say(f"  {tenth * 10}%")

    def power_cycle(self, text):
        self.say("DO THIS NOW: " + text)

    def confirm_motors(self, state):
        self.say(f"WARNING: {state}. The update turns them off at once and the camera drops. The "
                 "gimbal does not refuse. Disarm the vehicle, stop the motors and hold the camera.")
        self.type_exactly("turn the motors off")

    def confirm(self, description):
        self.say("This will replace the firmware on the gimbal. Support the camera: it goes limp.")
        self.type_exactly(description)

    def type_exactly(self, description):
        self.say("To continue, type exactly: " + description)
        try:
            answer = self.read("> ").strip()
        except EOFError:
            answer = ""
        if answer != description:
            raise Stop("The text did not match.")


# --- commands ----------------------------------------------------------------------
def command_check(args, ui):
    try:
        firmware = load_stock(args.file)
    except Refused as not_stock:
        try:
            firmware = load_package(args.file, args.allowed)
        except Refused as error:
            raise Refused(f"{error}. Also, {not_stock}") from None
    ui.say(f"{firmware.name}: {len(firmware.image)} bytes, SHA-256 "
           f"{hashlib.sha256(firmware.image).hexdigest()}")
    if not firmware.stock:
        ui.say(f"Kind {firmware.kind}, motors {'enabled' if firmware.motors else 'disabled'}, "
               f"build {firmware.build_id.hex()}")
        ui.say("The SHA-256 comes from the package itself. It detects damage. It does not show "
               "who made the package.")
    ui.say("All file checks passed. No gimbal was contacted.")


def command_identify(_args, ui, updater):
    info = updater.identify()
    ui.hide(info.unit_id)
    if info.mode == "unknown":
        raise Stop(f"A matching USB device gave an answer this tool does not know: {info.version}.")
    ui.say("Found: " + info.describe())
    if info.build:
        ui.say(f"Build {info.build[5].hex()}, health {info.build[3]}, faults 0x{info.build[6]:08x}")
    text, step = verdict(info)
    ui.say(text)
    if step:
        ui.say("NEXT: " + runnable(step))


def command_write(args, ui, updater, firmware):
    info = updater.identify()
    ui.hide(info.unit_id)
    if info.mode == "unknown":
        raise Stop(f"This is not an A8 mini in a known state: {info.version}.",
                   POWER_CYCLE + " Then run the same command again. Close programs that use serial ports, "
                   "such as ModemManager: their bytes can block the loader until its power is cut.")
    updater.unit_id = info.unit_id
    ui.say("Found: " + info.describe())
    if info.mode == "loader":
        updater.state = "loader"
    elif not firmware.stock:
        base = "replacement" if info.mode == "replacement" else info.version
        if base not in firmware.bases:
            raise Stop(f"This package does not support starting from {info.mode} {info.version}.")
    ui.say(f"Plan: replace it with {firmware.name}, {len(firmware.image)} bytes.")
    motors = updater.motors_on(info)
    if not firmware.stock and not firmware.motors:
        ui.say("The new firmware keeps the motors off. The gimbal will stay limp until you restore "
               "stock.")
    if not args.write:
        if motors is not False:
            ui.say("WARNING: the motors may be on. Installing would turn them off at once.")
        ui.say("Dry run. Nothing was written. Add --write to do it.")
        return
    if motors is not False:
        ui.confirm_motors("the motors are on" if motors else "the gimbal does not say whether its "
                          "motors are on")
    ui.confirm(info.describe())
    info = updater.recheck(info)
    if motors is False and updater.motors_on(info) is not False:
        raise Stop("The motors were turned on while the question was open.")
    updater.write(firmware, info)
    known = updater.unit_id
    found = updater.verify(firmware)
    ui.hide(found.unit_id)
    ui.say(f"SUCCESS. The gimbal runs {firmware.name}" +
           ("." if firmware.stock else f", build {firmware.build_id.hex()}, and reports healthy. "
            "It has recorded that USB can reach it."))
    if not known:
        ui.say("The gimbal could not be identified while it was in its loader. This result is for the "
               "one that is connected now. Check that it is the same one.")


def parser():
    top = argparse.ArgumentParser(description="Install or restore A8 mini gimbal firmware over "
                                  "USB. Writing needs --write. Never tried on hardware.")
    commands = top.add_subparsers(dest="command", required=True)
    for name, text in (("check", "check a package or stock image, without a gimbal"),
                       ("identify", "show what the connected gimbal runs, without changing it"),
                       ("install", "install a replacement package"),
                       ("restore", "put stock firmware back")):
        command = commands.add_parser(name, help=text)
        if name != "identify":
            command.add_argument("file")
        if name in ("check", "install"):
            for kind in ("diagnostic", "simulation", "bench"):
                command.add_argument(f"--allow-{kind}", dest="allowed", action="append_const",
                                     const=kind, default=[], help=f"accept a {kind} image")
        if name == "install":
            command.add_argument("--stock", help="stock image to go back to (required)")
        if name in ("install", "restore"):
            command.add_argument("--write", action="store_true", help="really write")
        command.add_argument("--log-dir", default=".", help="folder for the log file")
        command.add_argument("--log-unit-id", action="store_true",
                             help="record the unit's identifier in the log")
    return top


def run(args, bus_factory, ui):
    """Run one command. Return the exit status after telling the owner where things stand."""
    updater, problem, advice = None, None, None
    try:
        firmware = None
        if args.command == "check":
            command_check(args, ui)
            return OK
        if args.command == "install":
            if not args.stock:
                raise Refused("install needs --stock FILE: a stock image to go back to")
            firmware, stock = load_package(args.file, args.allowed), load_stock(args.stock)
            ui.say(f"Package checked: {firmware.name}. Way back checked: {stock.name}.")
        elif args.command == "restore":
            firmware = load_stock(args.file)
            ui.say(f"Image checked: {firmware.name}.")
        updater = Updater(bus_factory(), ui)
        if firmware is None:
            command_identify(args, ui, updater)
        else:
            command_write(args, ui, updater, firmware)
        return OK
    except (Refused, Stop) as error:
        problem, advice = str(error), getattr(error, "step", None)
    except KeyboardInterrupt:
        problem = "Stopped by you."
    except PortUnavailable as error:
        problem = str(error)
    except LinkLost:
        problem = "The USB connection was lost."
    except Exception as error:  # the owner must still learn the gimbal's state
        problem = f"Unexpected error in this tool: {type(error).__name__}: {error}"
    finally:
        if updater:
            try:
                updater.close()
            except BaseException:  # a port that is already gone, or a second Ctrl-C
                pass
    code, state, step = STATES[updater.state if updater else "unchanged"]
    ui.say("STOPPED: " + problem)
    ui.say("STATE: " + (state if updater else "No gimbal was contacted."))
    ui.say("NEXT: " + runnable(advice or step, args.file if args.command == "restore" else getattr(args, "stock", None)))
    return code


def main(argv=None):
    args = parser().parse_args(argv)

    def system_bus():
        from a8_usb_serial import SystemBus     # the only use of the real serial code
        return SystemBus()

    def interrupted(_number, _frame):
        for name in names:          # once is enough: the state must still be printed
            signal.signal(name, signal.SIG_IGN)
        raise KeyboardInterrupt
    names = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
    for name in names:
        signal.signal(name, interrupted)
    stem = os.path.join(args.log_dir, "a8_update-" + time.strftime("%Y%m%d-%H%M%S"))
    path, count = stem + ".log", 1
    try:
        while True:
            try:
                log = open(path, "x", encoding="utf-8")
                break
            except FileExistsError:
                count += 1
                path = f"{stem}-{count}.log"
                if count > 1000:
                    raise
    except OSError as error:
        print(f"STOPPED: cannot create the log file {path}: {error.strerror}\n"
              "STATE: No gimbal was contacted.\nNEXT: Use --log-dir with a folder you can write to.")
        return REFUSED
    ui = Console(log, args.log_unit_id)
    ui.say(f"Command: {args.command}", screen=False)
    code = run(args, system_bus, ui)
    ui.say(f"Exit status {code}", screen=False)
    try:
        log.close()
        print(f"Log: {path}")
    except OSError as error:
        print(f"The log is incomplete: {error.strerror}")
    return code


if __name__ == "__main__":
    import a8_update            # one copy of LinkLost, shared with a8_usb_serial
    sys.exit(a8_update.main())
