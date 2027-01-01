"""The guard in front of the first block of a8_update.py, and random faults around it.

The hazard is a block written while the loader's ready word is set: power loss then leaves an
image that only SWD can replace. Case.watch() in test_a8_update.py records every such block, by
looking into the simulated chip. Nothing here relies on what the tool believes.
"""
import os
import random
import unittest

import test_a8_update as base
from test_a8_update import Case, Owner, Unit, proto, up
from a8_original import READY, READY_WORD


class Guard(Case):
    def link(self, finished=False, begun=False):
        self.unit(base.loader_flash())
        cpu = self.unit_.cpu
        if finished:
            proto.Transfer(self.image, cpu.exchange).run()
        if begun:
            cpu.exchange(proto.begin_frame(len(self.image)))
        return up.Link(self.bus, self.bus.open(self.bus.list()[0]))

    def test_question_tells_the_states_apart_and_changes_nothing(self):
        for state, answer in (({}, False), ({"begun": True}, True), ({"finished": True}, True)):
            link = self.link(**state)
            before = self.unit_.flash()
            self.assertIs(link.session_open(), answer)
            self.assertIs(link.session_open(), answer)
            self.assertEqual(self.unit_.flash(), before)

    def test_no_answer_is_no_proof(self):
        link = self.link()
        self.bus.on_read = lambda data: b""
        self.assertIsNone(link.session_open())
        for lost in range(5):       # one version answer is missing, whichever it is
            link, count = self.link(), [0]

            def on_read(data):
                count[0] += 1
                return b"" if count[0] == lost + 1 else data
            self.bus.on_read = on_read
            self.assertIn(link.session_open(), (None, False) if lost > 2 else (None,))

    def test_running_firmware_is_not_a_loader(self):
        self.unit()
        self.assertIsNone(up.Link(self.bus, self.bus.open(self.bus.list()[0])).session_open())

    def refused(self, link, started):
        session = up.Session(self.image, link, lambda *_: None, started)
        with self.assertRaises(up.Unproven):
            session.begin()
        with self.assertRaises(up.Unproven):
            session.send_block()
        self.assertNotIn(proto.CMD_BEGIN, self.sent)
        self.assertNotIn(proto.CMD_DATA, self.sent)

    def test_each_proof_is_needed(self):
        link = self.link()
        self.refused(link, None)
        other = up.Link(self.bus, link.handle)
        self.refused(link, other)
        link = self.link(finished=True)
        self.refused(link, link)
        link = self.link()
        self.bus.on_read = lambda data: b""
        self.refused(link, link)
        link = self.link()
        up.Session(self.image, link, lambda *_: None, link).begin()

    def test_blocks_need_the_begin_of_the_same_session(self):
        link = self.link()
        up.Session(self.image, link, lambda *_: None, link).begin()
        with self.assertRaises(up.Unproven):
            up.Session(self.image, link, lambda *_: None, link).send_block()

    def hidden(self):
        """Finished, then closed by other software with a refused begin: looks fresh, is not."""
        link = self.link(finished=True)
        self.unit_.cpu.exchange(proto.begin_frame(1))
        self.assertIs(link.session_open(), False)
        self.assertEqual(self.unit_.cpu.r32(READY), READY_WORD)

    def test_hidden_finished_image_is_not_overwritten(self):
        """Here only the restart that the tool sees protects the gimbal."""
        self.hidden()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, power=False)
        self.assertEqual(self.install(owner=owner), up.IN_LOADER)
        self.assertEqual(self.hazards, [])
        self.assertNotIn(proto.CMD_DATA, self.sent)
        self.hidden()
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assertEqual(self.hazards, [])

    def test_lost_mark_proves_no_restart(self):
        """The mark never reached the loader, so its silence after the restart says nothing."""
        self.hidden()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, power=False)
        begins = []

        def on_write(data):
            if base.frame_command(data) == proto.CMD_BEGIN:
                begins.append(data)
                return b"" if len(begins) == 1 else data
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(owner=owner), up.IN_LOADER)
        self.assertEqual(self.hazards, [])
        self.assertNotIn(proto.CMD_DATA, self.sent)

    def test_changed_unit_after_the_question(self):
        self.unit()
        owner, ask = Owner(self.bus), None
        ask = owner.read

        def answer(prompt):
            self.unit_.cpu.exchange(proto.begin_frame(len(self.image)))
            self.bus.unplug(self.unit_, power=True, back=0)
            self.bus.sleep(1)
            return ask(prompt)
        owner.read = answer
        self.assertEqual(self.install(owner=owner), up.REFUSED, owner.text)
        self.assert_told(up.REFUSED, "changed while the question was open")
        self.assertNotIn(proto.CMD_BEGIN, self.sent)


