"""Tests of a8_update.py against the original A8 loader and stock applications in Unicorn.

Needs Unicorn 2, A8_MCU_IMAGE and the vendor 0.4.12 image. Run through
`make -f tools/dev.mk gimbal-mcu-updater-test`. No real port can be opened: this file blocks
the import of the serial module and any attempt to open a serial device.
"""

import ast
import io
import os
from pathlib import Path
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile


class NoSerial:
    def find_spec(self, name, _path=None, _target=None):
        if name in ("a8_usb_serial", "serial", "usb"):
            raise AssertionError(f"a test tried to load {name}")


def no_devices(event, args):
    if event == "open" and isinstance(args[0], (str, bytes)):
        path = os.fsdecode(args[0])
        if path.startswith(("/dev/tty", "/dev/cu", "/dev/bus", "/dev/serial", "/sys/class/tty",
                            "/sys/bus/usb")):
            raise AssertionError(f"a test tried to open {path}")


sys.meta_path.insert(0, NoSerial())
sys.addaudithook(no_devices)
TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))

import a8_loader_protocol as proto  # noqa: E402
import a8_status  # noqa: E402
import a8_update as up  # noqa: E402
from a8_original import APP, FLASH, READY, READY_WORD, Loader, load_image, patch  # noqa: E402
from a8_sim_unit import (  # noqa: E402
    SAVED, Bus, Owner, SimLoader, Unit, manifest, replacement, stock_049, vendor_image,
    write_package)

LOADER_REGION = slice(0, APP - FLASH)


