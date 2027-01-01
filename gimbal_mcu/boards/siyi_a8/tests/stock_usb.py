"""The factory loader and application with their own USB drivers, on the USB model."""
import sys
from pathlib import Path

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_MSP, UC_ARM_REG_PC, UC_ARM_REG_SP

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
import a8_original as original  # noqa: E402
from usb_model import Host, Usb  # noqa: E402

USB_VECTOR = 16 + 20
RETURN = 0x1FFFF900


class Interrupts:
    """Calls the factory interrupt handler at an instruction boundary, as the core would."""

    def attach(self, vectors):
        self.vectors = vectors
        self.usb = Usb(self.uc, self.r32)
        self.host = Host(self.usb, self.step)

    def serve(self, limit=50):
        while self.usb.irq():
            limit -= 1
            if not limit:
                raise RuntimeError("the interrupt stays active")
            state = self.uc.context_save()
            self.uc.reg_write(UC_ARM_REG_SP, self.uc.reg_read(UC_ARM_REG_SP) - 0x80 & ~7)
            self.uc.reg_write(UC_ARM_REG_LR, RETURN | 1)
            self.uc.emu_start(self.r32(self.vectors + 4 * USB_VECTOR) | 1, RETURN, count=200_000)
            self.uc.context_restore(state)


class StockLoader(original.Machine, Interrupts):
    """The original loader with a running millisecond tick. Nothing is injected into its rings."""

    PASSES = 40     # main-loop passes per step

    def __init__(self, image):
        super().__init__(image)
        self.state, self.milliseconds, self.ticks = None, 0, 0
        self.at(original.LOADER_LOOP, lambda: setattr(self, "state", "loader"))
        self.at(original.LOADER_TICK, self._tick)
        self.at(self.r32(original.APP + 4) & ~1, self._application)
        self.attach(original.FLASH)

    def _application(self):
        self.state = "application"
        self.entry_msp = self.uc.reg_read(UC_ARM_REG_MSP)
        self.uc.emu_stop()

    def _tick(self):
        self.ticks += 1
        if self.ticks % self.PASSES == 0:
            self.milliseconds += 1
            self.w32(original.LOADER_TICK_WORD, self.r32(original.LOADER_TICK_WORD) + 1)
            self.uc.emu_stop()

    def boot(self, milliseconds=0):
        self.uc.reg_write(UC_ARM_REG_SP, self.r32(original.FLASH))
        self.run(self.r32(original.FLASH + 4), 8_000_000)
        while self.state != "application" and self.milliseconds < milliseconds and not self.usb.attached():
            self.step()
        return self.state

    def exchange(self, data):
        """Waits long enough for a commit, and not at all for the tool's flush bytes."""
        self.host.send(data)
        quiet = 2 if data[10:11] in (b"\x0a", b"\x20", b"\x23", b"\x26") else 0
        for _ in range(60 if quiet else 1):
            answer = self.host.collect(2)
            if answer or self.state == "application" or self.resets:
                return answer
        return b""

    def step(self):
        """One millisecond of loader time, with the frame marker its driver waits for."""
        if self.state == "application" or self.resets:
            return
        self.serve()
        if self.usb.attached() and self.usb.address & 0x80:
            self.usb.start_of_frame()
            self.serve()
        self.run(self.uc.reg_read(UC_ARM_REG_PC), 200_000)


class StockApplicationUsb(original.StockApplication, Interrupts):
    """Stock application 0.4.9 with its own USB driver instead of an injected read callback."""

    PC_LINK_READ = 0x1FFFF000   # never executed, so the original callback stays in place

    def __init__(self, image):
        super().__init__(image)
        self.attach(original.APP)

    UNPLUG, PLUG = 0x0801CC60, 0x0803A9BC

    def plug(self):
        self.call(self.UNPLUG)
        self.call(self.PLUG, 1)

    def exchange(self, data, quiet=12):
        self.host.send(data)
        return self.host.collect(quiet)

    def step(self):
        self.serve()
        if self.usb.attached() and self.usb.address & 0x80:
            self.usb.start_of_frame()
            self.serve()
        if not self.resets:
            self.call(self.PROTOCOL_POLL)


class Stock0412Usb(StockApplicationUsb):
    OS_START, PROTOCOL_INIT, PROTOCOL_POLL = 0x08012C5C, 0x080321EC, 0x08032340
    LOG_OUTPUT = (0x0801D9CC, 0x0801D9B4, 0x0801D908)
    UNPLUG, PLUG = 0x0801C8F0, 0x0803ABA4