def finished_loader():
    unit = Unit(base.loader_flash(), uid=b"\x77" * 12)
    proto.Transfer(base.replacement(), unit.cpu.exchange).run()
    return unit


class Faults(Case):
    """Runs of the tool with random faults at random moments. None may write over a ready image."""

    RUNS = int(os.environ.get("A8_GUARD_RUNS", "40"))

    def one(self, seed):
        rng = random.Random(seed)
        start = rng.choice(("stock", "loader", "finished", "hidden"))
        self.unit(None if start == "stock" else base.loader_flash())
        if start in ("finished", "hidden"):
            proto.Transfer(self.image, self.unit_.cpu.exchange).run()
            if start == "hidden":
                self.unit_.cpu.exchange(proto.begin_frame(1))
        other = finished_loader()
        other.present = False
        self.bus.units.append(other)
        rate, drops = rng.choice((0.003, 0.02, 0.1)), rng.random() < 0.5

        def plugged():
            return next((u for u in self.bus.units if u.present), None)

        def fault():
            unit = plugged()
            if unit is None:
                return
            kind = rng.choice(("usb", "power", "swap", "other run", "jam"))
            if kind in ("usb", "power"):
                self.bus.unplug(unit, power=kind == "power", back=rng.choice((0.2, 2.0, 8.0)))
            elif kind == "swap":
                self.bus.unplug(unit, power=rng.random() < 0.5, back=None)
                next(u for u in self.bus.units if u is not unit).present = True
            elif kind == "jam":
                unit.cpu.exchange(b"AT\r" * 60)
            elif unit.mode == "loader":     # other software, which the lock cannot stop
                self.bus.unplug(unit, power=False)
                proto.Transfer(self.image, unit.cpu.exchange).run()

        def on_write(data):
            if rng.random() < rate:
                fault()
            return b"" if drops and rng.random() < rate else data
        self.bus.on_write = on_write
        self.bus.on_read = lambda data: b"" if drops and rng.random() < rate else data
        owner = Owner(self.bus)
        ask = owner.read

        def answer(prompt):
            if rng.random() < 0.3:
                fault()
            return ask(prompt)

        def cycle():
            unit = plugged()
            if unit is not None:
                self.bus.unplug(unit, power=rng.random() < 0.6, back=rng.choice((1.0, 5.0)))
        owner.read, owner.on_power_cycle = answer, cycle
        try:
            code = self.run_tool(*rng.choice((("install", self.package, "--stock", self.v049), ("restore", self.v0412))),
                                 "--write", owner=owner)
        except (AssertionError, proto.TransferError) as error:      # the simulated chip, not the tool
            code = repr(error)
        self.assertEqual(self.hazards, [], f"seed {seed}, start {start}, result {code}\n{owner.text}")
        return start, code, proto.CMD_DATA in self.sent

    def test_random_faults(self):
        first = int(os.environ.get("A8_GUARD_SEED", "0"))
        results = [self.one(seed) for seed in range(first, first + self.RUNS)]
        wrote = sum(w for _, _, w in results)
        done = sum(c == up.OK for _, c, _ in results)
        print(f"{len(results)} runs, {wrote} wrote blocks, {done} succeeded, no block over a ready image")
        self.assertGreater(wrote, self.RUNS // 5)
        self.assertGreater(done, 0)


if __name__ == "__main__":
    unittest.main()
