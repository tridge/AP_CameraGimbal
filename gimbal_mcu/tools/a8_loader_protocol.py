"""A8 mini gimbal-MCU factory-loader "pc link" protocol: host-side encoder,
image validator and a behavioural loader model.

SIMULATION ONLY. This module contains NO serial or USB transport. The only
transport here is NullTransport, which refuses to send and says so. Nothing in
this file can touch a real device.

Everything below is reconstructed from offline evidence, not from a datasheet:

  * recovered loader 0.2.1 in firmware/recovered-c/bootloader.c
      - frame parser        FUN_080026bc   (0x080026bc)
      - begin  (cmd 0x20)   FUN_08002d14   (0x08002d14)
      - data   (cmd 0x23)   FUN_08002b8a   (0x08002b8a)
      - finish (cmd 0x26)   FUN_08002c2c   (0x08002c2c)
      - commit ready word   0x55aa55aa written by finish on success
  * the loader update descriptor recovered from RAM
      (gimble-evidence .../claude-board/links.py): max window 0x7a000,
      device 0x2e, link address 0x08003800, marker offset 0x200.
  * firmware/renode/transfer.c, which drives the same three handlers.

The model reproduces the handlers' *decisions* (accept / reject and the status
byte), which is what a host updater must agree with. It is not a cycle model of
the MCU; use firmware/renode (Renode) for that.
"""

from __future__ import annotations
from dataclasses import dataclass, field

# --- constants from the recovered loader ----------------------------------
DEVICE_GIMBAL_MCU = 0x2E        # loader only answers frames addressed here
HOST = 0xD0                     # loader requires this source marker
FLAG_F0 = 0xF0                  # byte at frame index 9 ("checksum select")
FRAME_START = 0xAA
FRAME_END = 0x66

CMD_VERSION = 0x0A
CMD_BEGIN = 0x20
CMD_DATA = 0x23
CMD_FINISH = 0x26

APP_LINK_ADDR = 0x08003800      # where the application image is programmed
FLASH_WINDOW_MAX = 0x7A000      # 499712, max image the loader accepts (begin)
# A replacement image must end at or below this address. Its saved settings follow, 0x0807C000 and
# 0x0807C800, then its boot guard's marks at 0x0807D000. This is the one definition: build.mk reads
# this line for the linker and the firmware, the package maker and the installer import it. Stock
# keeps nothing in these pages and is bound by FLASH_WINDOW_MAX only.
IMAGE_END = 0x0807C000
IMAGE_MIN = 0x204               # 516 bytes: marker at 0x200 plus four bytes
MARKER_OFFSET = 0x200
MARKER = b"\x2e\x73"            # little-endian 0x732e, checked by the loader
BLOCK = 128                     # data payload staged per block
PAGE = 2048
SAVED_PAGES = 0x0807D800        # settings and calibration start right after the window
SRAM_LO = 0x20000000
# The loader loads MSP from the vector, then pops four words above it. If those words are
# outside RAM the unit faults on every boot and only SWD can recover it. The physical RAM
# size is unknown, so the limit is the highest address a vendor image already relies on:
# vendor 0.4.12 starts at 0x200107F0, and the pop reads up to 0x20010800.
LOADER_POP = 16
SRAM_PROVEN_END = 0x20010800
MIN_STACK = 0x400

# status bytes the loader puts in its acks
ST_OK = 0x01
ST_BEGIN_TOO_BIG = 0xF3
ST_DATA_BAD = 0xFF
ST_DATA_DUP = 0x03
ST_MARKER_FAIL = 0xFD
ST_FINISH_LEN = 0xF6
ST_FINISH_SUM = 0xF9


class NoTransport(Exception):
    pass


class NullTransport:
    """The only transport in this version. It cannot reach hardware."""

    name = "null (simulation only — no serial or USB)"

    def send(self, _frame: bytes) -> bytes:
        raise NoTransport(
            "NullTransport cannot talk to a device. This tool is simulation "
            "only; drive LoaderModel in-process or the Renode fixture instead."
        )


# --- framing ---------------------------------------------------------------
def build_frame(cmd: int, payload: bytes = b"", *, device: int = DEVICE_GIMBAL_MCU,
                src: int = HOST) -> bytes:
    """Encode one host->loader frame.

    Layout (recovered FUN_080026bc): AA 00 02 <len> 55 00 00 <src> <device>
    F0 <cmd> <payload...> 66, where <len> counts payload bytes after <cmd>.
    """
    if not 0 <= len(payload) <= 0xFF:
        raise ValueError("payload too long for one frame")
    return bytes([FRAME_START, 0x00, 0x02, len(payload), 0x55, 0x00, 0x00,
                  src, device, FLAG_F0, cmd]) + payload + bytes([FRAME_END])


