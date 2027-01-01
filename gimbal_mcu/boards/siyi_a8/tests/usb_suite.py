"""Offline tests of the A8 USB port. Run through `make gimbal-mcu-usbdev-test`.

The built firmware, the original loader and the original stock application run against one
register-level USB model (usb_model.py). Cases are independent and run in parallel. A case
named not-X rebuilds the firmware with one defect and passes only if the named check fails.

Exit status: 0 all passed, 1 a case failed, 2 something could not be run.
"""
import argparse
import functools
import json
import os
import random
import struct
import subprocess
import sys
import time
import traceback
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

try:
    from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UcError
    from unicorn.arm_const import UC_ARM_REG_PRIMASK, UC_ARM_REG_SP
except ImportError as error:
    print(f"gimbal-mcu-usbdev-test: BLOCKED, nothing was run: {error}")
    sys.exit(2)

import suite
from machine import APP, FF, PENDSV, READY, RETAINED, SPI, STATE, TICK, flash_image
from suite import COLD, DUMP, HEALTHY, SOURCE, WARM, hang, need, undefined
from usb_machine import UID, USB_IRQ, UsbMachine
from usb_model import CTRL, PULL_UP, HostError, Interrupted

os.environ["A8_MCU_IMAGE"] = str(DUMP)
# stock_usb adds gimbal_mcu/tools to the path
from stock_usb import Stock0412Usb, StockApplicationUsb, StockLoader, original  # noqa: E402
import a8_loader_protocol as proto  # noqa: E402
import a8_status  # noqa: E402
import a8_package  # noqa: E402
import a8_sim_unit as sim  # noqa: E402
import a8_update as up  # noqa: E402

VENDOR = Path(os.environ.get("A8_VENDOR_0412", Path.home() /
                             "gimble/firmware/vendor/gimbal-v0.4.12-svn10733.bin"))
VENDOR_MAIN, STOCK_049_MAIN = 0x08028D84, 0x080290DC
os.environ["A8_MCU_IMAGE_0412"] = str(VENDOR)
suite.BUILD = suite.ROOT / "build/siyi_a8_usb"
suite.VARIANTS = {"locked": "", "armed": "-DSIYI_A8_MOTOR_UNLOCK=1 -DSIYI_A8_HEATER=1"}
IDENTIFY, UPDATE, STATUS, BUILD = 0x0A, 0x20, 0x70, 0xB0
MEASURE, ENCODERS = a8_status.MEASURE, a8_status.ENCODERS
OK_SIZE = 0x3EA28


# Machines

def board(variant="locked", loader=False, seed=1, **options):
    app, names = suite.files(variant)
    m = UsbMachine(flash_image(app, DUMP.read_bytes()[:0x3800] if loader else None, **options), names, seed)
    m.original = m.flash
    m.variant = variant
    return m


def running(variant="locked", seconds=0.7, **options):
    m = board(variant, **options)
    m.boot(power_loss=True)
    need(m.run(seconds) is None, f"reset while starting: {m.reset_cause}")
    return m


def connected(*args, **options):
    m = running(*args, **options)
    m.host.enumerate()
    return m


def stock(image=None):
    m = StockApplicationUsb(image or original.load_image())
    need(m.start(), m.faults)
    m.plug()
    return m


def loader(image):
    m = StockLoader(image)
    need(m.boot(4000) == "loader" and m.usb.attached(), f"original loader did not start: {m.state} {m.faults}")
    return m


def empty_ready(image):
    return original.patch(bytes(image), READY_PAGE, b"\xff" * 4)


READY_PAGE = STATE


def ask(m, command, payload=b"", quiet=6):
    m.host.send(proto.build_frame(command, payload))
    return m.host.collect(quiet)


def replies(data):
    return [(c, p) for c, _, p in a8_status.frames(data)]


def alive(m):
    """Identification and status work, nothing was written and nothing odd happened."""
    need(m.reset_cause is None, f"reset: {m.reset_cause}")
    got = replies(ask(m, IDENTIFY))
    need(len(got) == 1 and got[0][0] == IDENTIFY and len(got[0][1]) == 20, f"identification {got}")
    status = a8_status.decode(ask(m, STATUS))
    need("usb_serviced" in status["health"], status)
    suite.clean(m)
    return status


def forked(m, actions):
    """Each action on a private copy of a running machine."""
    return suite.each_forked(m, actions)


# Equal to stock

def registers_match_stock():
    """Peripheral, clock, pins, pull-up and endpoint set-up, after the host's configuration."""
    reference = {"application": stock(), "loader": loader(empty_ready(original.load_image()))}
    mine = running()
    need(mine.usb.writes[:3] == [(CTRL, 1), (CTRL, 0), (0x40005C44, 0)], "start order")

    def state(m):
        pins = m.r32(0x40010804)
        return {
            "clock on": m.r32(0x4002101C) >> 23 & 1, "divider": m.r32(0x40021004) >> 22 & 3,
            "pull-up": m.r32(PULL_UP), "PA11, PA12 mode": pins >> 12 & 0xFF,
            "table": m.usb.table, "address": m.usb.address,
            "endpoint set-up": [v & 0x070F for v in m.usb.ep[:4]],
            "data endpoint states": [v & 0x3030 for v in m.usb.ep[1:4]],
            "room": [m.usb.half(o) >> 10 for o in (6, 30)],     # packet_buffers() covers the addresses
            "interrupt mask": m.usb.ctrl}
    for m in (*reference.values(), mine):
        m.host.enumerate()
        for o in (6,):      # the received length shares this word
            m.usb.half(o, m.usb.half(o) & 0xFC00)
    ours = state(mine)
    for name, m in reference.items():
        theirs = state(m)
        different = {k: (theirs[k], ours[k]) for k in ours if theirs[k] != ours[k]}
        need(not different, f"{name}: {different}")
        need(m.uc.mem_read(0xE000E414, 1)[0] == 0x80, f"{name}: priority")
    need(mine.uc.mem_read(0xE000E414, 1)[0] == 0xC0, "priority")
    return "differences: priority 0xC0 instead of 0x80, interrupt 19 off"


def identity_matches_stock():
    answers = [m.host.enumerate() for m in (stock(), loader(empty_ready(original.load_image())), running())]
    need(answers[0] == answers[2], f"stock application {answers[0]}\nthis firmware {answers[2]}")
    need(answers[1] == answers[2], "loader")


REQUESTS = {
    "qualifier": (0x80, 6, 0x600, 0, 10), "language": (0x80, 6, 0x300, 0, 255), "string EE": (0x80, 6, 0x3EE, 0, 255),
    "string, language 0": (0x80, 6, 0x301, 0, 255), "configuration index 1": (0x80, 6, 0x201, 0, 255),
    "short device": (0x80, 6, 0x100, 0, 8), "exactly 64": (0x80, 6, 0x200, 0, 64), "bos": (0x80, 6, 0xF00, 0, 5),
    "device status": (0x80, 0, 0, 0, 2), "interface 0": (0x81, 0, 0, 0, 2), "interface 2": (0x81, 0, 0, 2, 2),
    "endpoint 81": (0x82, 0, 0, 0x81, 2), "endpoint 03": (0x82, 0, 0, 3, 2), "endpoint 85": (0x82, 0, 0, 0x85, 2),
    "configuration": (0x80, 8, 0, 0, 1), "alternate 0": (0x81, 10, 0, 0, 1), "alternate of 2": (0x81, 10, 0, 2, 1),
    "set alternate": (1, 11, 0, 1, 0), "set alternate 1": (1, 11, 1, 0, 0), "configuration 2": (0, 9, 2, 0, 0),
    "line coding": (0xA1, 0x21, 0, 0, 7), "break": (0x21, 0x23, 0xFFFF, 0, 0), "vendor": (0xC0, 1, 0, 0, 4),
    "halt 81": (2, 3, 0, 0x81, 0), "halted 81": (0x82, 0, 0, 0x81, 2), "resume 81": (2, 1, 0, 0x81, 0),
    "resumed 81": (0x82, 0, 0, 0x81, 2), "halt 03": (2, 3, 0, 3, 0), "halted 03": (0x82, 0, 0, 3, 2),
    "resume 03": (2, 1, 0, 3, 0), "unconfigure": (0, 9, 0, 0, 0), "unconfigured": (0x80, 8, 0, 0, 1),
    "configure": (0, 9, 1, 0, 0), "string 4": (0x80, 6, 0x304, 0x409, 255), "comm feature": (0x21, 2, 0, 0, 0),
    "remote wakeup": (0, 3, 1, 0, 0),
}
# Stock crashes on the first and accepts the others without doing anything.
STRICTER = {"string 4", "comm feature", "remote wakeup"}


