"""Register-level model of the A8's USB device peripheral, and a USB host that drives it.

The register behaviour was read off the factory driver (loader 0.2.1, application 0.4.9) as
it runs: which bits it toggles, which it clears by writing zero, where it puts buffers and
what it expects after each transfer. Hardware rules the driver relies on but does not show,
such as automatic NAK after a transfer, follow the STM32F1 peripheral this one resembles.
Both factory programs enumerate and work against this model, which is its calibration.

Not modelled: electrical levels, bit timing, clock accuracy, CRC and bit-stuff errors on the
wire, silicon errata, and the real host's timing.
"""
import struct

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE

EP, CTRL, STS, FRAME, ADDRESS, TABLE = (0x40005C00 + x for x in (0, 0x40, 0x44, 0x48, 0x4C, 0x50))
PACKET_RAM, PULL_UP, RCC_CFG, RCC_APB1 = 0x40006000, 0x40001820, 0x40021004, 0x4002101C
CTR, ERR, WAKE, SUSPEND, RESET, SOF = (1 << n for n in (15, 13, 12, 11, 10, 9))
DISABLED, STALL, NAK, VALID = range(4)
TOGGLED = 0x7070   # status and data toggle bits change where a one is written
CLEARED = 0x8080   # completion flags clear where a zero is written
PLAIN = 0x070F


