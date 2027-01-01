"""The board model of machine.py with the USB peripheral and its interrupt attached."""
from unicorn import UC_HOOK_MEM_WRITE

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
        self.pended, self.next_frame = False, 0.0
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self._nvic, begin=0xE000E100, end=0xE000E2FF)
        self.w32(0xE000E100, 0)
        self.enabled = 0

    def _nvic(self, _uc, _access, address, _size, value, _data):
        # Set and clear registers work on ones only. Unicorn would store the value as it is.
        if address == 0xE000E200 and value >> 20 & 1:
            self.pended = True
        if address == 0xE000E100:
            self.enabled |= value
            self.events.append((self.time, lambda: self.w32(0xE000E100, self.enabled), "nvic"))
        if address == 0xE000E180:
            self.enabled &= ~value
            self.events.append((self.time, lambda: self.w32(0xE000E100, self.enabled), "nvic"))

    def irq_enabled(self):
        return bool(self.enabled >> 20 & 1)

    def _dispatch(self):
        machine.PRIORITY.update({
            machine.PENDSV: self.uc.mem_read(0xE000ED22, 1)[0], machine.SPI: self.uc.mem_read(0xE000E40E, 1)[0],
            machine.TICK: self.uc.mem_read(0xE000ED23, 1)[0], USB_IRQ: self.uc.mem_read(0xE000E414, 1)[0]})
        # Ticks that come due during one flash erase leave a single one pending, as in the core.
        if self.next_tick is not None:
            while self.time - self.next_tick >= self._tick_us():
                self.next_tick += self._tick_us()
        if self.usb.frames and self.time >= self.next_frame:
            self.next_frame = self.time + 1000
            self.usb.start_of_frame()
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

    # As a unit on the bus of a8_sim_unit.py
    resets = property(lambda self: int(self.reset_cause is not None))

    def exchange(self, data, quiet=12):
        self.host.send(data)
        return self.host.collect(quiet)