def control_requests_match_stock():
    def sweep(m):
        m.host.RETRIES = 20
        m.host.enumerate()
        out = {}
        for name, request in REQUESTS.items():
            try:
                out[name] = m.host.control(*request).hex()
            except HostError:
                out[name] = "refused"
            except UcError:
                out[name] = "crashed"
                m = stock()
                m.host.RETRIES = 20
                m.host.enumerate()
        return out
    theirs, ours = sweep(stock()), sweep(running())
    different = {k for k in REQUESTS if theirs[k] != ours[k]}
    need(different == STRICTER, {k: (theirs[k], ours[k]) for k in different})
    need(all(ours[k] == "refused" for k in STRICTER) and theirs["string 4"] == "crashed", "stricter answers")
    return f"{len(REQUESTS)} requests, {len(STRICTER)} refused here only"


def link_matches_stock():
    """Framing, hardware ID, size limits and the silent reset, byte for byte."""
    image, mine = original.load_image(), connected(loader=True)
    low = next(u for u in (struct.pack("<3I", i, 7, 9) for i in range(1 << 20)) if 10 <= _crc(u) & 0xFFFF < 100)
    for uid in (UID, b"\xff" * 12, bytes(12), low):
        s = StockApplicationUsb(image)
        s.uc.mem_write(0x1FFFF7F0, uid)
        need(s.start(), s.faults)
        s.plug()
        s.host.enumerate()
        theirs = ask(s, IDENTIFY)
        mine.uc.mem_write(0x1FFFF7F0, uid)
        state = mine.uc.context_save()
        mine.call("requests_init")
        mine.uc.context_restore(state)
        ours = ask(mine, IDENTIFY)
        need(len(theirs) == 32 and theirs[:5] == ours[:5] and theirs[7:11] == ours[7:11], "framing")
        same = slice(15, 29 if uid == bytes(12) else None)     # stock sends stray bytes after this ID
        need(theirs[same] == ours[same], f"loader version or hardware ID {theirs.hex()} {ours.hex()}")
        need(theirs[11:15] == b"\x09\x04\x00\x73" and ours[11:15] == b"\x01\x00\x00\x73", "version")
    begin = proto.begin_frame(0x203)
    variants = [begin]
    for index, values in ((1, (1, 2)), (2, (0, 1)), (5, (7,)), (6, (9,)), (7, (0, 0x2C, 0xFF)),
                          (1, (4, 8, 0xFF)), (2, (3,)), (4, (0,)), (8, (0, 0x13, 0xFF)), (9, (0, 0x6B)), (15, (0,))):
        variants += [begin[:index] + bytes([v]) + begin[index + 1:] for v in values]
    variants += [proto.begin_frame(n) for n in (0, proto.FLASH_WINDOW_MAX + 1, FF)]
    for frame in variants:
        got = []
        for m in (s, mine):
            m.host.send(frame)
            got.append(replies(m.host.collect(6)))
            m.step()
        mine.run(0.25)      # ends a request that one side still waits for
        need(got[0] == got[1], f"{frame.hex()}: {got}")
        s.host.send(bytes(300))
    for size in (proto.IMAGE_MIN, OK_SIZE, proto.FLASH_WINDOW_MAX):
        def enter(x):
            need(ask(x, UPDATE, size.to_bytes(4, "little")) == b"" and x.reset_cause == "software", hex(size))
            need(x.r32(STATE) != READY, "ready word")
        s = stock()
        s.host.enumerate()
        need(ask(s, UPDATE, size.to_bytes(4, "little")) == b"" and s.resets == 1 and s.erased == [STATE], "stock")
        forked(mine, [(hex(size), enter)])
    return f"{len(variants)} request forms, 4 unique IDs"


def _crc(data):
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = (crc << 1 ^ (0x04C11DB7 if crc >> 31 else 0)) & FF
    return crc


def refuses_everything_else():
    m = connected()
    for command in range(256):
        for payload in (b"", bytes(4), bytes(130)):
            if command == IDENTIFY or (command in (STATUS, MEASURE, ENCODERS, BUILD) and not payload):
                continue
            expected = 0xF3 if command == UPDATE and payload else a8_status.REFUSED
            got = replies(ask(m, command, payload, 3))
            need(got == [(command, bytes([expected, 0]))], f"{command:#x} {len(payload)}: {got}")
    for device in (0, 0x13, 0x2C, 0x2F, 0xFF):
        m.host.send(proto.build_frame(UPDATE, OK_SIZE.to_bytes(4, "little"), device=device))
        need(m.host.collect() == b"", "answered for another device")
    alive(m)


def status_report():
    marks = [suite.identity("locked"), COLD, HEALTHY, COLD, WARM]
    m = board(marks=marks)
    m.boot(power_loss=True)
    m.run(0.7)
    m.host.enumerate()
    s = alive(m)
    build_id = suite.files("locked")[0][m.names["_build_id"] - APP:][:20].hex()
    need(s["build_id"] == build_id, "build ID")
    need((s["boots"], s["unfinished_boots"], s["crashes"], s["warm_boot"]) == (4, 3, 1, 0), s)
    need(s["uptime_ms"] in range(100, 300) and s["reset_flags"] == m.r32(RETAINED + 20), s)
    need({"crystal", "imu_found", "imu_valid", "encoder_yaw"} < set(s["health"]) and "healthy" not in s["health"], s)
    need((s["controller_state"], s["fault_cause"], s["fault_count"]) == (4, 0, 0), s)
    m.raise_exception(5)
    need(m.run(1) == "software", "no fault")
    m.boot()
    m.run(0.7)
    m.host.enumerate()
    s = alive(m)
    need((s["fault_cause"], s["fault_count"], s["warm_boot"], s["boots"]) == (5, 1, 1, 5), s)
    return f"{a8_status.LAYOUT.size} bytes"


# Host behaviour

def reset_at_every_transaction(part, parts):
    """A bus reset after each single transaction of the enumeration, before the device has
    reacted to it and after."""
    m = running()
    m.host.transactions = 0
    expected = m.host.enumerate()
    total = m.host.transactions
    need(total > 30, total)
    for n in range(1 + part, total + 1, parts):
        for reacted in (False, True):
            m.host.transactions, m.host.stop_at = 0, n
            try:
                m.host.enumerate(address=n % 127 + 1)
            except Interrupted:
                pass
            m.host.stop_at = None
            if reacted:
                m.step()
            need(m.host.enumerate(address=(n + 9) % 127 + 1) == expected, f"after transaction {n}")
            need(len(replies(ask(m, IDENTIFY))) == 1, f"no service after transaction {n}")
    alive(m)
    return f"{total} transactions"


def suspend_and_resume():
    m = connected()
    for moment in ("idle", "half a request", "unread reply"):
        if moment == "half a request":
            m.host.send(proto.build_frame(IDENTIFY)[:7])
        if moment == "unread reply":
            m.host.send(proto.build_frame(IDENTIFY))
        m.usb.idle()
        need(m.run(0.3) is None, "reset while suspended")
        m.usb.wake()
        if moment == "unread reply":
            need(len(replies(m.host.collect())) == 1, "reply lost in suspend")
        alive(m)
    m.usb.idle()
    m.run(0.05)
    m.host.enumerate(address=9)     # a host may reset on resume
    alive(m)