class Case(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        self.v049, self.v0412 = self.file("s049.bin", stock_049()), self.file("s0412.bin", vendor_image())
        self.image = replacement()
        self.package = write_package(str(self.dir / "package"), self.image)

    def file(self, name, data):
        path = self.dir / name
        path.write_bytes(data)
        return str(path)

    def unit(self, flash=None, **kw):
        self.unit_ = Unit(flash, **kw)
        self.before = self.unit_.flash()
        self.bus = Bus(self.unit_)
        self.watch(self.bus)
        return self.unit_

    def watch(self, bus):
        """Record any block sent while the ready word would start a half-written image."""
        self.hazards = []
        self.sent = []
        original = bus.open

        def open_port(port):
            handle = original(port)
            write = handle.write

            def checked(data):
                cpu = handle.unit.cpu
                command = frame_command(data)
                self.sent.append(command)
                if command == proto.CMD_DATA and isinstance(cpu, Loader) \
                        and cpu.r32(READY) == READY_WORD:
                    self.hazards.append("block sent while the ready word is set")
                write(data)
            handle.write = checked
            return handle
        bus.open = open_port

    def run_tool(self, *argv, owner=None, **kw):
        self.owner = owner or Owner(self.bus, **kw)
        return up.run(up.parser().parse_args(argv), lambda: self.bus, self.owner)

    def install(self, *more, **kw):
        return self.run_tool("install", self.package, "--stock", self.v049, "--write", *more, **kw)

    def assert_safe(self):
        after = self.unit_.flash()
        self.assertEqual(after[SAVED], self.before[SAVED], "calibration pages changed")
        self.assertEqual(after[LOADER_REGION], self.before[LOADER_REGION], "loader changed")
        self.assertEqual(self.hazards, [])

    def assert_runs(self, mode, image):
        self.assertEqual(self.unit_.mode, mode, self.owner.text)
        self.assertEqual(self.unit_.flash()[APP - FLASH:APP - FLASH + len(image)], image)
        self.assertEqual(self.unit_.cpu.flash()[READY - FLASH:][:4], READY_WORD.to_bytes(4, "little"))
        self.assert_safe()

    def assert_told(self, code, *words):
        """Every failure names a state and a next step, and the state is true."""
        text = self.owner.text
        for word in ("STOPPED: ", "STATE: ", "NEXT: ", *words):
            self.assertIn(word, text)
        self.assertNotIn("SUCCESS", text)
        self.assertNotIn("Unexpected error", text)
        if code == up.IN_LOADER and self.unit_.present:
            self.assertEqual(self.unit_.mode, "loader")


def frame_command(data):
    if data.startswith(proto.finish_frame(0, 0)):
        return "question"       # Link.session_open() asks with an empty finish, which changes nothing
    return data[10] if len(data) > 11 and data[0] == 0xAA and data[2] == 2 else None


def loader_flash():
    return patch(load_image(), READY, b"\xff" * 4)


class RoundTrip(Case):
    def test_stock_049_to_0412_and_back(self):
        self.unit()
        self.assertEqual(self.run_tool("restore", self.v0412, "--write"), up.OK, self.owner.text)
        self.assert_runs("0.4.12", vendor_image())
        self.assertEqual(self.run_tool("restore", self.v049, "--write"), up.OK, self.owner.text)
        self.assert_runs("0.4.9", stock_049())

    def test_restore_from_a_chip_capture_sends_only_the_application(self):
        self.unit(patch(load_image(), APP + 0x10000, b"\0" * 64))
        capture = self.file("capture.bin", load_image())
        self.unit_.mode = None
        firmware = up.load_stock(capture)
        self.assertEqual((firmware.version, firmware.image), ("0.4.9", stock_049()))

    def test_install_reinstall_and_restore(self):
        self.unit()
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assertIn("reports healthy", self.owner.text)
        self.assert_runs("replacement", self.image)
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assert_runs("replacement", self.image)
        self.assertEqual(self.run_tool("restore", self.v0412, "--write"), up.OK, self.owner.text)
        self.assert_runs("0.4.12", vendor_image())


class ReadOnly(Case):
    def check_unchanged(self, flash, *argv, expect):
        unit = self.unit(flash)
        code = self.run_tool(*argv)
        self.assertEqual(code, up.OK, self.owner.text)
        self.assertIn(expect, self.owner.text)
        self.assertEqual(unit.flash(), self.before)
        self.assertEqual((unit.boots, unit.cpu.resets), (1, 0))
        self.assertLessEqual(set(self.sent), {None, up.CMD_VERSION, up.CMD_BUILD, a8_status.COMMAND})
        if isinstance(unit.cpu, Loader):
            self.assertEqual((unit.cpu.erased, unit.cpu.programmed), ([], set()))

    def flashes(self):
        ready = READY_WORD.to_bytes(4, "little")
        return ((None, "stock 0.4.9"), (loader_flash(), "factory loader 0.2.1"),
                (patch(patch(load_image(), APP, vendor_image()), READY, ready), "stock 0.4.12"),
                (patch(patch(load_image(), APP, self.image), READY, ready), "replacement 1.0.0"))

    def test_identify_changes_nothing(self):
        for flash, expect in self.flashes():
            with self.subTest(expect):
                self.check_unchanged(flash, "identify", expect=expect)

    def test_dry_run_changes_nothing(self):
        for flash, expect in self.flashes():
            with self.subTest(expect):
                self.check_unchanged(flash, "install", self.package, "--stock", self.v049,
                                     expect="Dry run")
                self.check_unchanged(flash, "restore", self.v0412, expect="Dry run")

    def test_identify_keeps_an_open_loader_transfer(self):
        loader = SimLoader(loader_flash())
        loader.start()
        loader.exchange(proto.begin_frame(0x1000))
        loader.exchange(up.FLUSH)
        loader.exchange(proto.build_frame(up.CMD_VERSION))
        self.assertEqual(proto.parse_reply(loader.exchange(proto.finish_frame(0, 0)),
                                           proto.CMD_FINISH), proto.ST_FINISH_LEN)


class LoaderFacts(Case):
    """Facts about the original loader that the tool's rules depend on."""

    def finished(self):
        loader = SimLoader(loader_flash())
        loader.start()
        proto.Transfer(self.image, loader.exchange).run()
        return loader

    def test_overwriting_a_finished_image_can_brick(self):
        loader = self.finished()
        loader.exchange(proto.begin_frame(len(self.image)))
        self.assertEqual(loader.r32(READY), READY_WORD)     # begin does not clear it
        loader.cut_after_erase = APP
        for number in range(len(self.image) // 128):
            loader.exchange(proto.data_frame(number, self.image[number * 128:][:128]))
        self.assertTrue(loader.power_lost)
        for _ in range(2):
            again = SimLoader(loader.flash())
            again.start(10)
            self.assertIsNone(again.state)                  # never the loader again
            self.assertTrue(again.faults)

    def test_finish_probe_tells_whether_the_loader_restarted(self):
        loader = SimLoader(loader_flash())
        loader.start()
        before = loader.flash()
        probe = proto.finish_frame(0, 0)
        self.assertEqual(loader.exchange(probe), b"")
        loader.exchange(proto.begin_frame(0x1000))
        self.assertEqual(proto.parse_reply(loader.exchange(probe), proto.CMD_FINISH),
                         proto.ST_FINISH_LEN)
        self.assertEqual((loader.flash(), loader.erased), (before, []))

    def test_zeros_block_the_receiver_and_the_flush_does_not(self):
        question = proto.build_frame(up.CMD_VERSION)
        for filler, answers in ((bytes(280), False), (up.FLUSH * 4, True)):
            loader = SimLoader(loader_flash())
            loader.start()
            loader.exchange(filler)
            self.assertEqual(bool(loader.exchange(question)), answers)

    def test_flush_ends_a_half_received_block(self):
        for cut in (1, 2, 3, 9, 12, 60, 141):
            loader = SimLoader(loader_flash())
            loader.start()
            loader.exchange(proto.begin_frame(len(self.image)))
            frame = proto.data_frame(0, self.image[:128])
            loader.exchange(frame[:cut])
            loader.exchange(up.FLUSH)
            self.assertEqual(proto.parse_reply(loader.exchange(frame), proto.CMD_DATA), proto.ST_OK,
                             cut)


class StaleLoader(Case):
    def leave_finished(self):
        """A run that died after finish: the loader still runs, with a complete image ready."""
        self.unit(loader_flash())
        proto.Transfer(self.image, self.unit_.cpu.exchange).run()

    def test_unit_found_in_loader_is_restarted_first(self):
        self.leave_finished()
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assert_runs("replacement", self.image)

    def test_owner_who_only_replugs_usb_is_asked_again(self):
        self.leave_finished()
        owner = Owner(self.bus)

        def lazy():
            self.bus.unplug(self.unit_, power=owner.cycles > 1)
        owner.on_power_cycle = lazy
        self.assertEqual(self.install(owner=owner), up.OK, owner.text)
        self.assertIn("kept its power", owner.text)
        self.assert_runs("replacement", self.image)

    def test_owner_who_never_cuts_power_gets_no_write(self):
        self.leave_finished()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, power=False)
        self.assertEqual(self.install(owner=owner), up.IN_LOADER)
        self.assert_told(up.IN_LOADER, "could not be restarted")
        self.assertNotIn(proto.CMD_DATA, self.sent)

    def test_unplug_after_finish_without_power_cut(self):
        self.unit()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, power=owner.cycles > 1)
        self.assertEqual(self.install(owner=owner), up.OK, owner.text)
        self.assertEqual(owner.cycles, 2)
        self.assert_runs("replacement", self.image)


