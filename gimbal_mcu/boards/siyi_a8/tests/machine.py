"""Offline model of the A8 board for the built image and the factory loader.

The Cortex-M4 code runs in Unicorn. Exceptions, SysTick, SPI2 with DMA, flash, watchdog,
ADC, UART DMA, GPIO and reset are modelled here from the recovered facts. Time advances
with waiting, transfers and instruction counts, so it is not cycle accurate. A pass says
what the code does, never how the board or a motor responds.
"""
import os
import random
import struct
import subprocess
from pathlib import Path

from unicorn import (UC_ARCH_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MODE_MCLASS,
                     UC_MODE_THUMB, Uc, UcError)
from unicorn.arm_const import *

ARM = os.environ.get("A8_ARM", "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-")
FLASH, APP, STATE, READY = 0x08000000, 0x08003800, 0x0807F800, 0x55AA55AA
SETTINGS = 0x0807C000  # two pages of saved settings
MARKS = 0x0807D000  # the guard's own page, the last of the application window
RESET_FLAGS = 0x40021024
FF = 0xFFFFFFFF
LOADER_LOOP = 0x08002820
RETURN = 0x10000000  # stands in for EXC_RETURN
RETAINED = 0x20010400
GPIO = {"A": 0x40010800, "B": 0x40010C00, "C": 0x40011000, "D": 0x40011400}
PHASES = [(0x40000838, "B", 7), (0x4000083C, "B", 8), (0x40000840, "B", 9),
          (0x40000434, "C", 6), (0x40000438, "C", 7), (0x4000043C, "C", 8),
          (0x40000038, "A", 1), (0x4000003C, "A", 2), (0x40000040, "A", 3)]
COMPARES = [p[0] for p in PHASES]
CALIBRATION_RANGE = range(0x0807D800, 0x0807F800)
TICK, SPI, PENDSV, HARDFAULT = 15, 30, 14, 3
PRIORITY = {TICK: 0x00, SPI: 0x40, PENDSV: 0xC0}  # as documented. Runs use the registers
REGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR,
        UC_ARM_REG_PC)
FLOATS = [getattr(__import__("unicorn.arm_const", fromlist=["x"]), f"UC_ARM_REG_S{i}") for i in range(32)]


class PowerCut(Exception):
    pass


class Names(dict):
    """Addresses by short name. A name that exists twice has no address, so no test takes the wrong one."""
    def __init__(self):
        super().__init__()
        self.twice = set()

    def __getitem__(self, name):
        if name in self.twice:
            raise KeyError(f"{name} exists more than once in this image")
        return super().__getitem__(name)


def symbols(elf):
    out = subprocess.run([ARM + "nm", "-C", str(elf)], capture_output=True, text=True, check=True).stdout
    found = Names()
    for line in out.splitlines():
        address, _, name = line.split(" ", 2)
        name = name.replace("(anonymous namespace)::", "").split("(")[0].split("::")[-1]
        if not address:
            continue  # asked for by the build but not written yet
        if name in found:
            found.twice.add(name)
        found[name] = int(address, 16) & ~1 if int(address, 16) < 0x20000000 else int(address, 16)
    return found


def calibration(heater=20.0, aims=(1000.0, 1200.0, 1400.0)):
    """Synthetic records in the recovered layout. No unit data."""
    page = bytearray(b"\0" * 0x2000)
    page[0] = 8
    page[0x800] = 7
    for i, aim in enumerate(aims):
        struct.pack_into("<f", page, 0x80C + 16 * i, aim)
        page[0x810 + 16 * i] = 0x1C + 16 * i
    page[0x1000:0x1003] = bytes([5, 0x4C, 0x5C])
    struct.pack_into("<3f", page, 0x1028, 1.0, 1.0, 1.0)
    page[0x1800] = 9
    struct.pack_into("<f", page, 0x181C, heater)
    return bytes(page)