def plug_and_unplug():
    """The plug leaves at a random moment and returns with a new address, many times."""
    m, rng = running(), random.Random(3)
    need(m.usb.ep[0] == 0 and not m.usb.address, "active before the first bus reset")
    for cycle in range(40):
        m.host.transactions, m.host.stop_at = 0, rng.randrange(1, 110)
        try:
            m.host.enumerate(address=rng.randrange(1, 128))
            for _ in range(10):
                m.host.send(proto.build_frame(rng.choice((IDENTIFY, STATUS, 0x55))), packet=rng.choice((3, 64)))
                if rng.random() < 0.5:
                    m.host.collect(3)
        except Interrupted:
            pass
        m.host.stop_at = None
        m.usb.frames = False
        need(m.run(rng.choice((0.0005, 0.02))) is None, "reset while unplugged")
    m.host.enumerate()
    need(m.get("counters") > 0, "no interrupts")
    alive(m)


def packets():
    """Split, merged, empty and repeated packets, and replies that end on a full packet."""
    m = connected()
    request = proto.build_frame(IDENTIFY)
    for size in range(1, len(request)):
        m.host.send(request, packet=size)
        need(len(replies(m.host.collect())) == 1, f"packets of {size}")
        m.host.send(request[:size])
        m.host.send(b"")
        m.host.send(request[size:])
        need(len(replies(m.host.collect())) == 1, f"split at {size}")
    m.host.send(request * 5)
    need(len(replies(m.host.collect())) == 5, "five in one packet")

    toggle = m.host.out_toggle[3]       # the host missed the acknowledgement and repeats
    need(m.usb.out(m.host.address, 3, toggle, request) == "ack", "not ready")
    m.step()
    m.host._retry(lambda: m.usb.out(m.host.address, 3, toggle, request), "repeat")
    m.host.out_toggle[3] = toggle ^ 1
    need(len(replies(m.host.collect())) == 1, "a repeated packet ran twice")

    m.host.send(request)                # the device missed the host's acknowledgement
    first = m.usb.in_(m.host.address, 1, lose_ack=True)
    m.step()
    need(m.usb.in_(m.host.address, 1, lose_ack=True) == first, "reply not repeated")
    need(replies(m.host.collect()) == replies(first[1]), "reply lost")

    m.usb.out(m.host.address, 3, m.host.out_toggle[3], request, damaged=True)
    m.step()
    need(m.host.collect() == b"", "damaged packet used")

    for count in (2, 3, 4, 5):          # 32 bytes each, sent as 64-byte packets while unread
        m.host.send(request * 1)
        sizes = []
        m.host.send(request * (count - 1))
        for _ in range(30):
            answer = m.usb.in_(m.host.address, 1)
            m.step()
            if isinstance(answer, tuple):
                sizes.append(len(answer[1]))
                m.host.in_toggle[1] = answer[0] ^ 1
        need(sum(sizes) == 32 * count and sizes[-1] < 64, f"transfer does not end: {sizes}")
    need(64 in sizes, "no full packet was tested")
    alive(m)


def stalls_and_recovery():
    m = connected()
    request = proto.build_frame(IDENTIFY)
    for endpoint, attempt in ((3, lambda: m.usb.out(m.host.address, 3, m.host.out_toggle.get(3, 0), request)),
                              (0x81, lambda: m.usb.in_(m.host.address, 1)), (0x82, lambda: m.usb.in_(m.host.address, 2))):
        if endpoint == 0x81:
            m.host.send(request)
        m.host.send(bytes(3))           # an odd number of packets so far
        m.host.control(2, 3, 0, endpoint)
        need(attempt() == "stall", f"{endpoint:#x} not halted")
        if endpoint != 3:
            m.host.send(request)        # requests still run, replies wait
        m.host.control(2, 1, 0, endpoint)
        (m.host.out_toggle if endpoint == 3 else m.host.in_toggle)[endpoint & 7] = 0
        m.host.collect()
        alive(m)
    for request in ((0x80, 6, 0x600, 0, 10), (0x21, 0x20, 0, 0, 0), (0x40, 9, 9, 9, 0), (0, 5, 200, 0, 0),
                    (2, 3, 0, 0x80, 0), (0, 7, 0x100, 0, 0), (1, 11, 0, 7, 0)):
        try:
            m.host.RETRIES = 20
            m.host.control(*request)
            need(False, f"accepted {request}")
        except HostError as error:
            need("stall" in str(error), f"{request}: {error}")
        need(len(m.host.descriptor(1)) == 18, "the next request failed")
    m.host.setup(struct.pack("<BBHHH", 0x21, 0x20, 0, 0, 7))    # wrong data length
    m.host.out_toggle[0] = 1
    m.host.write(bytes(64), toggle=1)
    need(m.usb.in_(m.host.address, 0) == "stall", "overlong line coding accepted")
    m.host.setup(struct.pack("<BBHHH", 0x80, 6, 0x200, 0, 255))  # abandoned after one packet
    m.host._retry(lambda: m.usb.in_(m.host.address, 0), "in")
    need(len(m.host.descriptor(2)) == 67, "abandoned transfer")
    alive(m)


def harmful(frames_):
    return any(c == UPDATE for c in frames_)


def garbage(seed):
    """Random bytes, damaged requests and random control requests. Nothing may be written."""
    m, rng = connected(), random.Random(seed)
    good = [proto.build_frame(c, bytes(n)) for c, n in ((IDENTIFY, 0), (STATUS, 0), (0x23, 130), (0x26, 8))]
    good.append(proto.begin_frame(OK_SIZE))
    stream = bytearray()
    while len(stream) < 12000:
        kind = rng.randrange(4)
        if kind == 0:
            stream += rng.randbytes(rng.randrange(1, 90))
        elif kind == 1:
            stream += bytes(rng.choice((0xAA, 0x55, 0x2E, 0xF0, 2, 0, 0x66)) for _ in range(rng.randrange(1, 60)))
        else:
            frame = bytearray(rng.choice(good))
            index = rng.choice((0, 4, 8, 9, len(frame) - 1))
            if kind == 2:
                frame[index] ^= 1 << rng.randrange(8)
            else:
                del frame[index:]
            stream += frame
    while stream:
        size = rng.randrange(0, 65)
        m.host.send(bytes(stream[:size]))
        del stream[:size]
        if rng.random() < 0.3:
            m.host.collect(1)
        need(m.reset_cause is None, "garbage reset the unit")
    m.host.RETRIES = 12
    for _ in range(250):
        setup = struct.pack("<BBHHH", rng.choice((0, 1, 2, 0x21, 0x80, 0x81, 0x82, 0xA1, 0xC0, rng.randrange(256))),
                            rng.randrange(0, 36), rng.choice((0, 0x100, 0x200, 0x301, rng.randrange(65536))),
                            rng.choice((0, 1, 3, 0x81, rng.randrange(65536))), rng.choice((0, 7, 64, rng.randrange(65536))))
        if setup[:2] == b"\0\x05":
            continue        # a valid new address would only confuse this host
        m.usb.setup(m.host.address, 0, setup if rng.random() < 0.9 else setup[:rng.randrange(8)])
        m.step()
        for _ in range(rng.randrange(3)):
            rng.choice((lambda: m.usb.in_(m.host.address, 0),
                        lambda: m.usb.out(m.host.address, 0, rng.randrange(2), rng.randbytes(rng.randrange(65)))))()
            m.step()
    need(m.reset_cause is None, "control garbage reset the unit")
    m.host.RETRIES = 400
    m.host.enumerate()
    alive(m)


