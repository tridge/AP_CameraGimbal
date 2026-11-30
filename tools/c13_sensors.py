#!/usr/bin/env python3
"""Read C13 stock firmware sensors from a host on the camera LAN."""

import argparse
import ipaddress
import re
import socket
import subprocess
import sys
import time
from pathlib import Path


def checksum(body):
    return f"{sum(body) & 255:02X}".encode("ascii")


def read_sensor(host, opcode, digits):
    body = b"#TPUD2r" + opcode + b"00"
    # Stock replies count decoded bytes. Each byte occupies two ASCII hex digits.
    prefix = f"#TPDU{digits // 2:X}r".encode("ascii") + opcode
    pattern = prefix + rb"([0-9A-Fa-f]{%d})" % digits
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect((host, 5000))
        sock.send(body + checksum(body))
        deadline = time.monotonic() + 3
        while (remaining := deadline - time.monotonic()) > 0:
            sock.settimeout(remaining)
            packet = sock.recv(65535)
            match = re.fullmatch(pattern, packet[:-2])
            if match and packet[-2:].upper() == checksum(packet[:-2]):
                return int(match[1], 16)
    raise TimeoutError("no valid reply")


def thermal_snapshot(host, output):
    # Let GStreamer decode one complete thermal frame before creating the file.
    pipeline = [
        "gst-launch-1.0", "-q", "rtspsrc", f"location=rtsp://{host}:555/stream=2",
        "protocols=tcp", "!", "rtph265depay", "!", "h265parse", "!", "avdec_h265",
        "!", "videoconvert", "!", "pngenc", "snapshot=true", "!", "fdsink", "fd=1",
    ]
    png = subprocess.run(pipeline, check=True, stdout=subprocess.PIPE, timeout=15).stdout
    if not png.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError("decoder produced no PNG frame")
    output.write_bytes(png)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", type=ipaddress.IPv4Address, default="192.168.144.108")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("palette", help="read the thermal palette index")
    commands.add_parser("range", help="request a single laser distance measurement")
    thermal = commands.add_parser("thermal", help="save a thermal video frame as a PNG")
    thermal.add_argument("output", type=Path)
    args = parser.parse_args()
    host = str(args.host)
    try:
        if args.command == "thermal":
            thermal_snapshot(host, args.output)
        elif args.command == "palette":
            print(read_sensor(host, b"IMG", 2))
        else:
            distance_dm = read_sensor(host, b"SLR", 4)
            if distance_dm == 0:
                raise ValueError("no measurable distance (raw 0)")
            if not 50 <= distance_dm <= 10000:
                raise ValueError(f"reading outside rated 5–1000 m range (raw {distance_dm})")
            print(f"{distance_dm / 10:.1f} m")
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))


if __name__ == "__main__":
    main()
