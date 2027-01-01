"""a8_usb_serial.py on Linux pseudo-terminals. No real serial or USB port is ever opened.

A pseudo-terminal has the same line settings, hang-up and exclusive use as a USB serial port.
It has no USB: see UNPROVEN.
"""
import os
import pty
import sys
import termios
import threading
import time
import tty
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))

import a8_update as up  # noqa: E402
import a8_usb_serial as serial  # noqa: E402

UNPROVEN = (
    "a8_usb_serial.py on macOS: never run",
    "a real USB port: enumeration, its /sys entries, ModemManager, permissions set by udev",
    "the same port name or a new one after each restart, and how long that takes",
    "USB packets, flow control and the 115200 setting, which USB ignores and a pseudo-terminal does too",
)


def need(condition, message):
    if not condition:
        raise AssertionError(message)


class Terminal:
    """The far end, and a check that only a pseudo-terminal is opened."""

    def __init__(self):
        self.master, slave = pty.openpty()
        self.path = os.ttyname(slave)
        need(self.path.startswith("/dev/pts/"), self.path)
        self.slave = slave          # holds the line up until someone opens it

    def open(self):
        handle = serial.SerialHandle(self.path)
        os.close(self.slave)
        return handle

    def hang_up(self):
        os.close(self.master)


def raises(kind, action):
    try:
        action()
    except kind as error:
        return str(error)
    raise AssertionError(f"no {kind.__name__}")


def take(handle, count, seconds=3.0):
    data, end = b"", time.monotonic() + seconds
    while len(data) < count and time.monotonic() < end:
        data += handle.read(0.1)
    return data


def transport():
    """Settings, all byte values, waiting, hang-up and a second user."""
    far = Terminal()                # a new terminal echoes, edits lines and acts on ^C
    os.write(far.master, b"before\n")
    time.sleep(0.05)
    need(os.read(far.master, 100) == b"before\r\n", "a new terminal should echo")
    near = far.open()
    need(near.read(0.1) == b"", "kept bytes from before it was opened")
    mode = termios.tcgetattr(near.fd)
    need(mode[0] == mode[1] == mode[3] == 0 and mode[2] & termios.CS8 and mode[4] == termios.B115200, mode)
    everything = bytes(range(256)) * 8
    os.write(far.master, everything)
    need(take(near, len(everything)) == everything, "bytes changed on the way in")
    near.write(everything)
    got = b""
    while len(got) < len(everything):
        got += os.read(far.master, 4096)
    need(got == everything, "bytes changed on the way out, or were echoed")
    began = time.monotonic()
    need(near.read(0.2) == b"" and 0.15 < time.monotonic() - began < 1, "waiting time")
    if os.geteuid():
        text = raises(up.PortUnavailable, lambda: serial.SerialHandle(far.path))
        need("Another program" in text, text)
    near.close()
    near.close()
    far = Terminal()                # someone else holds this one open all the time
    first = serial.SerialHandle(far.path)
    first.close()
    near = far.open()
    far.hang_up()
    raises(up.LinkLost, lambda: near.read(0.2))
    raises(up.LinkLost, lambda: near.write(b"x"))
    near.close()
    near.close()
    raises(up.LinkLost, lambda: serial.SerialHandle(far.path))
    if os.geteuid():
        closed = Terminal()
        os.chmod(closed.path, 0)
        need("No permission" in raises(up.PortUnavailable, lambda: serial.SerialHandle(closed.path)), "text")


def slow_far_end():
    """A reader that is slow gets everything in order. One that stops ends the write in 5 s."""
    far = Terminal()
    near = far.open()
    data, got = os.urandom(200000), bytearray()

    def reader():
        while len(got) < len(data):
            got.extend(os.read(far.master, 1000))
            time.sleep(0.001)
    thread = threading.Thread(target=reader, daemon=True)
    thread.start()
    near.write(data)
    thread.join(20)
    need(bytes(got) == data, f"{len(got)} of {len(data)} bytes, or wrong order")
    began = time.monotonic()
    text = raises(up.LinkLost, lambda: near.write(data))
    need("stopped accepting" in text and 4 < time.monotonic() - began < 8, text)


def port_list(folder):
    """The /sys reader, on a made-up tree: our port, another product, and one that vanished."""
    links = []
    for index, (vendor, product, name) in enumerate((("0483", "5740", "N32G4FR Port"),
                                                     ("0483", "5740", None), (None, "1", "x"))):
        device = folder / f"devices/1-{index}"
        interface = device / f"1-{index}:1.0"
        entry = folder / f"class/ttyACM{index}"
        interface.mkdir(parents=True)
        entry.mkdir(parents=True)
        (entry / "device").symlink_to(interface)
        for file, text in (("idVendor", vendor), ("idProduct", product), ("product", name)):
            if text:
                (device / file).write_text(text + "\n")
        links.append(str(entry))

    class Only:
        glob = staticmethod(lambda pattern: links if pattern == "/sys/class/tty/ttyACM*" else [])
    original, serial.glob = serial.glob, Only
    try:
        ports = serial.SystemBus().list()
    finally:
        serial.glob = original
    need([(p.path, p.location, p.vid, p.pid, p.product) for p in ports] == [
        ("/dev/ttyACM0", "1-0", 0x483, 0x5740, "N32G4FR Port"), ("/dev/ttyACM1", "1-1", 0x483, 0x5740, "")], ports)
    need([up.is_candidate(p) for p in ports] == [True, False], "candidates")


class PtyBus(serial.SystemBus):
    """A simulated unit behind a pseudo-terminal, served by a thread. Time is real. open(), the
    port itself and both clocks are the code that ships. Only the list of ports is made up."""

    def __init__(self, unit):
        self.unit, self.terminal, self.names = unit, None, []
        self.cable, self.ended, self.problem = None, False, None
        self.lock = threading.Lock()
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def list(self):
        terminal = self.terminal
        return [up.Port(terminal.path, self.unit.location, *up.USB_ID, self.unit.product)] if terminal else []

    def open(self, port):
        need(port.path.startswith("/dev/pts/"), port.path)
        return super().open(port)

    def power_cycle(self):
        self.cable = time.monotonic() + 1.0

    def plug(self):
        terminal = Terminal()
        tty.setraw(terminal.slave)
        os.set_blocking(terminal.master, False)
        self.names.append(terminal.path)
        self.terminal = terminal

    def unplug(self):
        terminal, self.terminal = self.terminal, None
        os.close(terminal.slave)
        terminal.hang_up()

    def serve(self):
        try:
            self.plug()
            while not self.ended:
                if self.cable:
                    self.unplug()
                    time.sleep(max(0, self.cable - time.monotonic()))
                    self.cable = None
                    self.unit.boot()
                    self.plug()
                try:
                    data = os.read(self.terminal.master, 4096)
                except BlockingIOError:
                    data = b""
                if data:
                    reply = self.unit.cpu.exchange(data)
                    while reply:
                        try:
                            reply = reply[os.write(self.terminal.master, reply):]
                        except BlockingIOError:
                            time.sleep(0.001)
                elif self.unit.mode == "replacement":
                    self.unit.cpu.run(0.02)
                else:
                    time.sleep(0.001)
                if self.unit.cpu.resets:
                    self.unplug()
                    time.sleep(0.3)
                    self.unit.boot()
                    self.plug()
        except BaseException as error:      # shown by the case
            self.problem = error
            raise

    def finish(self):
        self.ended = True
        self.thread.join(60)
        need(self.problem is None, repr(self.problem))