def cut_short_requests():
    """A request cut off in a long payload must not swallow the next one for ever."""
    m = connected()
    for cut in (5, 11, 12, 60, 141):
        m.host.send(proto.build_frame(0x23, bytes(130))[:cut])
        m.run(0.25)
        need(len(replies(ask(m, IDENTIFY))) == 1, f"lost after a request cut at {cut}")
    for cut in (1, 2, 5, 9, 10, 11):    # no pause needed when the header itself is broken
        m.host.send(proto.build_frame(IDENTIFY)[:cut] + proto.build_frame(IDENTIFY))
        m.run(0.25)
        count = len(replies(m.host.collect()))
        need(count == 1 or cut >= 10, f"header cut at {cut}: {count}")
        alive(m)


# Time

def flood(m, data, period_us, read=False):
    """Sends one packet whenever the device takes it, from events in the running machine."""
    sent = [0]
    toggle = [m.host.out_toggle.get(3, 0)]

    def packet():
        before = m.usb.ep[3]
        if m.usb.out(m.host.address, 3, toggle[0], data) == "ack" and m.usb.ep[3] != before:
            toggle[0] ^= 1
            sent[0] += 1
        if read:
            m.usb.in_(m.host.address, 1)
        m.events.append((m.time + period_us, packet, "usb"))
    packet()
    return sent


def floods():
    """Full-rate traffic, read or not. Control, sensors, main loop and watchdog keep their pace."""
    m = connected()

    def rate(x, seconds=0.4):
        begin = x.get("control_ticks"), x.get("completed"), len(x.feeds)
        need(x.run(seconds) is None, f"reset: {x.reset_cause}")
        return x.get("control_ticks") - begin[0], x.get("completed") - begin[1], len(x.feeds) - begin[2]
    base = [(1595, 1595, 20)]       # 4 kHz and 50 Hz, as without USB traffic
    forked(m, [("rate", lambda x: need(all(a >= b for a, b in zip(rate(x), base[0])), "baseline"))])

    def load(data, read, setups=False, answered=True):
        def run(x):
            sent = flood(x, data, 52, read)
            if setups:
                def control():
                    x.usb.setup(x.host.address, 0, bytes.fromhex("8006000200004300"))
                    x.events.append((x.time + 130, control, "usb"))
                control()
            ticks, reads, feeds = rate(x)
            need(ticks >= base[0][0] - 5 and reads >= base[0][1] - 5 and feeds >= base[0][2] - 2, f"slowed: {ticks} {reads} {feeds}")
            need(390 <= sent[0] <= 410, f"{sent[0]} packets were taken in 400 frames")
            x.events = [e for e in x.events if e[2] != "usb"]
            x.run(0.25)
            x.host.enumerate()
            status = alive(x)
            need(bool(status["usb_dropped_replies"]) == (answered and not read), status)
        return run
    frame = proto.build_frame(IDENTIFY)
    return forked(m, [("status requests, read", load((proto.build_frame(STATUS) * 5), True)),
                      ("status requests, never read", load((proto.build_frame(STATUS) * 5), False)),
                      ("identification, never read", load(frame * 4, False)),
                      ("garbage", load(random.Random(1).randbytes(64), False, answered=False)),
                      ("start bytes", load(b"\xaa" * 64, False, answered=False)),
                      ("with control requests", load(frame * 4, False, True))])


def never_reads():
    """A host that stops reading loses replies, not service. Loader entry still works."""
    m = connected()
    for _ in range(300):
        m.host.send(proto.build_frame(STATUS))
    need(m.reset_cause is None, "reset")

    def enter(x):
        x.host.send(proto.begin_frame(OK_SIZE))
        entered(x)

    def reads_again(x):
        x.host.collect()
        need(alive(x)["usb_dropped_replies"] > 200, "nothing dropped")
    return forked(m, [("loader entry", enter), ("reads again", reads_again)])


def time_bound():
    """The bound on control: the USB interrupt is the least urgent one and never masks
    interrupts, so it cannot hold up a tick. Its own length is bounded as well."""
    m = connected()
    level = {n: m.uc.mem_read(a, 1)[0] >> 6 for n, a in ((TICK, 0xE000ED23), (SPI, 0xE000E40E), (PENDSV, 0xE000ED22),
                                                          (USB_IRQ, 0xE000E414))}
    need(level[TICK] < level[SPI] < level[PENDSV] < level[USB_IRQ], f"priorities {level}")
    longest = {}

    def measure(label):
        if not m.usb.irq():
            return
        count, masked = [0], [0]

        def each(u, *_):
            count[0] += 1
            masked[0] += u.reg_read(UC_ARM_REG_PRIMASK) & 1
        state, stack = m.uc.context_save(), bytes(m.uc.mem_read(0x20023E00, 0x100))
        hook = m.uc.hook_add(UC_HOOK_CODE, each)
        m.call("usb_irq")
        m.uc.hook_del(hook)
        m.uc.context_restore(state)
        m.uc.mem_write(0x20023E00, stack)
        need(masked[0] == 0, f"{label}: {masked[0]} instructions with interrupts masked")
        longest[label] = max(longest.get(label, 0), count[0])
    m.host.step = lambda: (measure("control requests"), m.run(20e-6))
    m.host.enumerate()
    packets_ = {"status requests": proto.build_frame(STATUS) * 5, "identification": proto.build_frame(IDENTIFY) * 5,
                "measurements": proto.build_frame(MEASURE) * 5, "encoder registers": proto.build_frame(ENCODERS) * 5,
                "start bytes": b"\xaa" * 64, "near headers": (b"\xaa\0\0\0\x55\0\0\0" * 8), "refusals": proto.build_frame(0x55) * 5}
    for label, data in packets_.items():
        m.host.step = lambda: (measure(label), m.run(20e-6))
        for _ in range(8):
            m.host.send(data)
        m.host.collect(3)
    # About 0.2 ms at 144 MHz, for five long replies to one packet, which comes once a millisecond
    need(max(longest.values()) < 30000, longest)
    worst = max(longest.values())
    return f"control delay 0 masked instructions, longest USB interrupt {worst} instructions: {longest}"


# Loader entry

def entered(m, seconds=0.3):
    """Outputs off before the first flash operation, page cleared, reset."""
    first = []
    page_before = len(m.flash_log)

    def flash(_u, _t, _a, _n, value, _d):
        if value & 0x42 == 0x42 and not first:
            first.append((m.motors(), m.heater_on()))
    m.uc.hook_add(UC_HOOK_MEM_WRITE, flash, begin=0x40022010, end=0x40022010)
    m.run(seconds)
    need(m.reset_cause == "software", f"no reset into the loader: {m.reset_cause}")
    need(first and first[0][0] in ("off", "released") and first[0][1] == 0, f"outputs at the erase: {first}")
    need("erase-ready" in m.flash_log[page_before:] and m.state_page() == [FF] * 512, "ready word not cleared")
    need(m.motors() != "driven" and m.heater_on() == 0, "outputs at reset")
    suite.clean(m)
    m.factory_flash = original.patch(bytes(m.uc.mem_read(original.FLASH, 0x80000)), original.FLASH,
                                     DUMP.read_bytes()[:0x3800])
    need(StockLoader(m.factory_flash).boot() == "loader", "the original loader started the application again")


def request_entry(m):
    m.host.send(proto.begin_frame(OK_SIZE))
    entered(m)


