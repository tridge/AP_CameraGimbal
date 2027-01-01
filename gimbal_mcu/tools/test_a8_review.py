"""Independent review of the A8 USB install tool. Tests here describe the behaviour an owner
needs. A failing test is a defect found by the review, not a broken test.

Same environment as test_a8_update.py. No real port is opened; the serial test uses a pty.
"""
import builtins
import contextlib
import io
import os
import plistlib
import subprocess
import sys
import unittest
from unittest import mock

import test_a8_update as base
from test_a8_update import Case, Owner, Unit, proto, replacement, up, write_package
from a8_original import APP, READY, READY_WORD
from a8_sim_unit import SimLoader


class SecondTransfer(Case):
    """No block may be sent while a finished image is still marked ready."""

    def finished_unit(self):
        other = Unit(base.loader_flash(), uid=b"\x77" * 12)
        proto.Transfer(self.image, other.cpu.exchange).run()
        self.assertEqual(other.cpu.r32(READY), READY_WORD)
        return other

    def swap(self, other):
        self.bus.unplug(self.unit_, back=None)
        other.present = True

    def assert_no_brick(self, unit):
        """Cut the power at the first page erase, as the worst moment."""
        if self.hazards:
            again = SimLoader(unit.cpu.flash())
            again.start(10)
            self.fail(f"{len(self.hazards)} blocks over a ready image. Screen:\n{self.owner.text}")

    def test_unit_exchanged_while_the_question_is_open(self):
        self.unit()
        other = self.finished_unit()
        other.present = False
        self.bus.units.append(other)
        owner = Owner(self.bus)
        ask = owner.read

        def answer(prompt):
            self.swap(other)
            return ask(prompt)
        owner.read = answer
        self.install(owner=owner)
        self.assert_no_brick(other)

    def test_same_unit_written_by_another_run_while_the_question_is_open(self):
        self.unit()
        owner = Owner(self.bus)
        ask = owner.read

        def answer(prompt):
            self.bus.unplug(self.unit_, power=False)
            self.unit_.cpu.exchange(proto.begin_frame(len(self.image)))
            self.unit_.boot()
            proto.Transfer(self.image, self.unit_.cpu.exchange).run()
            return ask(prompt)
        owner.read = answer
        self.install(owner=owner)
        self.assert_no_brick(self.unit_)

    def test_power_cut_after_that_leaves_a_unit_usb_can_reach(self):
        """The same as above, with the power cut at the first page erase."""
        self.unit()
        owner, ask = Owner(self.bus), None
        ask = owner.read

        def answer(prompt):
            self.bus.unplug(self.unit_, power=False)
            self.unit_.cpu.exchange(proto.begin_frame(len(self.image)))
            self.unit_.boot()
            proto.Transfer(self.image, self.unit_.cpu.exchange).run()
            self.unit_.cpu.cut_after_erase = APP
            return ask(prompt)
        owner.read = answer
        flash = []

        def on_write(data):
            cpu = self.unit_.cpu
            if getattr(cpu, "power_lost", False):
                flash.append(cpu.flash())
                raise KeyboardInterrupt         # the computer went away with the power
            return data
        self.bus.on_write = on_write
        self.install(owner=owner)
        if flash:
            again = SimLoader(flash[0])
            self.assertEqual(again.start(10), "loader", f"USB never comes back: {again.faults[:1]}")

    def test_unit_exchanged_after_an_interrupted_transfer(self):
        self.unit()
        other = self.finished_unit()
        other.present = False
        self.bus.units.append(other)

        def on_write(data):
            if base.frame_command(data) == proto.CMD_DATA and data[11] == 9 and self.unit_.present:
                self.swap(other)
            return data
        self.bus.on_write = on_write
        self.install()
        self.assert_no_brick(other)

    def test_silence_after_the_restart_is_not_proof_of_a_restart(self):
        """The finish answers are lost, the owner only ever pulls USB, and the loader is
        silent for a while after the first time."""
        self.unit()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, power=False)
        dropped = [False]

        def on_write(data):
            if base.frame_command(data) == proto.CMD_FINISH and not dropped[0]:
                dropped[0] = True
                self.unit_.cpu.exchange(data)
                self.bus.unplug(self.unit_, power=False)
            return data

        def on_read(data):
            if dropped[0] and (owner.cycles == 1 or any(
                    command == proto.CMD_FINISH for command in [data[10] if len(data) > 10 else None])):
                return b""
            return data
        self.bus.on_write, self.bus.on_read = on_write, on_read
        self.install(owner=owner)
        self.assert_no_brick(self.unit_)


