"""Real USB serial access for a8_update.py on Linux and macOS. Standard library only.

NEVER TRIED ON HARDWARE. Only boards/siyi_a8/tests/serial_pty.py may import this module in a test,
and it opens nothing but pseudo-terminals. test_a8_update.py enforces that.
"""

import errno
import fcntl
import glob
import os
import plistlib
import re
import select
import subprocess
import sys
import tempfile
import termios
import time

from a8_update import LinkLost, Port, PortUnavailable


def _linux_ports():
    for tty in sorted(glob.glob("/sys/class/tty/ttyACM*")):
        device = os.path.dirname(os.path.realpath(os.path.join(tty, "device")))

        def text(name):
            with open(os.path.join(device, name), encoding="utf-8", errors="replace") as handle:
                return handle.read().strip()
        try:
            product = text("product") if os.path.exists(os.path.join(device, "product")) else ""
            yield Port("/dev/" + os.path.basename(tty), os.path.basename(device),
                       int(text("idVendor"), 16), int(text("idProduct"), 16), product)
        except (OSError, ValueError):
            continue                            # unplugged while it was being read


def _mac_ports():
    output = subprocess.run(["/usr/sbin/ioreg", "-a", "-l", "-r", "-c", "IOUSBHostDevice"],
                            capture_output=True, timeout=20, check=True).stdout
    found = {}

    def walk(node, device):
        if "idVendor" in node and "locationID" in node:
            device = node
        path = node.get("IOCalloutDevice")
        if path and device:
            product = device.get("USB Product Name") or device.get("kUSBProductString") or ""
            found[path] = Port(path, f"{device['locationID']:08x}", device["idVendor"],
                               device["idProduct"], product)
        for child in node.get("IORegistryEntryChildren", ()):
            walk(child, device)
    # ioreg copies control characters from device names, which are not valid XML.
    output = re.sub(rb"[\x00-\x08\x0b\x0c\x0e-\x1f]", b"?", output)
    for root in plistlib.loads(output) if output.strip() else ():
        walk(root, None)
    return found.values()


class SerialHandle:
    def __init__(self, path):
        try:
            self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK | os.O_CLOEXEC)
        except PermissionError:
            raise PortUnavailable(f"No permission to open {path}. On Linux, add yourself to the "
                                  "group that owns it (often dialout), then log in again.") from None
        except OSError as error:
            if error.errno == errno.EBUSY:
                raise PortUnavailable(f"Another program is using {path}. Close it.") from None
            raise LinkLost(str(error)) from None
        try:
            fcntl.ioctl(self.fd, termios.TIOCEXCL)
            mode = termios.tcgetattr(self.fd)
            mode[0] = mode[1] = mode[3] = 0
            mode[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            mode[4] = mode[5] = termios.B115200
            mode[6][termios.VMIN] = mode[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, mode)
            termios.tcflush(self.fd, termios.TCIOFLUSH)
        except (OSError, termios.error) as error:
            self.close()
            raise LinkLost(str(error)) from None

    def write(self, data):
        view, deadline = memoryview(data), time.monotonic() + 5
        try:
            while view:
                left = deadline - time.monotonic()
                if left <= 0 or not select.select([], [self.fd], [], left)[1]:
                    raise LinkLost("the port stopped accepting data")
                try:
                    view = view[os.write(self.fd, view):]
                except BlockingIOError:
                    continue
        except (OSError, ValueError) as error:
            raise LinkLost(str(error)) from None

    def read(self, timeout):
        """Return whatever arrives within timeout seconds, or nothing."""
        try:
            if not select.select([self.fd], [], [], max(0, timeout))[0]:
                return b""
            data = os.read(self.fd, 4096)
        except BlockingIOError:
            return b""
        except (OSError, ValueError) as error:
            raise LinkLost(str(error)) from None
        if not data:
            raise LinkLost("the port closed")
        return data

    def close(self):
        if self.fd >= 0:
            fd, self.fd = self.fd, -1
            try:        # or the next open fails while another program also holds the port
                fcntl.ioctl(fd, termios.TIOCNXCL)
            except OSError:
                pass
            try:
                os.close(fd)
            except OSError:
                pass


LOCK = os.path.join(tempfile.gettempdir(), "a8-gimbal-usb.lock")


def take_lock():
    """One run at a time on this computer. The system releases it when the program ends."""
    for flags in (os.O_RDONLY | os.O_CREAT, os.O_RDONLY):    # the file may belong to another user
        try:
            fd = os.open(LOCK, flags | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644)
            break
        except OSError as error:
            problem = error
    else:
        raise PortUnavailable(f"Cannot open the lock file {LOCK}: {problem.strerror}.")
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        raise PortUnavailable("Another run of this tool is active. Wait until it ends.") from None
    return fd


class SystemBus:
    def __init__(self):
        self.lock = take_lock()

    def list(self):
        return list(_mac_ports() if sys.platform == "darwin" else _linux_ports())

    def open(self, port):
        return SerialHandle(port.path)

    now = staticmethod(time.monotonic)
    sleep = staticmethod(time.sleep)
