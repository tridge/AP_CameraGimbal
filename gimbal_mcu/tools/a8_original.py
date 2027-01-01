"""Run the original A8 mini loader and stock application in Unicorn. Offline only.

The captured 512 KiB controller image is not part of this repository. Name it in the
environment variable A8_MCU_IMAGE. Nothing here opens a serial port or USB device.

What is modelled: clock-ready flags, flash erase and busy flags, the millisecond tick, the
far end of the USB byte rings, and USART registers that always offer a received byte.
Silicon behaviour and board wiring are not modelled and so are not proven by any result.
"""

from __future__ import annotations
import os
import struct

from unicorn import (Uc, UcError, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB, UC_HOOK_CODE,
                     UC_HOOK_MEM_READ, UC_HOOK_MEM_UNMAPPED, UC_HOOK_MEM_WRITE)
from unicorn.arm_const import (UC_ARM_REG_FPEXC, UC_ARM_REG_LR, UC_ARM_REG_MSP, UC_ARM_REG_PC,
                               UC_ARM_REG_PRIMASK, UC_ARM_REG_R0, UC_ARM_REG_SP,
                               UC_CPU_ARM_CORTEX_M4)

FLASH, FLASH_SIZE, PAGE = 0x08000000, 0x80000, 0x800
APP, READY = 0x08003800, 0x0807F800
SAVED_LO, SAVED_HI = 0x0807D800, 0x0807F800     # calibration and settings, end exclusive
READY_WORD = 0x55AA55AA
RAM, RAM_SIZE = 0x20000000, 0x24000

USARTS = {"USART1": 0x40013800, "USART2": 0x40004400, "USART3": 0x40004800,
          "UART4": 0x40004C00, "UART5": 0x40005000, "UART6": 0x40011C00, "UART7": 0x40012000}
UART5_IRQ = 53

LOADER_LOOP, LOADER_TICK = 0x08002820, 0x080024A0
LOADER_TICK_WORD = 0x200001F0
LOADER_TX_RING, LOADER_RX_RING, LOADER_USB_UP = 0x20000080, 0x2000008C, 0x20000098


def load_image() -> bytes:
    path = os.environ.get("A8_MCU_IMAGE")
    if not path:
        raise FileNotFoundError("set A8_MCU_IMAGE to the captured 512 KiB controller image")
    with open(path, "rb") as handle:
        data = handle.read()
    if len(data) != FLASH_SIZE:
        raise ValueError(f"{path}: expected {FLASH_SIZE} bytes, got {len(data)}")
    return data


def patch(image: bytes, address: int, data: bytes) -> bytes:
    out = bytearray(image)
    out[address - FLASH:address - FLASH + len(data)] = data
    return bytes(out)