STAGES = {"request": (proto.CMD_BEGIN, 1), "begin": (proto.CMD_BEGIN, 2), "block 0": (proto.CMD_DATA, 1),
          "block 1": (proto.CMD_DATA, 2), "marker block": (proto.CMD_DATA, 5),
          "page end": (proto.CMD_DATA, 16), "page start": (proto.CMD_DATA, 17),
          "last block": (proto.CMD_DATA, 37), "finish": (proto.CMD_FINISH, 1)}


class Disconnect(Case):
    """One method per stage is generated below."""

    def cut(self, stage, delivered, power, back):
        command, count = STAGES[stage]
        seen = [0]

        def on_write(data):
            if frame_command(data) == command:
                seen[0] += 1
                if seen[0] == count:
                    if delivered:
                        self.unit_.cpu.exchange(data)
                    reset = self.unit_.cpu.resets
                    self.bus.unplug(self.unit_, power=power or bool(reset), back=back)
            return data
        self.bus.on_write = on_write

    def check_stage(self, stage):
        for delivered in (False, True):
            for power in (False, True):
                with self.subTest(delivered=delivered, power=power, back=True):
                    self.unit()
                    self.cut(stage, delivered, power, 3.0)
                    self.assertEqual(self.install(), up.OK, self.owner.text)
                    self.assert_runs("replacement", self.image)
                with self.subTest(delivered=delivered, power=power, back=False):
                    self.unit()
                    self.cut(stage, delivered, power, None)
                    code = self.install()
                    expected = up.NOT_CONFIRMED if stage == "finish" else up.IN_LOADER
                    self.assertEqual(code, expected, self.owner.text)
                    self.assert_told(code)
                    self.assert_safe()
                    # The owner does what the message says.
                    self.bus.on_write = lambda data: data
                    self.bus.unplug(self.unit_, power=True, back=1)
                    self.bus.sleep(2)
                    self.assertEqual(self.install(), up.OK, self.owner.text)
                    self.assert_runs("replacement", self.image)


def _stage(name):
    return lambda self: self.check_stage(name)


for _name in STAGES:
    setattr(Disconnect, "test_" + _name.replace(" ", "_"), _stage(_name))


class PowerCut(Case):
    def test_finish_taken_but_every_answer_lost(self):
        """The image may be marked ready, so it must not be overwritten before a restart."""
        self.unit()
        seen = []

        def on_write(data):
            if frame_command(data) == proto.CMD_FINISH and self.unit_.boots == 2:
                if not seen:
                    seen.append(True)
                    self.unit_.cpu.exchange(data)
                    self.bus.unplug(self.unit_, power=False)
                return b""
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assert_runs("replacement", self.image)

    def test_power_lost_while_the_ready_page_is_erased(self):
        self.unit()

        def on_write(data):
            cpu = self.unit_.cpu
            if frame_command(data) == proto.CMD_FINISH and self.unit_.boots == 2:
                cpu.cut_after_erase = READY
                cpu.exchange(data)
                self.assertTrue(cpu.power_lost)
                self.bus.unplug(self.unit_, back=3.0)
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assert_runs("replacement", self.image)

    def test_connection_that_always_drops_ends(self):
        self.unit()

        def on_write(data):
            if frame_command(data) == proto.CMD_DATA and data[11] == 9:
                self.bus.unplug(self.unit_, power=False)
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(), up.IN_LOADER)
        self.assert_told(up.IN_LOADER, "three times")
        # One request, three transfers, and a mark before each of the two restarts between them
        self.assertEqual(sum(c == proto.CMD_BEGIN for c in self.sent), 6)
        self.assert_safe()

    def test_silent_loader_ends(self):
        self.unit()
        self.bus.on_write = lambda data: b"" if frame_command(data) == proto.CMD_DATA else data
        self.assertEqual(self.install(), up.IN_LOADER)
        self.assertEqual(sum(c == proto.CMD_DATA for c in self.sent), 9)
        self.assert_told(up.IN_LOADER, "three times")


