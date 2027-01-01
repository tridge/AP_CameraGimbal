"""A simulated A8 mini on a simulated USB bus, for test_a8_update.py. No real port is used.

The factory loader and stock applications 0.4.9 and 0.4.12 are the original code in Unicorn.
ReplacementModel is NOT firmware. It is a stand-in that answers the identity questions.
"""

from __future__ import annotations
import hashlib
import json
import os
import struct

from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_R0

import a8_loader_protocol as proto
import a8_status
import a8_update as up
from a8_original import (APP, FLASH, LOADER_RX_RING, READY, READY_WORD, SAVED_HI, SAVED_LO, Loader,
                         StockApplication, load_image, patch)

SAVED = slice(SAVED_LO - FLASH, SAVED_HI - FLASH)
UID_ADDRESS = 0x1FFFF7F0


def vendor_image():
    path = os.environ.get("A8_MCU_IMAGE_0412") or os.path.join(
        os.path.dirname(os.environ["A8_MCU_IMAGE"]), "..", "vendor", "gimbal-v0.4.12-svn10733.bin")
    with open(path, "rb") as handle:
        return handle.read()


def stock_049():
    return load_image()[APP - FLASH:APP - FLASH + 258048]


def replacement(version="1.0.0", kind="release", motors=True, size=0x1234, sp=0x20010000,
                build=b"\x5a" * 16, block=True):
    """An image that satisfies every rule. Its code only loops."""
    image = bytearray(b"\x11" * size)
    image[:64] = struct.pack("<16I", sp, *[APP + 0x401] * 6, 0, 0, 0, 0, *[APP + 0x401] * 2, 0,
                             *[APP + 0x401] * 2)
    image[0x200:0x202] = proto.MARKER
    image[0x400:0x402] = b"\xfe\xe7"
    if block:
        up.BLOCK.pack_into(image, 0x300, up.BLOCK_MAGIC, 1, up.KINDS[kind], motors, 0,
                           up.version_word(version), build, APP + 0x300)
    return bytes(image)


def manifest(image, version="1.0.0", kind="release", motors=True, build=b"\x5a" * 16, **changes):
    result = dict(schema=1, product="SIYI A8 mini", mcu="N32G4FR", kind=kind,
                  motors_enabled=motors, version=version, build_id=build.hex(),
                  link_address="0x08003800", bases=["0.4.9", "0.4.12", "replacement"],
                  file="gimbal.bin", size=len(image), sha256=hashlib.sha256(image).hexdigest())
    result.update(changes)
    return result


def write_package(folder, image, data=None):
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, "gimbal.bin"), "wb") as handle:
        handle.write(image)
    with open(os.path.join(folder, "manifest.json"), "w", encoding="utf-8") as handle:
        json.dump(data or manifest(image), handle)
    return folder


class SimLoader(Loader):
    """The original loader. exchange() also returns if the loader stops taking bytes."""

    stuck, last = 0, None

    def exchange(self, data):
        reply = super().exchange(data)
        if len(data) >= len(up.FLUSH) and not self.power_lost:   # let it parse what it took
            self.quiet, self.patience = 0, 100
            self.run(self.uc.reg_read(UC_ARM_REG_PC))
            reply = bytes(self.from_loader)
        return reply

    def _tick(self):
        super()._tick()
        head, tail = self.r16(LOADER_RX_RING), self.r16(LOADER_RX_RING + 2)
        self.stuck = self.stuck + 1 if head != tail and tail == self.last else 0
        self.last = tail
        if self.stuck > 100:
            self.stuck = 0
            self.uc.emu_stop()


class Stock049(StockApplication):
    PC_LINK_WRITE = 0x08031D8C

    def __init__(self, image, uid):
        super().__init__(image)
        self.uc.mem_write(UID_ADDRESS, uid)
        self.sent = bytearray()
        self.at(self.PC_LINK_WRITE, self._pc_link_write)
        if not self.start():
            raise AssertionError(f"stock application did not start: {self.faults}")

    def _pc_link_write(self):
        buffer, size = self.uc.reg_read(UC_ARM_REG_R0), self.uc.reg_read(UC_ARM_REG_R0 + 1)
        self.sent += self.uc.mem_read(buffer, size)
        self._return(size)

    def exchange(self, data):
        self.sent.clear()
        self.usb_receive(data)
        while self.pc_link and not self.resets:
            self.call(self.PROTOCOL_POLL)
        assert not self.faults, self.faults
        return bytes(self.sent)