def entry_states():
    """Entry with one thing broken at a time. The controller is in FAULT throughout, because
    its profile is rejected, which is the failed configuration case."""
    m = connected()
    need(alive(m)["controller_state"] == 4, "controller not in FAULT")

    def main_loop(x):
        """Entry while the main loop hangs, before the supervision resets the unit."""
        x.at("uarts_poll", hang)
        x.run(0.01)
        need(x.reset_cause is None, "reset too early to test")
        request_entry(x)

    def control(x):
        """Control outranks USB. Hung, it is reset within milliseconds, then entry works."""
        x.at("integration_tick", hang)
        began = x.time
        need(x.run(0.1) == "software" and x.time - began < 4000, "control hang not ended")
        x.hooks_at.clear()
        need(x.boot() == "application" and x.run(0.7) is None, "no second start")
        x.host.enumerate()
        need(alive(x)["fault_cause"] == 0x1001, "cause")
        request_entry(x)

    def bus(x):
        x.spi_hang = True
        x.run(0.005)
        request_entry(x)

    def encoders(x):
        x.encoders = None
        x.run(0.1)
        need("encoder_yaw" not in alive(x)["health"], "encoders still valid")
        request_entry(x)

    def split(x):
        x.host.send(proto.begin_frame(OK_SIZE), packet=1)
        entered(x)

    def after_halt(x):
        x.host.control(2, 3, 0, 3)
        x.host.control(2, 1, 0, 3)
        x.host.out_toggle[3] = 0
        request_entry(x)
    return forked(m, [("normal, controller FAULT", request_entry), ("main loop hung", main_loop),
                      ("controller hung", control), ("sensor bus hung", bus),
                      ("encoders dead", encoders), ("split request", split), ("after an endpoint halt", after_halt)])


def entry_other_boots(name):
    """Entry from boots that began badly."""
    options, imu, before = {}, None, None
    if name == "no-imu":
        imu = {0x75: 0xFF}
    elif name == "blank-calibration":
        options["records"] = b"\xff" * 0x2000
    elif name == "full-mark-page":
        options["marks"] = ([suite.identity("locked")] + [COLD, HEALTHY] * 256)[:512]
    elif name == "foreign-mark-page":
        options["marks"] = [random.Random(2).getrandbits(31) for _ in range(512)]
    elif name == "foreign-ready-page":
        options["extra"] = [random.Random(4).getrandbits(32) for _ in range(511)]
    elif name == "after-two-crashes":
        before = 2
    m = board(**options)
    if imu:
        m.imu = imu
    m.boot(power_loss=True)
    for _ in range(before or 0):
        m.run(0.7)
        m.raise_exception(3)
        need(m.run(0.5) == "software" and m.boot() == "application", "crash")
    need(m.run(0.75) is None, f"reset: {m.reset_cause}")
    m.host.enumerate()
    status = alive(m)
    need(name != "no-imu" or "imu_found" not in status["health"], "IMU found")
    need(name != "after-two-crashes" or status["crashes"] == 2, status)
    request_entry(m)


def entry_when_healthy():
    m = connected()
    alive(m)
    m.run(6.2)
    need("healthy" in alive(m)["health"] and HEALTHY in m.marks(), "not healthy")
    request_entry(m)


def entry_while_armed():
    """Motors driving: they stop first, control cannot start them again, then entry proceeds."""
    m = connected("armed")
    m.put("motor_bench_permits", 15)
    for i, volts in enumerate((2.0, -1.5, 1.0)):
        m.put("motor_bench_demand_v", volts, i)
    m.run(0.3)
    suite.request(m)
    need(m.motors() == "driven" and m.heater_on() > 0, f"not driving, {m.get('motor_trip_reasons'):#x}")
    need("motors_active" in alive(m)["health"] and m.motors() == "driven", "status stopped the motors")
    request_entry(m)


def entry_in_failing_units():
    """A unit that cannot run at all gets to the loader without a request."""
    results = {}
    for label, place, how in (("sensor bus dead", None, None), ("crash in control", "integration_tick", undefined),
                              ("hang in the USB start", "usb_loader_entry", hang)):
        m = board(loader=True)
        m.spi_hang = place is None
        if place:
            m.at(place, how)
        boots = 0
        while m.boot(loader=True, power_loss=boots == 0) == "application":
            need(m.run(8) is not None, f"{label}: keeps running")
            boots += 1
            need(boots < 10, f"{label}: never in the loader")
        results[label] = boots
    need(set(results.values()) == {4}, results)     # the fourth start is the guard alone
    return str(results)


def flash_refuses():
    """If flash cannot be cleared the unit says so, keeps running with outputs off and answers on."""
    m = connected()
    m.flash_refuses = True
    got = replies(ask(m, UPDATE, OK_SIZE.to_bytes(4, "little"), 40))
    need(got == [(UPDATE, bytes([a8_status.FLASH_FAILED, 0]))], got)
    need(m.r32(STATE) == READY, "ready word")
    need(m.run(0.3) is None, "did not keep running with interrupts on")
    need("heater_cut_off" in alive(m)["health"], "heater")
    m.flash_refuses = False
    request_entry(m)


# Health report

def proven(m):
    """A host gets one reply, and the healthy mark follows."""
    m.host.enumerate()
    need(replies(ask(m, IDENTIFY)), "no reply")
    need(m.run(6.4) is None and m.marks()[-1] == HEALTHY, "no mark after a reply")


def starts_until_loader(m, limit, seconds=0.02):
    """Exactly limit starts stay in the application, with the one that runs now."""
    starts = 1
    while m.boot(power_loss=True) == "application":
        if m.run(seconds) != "software":
            starts += 1
        need(starts <= limit, f"still in the application at start {starts}")
    need(starts == limit, f"in the loader after {starts} starts")


def healthy_needs_a_host(label):
    """USB dead from the start, or a host that never gets a reply: every start counts, long or short.
    The two cases without a cable are one chain of eight long starts."""
    earlier = 4 if label == "no-cable-last-starts" else 0
    m = board(marks=[suite.identity("locked")] + [COLD] * earlier)
    m.boot(power_loss=True)
    m.run(0.7)
    if label == "bus-never-answered":
        m.usb._find = lambda *_: None
    elif label == "no-request":
        m.host.enumerate()
        m.host.send(b"AT\r")
    need(m.run(6.4) is None and m.marks() == [suite.identity("locked")] + [COLD] * (earlier + 1), m.marks())
    if label == "no-cable-first-starts":
        for start in range(2, 5):
            need(m.boot(power_loss=True) == "application" and m.run(6.4) is None, f"start {start}")
        need(m.marks() == [suite.identity("locked")] + [COLD] * 4, m.marks())
    else:
        starts_until_loader(m, suite.UNPROVEN_LIMIT - earlier, 6.4 if earlier else 0.02)
    suite.clean(m)


def proof_lasts(part):
    """After one reply the unit works without a cable, even when USB dies later."""
    m = board(marks=[suite.identity("locked"), COLD, HEALTHY] if part else [])
    m.boot(power_loss=True)
    m.run(0.7)
    if part == 0:
        proven(m)
        need("usb_proof_recorded" in alive(m)["health"] and len(m.marks()) == 3, "not as the other parts begin")
    if part == 2:
        need(m.run(6.4) is None and m.marks()[-1] == HEALTHY, "not healthy")
        m.boot(power_loss=True)
        m.run(0.02)
        return starts_until_loader(m, suite.UNFINISHED_LIMIT)
    for start in range(5):
        need(m.boot(power_loss=True) == "application", f"start {start}")
        if part == 1:
            m.usb._write = None
            m.uc.hook_add(UC_HOOK_MEM_WRITE, lambda *_: setattr(m.usb, "ctrl", 3), begin=CTRL, end=CTRL)
        need(m.run(6.4) is None and m.marks()[-1] == HEALTHY, f"not healthy without a cable at start {start}")


def proof_of_another_build(which):
    """A healthy mark of another image, or of this one before it was installed again, proves nothing."""
    own = suite.identity("locked")
    marks = ([own ^ 1, COLD, HEALTHY], [own, COLD, HEALTHY, own ^ 1, COLD, HEALTHY], [own, COLD, HEALTHY, own])[which]
    m = board(marks=marks)
    m.boot(power_loss=True)
    need(m.run(6.5) is None and m.marks()[-1] == COLD, "old proof accepted")
    starts_until_loader(m, suite.UNPROVEN_LIMIT)