class Machine:
    def __init__(self, image: bytes, uart_bytes: dict | None = None):
        uc = self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M4)
        for base, size in ((FLASH, FLASH_SIZE), (0x1FFFF000, 0x1000), (RAM, RAM_SIZE),
                           (0x40000000, 0x30000), (0x42000000, 0x600000), (0xE0000000, 0x100000),
                           (0x50000000, 0x10000)):
            uc.mem_map(base, size)
        uc.mem_write(FLASH, bytes(image))
        uc.mem_write(0x1FFFF000, b"\xff" * 0x1000)
        self.w32(0x40021000, 0x83)
        self.w32(0x40021024, 0x0C000000)
        uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        self.w32(0xE000EF34, 0xC0000000)
        self.touched: dict[int, int] = {}       # peripheral address -> access count
        self.erased: list[int] = []
        self.programmed: set[int] = set()       # flash pages written
        self.cut_after_erase = None             # page after whose erase the power fails
        self.resets = 0
        self.power_lost = False
        self.faults: list[str] = []
        self.uart = {name: bytearray(data) for name, data in (uart_bytes or {}).items()}
        self.uart_taken = {name: 0 for name in USARTS}
        for lo, hi in ((0x40000000, 0x425FFFFF), (0xE0000000, 0xE00FFFFF)):
            uc.hook_add(UC_HOOK_MEM_WRITE, self._write, begin=lo, end=hi)
            uc.hook_add(UC_HOOK_MEM_READ, self._read, begin=lo, end=hi)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._program, begin=FLASH, end=FLASH + FLASH_SIZE - 1)
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._unmapped)

    def r32(self, address):
        return struct.unpack("<I", self.uc.mem_read(address, 4))[0]

    def r16(self, address):
        return struct.unpack("<H", self.uc.mem_read(address, 2))[0]

    def w32(self, address, value):
        self.uc.mem_write(address, struct.pack("<I", value & 0xFFFFFFFF))

    def flash(self) -> bytes:
        return bytes(self.uc.mem_read(FLASH, FLASH_SIZE))

    def irq_enabled(self, number) -> bool:
        return bool(self.r32(0xE000E100 + 4 * (number // 32)) >> number % 32 & 1)

    def _unmapped(self, uc, _access, address, _size, _value, _data):
        self.faults.append(f"{uc.reg_read(UC_ARM_REG_PC):#x} accessed {address:#x}")
        return False

    def _program(self, _uc, _access, address, _size, _value, _data):
        self.programmed.add(address & ~(PAGE - 1))

    def _touch(self, address):
        self.touched[address] = self.touched.get(address, 0) + 1

    def _read(self, uc, _access, address, _size, _value, _data):
        self._touch(address)
        if address == 0x40021000:
            value = self.r32(address) & ~0x2020000
            self.w32(address, value | (value & 0x10000) << 1 | (value & 0x1000000) << 1)
        elif address == 0x40021004:
            value = self.r32(address)
            self.w32(address, value & ~0xC | (value & 3) << 2)
        elif address == 0x40021024:
            value = self.r32(address)
            self.w32(address, value & ~2 | (value & 1) << 1)
        elif address == 0x4002200C:
            self.w32(address, 0)
        elif address == 0x40022010:
            self.w32(address, self.r32(address) & ~0x40)
        for name, base in USARTS.items():
            if address == base:                 # RXNE, IDLE, TC and TXE: a byte is waiting
                self.w32(address, 0xC0 | (0x30 if self.uart.get(name) else 0))
            elif address == base + 4 and self.uart.get(name):
                self.w32(address, self.uart[name].pop(0))
                self.uart_taken[name] += 1

    def _write(self, uc, _access, address, size, value, _data):
        value &= (1 << 8 * size) - 1
        if 0x42000000 <= address < 0x42600000:  # bit-band alias
            bit = (address - 0x42000000) >> 2
            address, bit = 0x40000000 + bit // 32 * 4, bit % 32
            value = self.r32(address) & ~(1 << bit) | (value & 1) << bit
            self.w32(address, value)
        self._touch(address)
        if address == 0x40022010 and value & 0x42 == 0x42:
            page = self.r32(0x40022014) & ~(PAGE - 1)
            uc.mem_write(page, b"\xff" * PAGE)
            self.erased.append(page)
            if page == self.cut_after_erase:
                self.power_lost = True
                uc.emu_stop()
        if address == 0xE000ED0C and value & 4:
            self.resets += 1
            uc.emu_stop()

    def at(self, address, function):
        self.uc.hook_add(UC_HOOK_CODE, lambda *_: function(), begin=address, end=address)

    def run(self, pc, count=0, until=0xFFFFFFFE):
        try:
            self.uc.emu_start(pc | 1, until, count=count)
        except UcError as error:
            self.faults.append(str(error))

    def reset(self, count=0):
        self.uc.reg_write(UC_ARM_REG_SP, self.r32(FLASH))
        self.run(self.r32(FLASH + 4), count)

    def call(self, function, *args, count=5_000_000):
        self.uc.reg_write(UC_ARM_REG_SP, RAM + 0x20000)
        self.uc.reg_write(UC_ARM_REG_PRIMASK, 0)
        for index, value in enumerate(args):
            self.uc.reg_write(UC_ARM_REG_R0 + index, value)
        self.uc.reg_write(UC_ARM_REG_LR, 0x1FFFF801)
        self.run(function, count, 0x1FFFF800)
        return self.uc.reg_read(UC_ARM_REG_R0)


class Loader(Machine):
    """The original loader from its reset vector. Bytes enter through the USB receive ring."""

    def __init__(self, image, **kw):
        super().__init__(image, **kw)
        self.state = None
        self.to_loader = bytearray()
        self.from_loader = bytearray()
        self.quiet = self.patience = 0
        self.at(LOADER_LOOP, lambda: setattr(self, "state", "loader"))
        self.at(self.r32(APP + 4) & ~1, self._application)
        self.at(LOADER_TICK, self._tick)

    def _application(self):
        if self.state != "application":
            self.state = "application"
            self.entry_msp = self.uc.reg_read(UC_ARM_REG_MSP)
        self.uc.emu_stop()

    def _tick(self):
        self.w32(LOADER_TICK_WORD, self.r32(LOADER_TICK_WORD) + 1)
        head, tail = self.r16(LOADER_RX_RING), self.r16(LOADER_RX_RING + 2)
        if self.uc.mem_read(LOADER_USB_UP, 1)[0] == 1 and self.to_loader:
            size, buffer = self.r32(LOADER_RX_RING + 4), self.r32(LOADER_RX_RING + 8)
            space = (tail - head - 1) % size
            for byte in self.to_loader[:space]:
                self.uc.mem_write(buffer + head, bytes([byte]))
                head = (head + 1) % size
            del self.to_loader[:space]
            self.uc.mem_write(LOADER_RX_RING, struct.pack("<H", head))
            self.quiet = 0
        out, sent = self.r16(LOADER_TX_RING), self.r16(LOADER_TX_RING + 2)
        if out != sent:
            size, buffer = self.r32(LOADER_TX_RING + 4), self.r32(LOADER_TX_RING + 8)
            while sent != out:
                self.from_loader += self.uc.mem_read(buffer + sent, 1)
                sent = (sent + 1) % size
            self.uc.mem_write(LOADER_TX_RING + 2, struct.pack("<H", sent))
            self.quiet = 0
        elif head == tail:
            self.quiet += 1
            if self.quiet > self.patience:
                self.uc.emu_stop()

    def start(self, milliseconds=3000):
        """Cold boot, then run the loader loop long enough for its USB start-up."""
        self.patience = 3 * milliseconds
        self.reset(count=60_000_000)
        return self.state

    def exchange(self, data: bytes) -> bytes:
        """Send bytes over the USB ring and return everything the loader answers."""
        if self.power_lost:
            return b""
        self.to_loader += data
        self.from_loader.clear()
        self.quiet, self.patience = 0, 12
        self.run(self.uc.reg_read(UC_ARM_REG_PC))
        return b"" if self.power_lost else bytes(self.from_loader)


class StockApplication(Machine):
    """Stock application 0.4.9, run from its reset handler to the start of its scheduler.

    The IMU always answers 0x3D, its identity value. Serial traffic then enters UART5
    through the DMA buffer and the original interrupt handler. USB traffic enters at the
    "pc link" read callback.
    """

    OS_START, PROTOCOL_INIT, PROTOCOL_POLL = 0x08012F68, 0x08032230, 0x08032384
    PC_LINK_READ, UPDATE_START = 0x08031D7A, 0x0803A61C
    UART5_DMA_COUNT = 0x40020098
    LOG_OUTPUT = (0x0801DCE8, 0x0801DCD0, 0x0801DC24)

    def __init__(self, image):
        super().__init__(image)
        self.pc_link = bytearray()
        self.calls: list[int] = []
        self.started = False
        self.uc.hook_add(UC_HOOK_MEM_READ, self._spi, begin=0x40003808, end=0x4000380F)
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self._spi_dma, begin=0x40020058, end=0x40020058)
        self.uc.hook_add(UC_HOOK_MEM_READ, self._adc, begin=0x40020800, end=0x40020FFF)
        self.at(self.OS_START, self._os_start)
        self.at(self.PC_LINK_READ, self._pc_link_read)
        for function in self.LOG_OUTPUT:
            self.at(function, lambda: self._return(0))

    def _return(self, value):
        self.uc.reg_write(UC_ARM_REG_R0, value)
        self.uc.reg_write(UC_ARM_REG_PC, self.uc.reg_read(UC_ARM_REG_LR))

    def _os_start(self):
        self.started = True
        self.uc.emu_stop()

    def _spi(self, _uc, _access, address, _size, _value, _data):
        self.w32(address, 3 if address == 0x40003808 else 0x3D)

    def _spi_dma(self, _uc, _access, _address, _size, value, _data):
        if value & 1:
            self.uc.mem_write(0x20000020, b"\1")

    def _adc(self, _uc, _access, address, _size, _value, _data):
        offset = address & 0x3FF
        if offset == 0:
            self.w32(address, 0x36)
        elif offset == 8:
            self.w32(address, self.r32(address) & ~0xC)
        elif offset in (0x50, 0x58):
            self.w32(address, 0xFFFFFFFF)

    def _pc_link_read(self):
        buffer, room = self.uc.reg_read(UC_ARM_REG_R0), self.uc.reg_read(UC_ARM_REG_R0 + 1)
        data = bytes(self.pc_link[:room])
        del self.pc_link[:room]
        self.uc.mem_write(buffer, data)
        self._return(len(data))

    def start(self):
        self.uc.reg_write(UC_ARM_REG_SP, self.r32(APP))
        self.run(self.r32(APP + 4), 60_000_000)
        self.call(self.PROTOCOL_INIT)
        return self.started

    def uart5_receive(self, data: bytes):
        """Put bytes where DMA would, raise the idle interrupt and poll both links."""
        buffer, size = self.r32(0x20002DE0 + 0x68), self.r16(0x20002DE4 + 0x68)
        start = self.r32(0x20002DE8 + 0x68)
        self.uc.mem_write(buffer + start, data)
        self.w32(self.UART5_DMA_COUNT, size - start - len(data))
        self.uart["UART5"] = bytearray(b"\0")                     # raises the IDLE flag
        self.call(self.r32(APP + 4 * (16 + UART5_IRQ)) & ~1)
        self.call(self.PROTOCOL_POLL)

    def usb_receive(self, data: bytes):
        self.pc_link += data
        self.call(self.PROTOCOL_POLL)
