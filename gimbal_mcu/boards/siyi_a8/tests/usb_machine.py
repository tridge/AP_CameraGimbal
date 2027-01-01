"""The board model of machine.py with the USB peripheral and its interrupt attached."""
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_WRITE

import machine
from usb_model import Host, Usb

USB_IRQ = 16 + 20
UID = bytes(range(0x21, 0x2D))


class UsbMachine(machine.Machine):
    STEP = 60e-6

    def reset(self, power_loss=False, watchdog_s=5.0):
        super().reset(power_loss, watchdog_s)
        self.uc.mem_write(0x1FFFF7F0, UID)
        self.usb = Usb(self.uc, self.r32)
        self.usb.violations = self.violations
        self.host = Host(self.usb, self.step)
        self.pended = False
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self._nvic, begin=0xE000E100, end=0xE000E2FF)
        self.w32(0xE000E100, 0)

    def _nvic(self, _uc, _access, address, _size, value, _data):
        # Set and clear registers work on ones only. Unicorn would store the value as it is.
        if address == 0xE000E200 and value >> 20 & 1:
            self.pended = True
        if address == 0xE000E100:
            self.enabled = getattr(self, "enabled", 0) | value

    def irq_enabled(self):
        return bool(self.r32(0xE000E100) >> 20 & 1) if not hasattr(self, "enabled") else bool(self.enabled >> 20 & 1)

    def _dispatch(self):
        machine.PRIORITY.update({
            machine.PENDSV: self.uc.mem_read(0xE000ED22, 1)[0] >> 6, machine.SPI: self.uc.mem_read(0xE000E40E, 1)[0] >> 6,
            machine.TICK: self.uc.mem_read(0xE000ED23, 1)[0] >> 6, USB_IRQ: self.uc.mem_read(0xE000E414, 1)[0] >> 6})
        if (self.pended or self.usb.irq()) and self.irq_enabled():
            self.pending.add(USB_IRQ)
        else:
            self.pending.discard(USB_IRQ)
        before = len(self.stack)
        taken = super()._dispatch()
        if taken and len(self.stack) > before and self.stack[-1][0] == USB_IRQ:
            self.pended = False
        return taken

    def step(self):
        if self.reset_cause is None:
            self.run(self.STEP)

    def state_page(self):
        return [self.r32(machine.STATE + 4 * i) for i in range(512)]