def proof_and_power_cuts(mode, seed):
    """Cut power at the healthy mark: the proof is whole or absent, and the next reply records it."""
    m = board(seed=seed)
    m.boot(power_loss=True)
    m.run(0.7)
    m.host.enumerate()
    need(replies(ask(m, IDENTIFY)), "no reply")
    m.flash_ops, m.cut = 0, (1, mode)
    try:
        m.run(7)
    except suite.PowerCut:
        pass
    else:
        need(False, "no cut")
    m.cut = None
    whole = m.marks()[-1:] == [HEALTHY]
    need(mode == "torn" or whole == (mode == "after"), f"{mode}: {m.marks()}")
    need(m.boot(power_loss=True) == "application", "lost")
    m.run(6.5)
    need((m.marks()[-1] == HEALTHY) == whole, f"{mode}: trusted without a whole mark")
    m.host.enumerate()
    need(replies(ask(m, BUILD))[0][1][3] == (1 if whole else 2), "wrong report")
    m.run(0.1)
    need(replies(ask(m, BUILD))[0][1][3] == 1, "the reply was not recorded")


def proof_cannot_be_written():
    m = connected()
    m.flash_refuses = True
    need(replies(ask(m, IDENTIFY)), "no reply")
    need(m.run(7) is None, f"reset: {m.reset_cause}")
    need(replies(ask(m, BUILD))[0][1][3] == 2 and "usb_proof_recorded" not in alive(m)["health"], "claimed")


def set_interface():
    """USB 2.0 9.1.1.5: the data toggles of the interface start again. Stock forgets this."""
    m = connected()
    for interface, endpoints in ((1, (1, 3)), (0, (2,))):
        m.host.send(proto.build_frame(IDENTIFY))
        need(m.host.collect(), "no answer")
        m.host.control(1, 11, 0, interface)
        for n in endpoints:
            m.host.in_toggle.pop(n, None)
            m.host.out_toggle.pop(n, None)
        need(replies(ask(m, IDENTIFY)), "the first request is lost")


def packet_buffers():
    """No buffer reaches another or the table, with the largest room the peripheral may give."""
    m = connected()
    spans = [(0, 64)]
    for n, sending, receiving in ((0, 64, True), (1, 64, False), (2, 16, False), (3, 0, True)):
        transmit, receive, room = (m.usb.half(8 * n + i) for i in (0, 4, 6))
        spans += [(transmit, sending)] if sending else []
        spans += [(receive, max(64, ((room >> 10 & 31) + 1) * 32))] if receiving else []
    spans.sort()
    need(all(a + size <= b for (a, size), (b, _) in zip(spans, spans[1:])) and sum(spans[-1]) <= 512, spans)
    return str(spans)


def unhealthy(name):
    """USB cannot serve a request, everything else runs: no healthy mark, and the loader after 8 starts."""
    def break_(m):
        if name == "no-crystal":
            m.crystal = False
        elif name == "registers-dead":
            m.usb._write = None
            m.uc.hook_add(UC_HOOK_MEM_WRITE, lambda *_: setattr(m.usb, "ctrl", 3), begin=CTRL, end=CTRL)
        elif name == "interrupt-off":
            type(m).irq_enabled = lambda self: False
        elif name == "pull-up-dead":
            m.uc.hook_add(UC_HOOK_MEM_WRITE, lambda u, t, a, n, v, d: m.events.append(
                (m.time, lambda: m.w32(PULL_UP, 0), "usb")), begin=PULL_UP, end=PULL_UP)
        elif name == "requests-broken":
            m.at("requests_self_test", lambda x: suite_return(x, 0))
    m = board()
    m.boot(power_loss=True)
    if name not in ("interrupt-off", "requests-broken"):    # broken from the start
        break_(m)
    else:       # a host was served, so only the driver's own check can withhold the mark
        m.run(0.7)
        m.host.enumerate()
        need(replies(ask(m, IDENTIFY)), "no reply")
        break_(m)
    need(m.run(6.5) is None, f"reset: {m.reset_cause}")
    need(HEALTHY not in m.marks(), "marked healthy without working USB")
    need(len(m.feeds) > 200, "not running")
    need(name == "no-crystal" or m.r32(m.names["counters"] + 8) >= 3, "no restart of the driver was tried")
    if name != "no-crystal":
        return
    boots = 1
    while m.boot(power_loss=True) == "application":
        if m.run(0.02) != "software":
            boots += 1
        need(boots < 40, "never in the loader")
    need(boots == suite.UNPROVEN_LIMIT, boots)


def suite_return(m, value):
    from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0
    m.uc.reg_write(UC_ARM_REG_R0, value)
    m.uc.reg_write(UC_ARM_REG_PC, m.uc.reg_read(UC_ARM_REG_LR))


def driver_recovers():
    """Registers lost while running: the driver restarts itself and the host finds it again."""
    m = connected()
    m.w32(0x40021014 + 8, m.r32(0x4002101C) & ~(1 << 23))
    m.usb.power_on()
    need(m.run(1.5) is None and m.usb.attached(), "not restarted")
    m.violations.clear()
    m.host.enumerate()
    need(alive(m)["usb_restarts"] == 1, "restarts")


# The whole chain

def transfer(m, image):
    proto.Transfer(image, m.exchange).run()
    for _ in range(3000):
        if m.state == "application" or m.resets:
            break
        m.step()
    need(m.r32(STATE) == READY, "loader did not commit")
    return m.flash()


def full_chain():
    """Stock 0.4.9 to this image to stock 0.4.12, each step through the real USB drivers."""
    need(VENDOR.is_file(), f"vendor image not found: {VENDOR}. Set A8_VENDOR_0412.")
    dump = original.load_image()
    s = stock(dump)
    s.host.enumerate()
    need(ask(s, UPDATE, OK_SIZE.to_bytes(4, "little")) == b"" and s.resets == 1, "stock did not reset")
    first = loader(s.flash())
    first.host.enumerate()
    flash = transfer(first, suite.files("locked")[0])

    m = UsbMachine(flash, suite.files("locked")[1])
    m.original = m.flash
    need(m.boot(loader=True, power_loss=True) == "application", "this image was not started")
    need(m.run(0.75) is None, f"reset: {m.reset_cause}")
    m.host.enumerate()
    alive(m)
    m.host.send(proto.begin_frame(OK_SIZE))
    entered(m)

    second = loader(m.factory_flash)
    second.host.enumerate()
    vendor = VENDOR.read_bytes()
    flash = transfer(second, vendor)
    need(flash[0x3800:0x3800 + len(vendor)] == vendor, "vendor image differs")
    need(flash[0x7D800:0x7F800] == dump[0x7D800:0x7F800], "settings or calibration changed")
    last = original.Machine(flash)
    reached = []
    last.at(VENDOR_MAIN, lambda: (reached.append(True), last.uc.emu_stop()))
    last.reset(60_000_000)
    need(reached and not last.faults, f"stock 0.4.12 did not reach main: {last.faults}")
    return f"{len(vendor)} bytes of 0.4.12 installed over the modelled USB, main reached"


# The owner's tool against the real image

class RealUnit(sim.Unit):
    """a8_sim_unit's gimbal with nothing simulated but the chip: the original loader, both stock
    applications and the built image, each reached through its own USB driver."""

    def boot(self, flash=None):
        flash = flash or self.flash()
        self.boots += 1
        self.cpu = StockLoader(flash)
        self.cpu.uc.mem_write(0x1FFFF7F0, self.uid)
        self.mode = self.cpu.boot(4000)
        if self.mode == "application":
            app = flash[0x3800:]
            if app.startswith(sim.stock_049()) or app.startswith(sim.vendor_image()):
                self.cpu = (StockApplicationUsb if app.startswith(sim.stock_049()) else Stock0412Usb)(flash)
                self.cpu.uc.mem_write(0x1FFFF7F0, self.uid)
                need(self.cpu.start(), self.cpu.faults)
                self.cpu.plug()
                self.mode = "stock"
            else:
                _, names = suite.files("locked")
                self.cpu = UsbMachine(flash, names)
                self.cpu.boot(power_loss=True)
                self.cpu.run(0.7)
                self.mode = "replacement"
        if self.cpu.usb.attached():
            self.cpu.host.enumerate()

    def flash(self):
        return bytes(self.cpu.uc.mem_read(original.FLASH, 0x80000))