class NextStep(Case):
    """The owner must always be told something that works."""

    JAM = b"AT\r" * 60      # what a modem prober or a serial terminal sends

    def follow(self, command, runs=3):
        """Do what NEXT says, literally: cut the power only if it says so."""
        for _ in range(runs):
            code = command()
            if code == up.OK:
                return
            step = self.owner.text.rsplit("NEXT: ", 1)[1]
            self.bus.unplug(self.unit_, power="Unplug USB and power" in step, back=1)
            self.bus.sleep(2)
        self.fail(f"still stuck after {runs} runs. Last screen:\n{self.owner.text}")

    def test_loader_receiver_blocked_by_other_software(self):
        self.unit(base.loader_flash())
        self.unit_.cpu.exchange(self.JAM)
        self.follow(lambda: self.run_tool("restore", self.v049, "--write"))

    def test_loader_receiver_blocked_right_after_the_request(self):
        self.unit()
        jam = [True]
        sleep = self.bus.sleep

        def slept(seconds):
            sleep(seconds)
            if jam[0] and self.unit_.mode == "loader" and self.unit_.present:
                jam[0] = False
                self.unit_.cpu.exchange(self.JAM)
        self.bus.sleep = slept
        self.follow(self.install)

    def test_dead_replacement_names_the_way_back_without_a_probe(self):
        """33 starts shorter than five seconds make the boot guard enter the loader."""
        self.unit()
        owner = Owner(self.bus)
        owner.on_power_cycle = lambda: self.bus.unplug(self.unit_, back=None)
        self.install(owner=owner)
        self.assertRegex(owner.text, r"(?i)3[23] (times|short|starts)",
                         "sends the owner to SWD:\n" + owner.text)


class Truth(Case):
    def test_success_is_not_claimed_for_another_unit(self):
        self.unit(base.loader_flash())
        other = Unit(uid=b"\x77" * 12)
        other.present = False
        self.bus.units.append(other)
        owner = Owner(self.bus)

        def cycle():
            if owner.cycles == 1:
                owner.cycle()
            else:
                self.bus.unplug(self.unit_, back=None)
                other.present = True
        owner.on_power_cycle = cycle
        code = self.run_tool("restore", self.v049, "--write", owner=owner)
        self.assertFalse(code == up.OK and "could not be identified" not in owner.text,
                         "SUCCESS came from a gimbal that was never written:\n" + owner.text)

    def test_not_changed_is_not_claimed_after_the_new_firmware_started(self):
        self.unit()
        lost = [False]

        def on_write(data):
            if base.frame_command(data) == proto.CMD_FINISH and self.unit_.boots == 2:
                if not lost[0]:
                    lost[0] = True
                    self.unit_.cpu.exchange(data)
                    self.bus.unplug(self.unit_, power=False)
                return b""
            if self.unit_.mode == "replacement":
                self.unit_.armed = True
            return data
        self.bus.on_write = on_write
        code = self.install()
        self.assertEqual(self.unit_.mode, "replacement")
        self.assertNotEqual(code, up.REFUSED, self.owner.text)

    def test_lost_build_answer_does_not_make_it_stock(self):
        flash = base.patch(base.load_image(), APP, self.image)
        self.unit(base.patch(flash, READY, READY_WORD.to_bytes(4, "little")))
        self.bus.on_read = lambda data: b"" if data[10] == up.CMD_BUILD else data
        self.run_tool("identify")
        self.assertNotIn("stock", self.owner.text)