def begin_frame(size: int) -> bytes:
    return build_frame(CMD_BEGIN, size.to_bytes(4, "little"))


def data_frame(block_no: int, data: bytes) -> bytes:
    return build_frame(CMD_DATA, block_no.to_bytes(2, "little") + data)


def finish_frame(size: int, byte_sum: int) -> bytes:
    return build_frame(CMD_FINISH,
                       size.to_bytes(4, "little") + (byte_sum & 0xFFFFFFFF).to_bytes(4, "little"))


# --- full pre-write image validation ---------------------------------------
@dataclass
class Validation:
    ok: bool
    reasons: list = field(default_factory=list)

    def fail(self, why: str) -> "Validation":
        self.ok = False
        self.reasons.append(why)
        return self


def validate_image(image: bytes) -> Validation:
    """Reject an image the loader would reject, BEFORE any frame is sent.

    Checks marker, size window, link address and the vector table. This is
    stricter than the loader: the loader only bounds the size at begin and
    checks the marker at the first data block and at finish, so a bad image
    would otherwise only be caught after flash has been partly erased.
    """
    v = Validation(True)
    n = len(image)
    if n < IMAGE_MIN:
        v.fail(f"image {n} bytes < minimum {IMAGE_MIN}")
    if n > FLASH_WINDOW_MAX:
        v.fail(f"image {n} bytes > loader window {FLASH_WINDOW_MAX}")
    if n >= MARKER_OFFSET + 2:
        if image[MARKER_OFFSET:MARKER_OFFSET + 2] != MARKER:
            v.fail(f"marker at 0x{MARKER_OFFSET:x} is "
                   f"{image[MARKER_OFFSET:MARKER_OFFSET+2].hex()}, expected {MARKER.hex()}")
    else:
        v.fail("image too short to contain the marker")
    if n >= 8:
        sp = int.from_bytes(image[0:4], "little")
        reset = int.from_bytes(image[4:8], "little")
        if sp % 8:
            v.fail(f"initial SP 0x{sp:08x} is not 8-byte aligned")
        if sp < SRAM_LO + MIN_STACK:
            v.fail(f"initial SP 0x{sp:08x} leaves less than {MIN_STACK} bytes of stack")
        if sp + LOADER_POP > SRAM_PROVEN_END:
            v.fail(f"initial SP 0x{sp:08x} is unsafe: the loader reads {LOADER_POP} bytes above "
                   f"it and RAM is only proven up to 0x{SRAM_PROVEN_END:08x}")
        if not (reset & 1):
            v.fail(f"reset vector 0x{reset:08x} has no Thumb bit")
        if not (APP_LINK_ADDR <= (reset & ~1) < APP_LINK_ADDR + n):
            v.fail(f"reset vector 0x{reset:08x} outside app image "
                   f"0x{APP_LINK_ADDR:08x}-0x{APP_LINK_ADDR+n:08x}")
    else:
        v.fail("image too short for a vector table")
    return v


def byte_sum(image: bytes) -> int:
    return sum(image) & 0xFFFFFFFF


# --- guarded transfer ------------------------------------------------------
class TransferError(Exception):
    pass


def parse_reply(data: bytes, cmd: int):
    """Return the status byte of the last well-formed loader reply to cmd, or None."""
    status, i = None, 0
    while i + 12 <= len(data):
        end = i + 11 + data[i + 3]
        if (data[i] == FRAME_START and data[i + 2] == 2 and data[i + 4] == 0x55
                and end < len(data) and data[end] == FRAME_END):
            if data[i + 7] == DEVICE_GIMBAL_MCU and data[i + 8] == HOST \
                    and data[i + 9] == FLAG_F0 and data[i + 10] == cmd and data[i + 3]:
                status = data[i + 11]
            i = end + 1
        else:
            i += 1
    return status