class RealBus(sim.Bus):
    """Time also passes inside the image, so that it can become healthy."""

    def sleep(self, seconds):
        super().sleep(seconds)
        for unit in self.units:
            if unit.present and unit.mode == "replacement":
                unit.cpu.run(seconds)
                if unit.cpu.reset_cause:
                    self.unplug(unit, back=1.5)


def tool(bus, *arguments):
    owner = sim.Owner(bus)
    code = up.run(up.parser().parse_args([str(a) for a in arguments]), lambda: bus, owner)
    return code, owner


def updater(start):
    """a8_update.py against the real image: installs it over stock 0.4.9, or starts from it,
    restores stock 0.4.12 and installs it back."""
    folder = suite.BUILD / f"updater_{os.getpid()}"
    app, vendor = suite.files("locked")[0], str(VENDOR)
    package = a8_package.make(app, str(folder / "package"))
    install = ("install", package, "--stock", vendor, "--allow-diagnostic", "--write")
    image = original.load_image()
    steps = [(("identify",), "stock", "stock 0.4.9"), (install, "replacement", "replacement 0.0.1")]
    if start == "replacement":
        image = original.patch(image, APP, app)
        steps = [(("identify",), "replacement", "replacement 0.0.1"), (("restore", vendor, "--write"), "stock", "stock 0.4.12"),
                 (("identify",), "stock", "stock 0.4.12"), (install, "replacement", "replacement 0.0.1")]
    unit = RealUnit(image, uid=UID)
    bus, before = RealBus(unit), unit.flash()
    for arguments, mode, text in steps:
        code, owner = tool(bus, *arguments)
        need(code == up.OK and unit.mode == mode and text in owner.text, f"{arguments[0]}: {code} {unit.mode}\n{owner.text}")
        need(unit.cpu.usb.violations == [], unit.cpu.usb.violations[:3])
    need(unit.flash()[0x7D800:0x7F800] == before[0x7D800:0x7F800], "calibration changed")
    return f"{[s[0][0] for s in steps]}, {unit.boots} starts"


def no_second_transfer_hazard():
    """The loader keeps a ready word that is still set while it overwrites the image. Entry
    from this image clears it, so power loss at any point of the next transfers is safe."""
    m = connected()
    m.host.send(proto.begin_frame(OK_SIZE))
    entered(m)
    vendor = VENDOR.read_bytes()

    def partial(unit, blocks):
        session = proto.Transfer(vendor, unit.exchange)
        session.begin()
        for _ in range(blocks):
            session.send_block()

    def restarts_into(flash):
        return StockLoader(flash).boot()
    cuts = 0
    for plan in ((0,), (1,), (16,), (17,), (40,), (20, 5), (5, 0), (33, 17, 2)):
        unit = loader(m.factory_flash)
        unit.host.enumerate()
        for blocks in plan:             # each transfer is abandoned and the next one starts over it
            partial(unit, blocks)
            cuts += 1
            need(unit.r32(STATE) == FF and restarts_into(unit.flash()) == "loader", f"{plan}: {blocks} blocks")
    # Control: with the ready word still set, the same cut starts a broken image.
    unit = loader(m.factory_flash)
    unit.host.enumerate()
    unit.uc.mem_write(STATE, READY.to_bytes(4, "little"))
    partial(unit, 17)
    need(restarts_into(unit.flash()) == "application", "the hazard no longer shows, so the test proves nothing")
    return f"{cuts} power cuts. Only a finished transfer sets the word again: the host must then restart the unit"


def installer_contract():
    """Identity block, 0x0A, 0xB0 and the flush bytes, as a8_update.py reads them."""
    app, _ = suite.files("locked")
    offset = app.index(up.BLOCK_MAGIC)
    _, schema, kind, motors, zero, word, build, address = up.BLOCK.unpack_from(app, offset)
    need((schema, kind, motors, zero, word, address) == (1, up.KINDS["diagnostic"], 0, 0, 0x73000001, APP + offset), "block")
    armed, _ = suite.files("armed")
    need(up.BLOCK.unpack_from(armed, armed.index(up.BLOCK_MAGIC))[2:4] == (up.KINDS["bench"], 1), "bench block")
    m = connected(loader=True)
    need(ask(m, IDENTIFY)[11:19] == struct.pack("<II", word, up.LOADER_VERSION), "version words")
    m.host.send(up.FLUSH)
    need(m.host.collect() == b"", "answered the flush bytes")

    def reply():
        got = replies(ask(m, BUILD))
        need(len(got) == 1 and len(got[0][1]) == up.BUILD_REPLY.size, got)
        return up.BUILD_REPLY.unpack(got[0][1])
    need(reply() == (1, kind, 0, up.HEALTH_PENDING, word, build, 0), reply())
    m.encoders = None
    m.run(2.2)
    need(reply()[6] == 0x38, f"dead encoders: {reply()[6]:#x}")
    m.encoders = [1000, 1200, 1400]
    m.run(4.2)
    need(reply() == (1, kind, 0, up.HEALTH_OK, word, build, 0), reply())
    unknown = connected()               # no factory loader in this flash
    need(ask(unknown, IDENTIFY)[15:19] == bytes(4), "claims a loader it has not seen")
    return build.hex()


def parser_on_host():
    """The portable parser under address and undefined-behaviour checks, against a slow reference."""
    binary = suite.BUILD / f"test_pc_link_{os.getpid()}"
    subprocess.run(["g++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", suite.CHECKED, "-o", binary,
                    SOURCE / "boards/siyi_a8/tests/test_pc_link.cpp", suite.CHECKED / "drivers/pc_link.cpp"], check=True)
    try:
        result = subprocess.run([binary], capture_output=True, text=True)
        need(result.returncode == 0, result.stderr[-400:])
        return result.stdout.strip()
    finally:
        binary.unlink()


PARTS = 4
SLOW = ("proof-", "healthy-", "unhealthy-", "not-proof", "not-constant", "updater-")     # these start first
CASES = {f.__name__.replace("_", "-"): (f,) for f in (
    registers_match_stock, identity_matches_stock, control_requests_match_stock, link_matches_stock,
    refuses_everything_else, status_report, suspend_and_resume, plug_and_unplug, packets, stalls_and_recovery,
    cut_short_requests, floods, never_reads, time_bound, entry_states, entry_when_healthy, entry_while_armed,
    entry_in_failing_units, flash_refuses, proof_cannot_be_written, set_interface, packet_buffers, driver_recovers, full_chain, parser_on_host,
    no_second_transfer_hazard, installer_contract)}
CASES.update({f"reset-at-every-transaction-{i}": (reset_at_every_transaction, i, PARTS) for i in range(PARTS)})
CASES.update({f"updater-from-{s}": (updater, s) for s in ("stock", "replacement")})
CASES.update({f"healthy-needs-a-host-{n}": (healthy_needs_a_host, n) for n in ("no-cable-first-starts", "no-cable-last-starts", "bus-never-answered", "no-request")})
CASES.update({f"proof-lasts-{n}": (proof_lasts, i) for i, n in enumerate(("without-cable", "with-dead-usb", "short-starts"))})
CASES.update({f"proof-of-another-build-{i}": (proof_of_another_build, i) for i in range(3)})
CASES.update({f"proof-and-power-cuts-{m}-{s}": (proof_and_power_cuts, m, s)
              for m, n in (("before", 1), ("torn", 5), ("after", 1)) for s in range(n)})