class LineFaults(Case):
    """Random dropped, repeated, changed and late bytes. One method per seed."""

    def check_seed(self, seed):
        rng = random.Random(seed)
        self.unit()
        rate = rng.choice((0.02, 0.05, 0.1))

        def damage(data, reading):
            if rng.random() > rate:
                return data
            at, kind = rng.randrange(len(data)), rng.randrange(7)
            if kind == 0:
                return data[:at] + data[at + 1:]
            if kind == 1:
                return data[:at] + data[at:at + 1] + data[at:]
            if kind == 2:
                return data[:at] + bytes([data[at] ^ 1 << rng.randrange(8)]) + data[at + 1:]
            if kind == 3:
                return b""
            if kind == 4:
                return data + data
            if kind == 5:
                return data[:at]
            return (data, rng.choice((0.3, 0.9, 1.5))) if reading else data
        self.bus.on_write = lambda data: damage(data, False)
        self.bus.on_read = lambda data: damage(data, True)
        code = self.install()
        if code == up.OK:
            self.assert_runs("replacement", self.image)
            return
        self.assert_told(code)
        self.assert_safe()
        self.bus.on_write = self.bus.on_read = lambda data: data
        self.bus.unplug(self.unit_, back=1)
        self.bus.sleep(2)
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assert_runs("replacement", self.image)

    def test_one_changed_byte_in_a_block_is_never_accepted(self):
        self.unit()

        def on_write(data):
            if frame_command(data) == proto.CMD_DATA and data[11] == 9:
                data = data[:50] + bytes([data[50] ^ 1]) + data[51:]
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(), up.IN_LOADER)
        self.assert_told(up.IN_LOADER, "0xf9")
        self.assert_safe()

    def test_late_reply_does_not_answer_the_next_block(self):
        """Block 7 is answered twice and block 8 is lost. The second answer is not for 8."""
        self.unit()
        lost = [True]

        def on_read(data):
            if data[10:13] == b"\x23\x01\x07":
                again = data[:11] + b"\x03" + data[12:]
                self.unit_.replies.append((self.bus.clock + 0.01, again))
            return data

        def on_write(data):
            if lost and frame_command(data) == proto.CMD_DATA and data[11] == 8:
                lost.clear()
                return b""
            return data
        self.bus.on_read, self.bus.on_write = on_read, on_write
        self.assertEqual(self.install(), up.OK, self.owner.text)
        self.assert_runs("replacement", self.image)


for _seed in range(40):
    setattr(LineFaults, f"test_seed_{_seed:02d}", lambda self, seed=_seed: self.check_seed(seed))


class Selection(Case):
    def second(self):
        other = Unit(uid=b"another unit", location="1-3")
        other_before = other.flash()
        self.addCleanup(lambda: self.assertEqual(other.flash(), other_before))
        return other

    def test_two_units_are_refused(self):
        self.unit()
        self.bus.units.append(self.second())
        for argv in (("identify",), ("restore", self.v0412, "--write")):
            self.assertEqual(self.run_tool(*argv), up.REFUSED)
            self.assert_told(up.REFUSED, "2 gimbals")
        self.assertEqual(self.sent, [])
        self.assertEqual(self.unit_.flash(), self.before)

    def test_second_unit_appearing_during_the_restart(self):
        self.unit()
        other = self.second()

        def on_time():
            if self.unit_.boots == 2 and self.unit_.present and other not in self.bus.units:
                self.bus.units.append(other)
        self.bus.on_time = on_time
        self.assertEqual(self.install(), up.IN_LOADER)
        self.assert_told(up.IN_LOADER, "2 gimbals")

    def test_unit_in_another_socket_is_refused(self):
        self.unit()

        def on_time():
            if self.unit_.boots == 2:
                self.unit_.location = "1-4"
        self.bus.on_time = on_time
        self.assertEqual(self.install(), up.IN_LOADER)
        self.assert_told(up.IN_LOADER, "different USB socket")
        self.assertNotIn(proto.CMD_DATA, self.sent)

    def test_exchanged_unit_is_noticed(self):
        self.unit()
        owner = Owner(self.bus)

        def swap():
            other = Unit(uid=b"another unit", location="1-2")
            self.bus.units[0].present = False
            self.bus.units.append(other)
            self.unit_ = other
        owner.on_power_cycle = swap
        self.assertEqual(self.install(owner=owner), up.NOT_CONFIRMED)
        self.assert_told(up.NOT_CONFIRMED, "different gimbal")

    def test_other_devices_with_the_same_usb_id_are_never_opened(self):
        self.unit()
        self.bus.extra_ports = [up.Port("/sim/9", "1-9", *up.USB_ID, name)
                                for name in ("", "ArduPilot", "STM32 Virtual ComPort")]
        self.assertEqual(self.run_tool("identify"), up.OK, self.owner.text)
        self.bus.units.clear()
        self.assertEqual(self.run_tool("identify"), up.REFUSED)
        self.assert_told(up.REFUSED, "No A8 mini")

    def answer(self, application, loader):
        self.unit()

        def on_read(data):
            if data[10] == up.CMD_VERSION:
                data = data[:11] + struct.pack("<II", application, loader) + data[19:]
            return data
        self.bus.on_read = on_read
        self.assertEqual(self.install(), up.REFUSED)
        self.assertEqual(self.unit_.flash(), self.before)

    def test_wrong_board_is_refused(self):
        self.answer(0x74000409, 0x74000201)
        self.assert_told(up.REFUSED, "different product")

    def test_unknown_loader_is_refused(self):
        self.answer(0x73000409, 0x73000202)
        self.assert_told(up.REFUSED, "0.2.2")

    def test_unsupported_starting_version_is_refused(self):
        write_package(self.package, self.image, manifest(self.image, bases=["0.4.12"]))
        self.unit()
        self.assertEqual(self.install(), up.REFUSED)
        self.assert_told(up.REFUSED, "does not support starting from")
        self.assertEqual(self.unit_.flash(), self.before)