class Transfer:
    """Sends one validated image. exchange(frame) returns the loader's raw reply.

    The loader bounds only the declared size. It programs every block it is given, and
    blocks past the window erase the calibration pages. So the number of blocks, their
    length and their destination are all enforced here.
    """

    ATTEMPTS = 3

    def __init__(self, image: bytes, exchange):
        v = validate_image(image)
        if not v.ok:
            raise TransferError("image rejected before any write: " + "; ".join(v.reasons))
        self.image, self._exchange = bytes(image), exchange
        self.blocks = (len(image) + BLOCK - 1) // BLOCK
        self.next_block = 0

    def _ask(self, frame, cmd, accepted):
        for attempt in range(self.ATTEMPTS):
            status = parse_reply(self._exchange(frame), cmd)
            if status is not None:
                # A repeated block is only an answer to a retry whose first reply was lost.
                if status in accepted and (status != ST_DATA_DUP or attempt):
                    return
                raise TransferError(f"loader rejected command 0x{cmd:02x} (status 0x{status:02x})")
        raise TransferError(f"no reply to command 0x{cmd:02x} after {self.ATTEMPTS} attempts")

    def begin(self):
        self._ask(begin_frame(len(self.image)), CMD_BEGIN, (ST_OK,))
        self.next_block = 0

    def send_block(self):
        offset = self.next_block * BLOCK
        # The loader programs all 128 bytes of every block, including the last one.
        if self.next_block >= self.blocks or APP_LINK_ADDR + offset + BLOCK > SAVED_PAGES:
            raise TransferError("refusing a block past the end of the image")
        data = self.image[offset:offset + BLOCK]
        self._ask(data_frame(self.next_block, data), CMD_DATA, (ST_OK, ST_DATA_DUP))
        self.next_block += 1

    def finish(self):
        if self.next_block != self.blocks:
            raise TransferError("refusing to finish an incomplete image")
        self._ask(finish_frame(len(self.image), byte_sum(self.image)), CMD_FINISH, (ST_OK,))

    def run(self):
        self.begin()
        while self.next_block < self.blocks:
            self.send_block()
        self.finish()


# --- behavioural loader model ----------------------------------------------
@dataclass
class LoaderModel:
    """In-process model of loader 0.2.1's update handlers, checked against the original
    code in test_a8_original.py. Like the original it does not bound the block count.

    The ready word is absent while the loader runs. Begin does not touch it; a good
    finish writes it. committed() reports what a cold boot would do.
    """
    active: bool = False
    expected_size: int = 0
    received: int = 0
    next_block: int = 0
    flash: bytearray = field(default_factory=bytearray)
    sum_cached: int | None = None
    ready_word_written: bool = False

    def begin(self, size: int):
        self.received = self.next_block = 0
        self.sum_cached = None
        self.active = IMAGE_MIN <= size <= FLASH_WINDOW_MAX
        self.expected_size = size
        self.flash = bytearray()
        return ST_OK if self.active else ST_BEGIN_TOO_BIG

    def data(self, block_no: int, chunk: bytes):
        if not self.active:
            return None                # the original sends no reply at all
        if block_no != self.next_block:
            return ST_DATA_DUP if block_no == self.next_block - 1 else ST_DATA_BAD
        if block_no == MARKER_OFFSET // BLOCK and chunk[:2] != MARKER:
            return ST_MARKER_FAIL
        self.flash += chunk.ljust(BLOCK, b"\0")
        self.received += len(chunk)
        self.next_block += 1
        return ST_OK

    def finish(self, size: int, host_sum: int):
        if not self.active:
            return None
        if self.received != size or size < IMAGE_MIN:
            return ST_FINISH_LEN
        if self.flash[MARKER_OFFSET:MARKER_OFFSET + 2] != MARKER:
            return ST_MARKER_FAIL
        if self.sum_cached is None:
            self.sum_cached = byte_sum(self.flash[:self.expected_size])
        if self.sum_cached != host_sum & 0xFFFFFFFF:
            return ST_FINISH_SUM
        self.ready_word_written = True
        return ST_OK

    def exchange(self, frame: bytes) -> bytes:
        """Answer one frame as the original does over USB."""
        cmd, payload = frame[10], frame[11:-1]
        if cmd == CMD_BEGIN:
            status, tail = self.begin(int.from_bytes(payload[:4], "little")), 1
        elif cmd == CMD_DATA:
            status, tail = self.data(int.from_bytes(payload[:2], "little"), payload[2:]), 2
        elif cmd == CMD_FINISH:
            status, tail = self.finish(int.from_bytes(payload[:4], "little"),
                                       int.from_bytes(payload[4:8], "little")), 0
        else:
            return b""
        if status is None:
            return b""
        return build_frame(cmd, bytes([status]) + bytes(tail), device=HOST, src=DEVICE_GIMBAL_MCU)

    def committed(self) -> str:
        return "application" if self.ready_word_written else "loader-recovery"