class Program(Case):
    def main(self, *arguments):
        with contextlib.redirect_stdout(io.StringIO()) as out, \
                mock.patch("signal.signal"):
            code = up.main([*arguments, "--log-dir", str(self.dir)])
        return code, out.getvalue()

    def test_full_disk_does_not_end_in_a_traceback(self):
        real = builtins.open

        def full(path, *args, **kw):
            return real("/dev/full", "w") if str(path).endswith(".log") else real(path, *args, **kw)
        with mock.patch("builtins.open", full):
            code, _ = self.main("check", self.v049)
        self.assertEqual(code, up.OK)

    def test_two_commands_in_one_second(self):
        with mock.patch("time.strftime", lambda *_: "same"):
            self.assertEqual([self.main("check", self.v049)[0] for _ in range(2)], [0, 0])

    def test_second_ctrl_c_still_reports_the_state(self):
        self.unit()
        real = self.bus.open

        def open_port(port):
            handle = real(port)
            handle.close = mock.Mock(side_effect=KeyboardInterrupt)
            return handle
        self.bus.open = open_port

        def on_write(data):
            if base.frame_command(data) == proto.CMD_DATA:
                raise KeyboardInterrupt
            return data
        self.bus.on_write = on_write
        try:
            self.install()
        except KeyboardInterrupt:
            pass
        self.assertIn("STATE: ", self.owner.text)


class Images(Case):
    def test_build_without_usb_is_refused(self):
        """SIYI_A8_USB_LOADER_ENTRY=0 links, carries the loader marker and has no USB at all."""
        root = base.TOOLS.parents[1]
        out = self.dir / "nousb"
        subprocess.run(["make", "-s", "-j4", "-f", "gimbal_mcu/boards/siyi_a8/build.mk", f"OUT={out}",
                        "DEFINES=-DSIYI_A8_USB_LOADER_ENTRY=0"], cwd=root, check=True,
                       stdout=subprocess.DEVNULL)
        subprocess.run([sys.executable, "-B", str(base.TOOLS / "a8_package.py"), "make",
                        str(out / "app.bin"), str(out / "package")], check=True)
        with self.assertRaises(up.Refused):
            up.load_package(str(out / "package"), ("diagnostic",))

    def test_image_over_the_mark_page_is_refused(self):
        """Its own boot guard would erase the image's last page (0x0807D000)."""
        with self.assertRaises(up.Refused):
            up.load_package(write_package(str(self.dir / "big"), replacement(size=0x7A000)))
        limit = proto.IMAGE_END - proto.APP_LINK_ADDR
        up.load_package(write_package(str(self.dir / "fits"), replacement(size=limit)))
        with self.assertRaises(up.Refused):
            up.load_package(write_package(str(self.dir / "over"), replacement(size=limit + 1)))


SERIAL = r"""
import os, pty, sys, termios, threading, tty
sys.path.insert(0, sys.argv[1])
import a8_update as up, a8_usb_serial as s
"""


class RealSerialCode(unittest.TestCase):
    """a8_usb_serial.py in its own process, on a pty and on made-up ioreg output."""

    def python(self, code):
        done = subprocess.run([sys.executable, "-B", "-c", SERIAL + code, str(base.TOOLS)],
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout

    def test_pty_round_trip_and_hang_up(self):
        self.python(r"""
m, t = pty.openpty()
h = s.SerialHandle(os.ttyname(t)); os.close(t)
every = bytes(range(256))
h.write(every); assert os.read(m, 999) == every
os.write(m, every); assert h.read(1) == every
assert h.read(0.05) == b""
blocked = 0
try:
    h.write(bytes(1 << 20))
except up.LinkLost: blocked = 1
assert blocked
os.close(m)
try:
    while True: h.read(0.1)
except up.LinkLost: pass
else: raise SystemExit("no LinkLost")
try: h.write(b"x")
except up.LinkLost: pass
else: raise SystemExit("no LinkLost on write")
""")

    def ioreg(self, name):
        tree = [{"idVendor": 0x483, "idProduct": 0x5740, "locationID": 0x14200000,
                 "USB Product Name": "N32G4FR Port",
                 "IORegistryEntryChildren": [{"IORegistryEntryChildren": [
                     {"IOCalloutDevice": "/dev/cu.usbmodem1"}]}]},
                {"idVendor": 1, "idProduct": 2, "locationID": 3, "USB Product Name": "NAME"}]
        text = plistlib.dumps(tree).replace(b"NAME", name)
        return self.python(f"""
import types
s.subprocess.run = lambda *a, **k: types.SimpleNamespace(stdout={text!r})
ports = list(s._mac_ports()); print(ports); assert len(ports) == 1 and up.is_candidate(ports[0])
""")

    def test_mac_port_list(self):
        self.ioreg(b"Keyboard")

    def test_mac_port_list_survives_another_device_with_an_odd_name(self):
        self.ioreg(b"Key\x01board")     # ioreg does not escape control characters


if __name__ == "__main__":
    unittest.main()