class Consent(Case):
    def test_wrong_or_missing_confirmation(self):
        for answer in ("", "yes", "A8 mini", "a8 mini, stock 0.4.9"):
            self.unit()
            owner = Owner(self.bus)
            owner.answer = answer
            self.assertEqual(self.install(owner=owner), up.REFUSED)
            self.assert_told(up.REFUSED, "did not match")
            self.assertEqual((self.unit_.flash(), self.unit_.boots), (self.before, 1))

    def test_closed_input(self):
        self.unit()
        owner = Owner(self.bus)

        def closed(_prompt):
            raise EOFError
        owner.read = closed
        self.assertEqual(self.install(owner=owner), up.REFUSED)
        self.assertEqual(self.unit_.flash(), self.before)

    def test_install_needs_a_valid_stock_image(self):
        bad = self.file("bad.bin", stock_049()[:-1] + b"\x55")
        for more in ((), ("--stock", bad), ("--stock", str(self.dir / "missing")),
                     ("--stock", self.package)):
            self.unit()
            self.assertEqual(self.run_tool("install", self.package, "--write", *more), up.REFUSED)
            self.assert_told(up.REFUSED, "No gimbal was contacted")
            self.assertEqual(self.bus.opened, 0)

    def armed_replacement(self, **state):
        self.unit()                             # stock tells the model which ID the unit has
        known = self.unit_.hardware_id
        self.unit(patch(patch(load_image(), APP, self.image), READY, READY_WORD.to_bytes(4, "little")))
        self.unit_.hardware_id = known
        for name, value in state.items():
            setattr(self.unit_, name, value)

    def test_running_motors_need_their_own_consent(self):
        """The firmware turns its motors off and restarts. So the tool must ask before it sends."""
        for state, words in (({"armed": True}, "the motors are on"),
                             ({"mute_status": True}, "does not say whether")):
            self.armed_replacement(**state)
            owner = Owner(self.bus)
            owner.answer = "A8 mini, replacement 1.0.0"
            self.assertEqual(self.run_tool("restore", self.v0412, "--write", owner=owner), up.REFUSED)
            self.assert_told(up.REFUSED, words, "turns them off at once", "did not match")
            self.assertEqual((self.unit_.flash(), self.unit_.boots), (self.before, 1))
            self.assertEqual(self.run_tool("restore", self.v0412, "--write"), up.OK, self.owner.text)
            self.assertIn("turn the motors off", self.owner.text)

    def test_dry_run_warns_of_running_motors(self):
        self.armed_replacement(armed=True)
        self.assertEqual(self.run_tool("restore", self.v0412), up.OK)
        self.assertIn("motors may be on", self.owner.text)
        self.assertEqual((self.unit_.flash(), self.unit_.boots), (self.before, 1))

    def test_motors_that_are_off_need_no_extra_question(self):
        self.armed_replacement()
        self.assertEqual(self.run_tool("restore", self.v0412, "--write"), up.OK)
        self.assertNotIn("turn the motors off", self.owner.text)


