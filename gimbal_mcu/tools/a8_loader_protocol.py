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
IMAGE_MIN = 0x204               # 516 bytes: marker at 0x200 plus four bytes
MARKER_OFFSET = 0x200
MARKER = b"\x2e\x73"            # little-endian 0x732e, checked by the loader
BLOCK = 128                     # data payload staged per block
PAGE = 2048
SRAM_LO, SRAM_HI = 0x20000000, 0x20024000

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
        if not (SRAM_LO <= sp <= SRAM_HI):
            v.fail(f"initial SP 0x{sp:08x} outside SRAM 0x{SRAM_LO:08x}-0x{SRAM_HI:08x}")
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


# --- behavioural loader model ----------------------------------------------
@dataclass
class LoaderModel:
    """In-process model of loader 0.2.1's update handlers.

    committed() reports what a cold boot would do: if the ready word was
    written the board boots the new application, otherwise it stays in the
    loader recovery loop and a host can retry. Mirrors board.md.
    """
    active: bool = False
    expected_size: int = 0
    received: int = 0
    next_block: int = 0
    flash: bytearray = field(default_factory=bytearray)
    ready_word_written: bool = False
    erased_flag: bool = False

    def version(self) -> bytes:
        return b"loader 0.2.1 (model)"

    def begin(self, size: int):
        # FUN_08002d14: bound the size, then erase the ready-word page.
        if size > FLASH_WINDOW_MAX or size < 4:
            return ST_BEGIN_TOO_BIG
        self.active = True
        self.expected_size = size
        self.received = 0
        self.next_block = 0
        self.flash = bytearray()
        self.erased_flag = True        # loader clears the ready word first
        self.ready_word_written = False
        return ST_OK

    def data(self, block_no: int, chunk: bytes):
        # FUN_08002b8a: sequence check, marker check on the first block.
        if not self.active:
            return ST_DATA_BAD
        if block_no == self.next_block - 1:
            return ST_DATA_DUP         # repeated previous block, tolerated
        if block_no != self.next_block:
            return ST_DATA_BAD
        if block_no == 0 and chunk[MARKER_OFFSET:MARKER_OFFSET + 2] != MARKER \
                and len(chunk) > MARKER_OFFSET + 1:
            return ST_MARKER_FAIL
        self.flash += chunk
        self.received += len(chunk)
        self.next_block += 1
        return ST_OK

    def finish(self, size: int, host_sum: int):
        # FUN_08002c2c: length, marker and byte-sum, then commit ready word.
        if not self.active:
            return ST_DATA_BAD
        if self.received != size:
            return ST_FINISH_LEN
        if self.flash[MARKER_OFFSET:MARKER_OFFSET + 2] != MARKER:
            return ST_MARKER_FAIL
        if byte_sum(self.flash[:size]) != (host_sum & 0xFFFFFFFF):
            return ST_FINISH_SUM
        self.ready_word_written = True
        self.active = False
        return ST_OK

    def committed(self) -> str:
        if self.ready_word_written:
            return "application"       # cold boot jumps to the new app
        return "loader-recovery"       # stays in loader, host can retry
