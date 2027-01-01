"""What the original A8 application does with camera and SDK commands, for comparison with
gimbal_mcu/protocols/link.cpp. Runs the original handlers in Unicorn. Needs A8_MCU_IMAGE.

Requests enter the original handlers directly, because the emulator does not model the
USART3 receive path.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP  # noqa: E402
from a8_original import READY, READY_WORD, StockApplication, load_image, patch  # noqa: E402

SDK_TABLE = (0x200023B4, 0x20002424)
RATE_TIME, RATE_VALUE, CAMERA_RATE = 0x20002504, 0x20002508, 0x20002549


class Stock:
    def __init__(self):
        self.app = StockApplication(patch(load_image(), READY, struct.pack("<I", READY_WORD)))
        assert self.app.start(), self.app.faults
        self.sent = []
        reg = self.app.uc.reg_read

        def sdk_reply():
            size = self.app.r32(reg(UC_ARM_REG_SP)) & 0xFFFF
            self.sent.append(("sdk", reg(UC_ARM_REG_R2) & 0xFFFF, bytes(self.app.uc.mem_read(reg(UC_ARM_REG_R3), size)).hex()))
            self.app._return(0)
        self.app.at(0x0803218C, sdk_reply)
        for address in (0x08032534, 0x0803209C):
            def private():
                size = reg(UC_ARM_REG_R3) & 0xFFFF
                data = bytes(self.app.uc.mem_read(reg(UC_ARM_REG_R2), size)) if size else b""
                self.sent.append((f"{reg(UC_ARM_REG_R0) & 255:02x}/{reg(UC_ARM_REG_R1) & 255:02x}", data.hex()))
                self.app._return(0)
            self.app.at(address, private)
        self.handlers = {}
        for at in range(*SDK_TABLE, 8):
            self.handlers[self.app.r32(at) >> 8 & 0xFF] = self.app.r32(at + 4)
        for at in range(0x200022E4, 0x200023B4, 8):
            key = self.app.r32(at)
            self.handlers[(key & 0xFF, key >> 8 & 0xFF)] = self.app.r32(at + 4)

    def handle(self, key, payload=b"", ack=1):
        """Call one original handler with its original request record."""
        handler = self.handlers.get(key)
        if handler is None:
            return None
        command = key if isinstance(key, int) else key[1]
        data, record = 0x2001E000, 0x2001E100
        self.app.uc.mem_write(data, payload + bytes(16))
        self.app.uc.mem_write(record, struct.pack("<BBBBBBHHBBI", 0, 1, 0, 0, 2, 0 if isinstance(key, int) else 0x6B,
                                                  command, len(payload), ack, 0, data))
        self.sent.clear()
        before = len(self.app.faults)
        self.app.call(handler, record)
        assert len(self.app.faults) == before, self.app.faults[before:]
        return list(self.sent)


def main():
    stock = Stock()
    print("SDK opcodes the original gimbal answers itself:", " ".join(f"{k:02x}" for k in stock.handlers if isinstance(k, int)))
    print("private 6B commands:", " ".join(f"{k[1]:02x}" for k in stock.handlers if not isinstance(k, int)))
    for name, key, payload in (
            ("SDK 01 version", 0x01, b""), ("SDK 02 hardware", 0x02, b""), ("SDK 0D pose", 0x0D, b""),
            ("SDK 19 mode", 0x19, b""), ("SDK 25 stream", 0x25, b"\x01\x04"), ("SDK 08 centre", 0x08, b"\x01"),
            ("SDK 07 rate", 0x07, bytes((50, 0))),
            ("6B/0D telemetry", (0x6B, 0x0D), b"\x0a"), ("6B/14", (0x6B, 0x14), b""),
            ("6B/15 mode", (0x6B, 0x15), b""), ("6B/17 mounting", (0x6B, 0x17), b"")):
        for ack in (1, 0):
            print(f"{name:18} need_ack={ack}:", stock.handle(key, payload, ack))
    clock = [1000]
    stock.app.at(0x08023C70, lambda: stock.app._return(clock[0]))
    rate = lambda key, *v: (stock.handle(key, struct.pack("2b", *v), 0), clock.__setitem__(0, clock[0] + 1),
                            struct.unpack("2b", bytes(stock.app.uc.mem_read(RATE_VALUE, 2))))[-1]
    camera, sdk = (0x6B, 0x06), 0x07
    print("camera 50        ->", rate(camera, 50, 0))
    print("vehicle -30      ->", rate(sdk, -30, 0), "(ignored while the camera moves)")
    print("vehicle stop     ->", rate(sdk, 0, 0), "(cannot stop the camera)")
    print("camera stop      ->", rate(camera, 0, 0))
    print("vehicle -30      ->", rate(sdk, -30, 0), "(control passes at once, without a takeover)")
    print("vehicle 5 (dead) ->", rate(sdk, 5, 5))
    print("vehicle 6        ->", rate(sdk, 6, 0))


if __name__ == "__main__":
    main()