class Confirmation(Case):
    def refused_after_install(self, code, *words, owner=None, **changes):
        self.unit()
        self.unit_.model_changes = changes
        self.assertEqual(self.install(owner=owner), code, self.owner.text)
        self.assert_told(code, *words)
        self.assert_safe()

    def test_wrong_build(self):
        self.refused_after_install(up.NOT_CONFIRMED, "different build", build=b"\x77" * 16)

    def test_wrong_build_version(self):
        self.refused_after_install(up.NOT_CONFIRMED, "different build", word=0x73010001)

    def test_motor_setting_differs(self):
        self.refused_after_install(up.NOT_CONFIRMED, "different build", motors=False)

    def test_reported_fault(self):
        self.refused_after_install(up.NOT_CONFIRMED, "reports a fault", faults=4)
        self.refused_after_install(up.NOT_CONFIRMED, "reports a fault", health=3)

    def test_self_test_never_ends(self):
        self.refused_after_install(up.NOT_CONFIRMED, "self-test is not finished", health=0)

    def test_usb_proof_is_never_recorded(self):
        self.refused_after_install(up.NOT_CONFIRMED, "did not record that USB can reach it", health=2)

    def test_old_version_still_running(self):
        self.unit()
        owner = Owner(self.bus)

        def swap_back():
            self.bus.unplug(self.unit_, back=2)
            self.unit_.boot(self.before)
        owner.on_power_cycle = swap_back
        self.assertEqual(self.install(owner=owner), up.NOT_CONFIRMED)
        self.assert_told(up.NOT_CONFIRMED, "runs stock 0.4.9")

    def test_firmware_that_returns_to_the_loader(self):
        self.unit()
        owner = Owner(self.bus)

        def guard():
            flash = patch(self.unit_.flash(), READY, b"\xff" * 4)
            self.bus.unplug(self.unit_, back=2)
            self.unit_.boot(flash)
        owner.on_power_cycle = guard
        self.assertEqual(self.install(owner=owner), up.IN_LOADER)
        self.assert_told(up.IN_LOADER, "did not start", "Do not install this file again")
        self.assertEqual(self.run_tool("restore", self.v049, "--write"), up.OK, self.owner.text)
        self.assert_runs("0.4.9", stock_049())

    def test_firmware_that_keeps_restarting(self):
        """Each start answers the version and build questions once, then the link drops."""
        self.unit()
        answers = [0]

        def on_write(data):
            if self.unit_.mode == "replacement" and frame_command(data) == up.CMD_VERSION:
                answers[0] += 1
                if answers[0] % 3 == 0:
                    self.bus.unplug(self.unit_, back=1)
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(), up.NOT_CONFIRMED, self.owner.text)
        self.assert_told(up.NOT_CONFIRMED)

    def test_unit_never_returns(self):
        self.unit()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, back=None)
        self.assertEqual(self.install(owner=owner), up.NOT_CONFIRMED)
        self.assert_told(up.NOT_CONFIRMED, "SWD")