CASES.update({f"garbage-{i}": (garbage, i) for i in range(3)})
CASES.update({f"entry-{n}": (entry_other_boots, n) for n in (
    "no-imu", "blank-calibration", "full-mark-page", "foreign-mark-page", "foreign-ready-page", "after-two-crashes")})
CASES.update({f"unhealthy-{n}": (unhealthy, n) for n in (
    "no-crystal", "registers-dead", "interrupt-off", "pull-up-dead", "requests-broken")})

U, R, D = "boards/siyi_a8/usb.cpp", "boards/siyi_a8/usb_requests.cpp", "drivers/pc_link.cpp"
OFF = "    motor_off();\n    heater_output_kill();\n    for"
SEND = "    if (configuration == 0 || !transmit.push(data, length)) {"
MUTANTS = {
    "wrong-vendor": ("identity-matches-stock", "locked", U, "64, 0x83, 0x04", "64, 0x84, 0x04"),
    "ready-word-kept": ("no-second-transfer-hazard", "locked", "boards/siyi_a8/boot_guard.cpp", "    erase_page(STATE_PAGE);\n    if (word(STATE_PAGE, 0) == READY_WORD) {\n        program(STATE_PAGE, 0, 0);\n    }\n    if (word(STATE_PAGE, 0) != READY_WORD) {", "    if (true) {"),
    "wrong-build-reply": ("installer-contract", "locked", R, "out.put(_build_id[i], 1);\n    }\n    out.put(unit", "out.put(_build_id[i + 1], 1);\n    }\n    out.put(unit"),
    "wrong-clock": ("registers-match-stock", "locked", U, "CFG_USB_DIV3 = 3U << 22", "CFG_USB_DIV3 = 1U << 22"),
    "no-pull-up": ("registers-match-stock", "locked", U, "PULL_UP_ON = 1U << 28", "PULL_UP_ON = 1U << 25"),
    "early-address": ("identity-matches-stock", "locked", U, "        new_address = static_cast<uint8_t>(setup.value);",
                      "        reg32(USB_ADDR) = 0x80U | setup.value;\n        new_address = 0xFF;"),
    "reset-ignored": ("reset-at-every-transaction-0", "locked", U, "    endpoint_open(CONTROL, TYPE_CONTROL, rx(VALID) | tx(STALL));\n    reg32(USB_ADDR)", "    reg32(USB_ADDR)"),
    "no-empty-packet": ("packets", "locked", U, "full_packet_last = length == PACKET;", "full_packet_last = false;"),
    "halt-keeps-toggle": ("stalls-and-recovery", "locked", U, "RX_STATE | RX_TOGGLE, rx(VALID));\n        requests_reset", "RX_STATE, rx(VALID));\n        requests_reset"),
    "masks-interrupts": ("time-bound", "locked", U, "    counters.interrupts++;", "    counters.interrupts++;\n    __asm volatile(\"cpsid i\\n nop\\n cpsie i\");"),
    "urgent-usb": ("time-bound", "locked", U, "USB_PRIORITY = 0xC0", "USB_PRIORITY = 0x00"),
    "waits-for-host": ("never-reads", "locked", U, SEND, "    while (transmit.space() < length) {\n    }\n" + SEND),
    "silent-refusal": ("refuses-everything-else", "locked", R, "answer_code(frame.command, REFUSED);", ""),
    "no-pause-limit": ("cut-short-requests", "locked", R, "PAUSE_MS = 200", "PAUSE_MS = 200000"),
    "any-device": ("refuses-everything-else", "locked", D, "header_[8] == DEVICE", "true"),
    "motors-left-on": ("entry-while-armed", "armed", R, OFF, "    heater_output_kill();\n    for"),
    "entry-keeps-ready": ("entry-states", "locked", R, "    request_loader(Request_Link::USB);", "    reg32(SCB_AIRCR) = AIRCR_RESET;"),
    "constant-health": ("unhealthy-interrupt-off", "locked", U, "    if (serviced) {\n        usb_entry_report(now_us);\n    }", "    usb_entry_report(now_us);"),
    "proof-without-host": ("healthy-needs-a-host-no-request", "locked", U, "    if (reply_taken) {", "    if (serviced) {"),
    "proof-from-enumeration": ("healthy-needs-a-host-no-request", "locked", U, "    if (reply_taken) {", "    if (configuration != 0) {"),
    "proof-forgotten": ("proof-lasts-without-cable", "locked", "boards/siyi_a8/main.cpp", "recoverable = proof_recorded ||", "recoverable ="),
    "proof-of-any-build": ("proof-of-another-build-0", "locked", "boards/siyi_a8/boot_guard.cpp", "own = mark == identity;\n            proven = false;", "own = mark == identity || mark != 0;"),
    "unproven-limit": ("healthy-needs-a-host-no-request", "locked", "boards/siyi_a8/boot_guard.cpp", "(scan.proven ? UNFINISHED_LIMIT : UNPROVEN_LIMIT)", "UNFINISHED_LIMIT"),
    "proof-assumed": ("proof-cannot-be-written", "locked", "boards/siyi_a8/main.cpp", "proof_recorded = boot_guard_usb_proven();\n            }", "proof_recorded = true;\n            }"),
    "toggles-kept": ("set-interface", "locked", U, "        // The endpoints of the interface start", "        if (setup.index < 2) {\n            return true;\n        }\n        // The endpoints of the interface start"),
    "buffers-overlap": ("packet-buffers", "locked", U, "CONTROL_TX = 0xA0", "CONTROL_TX = 0x80"),
}


def verdicts(names, jobs, run):
    results = []
    with ProcessPoolExecutor(jobs, max_tasks_per_child=1) as pool:
        for future in as_completed([pool.submit(run, n) for n in names]):
            name, state, detail, seconds = future.result()
            results.append(dict(case=name, state=state, detail=detail, seconds=round(seconds, 1)))
            print(f"{state:7} {name} {seconds:.1f}s {detail}", flush=True)
    return results


def run(name):
    began = time.time()
    suite.CASES, suite.MUTANTS = CASES, MUTANTS
    try:
        if name.startswith("not-"):
            detail = suite.negative(name[4:])
        else:
            function, *arguments = CASES[name]
            detail = function(*arguments)
        return name, "ok", detail or "", time.time() - began
    except BaseException:
        return name, "FAIL", traceback.format_exc(limit=-4), time.time() - began


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="*", help="substrings of the cases to run")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("A8_JOBS", max(1, (os.cpu_count() or 2) - 2))))
    parser.add_argument("--list", action="store_true")
    options = parser.parse_args()
    names = [*("not-" + n for n in MUTANTS), *CASES]
    chosen = sorted(suite.select(names, options.names), key=lambda n: not n.startswith(SLOW))
    if options.list:
        print("\n".join(chosen))
        return 0
    missing = [str(p) for p in (DUMP, VENDOR) if not p.is_file()]
    if missing:
        print(f"gimbal-mcu-usbdev-test: BLOCKED, nothing was run. Missing: {missing}. "
              "Set A8_DUMP and A8_VENDOR_0412.")
        return 2
    for variant in suite.VARIANTS:
        result = suite.build(variant)
        if result.returncode:
            print(f"gimbal-mcu-usbdev-test: BLOCKED, {variant} does not build\n{result.stderr}")
            return 2
    results = verdicts(chosen, options.jobs, run)
    failed = sorted(r["case"] for r in results if r["state"] != "ok")
    (suite.BUILD / "results.json").write_text(json.dumps(sorted(results, key=lambda r: r["case"]), indent=1) + "\n")
    print(f"{len(results) - len(failed)} passed, {len(failed)} failed {failed}")
    suite.ran(len(results), names)
    left = len(names) - len(results)
    if left:
        print(f"BLOCKED: {left} cases were not run")
    return 1 if failed else 2 if left else 0


if __name__ == "__main__":
    sys.exit(main())