def flash_image(app, loader=None, marks=(), ready=READY, records=None, extra=()):
    image = bytearray(b"\xff" * 0x80000)
    if loader:
        image[:0x3800] = loader
    image[0x3800:0x3800 + len(app)] = app
    image[0x7D800:0x7F800] = records if records is not None else calibration()
    struct.pack_into(f"<I{len(extra)}I", image, 0x7F800, ready, *extra)
    struct.pack_into(f"<{len(marks)}I", image, 0x7D000, *marks)
    return image


class Machine:
    def __init__(self, image, names, seed=1):
        self.names = names
        self.random = random.Random(seed)
        self.flash = bytes(image)
        self.ram = self.random.randbytes(0x24000)
        self.violations = []
        self.flash_ops = 0
        self.flash_log = []      # "program" or "erase", one per operation
        self.cut = None          # (operation index, "before" | "torn" | "after")
        self.flash_refuses = self.erase_refuses = False
        self.bad_words = ()         # indexes of mark words that stay blank
        self.flash_busy = False
        self.transmit_hang = set()  # ports 3 and 5
        self.receive_dead = set()   # ports whose receive DMA cannot be enabled
        self.serial_error = {}      # port: status flags that return at every read
        self.adc_hang = False
        self.flags = 0
        self.crystal = True
        self.spi_hang = False
        self.hang_step = None     # (chip, receive buffer) of a transfer that never ends
        self.hide_extra = False   # a byte too many is not reported by the status register
        self.imu = {0x75: 0x3D}
        self.imu_noise = True
        self.temperature = 30.0
        self.imu_raw = (0, 4096, 0, 0, 0, 0)  # level and still
        self.sense = None        # called before each IMU read, to set imu_raw and encoders
        self.encoders = [1000, 1200, 1400]
        self.encoder_registers = [[(37 * r + 11 * e + 5) & 0xFF for r in range(32)] for e in range(3)]
        self.encoder_words = set()  # every word sent to an encoder
        self.encoder_latch = None
        self.adc = {(1, c): 2048 for c in range(18)} | {(2, c): 2048 for c in range(18)}
        self.adc[2, 13] = 1400
        self.hooks_at = {}
        self.chunk = 3000     # instructions between looks at the interrupts
        self.elapsed = None   # gives the microseconds of the last instructions, else a guess
        self.time = 0.0
        self.uc = None

    # Memory helpers
    def r32(self, a):
        return struct.unpack("<I", self.uc.mem_read(a, 4))[0]

    def w32(self, a, v):
        self.uc.mem_write(a, struct.pack("<I", v & FF))

    def get(self, name):
        return self.r32(self.names[name])

    def put(self, name, value, index=0):
        data = struct.pack("<f", value) if isinstance(value, float) else struct.pack("<I", value)
        self.uc.mem_write(self.names[name] + 4 * index, data)

    def state_words(self):
        return struct.unpack("<512I", self.flash[0x7F800:])

    def marks(self):
        """The guard's page without its unused tail."""
        page = list(struct.unpack("<512I", self.uc.mem_read(MARKS, 2048)))
        while page and page[-1] == FF:
            page.pop()
        return page

    def at(self, name, action):
        """Run action(machine) whenever the named function is entered."""
        address = name if isinstance(name, int) else self.names[name]
        known = address in self.hooks_at
        self.hooks_at[address] = action
        if self.uc and not known:
            self._hook_code(address)

    # Reset and power
    def reset(self, power_loss=False, watchdog_s=5.0):
        if self.uc:
            self.flash = bytes(self.uc.mem_read(FLASH, 0x80000))
            self.ram = bytes(self.uc.mem_read(0x20000000, 0x24000))
        # Cause bits pile up until someone clears them. Power loss starts afresh.
        cause = None if power_loss else getattr(self, "reset_cause", None)
        flags = 0x0C000000 if cause is None else self.flags | {"software": 1 << 28}.get(cause, 1 << 29)
        self.flags = flags
        if power_loss:
            self.ram = self.random.randbytes(0x24000)
        u = self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        u.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M4)
        u.mem_map(FLASH, 0x80000)
        u.mem_write(FLASH, self.flash)
        u.mem_map(0x20000000, 0x24000)
        u.mem_write(0x20000000, self.ram)
        u.mem_map(RETURN, 0x1000)
        u.mem_map(0x1FFFF000, 0x1000)
        u.mem_map(0x40000000, 0x30000)
        u.mem_map(0x42000000, 0x600000)
        u.mem_map(0xE0000000, 0x100000)
        for port in GPIO.values():
            self.w32(port, 0x44444444)
            self.w32(port + 4, 0x44444444)
        self.w32(0x40021000, 0x83)
        self.w32(RESET_FLAGS, flags)
        self.w32(0xE000EF34, 0xC0000000)
        u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        u.reg_write(UC_ARM_REG_PRIMASK, 0)
        u.hook_add(UC_HOOK_MEM_WRITE, self._write, begin=0x40000000, end=0xE00FFFFF)
        u.hook_add(UC_HOOK_MEM_READ, self._read, begin=0x40000000, end=0xE00FFFFF)
        u.hook_add(UC_HOOK_MEM_WRITE, self._flash_write, begin=FLASH, end=FLASH + 0x7FFFF)
        u.hook_add(UC_HOOK_CODE, self._returned, begin=RETURN, end=RETURN + 2)
        for address in {self.names["delay_us"], *self._wfi(), *self.hooks_at}:
            self._hook_code(address)
        self.pending = set()
        self.stack = []          # (exception number, sp, floats)
        self.events = []         # (time, action)
        self.spi_full = self.spi_slipped = self.dma_done = False
        self.extra = bytearray()  # bytes that wait in the SPI receiver without having been asked for
        self.next_tick = None
        self.reset_cause = None
        self.stop_reason = None
        self.cutting = False
        self.asleep = False
        self.unlocked = 0
        self.store = None
        self.erase_page = None
        self.spi_selected = None
        self.spi_rx = 0
        self.spi_step = 0
        self.feeds = []
        self.compare_log = []
        self.transmitted = {3: b"", 5: b""}
        self.watchdog_limit = watchdog_s
        self.watchdog_at = self.time + watchdog_s * 1e6

    def _wfi(self):
        if not hasattr(self, "_wfi_cache"):
            start = self.names["main_loop"]
            code = self.flash[start - FLASH:start - FLASH + 0x600]
            self._wfi_cache = [start + i for i in range(0, len(code), 2) if code[i:i + 2] == b"\x30\xbf"][:1]
        return self._wfi_cache

    def _hook_code(self, address):
        self.uc.hook_add(UC_HOOK_CODE, self._code, begin=address, end=address)

    def _code(self, u, pc, size, _):
        if pc in self.hooks_at:
            self.hooks_at[pc](self)
        if pc == self.names["delay_us"]:
            self.time += u.reg_read(UC_ARM_REG_R0)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        elif pc in self._wfi_cache:
            self.asleep = True
            u.reg_write(UC_ARM_REG_PC, pc + 2 | 1)
            u.emu_stop()

    def _returned(self, u, pc, size, _):
        self.stop_reason = "return"
        u.emu_stop()

    # Flash: a store lands at once and is corrected as soon as the code looks at it.
    def _operation(self, kind):
        self.flash_log.append(kind)
        self.flash_ops += 1
        if self.cut and self.cut[0] == self.flash_ops:
            self.cutting = True
            return self.cut[1]
        return None

    def _flash_write(self, u, access, a, size, value, _):
        old = self.r32(a & ~3)
        if size != 4 or a & 3 or not self.r32(0x40022010) & 1 or self.unlocked < 2:
            self.violations.append(("bad flash store", hex(a), hex(u.reg_read(UC_ARM_REG_PC))))
        if SETTINGS <= a < SETTINGS + 0x1000:
            if self.motors() == "driven":
                self.violations.append(("settings written while the motors are driven", hex(a)))
        elif not STATE <= a < STATE + 0x800 and not MARKS <= a < MARKS + 0x800:
            self.violations.append(("flash store outside the image's own pages", hex(a)))
        if old != FF and value != 0:
            self.violations.append(("programmed twice", hex(a), hex(old), hex(value)))
        mode = self._operation("program")
        new = old & value & FF
        if mode == "before" or self.flash_refuses or a - MARKS in [4 * i for i in self.bad_words]:
            new = old
        elif mode == "torn":
            new |= old & self.random.getrandbits(32)
        self.store = (a, new)
        if mode:
            u.emu_stop()

    def _settle(self):
        if self.store:
            self.w32(*self.store)
            self.store = None

    def _erase(self):
        page = self.r32(0x40022014) & ~0x7FF
        if page not in (STATE, MARKS, SETTINGS, SETTINGS + 0x800) or self.unlocked < 2:
            self.violations.append(("erase outside the image's own pages", hex(page)))
            return
        if page in (SETTINGS, SETTINGS + 0x800) and self.next_tick is not None:
            self.violations.append(("settings erased after start", hex(page)))
        self.time += 20000
        mode = self._operation("erase-ready" if page == STATE else "erase-marks" if page == MARKS else "erase-settings")
        if mode != "before" and not self.flash_refuses and not (self.erase_refuses is True or self.erase_refuses == page):
            new = b"\xff" * 2048
            if mode == "torn":
                old = self.uc.mem_read(page, 2048)
                new = bytes(b | self.random.getrandbits(8) for b in old)
            self.uc.mem_write(page, new)
        if mode:
            self.uc.emu_stop()

    # Peripherals
    def _read(self, u, access, a, size, value, _):
        self._settle()
        if a == 0xE000E018:
            self.time += 0.1
            left = max(0.0, (self.next_tick or self.time) - self.time)
            self.w32(a, min(self.r32(0xE000E014), int(left * self._core_mhz())))
        elif a == 0xE000ED04:
            if self.next_tick is not None and self.time >= self.next_tick:
                self._wrap()
            self.w32(a, (TICK in self.pending) << 26)
        elif a == 0x40021000:
            x = self.r32(a) & ~0x02020002 | 2
            on = x & 0x01010001
            x |= (on & ~0 if self.crystal else on & ~0x01010000) << 1
            self.w32(a, x)
        elif a == 0x40021004:
            x = self.r32(a)
            self.w32(a, x & ~0xC | (x & 3) << 2)
        elif a == RESET_FLAGS:
            self.w32(a, self.flags | 2)  # low-speed oscillator ready
        elif a == 0x4002200C:
            self.w32(a, int(self.flash_busy))
            self.time += 1.2 if self.flash_busy else 0  # ten cycles a poll at 8 MHz
        elif a == 0x40003808:
            self.w32(a, 2 | (self.spi_full and not self.hide_extra))
        elif a in (0x40004800, 0x40005000):
            self.w32(a, self.serial_error.get(3 if a == 0x40004800 else 5, 0))
        elif a == 0x4000380C:
            self.w32(a, self.spi_rx)
            self.spi_full = False
            self.extra.clear()
        elif a in (0x40020858, 0x40020C58):
            self.w32(a, 0x20)
        elif a in (0x40020808, 0x40020C08):
            self.w32(a, self.r32(a) & ~0xC)

    def _wrap(self):
        """The tick has one pending bit: wraps that pass while it is held off are lost."""
        self.pending.add(TICK)
        while self.time >= self.next_tick:
            self.next_tick += self._tick_us()

    def _tick_us(self):
        return (self.r32(0xE000E014) + 1) / self._core_mhz()

    def _core_mhz(self):
        return 144 if self.r32(0x40021004) & 3 == 2 else 8

    def _write(self, u, access, a, size, value, _):
        self._settle()
        value &= (1 << 8 * size) - 1
        if a in COMPARES:
            self.compare_log.append((u.reg_read(UC_ARM_REG_PC), a, value, size))
        if a & 0x3FF == 0x10 and a - 0x10 in GPIO.values():
            out = a - 4
            self.w32(out, self.r32(out) & ~(value >> 16) | value & 0xFFFF)
            self._select()
        elif a & 0x3FF == 0x0C and a - 0xC in GPIO.values():
            self.w32(a, value)
            self._select()
        elif a == 0x40003000:
            if value == 0xAAAA:
                self.feeds.append(self.time)
            if value in (0xAAAA, 0xCCCC):
                self.watchdog_limit = self.r32(0x40003008) * (4 << self.r32(0x40003004)) / 40e3 \
                    if self.r32(0x40003008) else self.watchdog_limit
                self.watchdog_at = self.time + self.watchdog_limit * 1e6
        elif a == RESET_FLAGS:
            self.flags = 0 if value & 1 << 24 else self.flags
            self.w32(a, self.flags | value & 0x01000001)
        elif a == 0x40022004:
            self.unlocked += value == (0x45670123, 0xCDEF89AB)[min(self.unlocked, 1)]
        elif a == 0x40022010 and value & 0x42 == 0x42:
            self._erase()
        elif a == 0x4000380C:
            self._spi_byte(value & 0xFF)
        elif a == 0x40003800 and not value & 0x40:
            self.spi_slipped = False
            if self.r32(0x40020044) & 1:
                self.violations.append(("SPI switched off under its DMA", hex(u.reg_read(UC_ARM_REG_PC))))
        elif a == 0x40020004 and value & 0xF000:
            self.dma_done = False
        elif a == 0x40020058 and value & 1:
            self._spi_dma()
        elif a == 0x40020044 and not value & 1:
            self.events = [e for e in self.events if e[2] != "spi"]
        elif a in (0x4002001C, 0x40020008) and value & 1:
            port = 3 if a == 0x4002001C else 5
            if port in self.transmit_hang:
                return
            count = self.r32(a + 4)
            self.transmitted[port] += bytes(u.mem_read(self.r32(a + 12), count))
            self.w32(a + 4, 0)
        elif a in (0x40020030, 0x40020094) and value & 1 and (3 if a == 0x40020030 else 5) in self.receive_dead:
            self.events.append((self.time, lambda: self.w32(a, self.r32(a) & ~1), "dma"))
        elif a in (0x40020808, 0x40020C08) and value & 0x500000 and not self.adc_hang:
            bank = 1 if a < 0x40020C00 else 2
            self.w32(a - 8 + 0x4C, self.adc[bank, self.r32(a - 8 + 0x34) & 31])
            self.w32(a - 8, 2)
        elif a == 0xE000E200 and value & 1 << 14:
            self.pending.add(SPI)
        elif a == 0xE000E010 and value & 1:
            self.next_tick = self.time + self._tick_us()
        elif a == 0xE000ED04 and value & 1 << 28:
            self.pending.add(PENDSV)
        elif a == 0xE000ED0C and value & 4:
            self.reset_cause = "software"
            u.emu_stop()

    def _select(self):
        b, c = self.r32(GPIO["B"] + 12), self.r32(GPIO["C"] + 12)
        low = [i for i, x in enumerate((c >> 10, b >> 3, b >> 4, b >> 5)) if not x & 1]
        if len(low) > 1 and self.next_tick is not None:
            self.violations.append(("two chips selected", low, hex(self.uc.reg_read(UC_ARM_REG_PC))))
        now = low[0] if len(low) == 1 else None
        if now != self.spi_selected:
            self.spi_selected, self.spi_step = now, 0

    def _spi_byte(self, out):
        step, self.spi_step = self.spi_step, self.spi_step + 1
        self.spi_rx = 0xFF
        if self.spi_selected == 0:
            if step == 0:
                self.spi_address, self.spi_reading = out & 0x7F, out >> 7
                if self.spi_reading and self.spi_address == 0x1D:
                    self._imu_sample()
            elif self.spi_reading:
                self.spi_rx = self.imu.get(self.spi_address + step - 1, 0)
            else:
                self.imu[self.spi_address] = out
        elif self.spi_selected:
            # 0x0000 reads the angle, 0x4000 | register << 8 a register: its value is the high
            # byte of the next word. 0x8000 would write, so any other word is a violation.
            e = self.spi_selected - 1
            if step == 0:
                self.spi_high = out
                word = self.encoders[e] << 4 if self.encoders else 0xFFFF
                if self.encoder_latch and self.encoder_latch[0] == e and self.encoders:
                    word = self.encoder_registers[e][self.encoder_latch[1]] << 8
                self.encoder_latch, self.spi_word = None, word
            elif step == 1:
                sent = self.spi_high << 8 | out
                self.encoder_words.add((e, sent))
                if sent & 0xE0FF == 0x4000:
                    self.encoder_latch = (e, sent >> 8 & 31)
                elif sent:
                    self.violations.append(("word other than a read sent to an encoder", hex(sent)))
            else:
                self.violations.append(("encoder transfer longer than one word", step))
            self.spi_rx = self.spi_word >> (0 if step & 1 else 8) & 0xFF
        self.spi_full = True
        if self.spi_slipped:
            self.spi_rx = self.spi_rx << 1 & 0xFF | 1
        if self.extra:  # the receiver hands out the oldest byte first
            self.extra.append(self.spi_rx)
            self.spi_rx = self.extra.pop(0)

    def _imu_sample(self):
        raw = round((self.temperature - 25) * 132.48)
        noise = self.random.randrange(-4, 5) if self.imu_noise else 0
        if self.sense:
            self.sense(self)
        ax, ay, az, gx, gy, gz = self.imu_raw
        for i, v in enumerate((raw + noise, *(x + (self.random.randrange(-2, 3) if self.imu_noise else 0) for x in (ax, ay, az)),
                               gx + noise, *(x + (self.random.randrange(-2, 3) if self.imu_noise else 0) for x in (gy, gz)))):
            b = struct.pack(">h", max(-32768, min(32767, v)))
            self.imu[0x1D + 2 * i], self.imu[0x1E + 2 * i] = b

    def _spi_dma(self):
        if self.spi_hang or self.spi_selected is not None and self.hang_step == (self.spi_selected, self.r32(0x40020050)):
            self.spi_slipped = True  # cut off within a byte
            return
        count, rx, tx = self.r32(0x40020048), self.r32(0x40020050), self.r32(0x40020064)

        def done():
            data = bytearray()
            for byte in bytes(self.uc.mem_read(tx, count)):
                self._spi_byte(byte)
                data.append(self.spi_rx)
            self.uc.mem_write(rx, bytes(data))
            self.w32(0x40020048, 0)
            self.w32(0x4002005C, 0)
            self.spi_full = bool(self.extra)
            self.dma_done = True
            self.pending.add(SPI)
        self.events.append((self.time + 0.5 * count, done, "spi"))

    def receive(self, port, data):
        """Deliver serial bytes through the circular receive DMA."""
        base = {3: 0x40020030, 5: 0x40020094}[port]
        size = 2048
        for byte in data:
            left = self.r32(base + 4)
            self.uc.mem_write(self.r32(base + 12) + size - left, bytes([byte]))
            self.w32(base + 4, left - 1 or size)

    # Exceptions
    def _enter(self, number):
        u = self.uc
        self.asleep = False     # also when the interrupt was already due as the core went to sleep
        sp = u.reg_read(UC_ARM_REG_SP)
        frame = (sp - 32) & ~7
        values = [u.reg_read(r) for r in REGS] + [u.reg_read(UC_ARM_REG_XPSR)]
        if 0x20000000 <= frame < 0x20024000:
            u.mem_write(frame, struct.pack("<8I", *[v & FF for v in values]))
        self.stack.append((number, sp, [u.reg_read(r) for r in FLOATS], u.reg_read(UC_ARM_REG_FPSCR), frame))
        u.reg_write(UC_ARM_REG_SP, frame)
        u.reg_write(UC_ARM_REG_LR, RETURN | 1)
        u.reg_write(UC_ARM_REG_IPSR, number)
        u.reg_write(UC_ARM_REG_PC, self.r32(self.r32(0xE000ED08) + 4 * number))

    def _leave(self):
        u = self.uc
        number, sp, floats, fpscr, frame = self.stack.pop()
        if number == SPI and self.dma_done:
            self.pending.add(SPI)  # the channel still asks
        values = struct.unpack("<8I", u.mem_read(frame, 32))
        u.reg_write(UC_ARM_REG_IPSR, self.stack[-1][0] if self.stack else 0)
        for r, v in zip(FLOATS, floats):
            u.reg_write(r, v)
        u.reg_write(UC_ARM_REG_FPSCR, fpscr)
        u.reg_write(UC_ARM_REG_APSR, values[7] & 0xF8000000)
        for r, v in zip(REGS, values):
            u.reg_write(r, v | 1 if r == UC_ARM_REG_PC else v)
        u.reg_write(UC_ARM_REG_SP, sp)

    def raise_exception(self, number):
        """Take an interrupt the firmware does not expect, or a fault, at this point."""
        self._enter(number)

    def _dispatch(self):
        for event in sorted((e for e in self.events if e[0] <= self.time), key=lambda e: e[0]):
            self.events.remove(event)
            event[1]()
        if self.next_tick is not None and self.time >= self.next_tick:
            self._wrap()
        if self.uc.reg_read(UC_ARM_REG_PRIMASK) & 1:
            return False
        PRIORITY.update({TICK: self.uc.mem_read(0xE000ED23, 1)[0], PENDSV: self.uc.mem_read(0xE000ED22, 1)[0],
                         SPI: self.uc.mem_read(0xE000E40E, 1)[0]})
        level = min((PRIORITY.get(s[0], -1) for s in self.stack), default=256)
        level = min(level, self.uc.reg_read(UC_ARM_REG_BASEPRI) or 256)
        ready = min(self.pending, key=PRIORITY.get, default=None)
        if ready is None or PRIORITY[ready] >= level:
            return False
        self.pending.remove(ready)
        self._enter(ready)
        return True

    def run(self, seconds, until=None):
        """Run until a reset, a condition or the time limit. Returns the reset cause."""
        end = self.time + seconds * 1e6
        faults = 0
        while self.time < end and self.reset_cause is None:
            if until and until(self):
                return None
            if self.time >= self.watchdog_at:
                self.reset_cause = "watchdog"
                break
            while self._dispatch():
                pass
            if self.asleep and not self.pending:
                times = [e[0] for e in self.events] + [self.watchdog_at, end]
                if self.next_tick is not None:
                    times.append(self.next_tick)
                self.time = max(self.time, min(times))
                if not self._dispatch():
                    if self.time >= min(end, self.watchdog_at):
                        continue
            self.asleep = False
            self.stop_reason = None
            count = self.chunk
            before = self.time
            try:
                self.uc.emu_start(self.uc.reg_read(UC_ARM_REG_PC) | 1, 0xFFFFFFFE, count=count)
            except UcError:
                faults += 1
                if faults > 1 or (self.stack and self.stack[-1][0] == HARDFAULT):
                    self.time, self.reset_cause = self.watchdog_at, "lockup"
                    break
                self.pending.clear()
                self._enter(HARDFAULT)
                continue
            self._settle()
            if self.cutting:
                raise PowerCut
            if self.elapsed:
                self.time += self.elapsed()
                if self.stop_reason == "return":
                    self._leave()
                continue
            if self.stop_reason == "return":
                self._leave()
                self.time += 1
            elif not self.asleep and self.reset_cause is None:
                # An idle spin is fast-forwarded to the next thing that can interrupt it.
                self.time = max(self.time, before + count / self._core_mhz())
                if self.spinning():
                    later = [self.watchdog_at] + [e[0] for e in self.events]
                    if self.next_tick is not None and not self.uc.reg_read(UC_ARM_REG_PRIMASK) & 1:
                        later.append(self.next_tick)
                    self.time = max(self.time, min(later))
        return self.reset_cause

    def spinning(self):
        pc = self.uc.reg_read(UC_ARM_REG_PC) & ~1
        return bytes(self.uc.mem_read(pc, 2)) == b"\xfe\xe7"

    # Entry points
    def handoff(self):
        """The state in which loader 0.2.1 was observed to enter an application."""
        u = self.uc
        self.w32(0xE000ED08, APP)
        self.w32(0x40021000, 0x03030083)  # crystal and PLL still running
        self.w32(0x40022000, 0x94)
        u.reg_write(UC_ARM_REG_PRIMASK, 1)
        u.reg_write(UC_ARM_REG_SP, self.r32(APP) + 16)
        u.reg_write(UC_ARM_REG_PC, self.r32(APP + 4))

    def run_loader(self):
        """Run the factory loader from its reset vector. Returns "application" or "loader"."""
        u, hit = self.uc, []
        target = self.r32(APP + 4) & ~1

        def stop(_u, pc, _s, _d):
            hit.append(pc)
            u.emu_stop()
        hooks = [u.hook_add(UC_HOOK_CODE, stop, begin=a, end=a) for a in (target, LOADER_LOOP)]
        u.reg_write(UC_ARM_REG_SP, self.r32(FLASH))
        u.emu_start(self.r32(FLASH + 4), 0xFFFFFFFE, count=8_000_000)
        for h in hooks:
            u.hook_del(h)
        assert hit, f"loader reached neither end, pc {u.reg_read(UC_ARM_REG_PC):#x}"
        if hit[0] == target:
            u.reg_write(UC_ARM_REG_PC, target | 1)
            return "application"
        return "loader"

    def boot(self, loader=False, power_loss=False):
        """Reset and go through the loader, real or modelled. Returns its decision."""
        self.reset(power_loss)
        if loader:
            return self.run_loader()
        if self.flags & 1 << 29:  # what loader 0.2.1 does after a watchdog reset
            self.flags = 0
            self.w32(RESET_FLAGS, 0)
        if self.r32(STATE) != READY:
            return "loader"
        self.handoff()
        return "application"

    def call(self, name, *args, count=20_000_000):
        """Call one firmware function to completion, outside normal scheduling."""
        u = self.uc
        address = name if isinstance(name, int) else self.names[name]
        u.reg_write(UC_ARM_REG_SP, 0x20023F00)
        for register, value in zip(REGS, args):
            u.reg_write(register, value & FF)
        u.reg_write(UC_ARM_REG_LR, RETURN | 1)
        u.emu_start(address | 1, 0xFFFFFFFE, count=count)
        self._settle()
        if self.cutting:
            raise PowerCut
        assert self.stop_reason == "return" or self.reset_cause, f"{name} did not return"
        self.stop_reason = None
        return u.reg_read(UC_ARM_REG_R0)

    # Observations
    def pin(self, port, number):
        config = self.r32(GPIO[port] + 4 * (number >> 3)) >> 4 * (number & 7) & 15
        return config, self.r32(GPIO[port] + 12) >> number & 1

    def motors(self):
        """released, off or driven."""
        pins = [self.pin(port, n)[0] for _, port, n in PHASES]
        if all(p == 4 for p in pins):
            return "released"
        values = [self.r32(a) & 0xFFFF for a in COMPARES]
        equal = all(len(set(values[i:i + 3])) == 1 for i in (0, 3, 6))
        return "off" if equal and all(p == 0xB for p in pins) else "driven"

    def status(self):
        """Board health as last published: overall, external link, camera link, ADC, USB."""
        return tuple(self.uc.mem_read(self.names["board_health"], 5))

    def heater_on(self):
        """Counts of on-time the pin sees: 0 off, 1200 full."""
        config, level = self.pin("B", 6)
        if config == 0xB:
            if self.r32(0x40000818) & 0xFF != 0x78 or not self.r32(0x40000820) & 1:
                return 1200
            return max(0, 1200 - self.r32(0x40000834))
        return 1200 * level if config == 3 else 0