class Packages(Case):
    def refuse(self, words, image=None, data=None, *allowed):
        image = self.image if image is None else image
        path = write_package(str(self.dir / "bad"), image, data or manifest(image))
        self.unit_ = None
        self.bus = Bus()
        self.assertEqual(self.run_tool("check", path, *allowed), up.REFUSED, words)
        self.assertIn(words, self.owner.text)
        self.assertEqual(self.run_tool("install", path, "--stock", self.v049, "--write", *allowed),
                         up.REFUSED)
        self.assertEqual(self.bus.opened, 0)

    def patched(self, offset, data):
        image = bytearray(self.image)
        image[offset:offset + len(data)] = data
        return bytes(image)

    def test_good_files(self):
        self.bus = Bus()
        archive = self.dir / "package.zip"
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as out:
            for name in ("manifest.json", "gimbal.bin"):
                out.write(Path(self.package) / name, name)
        for path in (self.package, str(archive), self.v049, self.v0412,
                     self.file("capture", load_image())):
            self.assertEqual(self.run_tool("check", path), up.OK, self.owner.text)

    def test_hash(self):
        self.refuse("SHA-256", data=manifest(self.image, sha256="0" * 64))
        self.refuse("SHA-256", self.patched(0x600, b"\x12"), manifest(self.image))

    def test_size(self):
        self.refuse("bytes, the manifest says", self.image[:-1], manifest(self.image))
        self.refuse("bytes, the manifest says", data=manifest(self.image, size=4661))
        self.refuse("larger than", replacement(size=proto.FLASH_WINDOW_MAX + 1))
        self.refuse("minimum", self.image[:0x203])
        self.refuse("minimum", b"")

    def test_marker(self):
        self.refuse("marker", self.patched(0x200, b"\0\0"))

    def test_stack_pointer(self):
        for pointer in (0x20024000, 0x200107F8, 0x20000000, 0x2000FFFC, 0, 0xFFFFFFFF, 0x10000000):
            self.refuse("initial SP", self.patched(0, struct.pack("<I", pointer)))
        up.load_package(write_package(str(self.dir / "top"), replacement(sp=0x200107F0)))

    def test_vectors(self):
        self.refuse("reset vector", self.patched(4, struct.pack("<I", APP + 0x400)))
        self.refuse("reset vector", self.patched(4, struct.pack("<I", 0x08000401)))
        self.refuse("exception vector 3", self.patched(12, struct.pack("<I", 0x08000401)))
        self.refuse("exception vector 1", self.patched(4, struct.pack("<I", APP + 1)))
        self.refuse("empty space", self.patched(0x400, b"\xff\xff"))

    def test_link_address(self):
        self.refuse("link address", data=manifest(self.image, link_address="0x08004000"))
        moved = self.patched(0x300 + up.BLOCK.size - 4, struct.pack("<I", 0x08004000 + 0x300))
        self.refuse("identity inside", moved)

    def test_identity_block(self):
        self.refuse("one complete identity", replacement(block=False))
        self.refuse("one complete identity", self.patched(0x700, up.BLOCK_MAGIC))
        self.refuse("identity inside", data=manifest(self.image, version="1.0.1"))
        self.refuse("identity inside", data=manifest(self.image, build=b"\1" * 16))
        self.refuse("identity inside", data=manifest(self.image, motors=False))
        self.refuse("identity inside", replacement(kind="bench"), manifest(replacement(kind="bench")))

    def test_special_kinds_need_their_own_flag(self):
        for kind, motors in (("diagnostic", False), ("simulation", False), ("bench", True)):
            image = replacement(kind=kind, motors=motors)
            data = manifest(image, kind=kind, motors=motors)
            others = [f"--allow-{k}" for k in ("diagnostic", "simulation", "bench") if k != kind]
            self.refuse(f"--allow-{kind}", image, data, *others)
            path = write_package(str(self.dir / kind), image, data)
            self.assertEqual(self.run_tool("check", path, f"--allow-{kind}"), up.OK)
        image = replacement(kind="diagnostic")
        self.refuse("must not enable", image, manifest(image, kind="diagnostic"), "--allow-diagnostic")

    def test_manifest(self):
        good = manifest(self.image)
        for key in good:
            self.refuse("exactly", data={k: v for k, v in good.items() if k != key})
            self.refuse("wrong type", data={**good, key: None})
        for change, words in (({"extra": 1}, "exactly"), ({"schema": 2}, "newer version"),
                              ({"product": "SIYI ZR10"}, "different board"),
                              ({"mcu": "STM32F4"}, "different board"), ({"kind": "x"}, "unknown image"),
                              ({"version": "1.0"}, "three numbers"), ({"version": "1.0.256"}, "three"),
                              ({"version": "0.4.9"}, "stock version"), ({"bases": []}, "no firmware"),
                              ({"build_id": "0" * 32}, "build_id"), ({"file": "../x"}, "plain file"),
                              ({"file": "/etc/passwd"}, "plain file"), ({"file": "none"}, "cannot read"),
                              ({"schema": True}, "wrong type")):
            self.refuse(words, data={**good, **change})

    def test_damaged_containers(self):
        self.bus = Bus()
        bad = {"text": b"{", "list": b"[]", "twice": b'{"schema":1,"schema":1}', "binary": b"\xff\xfe"}
        paths = [self.file("noise", b"PK\3\4" + bytes(100)), self.file("empty", b""), str(self.dir / "no")]
        for name, data in bad.items():
            folder = self.dir / name
            folder.mkdir()
            (folder / "manifest.json").write_bytes(data)
            paths.append(str(folder))
        whole = io.BytesIO()
        with zipfile.ZipFile(whole, "w") as out:
            for name in ("manifest.json", "gimbal.bin"):
                out.write(Path(self.package) / name, name)
        data = bytearray(whole.getvalue())
        data[data.index(self.image[:16]) + 200] ^= 1
        paths += [self.file("damaged.zip", data), self.file("short.zip", whole.getvalue()[:-30])]
        for path in paths:
            self.assertEqual(self.run_tool("check", path), up.REFUSED, path)
            self.assertNotIn("Unexpected", self.owner.text, path)

    def test_stock_images(self):
        self.bus = Bus()
        for data in (vendor_image()[:-1], vendor_image() + b"\0", stock_049()[:-1] + b"\x55", self.image,
                     load_image()[:-1], b"\xff" * up.CAPTURE_SIZE, bytes(up.CAPTURE_SIZE + 1)):
            self.assertEqual(self.run_tool("restore", self.file("x", data), "--write"), up.REFUSED)
            self.assertIn("STATE: No gimbal was contacted", self.owner.text)
        self.assertEqual(self.run_tool("restore", self.package, "--write"), up.REFUSED)
        self.assertEqual(self.run_tool("install", self.v0412, "--stock", self.v049), up.REFUSED)
        self.assertEqual(self.bus.opened, 0)

    def test_session_never_sends_past_the_image(self):
        self.unit(loader_flash())
        link = up.Link(self.bus, self.bus.open(self.bus.list()[0]))
        session = up.Session(self.image, link, lambda *_: None, link)
        session.run()
        count = self.sent.count(proto.CMD_DATA)
        with self.assertRaises(proto.TransferError):
            session.send_block()
        self.assertEqual(self.sent.count(proto.CMD_DATA), count)