class Usb:
    def __init__(self, uc, read32):
        self.uc, self.r32 = uc, read32
        self.violations = []
        self.power_on()
        uc.hook_add(UC_HOOK_MEM_READ, self._read, begin=EP, end=EP + 0x5F)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._write, begin=EP, end=EP + 0x5F)
        uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, self._packet_ram, begin=PACKET_RAM, end=PACKET_RAM + 0x3FF)

    def power_on(self):
        self.ep = [0] * 8
        self.ctrl, self.sts, self.address, self.table, self.frame = 3, 0, 0, 0, 0
        self.writes = []
        self.frames = False     # a host sends frame markers

    # Registers
    def clocked(self):
        return bool(self.r32(RCC_APB1) >> 23 & 1)

    def clock_48mhz(self):
        """Crystal x18 = 144 MHz as system clock, divided by 3 for USB."""
        cfg = self.r32(RCC_CFG)
        return cfg >> 22 & 3 == 3 and cfg & 0x003F0000 == 0x00050000 and cfg & 3 == 2 or \
            (cfg >> 22 & 3 == 3 and cfg & 0x08050000 == 0x08050000)

    def attached(self):
        return self.clocked() and self.clock_48mhz() and bool(self.r32(PULL_UP) >> 28 & 1) and not self.ctrl & 3

    def _completed(self):
        for n, value in enumerate(self.ep):
            if value & CLEARED:
                return CTR | (0x10 if value & 0x8000 else 0) | n
        return 0

    def status(self):
        return self.sts & 0x7F00 | self._completed()

    def irq(self):
        """Level of the normal-priority interrupt line."""
        return self.clocked() and bool(self.status() & self.ctrl & 0xFF00)

    def _check(self):
        if not self.clocked():
            self.violations.append("USB register used without its clock")

    def _read(self, uc, _access, a, _size, _value, _data):
        self._check()
        value = {CTRL: self.ctrl, STS: self.status(), FRAME: self.frame, ADDRESS: self.address,
                 TABLE: self.table}.get(a & ~3, self.ep[(a - EP) // 4 & 7] if a < EP + 0x20 else 0)
        uc.mem_write(a & ~3, struct.pack("<I", value))

    def _write(self, _uc, _access, a, size, value, _data):
        self._check()
        if size == 1 or a & 3:
            self.violations.append(f"partial USB register write at {a:#x}")
        value &= 0xFFFF
        self.writes.append((a, value))
        if a < EP + 0x20:
            old = self.ep[(a - EP) // 4]
            self.ep[(a - EP) // 4] = (old & 0x0800 | value & PLAIN | old & value & CLEARED |
                                      (old ^ value) & TOGGLED)
        elif a == CTRL:
            self.ctrl = value
            if value & 1:       # forced reset holds the endpoints and flags
                self.ep, self.sts, self.address = [0] * 8, 0, 0
        elif a == STS:
            self.sts &= value
        elif a == ADDRESS:
            self.address = value & 0xFF
        elif a == TABLE:
            self.table = value & 0xFFF8

    def _packet_ram(self, _uc, _access, a, size, _value, _data):
        self._check()
        if (a & 3) + min(size, 2) > 2:
            self.violations.append(f"packet RAM access to an unimplemented half at {a:#x}")

    # Packet RAM: 256 halfwords, each in its own 32-bit slot
    def half(self, offset, value=None):
        if offset >= 512:
            self.violations.append(f"packet RAM offset {offset:#x}")
            return 0
        a = PACKET_RAM + 2 * (offset & ~1)
        if value is None:
            return struct.unpack("<H", self.uc.mem_read(a, 2))[0]
        self.uc.mem_write(a, struct.pack("<H", value))

    def _load(self, offset, count):
        return b"".join(struct.pack("<H", self.half(offset + i)) for i in range(0, count, 2))[:count]

    # Bus side
    def bus_reset(self):
        if not self.attached():
            return
        self.frames = True
        self.ep = [value & CLEARED for value in self.ep]
        self.address = 0
        self.sts |= RESET

    def start_of_frame(self):
        self.frame = self.frame + 1 & 0x7FF
        self.sts |= SOF

    def idle(self):
        self.frames = False
        self.sts |= SUSPEND

    def wake(self):
        self.frames = True
        self.sts |= WAKE

    def _find(self, address, number):
        if not self.attached() or not self.address & 0x80 or self.address & 0x7F != address or self.sts & RESET:
            return None
        return next((n for n, v in enumerate(self.ep) if v & 15 == number), None)

    def _receive(self, n, data, setup):
        entry = self.table + 8 * n
        limit = self.half(entry + 6) >> 10
        room = (limit & 31) * 2 if not limit & 32 else ((limit & 31) + 1) * 32
        if len(data) > room:
            self.sts |= ERR
            return False
        base = self.half(entry + 4)
        for i in range(0, len(data), 2):
            self.half(base + i, struct.unpack("<H", data[i:i + 2].ljust(2, b"\xa5"))[0])
        self.half(entry + 6, limit << 10 | len(data))
        value = self.ep[n] & ~0x3800 | 0x8000 | NAK << 12 | (0x800 if setup else 0)
        value = value & ~0x0070 | 0x4000 | NAK << 4 | 0x40 if setup else value ^ 0x4000
        self.ep[n] = value
        return True

    def setup(self, address, number, data):
        """True if acknowledged. A control endpoint may not refuse, but it can be lost."""
        n = self._find(address, number)
        if n is None or self.ep[n] >> 9 & 3 != 1 or not self.ep[n] >> 12 & 3 or self.ep[n] & 0x8000:
            return None
        return True if self._receive(n, data, True) else None

    def out(self, address, number, toggle, data, damaged=False):
        """Returns "ack", "nak", "stall" or None for no answer."""
        n = self._find(address, number)
        state = self.ep[n] >> 12 & 3 if n is not None else DISABLED
        if state == DISABLED:
            return None
        if state != VALID:
            return ("", "stall", "nak")[state]
        if damaged:
            self.sts |= ERR
            return None
        if toggle != self.ep[n] >> 14 & 1:
            return "ack"        # a repeat whose first acknowledgement was lost
        if self.ep[n] & 0x100 and self.ep[n] >> 9 & 3 == 1 and data:
            self.ep[n] = self.ep[n] & ~0x3000 | STALL << 12
            return "stall"
        return "ack" if self._receive(n, data, False) else None

    def in_(self, address, number, lose_ack=False):
        """Returns (toggle, data), "nak", "stall" or None."""
        n = self._find(address, number)
        state = self.ep[n] >> 4 & 3 if n is not None else DISABLED
        if state == DISABLED:
            return None
        if state != VALID:
            return ("", "stall", "nak")[state]
        entry = self.table + 8 * n
        answer = self.ep[n] >> 6 & 1, self._load(self.half(entry), self.half(entry + 2) & 0x3FF)
        if not lose_ack:
            self.ep[n] = self.ep[n] & ~0x30 | NAK << 4 | 0x80
            self.ep[n] ^= 0x40
        return answer


class HostError(AssertionError):
    pass


class Interrupted(Exception):
    """The chosen transaction was reached. The device has not reacted to it yet."""


class Host:
    """A patient host. step() lets the device run for a moment and serves its interrupts."""

    RETRIES = 400

    def __init__(self, usb, step):
        self.usb, self.step = usb, step
        self.address, self.in_toggle, self.out_toggle = 0, {}, {}
        self.transactions, self.stop_at = 0, None

    def reset(self):
        self.usb.bus_reset()
        self.address, self.in_toggle, self.out_toggle = 0, {}, {}
        self.step()

    def _retry(self, action, what):
        for _ in range(self.RETRIES):
            result = action()
            if result == "stall":
                raise HostError(f"stall: {what}")
            if result is not None and result != "nak":
                self.transactions += 1
                if self.transactions == self.stop_at:
                    raise Interrupted
                return result
            self.step()
        raise HostError(f"no answer: {what}")

    def setup(self, request):
        self._retry(lambda: self.usb.setup(self.address, 0, request), "setup " + request.hex())
        self.step()

    def read(self, length, number=0, toggle=None, packet=64):
        data, toggle = b"", self.in_toggle.get(number, 0) if toggle is None else toggle
        while len(data) < length:
            got, part = self._retry(lambda: self.usb.in_(self.address, number), f"in {number}")
            self.step()
            if got != toggle:
                continue
            toggle ^= 1
            data += part
            if len(part) < packet:
                break
        self.in_toggle[number] = toggle
        return data

    def write(self, data, number=0, toggle=None, packet=64):
        toggle = self.out_toggle.get(number, 0) if toggle is None else toggle
        for i in range(0, len(data) or 1, packet):
            self._retry(lambda: self.usb.out(self.address, number, toggle, data[i:i + packet]), f"out {number}")
            toggle ^= 1
            self.step()
        self.out_toggle[number] = toggle

    def control(self, kind, request, value=0, index=0, length=0, data=b""):
        """One whole control transfer. Returns the data for an IN request."""
        length = len(data) or length
        self.setup(struct.pack("<BBHHH", kind, request, value, index, length))
        if kind & 0x80 and length:
            answer = self.read(length, toggle=1)
            self.write(b"", toggle=1)
            return answer
        if data:
            self.write(data, toggle=1)
        if self.read(1, toggle=1) != b"":
            raise HostError("status stage carried data")
        return b""

    def descriptor(self, kind, index=0, length=255, language=0):
        return self.control(0x80, 6, kind << 8 | index, language, length)

    STAGES = ("device-8", "address", "device", "configuration-9", "configuration", "language", "strings",
              "configure", "line-coding", "line-state", "read-line-coding")
    LINE = struct.pack("<IBBB", 115200, 0, 0, 8)

    def enumerate(self, address=5, stop_after=None):
        """What a desktop system sends when the device appears. Returns every answer."""
        seen = {}
        self.reset()

        def stage(name, action):
            if stop_after is None or stop_after not in seen:
                seen[name] = action()

        def assign():
            self.control(0, 5, address)
            self.address = address

        stage("device-8", lambda: self.descriptor(1, 0, 64)[:18])
        stage("address", assign)
        stage("device", lambda: self.descriptor(1, 0, 18))
        stage("configuration-9", lambda: self.descriptor(2, 0, 9))
        stage("configuration", lambda: self.descriptor(2))
        stage("language", lambda: self.descriptor(3, 0))
        stage("strings", lambda: [self.descriptor(3, i, 255, 0x409) for i in (1, 2, 3)])
        stage("configure", lambda: self.control(0, 9, 1))
        stage("line-coding", lambda: self.control(0x21, 0x20, data=self.LINE))
        stage("line-state", lambda: self.control(0x21, 0x22, 3))
        stage("read-line-coding", lambda: self.control(0xA1, 0x21, length=7))
        return seen

    def send(self, data, packet=64):
        self.write(data, 3, packet=packet)

    def collect(self, steps=40):
        """Everything the device sends until it stays quiet for that many steps."""
        data, quiet = b"", 0
        while quiet < steps:
            answer = self.usb.in_(self.address, 1)
            self.step()
            if isinstance(answer, tuple):
                if answer[0] == self.in_toggle.get(1, 0):
                    self.in_toggle[1] = answer[0] ^ 1
                    data += answer[1]
                quiet = 0
            else:
                quiet += 1
        return data