class Stock0412(Stock049):
    OS_START, PROTOCOL_INIT, PROTOCOL_POLL = 0x08012C5C, 0x080321EC, 0x08032340
    PC_LINK_READ, PC_LINK_WRITE = 0x08031D36, 0x08031D48
    LOG_OUTPUT = (0x0801D9CC, 0x0801D9B4, 0x0801D908)


class ReplacementModel:
    """Stand-in for the replacement firmware's USB side, as this tool expects it."""

    def __init__(self, flash, uid, unit):
        self._flash, self.uid, self.unit, self.resets = bytearray(flash), uid, unit, 0
        offset = flash.index(up.BLOCK_MAGIC, APP - FLASH)
        _, _, self.kind, self.motors, _, self.word, self.build, _ = up.BLOCK.unpack_from(flash, offset)
        self.parser = bytearray()

    def flash(self):
        return bytes(self._flash)

    def exchange(self, data):
        out = b""
        self.parser += data
        while (start := self.parser.find(b"\xaa\x00\x02")) >= 0 and len(self.parser) >= start + 12:
            end = start + 11 + self.parser[start + 3]
            if len(self.parser) <= end:
                break
            frame = bytes(self.parser[start:end + 1])
            del self.parser[:end + 1]
            if frame[-1] == 0x66 and frame[7:10] == b"\xd0\x2e\xf0":
                out += self.answer(frame[10], frame[11:-1])
        return out

    def answer(self, command, payload):
        def reply(body):
            return proto.build_frame(command, body, device=0xD0, src=0x2E)
        if command == up.CMD_VERSION:
            unit = b"73022" + hashlib.sha256(self.uid).hexdigest()[:5].encode() + b"\0\0"
            unit = self.unit.hardware_id or unit
            return reply(struct.pack("<II", self.word, 0x73000201) + unit)
        if command == up.CMD_BUILD:
            values = dict(kind=self.kind, motors=self.motors, health=1, word=self.word,
                          build=self.build, faults=0)
            values.update(self.unit.model_changes)
            return reply(up.BUILD_REPLY.pack(1, *values.values()))
        if command == a8_status.COMMAND and not self.unit.mute_status:
            values = [0] * len(a8_status.FIELDS)
            values[0], values[1] = 2, self.build + bytes(4)
            values[a8_status.FIELDS.index("health")] = 1 << 8 if self.unit.armed else 0
            return reply(a8_status.LAYOUT.pack(*values))
        if command == proto.CMD_BEGIN:      # as the firmware: motors that run are turned off
            size = int.from_bytes(payload[:4], "little")
            if not proto.IMAGE_MIN <= size <= proto.FLASH_WINDOW_MAX:
                return reply(b"\xf3\0")
            self._flash[READY - FLASH:READY - FLASH + 4] = b"\xff" * 4
            self.resets += 1
        return b""


class Unit:
    """One gimbal. Its flash survives power cuts. cpu is whatever runs at the moment."""

    def __init__(self, flash=None, uid=bytes(range(1, 13)), location="1-2"):
        flash = flash or patch(load_image(), READY, READY_WORD.to_bytes(4, "little"))
        self.uid, self.location, self.product = uid, location, "N32G4FR Port"
        self.present, self.returns, self.model_changes, self.armed = True, None, {}, False
        self.mute_status = False
        self.hardware_id, self.boots, self.replies = None, 0, []
        self.boot(flash)

    def boot(self, flash=None):
        flash = flash or self.cpu.flash()
        self.boots += 1
        loader = SimLoader(flash)
        self.mode = loader.start()
        self.cpu = loader
        if self.mode == "application":
            image = flash[APP - FLASH:]
            if image.startswith(stock_049()):
                self.cpu, self.mode = Stock049(flash, self.uid), "0.4.9"
            elif image.startswith(vendor_image()):
                self.cpu, self.mode = Stock0412(flash, self.uid), "0.4.12"
            elif up.BLOCK_MAGIC in image[:0x2000]:
                self.cpu, self.mode = ReplacementModel(flash, self.uid, self), "replacement"
        if self.hardware_id is None and isinstance(self.cpu, StockApplication):
            reply = self.cpu.exchange(proto.build_frame(up.CMD_VERSION))
            self.hardware_id = reply[19:31]

    def flash(self):
        return self.cpu.flash()