class Output(Case):
    def test_log_leaves_out_the_unit_id(self):
        self.unit()
        unit = self.unit_.hardware_id.rstrip(b"\0").decode()
        for keep in (False, True):
            log = io.StringIO()
            self.assertEqual(self.install(log=log, log_unit_id=keep), up.OK, self.owner.text)
            self.assertIn(unit[-4:], self.owner.text)
            self.assertEqual(unit[-4:] in log.getvalue(), keep)
            self.assertIn("SUCCESS", log.getvalue())
            self.assertNotIn("/sim/", log.getvalue())

    def test_full_disk_or_closed_screen_does_not_stop_a_transfer(self):
        class Full(io.StringIO):
            def write(self, _text):
                raise OSError("disk full")
        self.unit()
        owner = Owner(self.bus, log=Full())

        def closed(text):
            owner.lines.append(text)
            raise BrokenPipeError
        owner.out = closed
        self.assertEqual(self.install(owner=owner), up.OK)
        self.assert_runs("replacement", self.image)

    def test_interrupt_reports_the_state(self):
        for stage, code in ((0, up.REFUSED), (proto.CMD_DATA, up.IN_LOADER),
                            (proto.CMD_FINISH, up.NOT_CONFIRMED)):
            self.unit()

            def on_write(data):
                if stage and frame_command(data) == stage:
                    raise KeyboardInterrupt
                return data
            owner = Owner(self.bus)
            if not stage:
                def interrupt(_prompt):
                    raise KeyboardInterrupt
                owner.read = interrupt
            self.bus.on_write = on_write
            self.assertEqual(self.install(owner=owner), code)
            self.assert_told(code, "Stopped by you")

    def test_internal_error_still_reports_the_state(self):
        self.unit()

        def on_write(data):
            if frame_command(data) == proto.CMD_DATA:
                raise ZeroDivisionError
            return data
        self.bus.on_write = on_write
        self.assertEqual(self.install(), up.IN_LOADER)
        self.assertIn("STATE: The gimbal is waiting in its factory loader", self.owner.text)


class NoRealTransport(Case):
    def test_only_main_can_load_the_serial_module(self):
        """Nothing else in the project imports it, and the tool does so in one place."""
        users = {}
        for path in TOOLS.parent.rglob("*.py"):
            tree = ast.parse(path.read_text(encoding="utf-8"))
            for node in ast.walk(tree):
                names = [a.name for a in node.names] if isinstance(node, ast.Import) else \
                    [node.module or ""] if isinstance(node, ast.ImportFrom) else []
                if "a8_usb_serial" in names:
                    users.setdefault(path.name, []).append(node.col_offset)
        self.assertEqual(users, {"a8_update.py": [8], "a8_status.py": [4], "serial_pty.py": [0]})
        source = (TOOLS / "a8_update.py").read_text()
        for word in ("termios", "fcntl", "/dev/"):
            self.assertNotIn(f"import {word}", source)
        self.assertNotIn("a8_usb_serial", sys.modules)

    def test_guards_work(self):
        with self.assertRaises(AssertionError):
            __import__("a8_usb_serial")
        with self.assertRaises(AssertionError):
            open("/dev/ttyACM0", "rb")

    def script(self, fake, *argv, **kw):
        """Run the real command line next to a fake serial module, in a copy of the folder."""
        folder = self.dir / "copy"
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir()
        for name in ("a8_update.py", "a8_loader_protocol.py", "a8_status.py"):
            shutil.copy(TOOLS / name, folder)
        (folder / "a8_usb_serial.py").write_text(fake)
        return subprocess.run([sys.executable, "-B", str(folder / "a8_update.py"), *argv,
                               "--log-dir", str(folder)], capture_output=True, text=True, timeout=60,
                              stdin=subprocess.DEVNULL, **kw)

    def test_check_never_loads_the_serial_module(self):
        result = self.script("raise SystemExit(99)", "check", self.package)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("No gimbal was contacted", result.stdout)
        self.assertEqual(self.script("raise SystemExit(99)", "install", self.package,
                                     "--write").returncode, 2)

    def test_command_line_shares_its_exceptions_with_the_serial_module(self):
        fake = ("from a8_update import LinkLost, Port\nimport time\n"
                "class SystemBus:\n"
                "    now = staticmethod(time.monotonic)\n"
                "    sleep = staticmethod(lambda s: None)\n"
                "    def list(self): return [Port('x', '1', 0x483, 0x5740, 'N32G4FR Port')]\n"
                "    def open(self, port): return self\n"
                "    def write(self, data): raise LinkLost('x')\n"
                "    def close(self): pass\n")
        result = self.script(fake, "identify")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("connection keeps dropping", result.stdout)
        self.assertTrue(list((self.dir / "copy").glob("*.log")))

    def test_terminate_signal_reports_the_state(self):
        fake = ("import os, signal\nclass SystemBus:\n"
                "    def list(self): os.kill(os.getpid(), signal.SIGTERM); return []\n"
                "    def now(self): return 0\n    def sleep(self, s): pass\n")
        self.assertTrue(signal.SIGTERM)
        result = self.script(fake, "identify")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("STATE: ", result.stdout)

    def test_serial_module_is_valid_python(self):
        """It is never run here. serial_pty.py runs it on pseudo-terminals, in its own process."""
        ast.parse((TOOLS / "a8_usb_serial.py").read_text())


if __name__ == "__main__":
    unittest.main()
