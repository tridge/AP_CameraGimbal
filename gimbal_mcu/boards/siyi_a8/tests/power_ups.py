"""Normal power-ups of the packaged image through the original loader, as one chain.

A chain of 1,000 takes hours, so it is cut into parts that run at the same time:

    power_ups.py plan INPUT COUNT PARTS    INPUT/part-N.bin: both guard pages before part N
    power_ups.py part INPUT N PARTS COUNT  runs part N in full, and prints one JSON line

The plan only predicts: it lets each start run to the main loop and then calls the function that
marks it healthy. Every part must end on exactly the pages where the next one began. So the parts
together are one unbroken chain, whatever the plan assumed. It begins as the installer leaves the
unit: one start in which USB was proven. No cable is connected after that.

INPUT also holds app.bin, names.json and loader.bin. Calibration is synthetic.
"""
import hashlib
import json
import random
import struct
import sys
from pathlib import Path

import machine
from machine import MARKS, READY, STATE, flash_image
from usb_machine import UsbMachine

PAGES = (MARKS, STATE)
STARTED, HEALTHY = 0xA5C3965A, 0x3C5A69C3


def load(folder, seed):
    names = json.loads((folder / "names.json").read_text())
    image = flash_image((folder / "app.bin").read_bytes(), (folder / "loader.bin").read_bytes())
    m = UsbMachine(image, names, seed)
    m.original = m.flash
    return m


def pages(m):
    return b"".join(bytes(m.uc.mem_read(p, 2048)) for p in PAGES)


def names_offset(m):
    return m.names["_build_id"] - machine.APP


def start(m):
    decision = m.boot(loader=True, power_loss=True)
    if decision != "application":
        raise AssertionError("the loader kept the gimbal")


def plan(folder, count, parts):
    m = load(folder, 1)
    m.reset(True)
    identity = 0x69000000 | int.from_bytes((folder / "app.bin").read_bytes()[names_offset(m):][:3], "big")
    m.uc.mem_write(MARKS, struct.pack("<3I", identity, STARTED, HEALTHY))
    m.flash = bytes(m.uc.mem_read(machine.FLASH, 0x80000))
    for index in range(count):
        if index * parts % count == 0:
            (folder / f"part-{index * parts // count}.bin").write_bytes(pages(m))
        start(m)
        reached = []
        m.at("main_loop", lambda x: (reached.append(1), x.uc.emu_stop()))
        m.run(2, until=lambda _: bool(reached))
        if not reached:
            raise AssertionError(f"start {index} did not reach the main loop")
        m.call("boot_guard_mark_healthy", 1)
    (folder / f"part-{parts}.bin").write_bytes(pages(m))


def part(folder, index, parts, count):
    m, rng = load(folder, 100 + index), random.Random(index)
    flash, begin = bytearray(m.flash), (folder / f"part-{index}.bin").read_bytes()
    for i, page in enumerate(PAGES):
        flash[page - machine.FLASH:page - machine.FLASH + 2048] = begin[2048 * i:2048 * (i + 1)]
    m.flash = bytes(flash)
    done = count // parts
    for number in range(done):
        start(m)
        # Until this start was recorded and then marked healthy, and a power cut at some later moment.
        # The page still ends with the healthy mark of the start before, which must not count.
        recorded = []

        def healthy(x):
            last = x.marks()[-1:]
            if last == [STARTED]:
                recorded.append(1)
            return bool(recorded) and last != [STARTED]
        cause = m.run(8, until=healthy)
        if not recorded:
            raise AssertionError(f"start {number}: not recorded")
        if cause or m.run(0.02 + rng.random() * 0.2):
            raise AssertionError(f"start {number}: reset by {cause or m.reset_cause}")
        if m.time / 1e6 > 8 * (number + 1) or m.r32(STATE) != READY or m.motors() != "released":
            raise AssertionError(f"start {number}: not healthy in time, or not ready, or motors {m.motors()}")
        if m.violations or m.status()[0] != 1:
            raise AssertionError(f"start {number}: {m.violations[:3]} health {m.status()}")
    after = bytes(m.uc.mem_read(machine.FLASH, 0x80000))
    window = slice(0, MARKS - machine.FLASH), slice(MARKS + 0x800 - machine.FLASH, STATE - machine.FLASH)
    if any(after[w] != m.original[w] for w in window):
        raise AssertionError("flash outside the two guard pages changed")
    if pages(m) != (folder / f"part-{index + 1}.bin").read_bytes():
        raise AssertionError("this part does not end where the next one began")
    print(json.dumps(dict(part=index, starts=done, erases=m.flash_log.count("erase-marks"),
                          image=hashlib.sha256((folder / "app.bin").read_bytes()).hexdigest(),
                          begin=hashlib.sha256(begin).hexdigest(), end=hashlib.sha256(pages(m)).hexdigest())))


if __name__ == "__main__":
    command, place, *numbers = sys.argv[1:]
    {"plan": plan, "part": part}[command](Path(place), *map(int, numbers))
