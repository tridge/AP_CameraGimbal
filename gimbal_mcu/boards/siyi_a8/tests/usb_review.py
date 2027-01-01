#!/usr/bin/env python3
"""Independent review cases for the USB driver and loader entry. Needs the builds of usb_suite.py.

    usb_review.py [substring ...]     exit 1 if a case fails, 2 if a name matches none

A failing case is a defect found by the review. The first and third case failed when written.
"""
import sys
import traceback

import usb_suite as us
from usb_suite import HEALTHY, OK_SIZE, UPDATE, alive, ask, board, connected, need, proto


def not_healthy_if_no_host_ever_saw_it():
    """Registers read back correctly and nothing ever works on the wire, as with a wrong pin,
    pull-up, clock or packet memory rule. The image must not count as recoverable."""
    m = board()
    m.boot(power_loss=True)
    m.usb._find = lambda *_: None       # no transaction is ever answered
    for _ in range(6):                  # a host keeps trying to find the device
        m.run(1.05)
        m.usb.bus_reset()
    need(m.get("counters", ) > 0, "the driver never ran")
    need(HEALTHY not in m.marks(), "marked healthy: every later start clears the count, so a unit "
         "that no host can reach stays in the application")


def short_starts_reach_the_loader():
    """What the owner can do in that state: 32 starts shorter than five seconds, then one more."""
    m = connected()
    us.proven(m)
    short = 0
    while m.boot(power_loss=True) == "application":
        if m.run(0.05) == "software":
            continue
        short += 1
        need(short < 60, "never in the loader")
    return f"{short} short starts"


def set_interface_resets_the_toggles():
    """USB 2.0 9.1.1.5: a successful SET_INTERFACE resets the data toggles of its endpoints."""
    m = connected()
    m.host.send(proto.build_frame(us.IDENTIFY))
    need(m.host.collect(), "no answer")
    m.host.control(1, 11, 0, 1)
    m.host.in_toggle.pop(1, None)
    m.host.out_toggle.pop(3, None)
    need(us.replies(ask(m, us.IDENTIFY)), "the first request after SET_INTERFACE is lost")


def stock_keeps_them_too():
    m = us.stock()
    m.host.enumerate()
    m.host.send(proto.build_frame(us.IDENTIFY))
    m.host.collect()
    m.host.control(1, 11, 0, 1)
    before = [m.usb.ep[1] & 0x40, m.usb.ep[3] & 0x4000]
    return f"stock toggles after SET_INTERFACE: {before}"


def entry_inside_the_healthy_mark():
    """The update request interrupts the main loop at every step of its own flash work."""
    frame, done = proto.begin_frame(OK_SIZE), []
    full = ([us.suite.identity("locked")] + [us.COLD, HEALTHY] * 256)[:510]

    def inject(place, nth):
        def action(m):
            seen, armed = [0], [False]

            def hit(x):
                armed[0] |= place == "boot_guard_mark_healthy"
                if armed[0]:
                    seen[0] += 1
                    if seen[0] == nth:
                        x.usb.out(x.host.address, 3, x.host.out_toggle.get(3, 0), frame)
            m.at("boot_guard_mark_healthy", lambda x: armed.__setitem__(0, True))
            m.at(place, hit)
            m.run(1.5)
            need(seen[0] >= nth, f"not reached: {seen[0]}")
            need(m.reset_cause == "software", f"{m.reset_cause}")
            need(m.r32(us.STATE) != us.READY, "ready word kept")
            need(m.boot() == "loader", "application again")
        return f"{place} {nth}", action
    for marks, places in (({}, (("boot_guard_mark_healthy", 1), ("append", 1), ("program", 1), ("flash_idle", 1))),
                          ({"marks": full}, (("append", 1), ("erase_page", 1), ("flash_idle", 2), ("append", 2),
                                             ("program", 3)))):
        m = connected(seconds=4.9, **marks)
        need(HEALTHY not in m.marks()[-1:], "already marked")
        alive(m)                            # the reply that allows the mark
        done.append(us.forked(m, [inject(*p) for p in places]))
    return str(done)


def double_packets_and_early_setup():
    """A new SETUP at every point of an unfinished control transfer, and a status packet sent twice."""
    import struct
    m = connected()
    ask_all = struct.pack("<BBHHH", 0x80, 6, 0x200, 0, 255)
    for parts in range(3):
        m.host.setup(ask_all)
        for _ in range(parts):
            m.host._retry(lambda: m.usb.in_(m.host.address, 0), "in")
        need(len(m.host.descriptor(2)) == 67, f"after {parts} packets")
    m.host.setup(struct.pack("<BBHHH", 0x21, 0x20, 0, 0, 7))
    need(len(m.host.descriptor(1)) == 18, "line coding without data")
    m.host.setup(ask_all)                           # early status
    m.host.write(b"", toggle=1)
    need(len(m.host.descriptor(1)) == 18, "early status")
    lost = [True]
    real = m.usb.in_

    def lose(address, number, lose_ack=False):      # the host repeats each packet once
        answer = real(address, number, lose_ack=lost[0])
        lost[0] = not lost[0] if isinstance(answer, tuple) else lost[0]
        return None if isinstance(answer, tuple) and not lost[0] else answer
    m.usb.in_ = lose
    need(len(m.host.descriptor(2)) == 67, "lost acknowledgements")
    m.usb.in_ = real
    alive(m)


CASES = [f for n, f in list(globals().items()) if callable(f) and getattr(f, "__module__", "") == __name__]


def main():
    failed, names = 0, [case.__name__ for case in CASES]
    chosen = us.suite.select(names, sys.argv[1:])
    for case in CASES:
        name = case.__name__
        if name not in chosen:
            continue
        try:
            print("ok  ", name, case() or "", flush=True)
        except Exception:
            failed += 1
            print("FAIL", name, traceback.format_exc(limit=-2), flush=True)
    us.suite.ran(len(chosen), names)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