class Bus:
    """In-memory USB bus with its own clock.

    on_write(data) and on_read(data) may change the bytes, and may call unplug().
    """

    def __init__(self, *units):
        self.units, self.clock, self.opened = list(units), 0.0, 0
        self.on_write = self.on_read = lambda data: data
        self.on_time = lambda: None
        self.extra_ports = []

    def now(self):
        return self.clock

    def sleep(self, seconds):
        assert self.clock < 20000, "the tool is stuck"
        self.clock += seconds
        for unit in self.units:
            if unit.returns is not None and self.clock >= unit.returns:
                unit.present, unit.returns = True, None
        self.on_time()

    def unplug(self, unit, power=True, back=2.0):
        """Pull the cable, and the power too unless told otherwise. back=None: never returns."""
        unit.present, unit.replies = False, []
        unit.returns = None if back is None else self.clock + back
        if power:
            unit.boot()

    def list(self):
        return self.extra_ports + [
            up.Port(f"/sim/{i}", unit.location, *up.USB_ID, unit.product)
            for i, unit in enumerate(self.units) if unit.present]

    def open(self, port):
        self.opened += 1
        return Handle(self, self.units[int(port.path.rsplit("/", 1)[1])])


class Handle:
    def __init__(self, bus, unit):
        self.bus, self.unit, self.boots, self.dead = bus, unit, unit.boots, False

    def check(self):
        self.dead |= not self.unit.present
        if self.dead:
            raise up.LinkLost("simulated")

    def write(self, data):
        self.check()
        data = self.bus.on_write(bytes(data))
        self.check()
        if data:
            self.reply(self.unit.cpu.exchange(data))
        if self.unit.cpu.resets:
            self.bus.unplug(self.unit, back=1.5)

    def reply(self, data):
        data = self.bus.on_read(data) if data else data
        if isinstance(data, tuple):             # (bytes, delay in seconds)
            self.unit.replies.append((self.bus.clock + data[1], data[0]))
        elif data:
            self.unit.replies.append((self.bus.clock, data))

    def read(self, timeout):
        self.check()
        ready = [item for item in self.unit.replies if item[0] <= self.bus.clock]
        if not ready:
            self.bus.sleep(max(timeout, 0.001))
            self.check()
            ready = [item for item in self.unit.replies if item[0] <= self.bus.clock]
        self.unit.replies = [item for item in self.unit.replies if item not in ready]
        return b"".join(data for _, data in ready)

    def close(self):
        self.dead = True


class Owner(up.Console):
    """Follows the instructions on the screen, unless a test makes it behave badly."""

    def __init__(self, bus, **kw):
        super().__init__(out=self.record, read=self.type, **kw)
        self.bus, self.lines = bus, []
        self.answer = None
        self.on_power_cycle = self.cycle
        self.cycles = 0

    def record(self, text):
        self.lines.append(text)

    @property
    def text(self):
        return "\n".join(self.lines)

    def type(self, _prompt):
        if self.answer is not None:
            return self.answer
        return self.lines[-1].split("type exactly: ")[1]

    def cycle(self):
        for unit in self.bus.units:
            if unit.present:
                self.bus.unplug(unit, back=5.0)

    def power_cycle(self, text):
        super().power_cycle(text)
        self.cycles += 1
        self.on_power_cycle()
