#!/usr/bin/env python3
"""Exercise concurrent UDP/TCP-to-private-UART camera protocol bridging."""

import math
import os
import pty
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time


def crc16(data):
    crc = 0
    for value in data:
        crc ^= value << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def crc8(data):
    value = 0
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = ((value >> 1) ^ 0x8C) if value & 1 else value >> 1
    return value


def siyi(control, sequence, opcode, payload=b""):
    packet = struct.pack("<BBBHHB", 0x55, 0x66, control, len(payload), sequence, opcode) + payload
    return packet + struct.pack("<H", crc16(packet))


def private(control, sequence, source, destination, command, payload=b"", *, link=0x6B):
    header = bytearray(struct.pack("<BBBHBHBBBB", 0xAA, control, 3, len(payload), 0,
                                   sequence, source, destination, link, command))
    header[5] = crc8(header[:5])
    frame = bytes(header) + payload
    return frame + struct.pack("<H", crc16(frame))


def read_frames(master, count, timeout=2.0, encoders=False):
    data = bytearray()
    frames = []
    deadline = time.monotonic() + timeout
    while len(frames) < count and time.monotonic() < deadline:
        readable, _, _ = select.select([master], [], [], deadline - time.monotonic())
        if not readable:
            break
        data.extend(os.read(master, 4096))
        while len(data) >= 5:
            if data[0] != 0xAA:
                del data[0]
                continue
            total = 14 + struct.unpack_from("<H", data, 3)[0]
            if len(data) < total:
                break
            frame = bytes(data[:total])
            del data[:total]
            # the app's repeated joint encoder stream requests are only wanted at startup
            if encoders or not (frame[11] == 0x16 and frame[19:22] == b"\x25\x03\x06"):
                frames.append(frame)
    return frames


def read_siyi_frame(master, timeout=2.0):
    data = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        readable, _, _ = select.select([master], [], [], deadline - time.monotonic())
        if not readable:
            break
        data.extend(os.read(master, 4096))
        while len(data) >= 2 and data[:2] != b"\x55\x66":
            del data[0]
        if len(data) >= 10:
            total = 10 + struct.unpack_from("<H", data, 3)[0]
            if len(data) >= total:
                return bytes(data[:total])
    raise TimeoutError("SIYI UART reply")


def reserve_udp_port():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    return sock, port


class SiyiStream:
    """Read complete SIYI packets from a TCP byte stream."""

    def __init__(self, sock):
        self.sock = sock
        self.buffer = bytearray()

    def recv(self):
        deadline = time.monotonic() + self.sock.gettimeout()
        while True:
            if len(self.buffer) >= 10:
                assert self.buffer[:2] == b"\x55\x66"
                total = 10 + struct.unpack_from("<H", self.buffer, 3)[0]
                if len(self.buffer) >= total:
                    packet = bytes(self.buffer[:total])
                    del self.buffer[:total]
                    return packet
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise socket.timeout()
            self.sock.settimeout(remaining)
            self.buffer.extend(self.sock.recv(4096))


def check_vehicle_state(master, client, mav_port, config):
    """MAVLink vehicle state reaches the gimbal controller as SIYI 0x22 and 0x3e."""
    from test_mavlink_integration import mavutil

    link = mavutil.mavlink_connection(f"tcp:127.0.0.1:{mav_port}", source_system=1,
                                      source_component=1)

    def send_position(boot_ms, lat=-352823360, lon=1490066240):
        link.mav.global_position_int_send(boot_ms, lat, lon, 612340, 100000, 1234, -567, 89, 0)

    def heartbeat(connection):
        connection.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_QUADROTOR,
                                      mavutil.mavlink.MAV_AUTOPILOT_ARDUPILOTMEGA, 0, 0, 3)

    def state_frames(boot_ms, timeout=0.5, angles=(0.1, -0.2, 1.5), **coords):
        heartbeat(link)
        send_position(boot_ms, **coords)
        link.mav.attitude_send(boot_ms, *angles, 0.01, 0.02, 0.03)
        return read_state(timeout)

    def read_state(timeout):
        found = {}
        deadline = time.monotonic() + timeout
        while len(found) < 2 and time.monotonic() < deadline:
            for f in read_frames(master, 1, timeout=deadline - time.monotonic()):
                if f[11] == 0x16 and f[19] in (0x22, 0x3E):
                    found[f[19]] = f[20:-4]
        return found

    def check_interval(expected, connection=link):
        deadline = time.monotonic() + (0.2 if expected is None else 2)
        while time.monotonic() < deadline:
            msg = connection.recv_match(type="COMMAND_LONG", blocking=True, timeout=0.2)
            if (msg and msg.command == mavutil.mavlink.MAV_CMD_SET_MESSAGE_INTERVAL
                    and msg.param1 == mavutil.mavlink.MAVLINK_MSG_ID_ATTITUDE):
                assert msg.param2 == expected, msg
                return
        assert expected is None, "missing ATTITUDE interval request"

    try:
        read_frames(master, 20, timeout=0.1)
        assert set(state_frames(4000, timeout=0.2, lat=0, lon=0)) == {0x22}
        found = state_frames(4300)
        assert set(found) == {0x22, 0x3E}, found
        attitude = struct.unpack("<I6f", found[0x22])
        expected = (0.1, -0.2, 1.5, 0.01, 0.02, 0.03)
        assert all(abs(a - b) < 1e-6 for a, b in zip(attitude[1:], expected)), attitude
        position = struct.unpack("<I7i", found[0x3E])
        assert position[0] == attitude[0]
        assert position[1:] == (-352823360, 1490066240, 61234, 61234, 12340, -5670, 890), position
        check_interval(100000)
        link.mav.param_set_send(1, 100, b"MAV_GMB_STATE", 0, mavutil.mavlink.MAV_PARAM_TYPE_REAL32)
        assert link.recv_match(type="PARAM_VALUE", blocking=True, timeout=2).param_value == 0
        # A heartbeat on another connection must restore only the original link.
        other = mavutil.mavlink_connection(f"tcp:127.0.0.1:{mav_port}", source_system=1,
                                           source_component=1)
        try:
            heartbeat(other)
            check_interval(0)
            check_interval(None, other)
        finally:
            other.close()
        assert not state_frames(4700, timeout=0.3)
        check_interval(0)
        heartbeat(link)
        check_interval(0)
        heartbeat(link)
        check_interval(None)
        link.mav.param_set_send(1, 100, b"MAV_GMB_STATE", 1, mavutil.mavlink.MAV_PARAM_TYPE_REAL32)
        assert link.recv_match(type="PARAM_VALUE", blocking=True, timeout=2).param_value == 1
        assert set(state_frames(5700)) == {0x22, 0x3E}
        check_interval(100000)

        # A web save should take effect without restart. On a level aircraft a
        # nose-down base should supply negative pitch, with no roll or yaw.
        with open(config, "a", encoding="ascii") as ini:
            ini.write("\n[calibration]\nmount_pitch = -5.0\n")
        # PARAM_VALUE reads the file immediately. Wait for the live feed to change.
        boot_ms = 5700
        deadline = time.monotonic() + 2
        while True:
            boot_ms += 50
            level = state_frames(boot_ms, angles=(0, 0, 0))
            attitude = struct.unpack("<I6f", level[0x22])
            if attitude[2] != 0:
                break
            assert time.monotonic() < deadline, "mount was not reloaded"
        assert attitude[1] == attitude[3] == 0 and abs(attitude[2] - math.radians(-5)) < 1e-6, attitude

        # Non-commuting rotations. Reference: scipy Rotation.from_euler('xyz', aircraft)
        # * Rotation.from_euler('xyz', [1.23, -5, 2.75], degrees=True), inverse mount for rates.
        for name, value in [(b"CAL_G_ROLL", 1.23), (b"CAL_G_YAW", 2.75)]:
            link.mav.param_set_send(1, 100, name, value, mavutil.mavlink.MAV_PARAM_TYPE_REAL32)
            reply = link.recv_match(type="PARAM_VALUE", blocking=True, timeout=2)
            assert reply.param_id == name.decode() and abs(reply.param_value - value) < 1e-6, reply
        mounted = state_frames(boot_ms + 50)
        attitude = struct.unpack("<I6f", mounted[0x22])
        expected = (0.11368074, -0.29146275, 1.54057777, 0.01352106, 0.02011374, 0.02850646)
        assert all(abs(a - b) < 1e-6 for a, b in zip(attitude[1:], expected)), attitude
        assert mounted[0x3E][4:] == found[0x3E][4:]
        # later times follow on from the reload wait
        t0 = boot_ms + 50

        # Primary attitude with no fresh ATTITUDE: body rates of a steady turn at the yaw rate.
        time.sleep(0.4)
        read_frames(master, 20, timeout=0.1)
        roll = 0.5

        def primary(boot_ms, status, measured=0):
            link.mav.autopilot_state_for_gimbal_device_send(
                0, 0, boot_ms * 1000, [math.cos(roll / 2), math.sin(roll / 2), 0, 0],
                0, 0, 0, 0, 0, 0.2, status, 0, measured)

        primary(t0 + 750, 0, 0.2)
        send_position(t0 + 750)
        frames = read_state(0.2)
        assert set(frames) == {0x22}, frames
        attitude = struct.unpack("<I6f", frames[0x22])
        # Same mount, with a 0.2 rad/s rotation about earth down expressed in base axes.
        expected = (0.52355552, -0.09956519, 0.00016065, 0.01988015, 0.09949729, 0.17235158)
        assert all(abs(a - b) < 1e-5 for a, b in zip(attitude[1:], expected)), attitude

        # Recovery needs a new position. A trimmed zero yaw rate beats the command.
        good = (mavutil.mavlink.ESTIMATOR_ATTITUDE | mavutil.mavlink.ESTIMATOR_VELOCITY_HORIZ
                | mavutil.mavlink.ESTIMATOR_POS_HORIZ_ABS)
        primary(t0 + 1050, good)
        frames = read_state(0.2)
        assert set(frames) == {0x22}, frames
        assert struct.unpack("<I6f", frames[0x22])[4:] == (0, 0, 0)
        send_position(t0 + 1350)
        primary(t0 + 1350, good)
        assert set(read_state(0.5)) == {0x22, 0x3E}

        # ATTITUDE and a new position can take over after a bad primary stream stops.
        primary(t0 + 1650, 0)
        assert set(read_state(0.4)) == {0x22}
        assert set(state_frames(t0 + 2250, lon=0)) == {0x22, 0x3E}

        # The controller's replies to the app's own packets are not passed to a SIYI
        # client; one that feeds the state itself gets them.
        def reply_reaches_client(sequence, control=2):
            packet = siyi(control, sequence, 0x22, b"\x01")
            os.write(master, private(0x0a, sequence, 0x2e, 0x34, 0x16, packet))
            client.settimeout(0.3)
            try:
                while client.recv(2048) != packet:
                    pass
                return True
            except socket.timeout:
                return False
            finally:
                client.settimeout(1)

        assert reply_reaches_client(69, control=1)  # same opcode, no ACK bit
        assert not reply_reaches_client(70)
        # A relay reply is not input from the external UART.
        fed = siyi(1, 71, 0x22, bytes(28))
        os.write(master, private(0x0a, 71, 0x2e, 0x34, 0x3f, fed))
        assert set(state_frames(t0 + 2750)) == {0x22, 0x3E}
        # Take over while the app's 0x22 is still in flight.
        client.send(fed)
        deadline = time.monotonic() + 2
        while not any(f[12:-2] == fed for f in read_frames(master, 1, timeout=0.2)):
            assert time.monotonic() < deadline, "client vehicle state not passed on"
        assert reply_reaches_client(72)  # outstanding app ACK
        assert reply_reaches_client(73)  # client ACK
        read_frames(master, 20, timeout=0.1)
        assert not state_frames(t0 + 3250, timeout=0.3)  # the client owns the feed
    finally:
        link.close()


def check_lidar_telemetry(master, client, mav_port, record):
    from test_mavlink_integration import mavutil, command

    link = mavutil.mavlink_connection(f"tcp:127.0.0.1:{mav_port}", source_system=1,
                                      source_component=1)
    try:
        # Keep the autopilot disarmed while a SIYI client controls the laser.
        link.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_QUADROTOR,
                                mavutil.mavlink.MAV_AUTOPILOT_ARDUPILOTMEGA, 0, 0, 3)

        def set_laser(enabled):
            client.send(siyi(1, 60, 0x32, bytes([enabled])))
            client.send(siyi(1, 61, 0x16))
            while client.recv(2048)[7] != 0x16:
                pass

        set_laser(True)
        link.mav.attitude_send(1000, 0, 0, 0, 0, 0, 0)
        command(link, 100, mavutil.mavlink.MAV_CMD_REQUEST_CAMERA_INFORMATION)
        attitude = siyi(2, 62, 0x0d, bytes(12))
        sample = siyi(2, 63, 0x15, struct.pack("<H", 123))
        frame = private(0x0a, 63, 0x2e, 0x34, 0x16, sample)
        level = private(0x0a, 62, 0x2e, 0x34, 0x16, attitude)
        for _ in range(2):
            os.write(master, level)
            time.sleep(0.05)  # Establish a stationary pose in the attitude history.
        tilted = siyi(2, 64, 0x0d, struct.pack("<6h", 0, -300, 0, 0, 0, 0))
        os.write(master, frame + private(0x0a, 64, 0x2e, 0x34, 0x16, tilted))
        msg = link.recv_match(type="DISTANCE_SENSOR", blocking=True, timeout=2)
        assert msg and msg.current_distance == 1230 and list(msg.quaternion) == [1, 0, 0, 0], msg

        # Block recording startup in the same MCU read as the next range sample.
        poll = siyi(1, 65, 0x15)
        client.send(poll)
        assert any(f[12:-2] == poll for f in read_frames(master, 20, timeout=0.1))
        os.mkfifo(record)
        toggle = private(0x0a, 64, 0x2e, 0x34, 0x0a, b"\x02")
        os.write(master, frame + toggle)
        try:
            reply = client.recv(2048)
            while reply[7] != 0x15:
                reply = client.recv(2048)
            assert reply == siyi(2, 65, 0x15, struct.pack("<H", 123))
            time.sleep(0.4)
        finally:
            with os.fdopen(os.open(record, os.O_RDONLY | os.O_NONBLOCK), "rb") as fifo:
                assert select.select([fifo], [], [], 2)[0] and fifo.read()
        assert link.recv_match(type="DISTANCE_SENSOR", blocking=True, timeout=0.3) is None
        os.write(master, toggle)

        # An off command between the app's first on command and its retries wins.
        read_frames(master, 20, timeout=0.1)
        link.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_QUADROTOR,
                                mavutil.mavlink.MAV_AUTOPILOT_ARDUPILOTMEGA,
                                mavutil.mavlink.MAV_MODE_FLAG_SAFETY_ARMED, 0, 3)
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            frames = read_frames(master, 1, timeout=deadline - time.monotonic())
            if any(f[11] == 0x16 and f[19:21] == b"\x32\x01" for f in frames):
                break
        else:
            raise AssertionError("missing app laser-on command")
        set_laser(False)
        frames = read_frames(master, 20, timeout=0.25)
        states = [f[20] for f in frames if f[11] == 0x16 and f[19] == 0x32]
        assert 0 in states and 1 not in states[states.index(0):], states
        os.write(master, frame)
        assert link.recv_match(type="DISTANCE_SENSOR", blocking=True, timeout=0.3) is None
    finally:
        link.close()


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_integration.py CAMERA_APP_HOST")
    from test_mavlink_integration import reserve_tcp_udp_port

    master, slave = pty.openpty()
    slave_path = os.ttyname(slave)
    external_master, external_slave = pty.openpty()
    external_slave_path = os.ttyname(external_slave)
    blocker, port = reserve_udp_port()
    with tempfile.TemporaryDirectory() as directory:
        captured_stderr = ""
        ready = os.path.join(directory, "ready")
        record = os.path.join(directory, "recording")
        config = os.path.join(directory, "camera.ini")
        with open(config, "w", encoding="ascii") as config_file:
            config_file.write(
                "[general]\n"
                "timezone = UTC\n"
                "[capture]\n"
                "photo_scope = thermal\n"
                "[uart]\n"
                "protocol = siyi\n")
        env = os.environ.copy()
        env["CAMERA_APP_READY_PATH"] = ready
        env["CAMERA_APP_RECORD_STATE"] = record
        env["CAMERA_APP_TEST_SETTIME_FAILURE"] = "1"
        mav_port = reserve_tcp_udp_port()
        env["CAMERA_APP_MAVLINK_TCP_PORT"] = str(mav_port)
        env["CAMERA_APP_MAVLINK_UDP_PORT"] = "0"
        env["CAMERA_APP_EXTERNAL_UART"] = external_slave_path
        process = subprocess.Popen(
            [sys.argv[1], "--uart", slave_path, "--port", str(port),
             "--config", config],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            time.sleep(0.25)
            assert process.poll() is None
            assert not os.path.exists(ready)
            blocker.close()
            deadline = time.monotonic() + 3
            while not os.path.exists(ready) and process.poll() is None and time.monotonic() < deadline:
                time.sleep(0.01)
            assert os.path.exists(ready), process.stderr.read()
            serial_settings = termios.tcgetattr(external_slave)
            assert serial_settings[4] == termios.B230400
            assert serial_settings[5] == termios.B230400
            control = serial_settings[2]
            assert control & termios.CSIZE == termios.CS8
            assert not control & termios.PARENB
            assert not control & termios.CSTOPB
            startup = read_frames(master, 11, encoders=True)
            # the joint encoder stream is requested at 50 Hz
            encoders = [frame for frame in startup if frame[11] == 0x16 and frame[19] == 0x25]
            assert [bytes(frame[20:22]) for frame in encoders] == [b"\x03\x06"]
            startup = [frame for frame in startup if frame not in encoders]
            # A restarted camera must cancel a private rate left on the MCU.
            stops = [f for f in startup if f[10:12] == bytes([0x11, 0x9a])]
            assert [f[12:-2] for f in stops] == [bytes(2), bytes(2)]
            startup = [f for f in startup if f not in stops]
            # LIDAR_ENABLE defaults to when armed: the laser is turned off, three times in case a frame is lost
            laser = [frame for frame in startup if frame[11] == 0x16 and frame[19] == 0x32]
            assert [frame[20] for frame in laser] == [0, 0, 0]
            assert all(frame[14] == 1 for frame in laser)  # Verified MT11 laser command requests an ACK.
            startup = [frame for frame in startup if frame not in laser]
            assert len(startup) == 5
            assert [(frame[1], frame[11]) for frame in startup] == [
                (0x09, 0x13), (0x09, 0x17), (0x09, 0xC7), (0x09, 0x62), (0x08, 0x0D)]

            os.write(external_master, siyi(1, 38, 0x16))
            serial_reply = read_siyi_frame(external_master)
            assert serial_reply[7] == 0x16 and serial_reply[8:10] == b"\x0a\x00"
            os.close(external_master)
            external_master = -1

            # Losing the optional UART must not take down the network service.
            tcp1 = socket.create_connection(("127.0.0.1", port), timeout=1)
            tcp2 = socket.create_connection(("127.0.0.1", port), timeout=1)
            stream1 = SiyiStream(tcp1)
            stream2 = SiyiStream(tcp2)

            tcp1.sendall(siyi(1, 39, 0x00, b"\x00"))
            assert read_frames(master, 1, timeout=0.1) == []

            fragmented = siyi(1, 40, 0x16)
            tcp1.sendall(fragmented[:5])
            tcp1.settimeout(0.05)
            try:
                tcp1.recv(1)
                raise AssertionError("partial TCP request produced a reply")
            except socket.timeout:
                pass
            tcp1.settimeout(1)
            tcp1.sendall(fragmented[5:])
            range_reply = stream1.recv()
            assert range_reply[7] == 0x16 and range_reply[8:10] == b"\x0a\x00"

            tcp2.sendall(siyi(1, 41, 0x16) + siyi(1, 42, 0x18))
            replies = [stream2.recv(), stream2.recv()]
            assert [reply[7] for reply in replies] == [0x16, 0x18]

            request1 = siyi(1, 43, 0x0D)
            request2 = siyi(1, 44, 0x0D)
            tcp1.sendall(request1)
            tunneled = read_frames(master, 1)
            assert len(tunneled) == 1 and tunneled[0][12:-2] == request1
            tcp2.sendall(request2)
            tunneled = read_frames(master, 1)
            assert len(tunneled) == 1 and tunneled[0][12:-2] == request2

            reply1 = siyi(2, 140, 0x0D,
                          struct.pack("<hhhhhh", -100, -300, 0, 0, 0, 0))
            reply2 = siyi(2, 141, 0x0D,
                          struct.pack("<hhhhhh", -200, -400, 0, 0, 0, 0))
            os.write(master, private(0x0A, 50, 0x2E, 0x34, 0x16, reply1))
            os.write(master, private(0x0A, 51, 0x2E, 0x34, 0x16, reply2))
            assert stream1.recv() == reply1
            assert stream2.recv() == reply2

            for client, sequence in ((tcp1, 45), (tcp2, 46), (tcp1, 47), (tcp1, 48)):
                poll = siyi(1, sequence, 0x15)
                client.sendall(poll)
                assert read_frames(master, 1)[0][12:-2] == poll
            distance = struct.pack("<H", 123)
            sample = siyi(2, 142, 0x15, distance)
            os.write(master, private(0x0A, 52, 0x2E, 0x34, 0x16, sample))
            assert stream1.recv() == siyi(2, 48, 0x15, distance)
            assert stream2.recv() == siyi(2, 46, 0x15, distance)
            # No pending client owns a second sample or an app laser-state reply.
            state = siyi(2, 143, 0x32, b"\x01")
            os.write(master, private(0x0A, 53, 0x2E, 0x34, 0x16, sample) +
                     private(0x0A, 54, 0x2E, 0x34, 0x16, state))
            assert not stream1.buffer and not stream2.buffer
            assert not select.select([tcp1, tcp2], [], [], 0.1)[0]

            def stream_rate(rate):
                request = siyi(1, 49, 0x25, bytes([2, rate]))
                tcp1.sendall(request)
                assert read_frames(master, 1)[0][12:-2] == request

            stream_rate(1)
            poll = siyi(1, 50, 0x15)
            tcp2.sendall(poll)
            assert read_frames(master, 1)[0][12:-2] == poll
            frame = private(0x0A, 55, 0x2E, 0x34, 0x16, sample)
            os.write(master, frame + frame)
            assert stream1.recv() == sample and stream1.recv() == sample
            assert stream2.recv() == siyi(2, 50, 0x15, distance)
            tcp1.sendall(poll)
            assert read_frames(master, 1)[0][12:-2] == poll
            os.write(master, frame)
            assert stream1.recv() == siyi(2, 50, 0x15, distance)
            stream_rate(0)
            os.write(master, frame)
            assert not stream1.buffer and not stream2.buffer
            assert not select.select([tcp1, tcp2], [], [], 0.1)[0]

            # Joint encoder frames of the app's stream only reach clients with
            # a pending read or their own stream request; the reply to the
            # app's stream request reaches none.
            angles = struct.pack("<3h", 12, -345, 6)
            sample = siyi(2, 144, 0x26, angles)
            joints = private(0x0A, 56, 0x2E, 0x34, 0x16, sample)
            os.write(master, joints + private(0x0A, 57, 0x2E, 0x34, 0x16, siyi(2, 145, 0x25, b"\x03")))
            assert not select.select([tcp1, tcp2], [], [], 0.1)[0]
            poll = siyi(1, 51, 0x26)
            tcp2.sendall(poll)
            assert read_frames(master, 1)[0][12:-2] == poll
            os.write(master, joints + joints)
            assert stream2.recv() == siyi(2, 51, 0x26, angles)
            assert not stream1.buffer and not stream2.buffer
            assert not select.select([tcp1, tcp2], [], [], 0.1)[0]
            # overlapping reads from one client are all answered
            poll2 = siyi(1, 52, 0x26)
            tcp2.sendall(poll + poll2)
            polls = read_frames(master, 2)
            assert [frame[12:-2] for frame in polls] == [poll, poll2]
            os.write(master, joints)
            assert [stream2.recv(), stream2.recv()] == [siyi(2, 51, 0x26, angles), siyi(2, 52, 0x26, angles)]
            # a stream request is answered by the app, not sent to the gimbal
            tcp1.sendall(siyi(1, 52, 0x25, bytes([3, 5])))
            reply = stream1.recv()
            assert reply[7] == 0x25 and reply[8:-2] == b"\x03", reply.hex()
            tcp2.sendall(poll)
            assert read_frames(master, 1)[0][12:-2] == poll
            os.write(master, joints + joints)
            assert stream1.recv() == sample and stream1.recv() == sample
            assert stream2.recv() == siyi(2, 51, 0x26, angles)
            assert not select.select([tcp2], [], [], 0.1)[0]
            tcp1.sendall(siyi(1, 53, 0x25, bytes([3, 0])))
            assert stream1.recv()[7] == 0x25
            os.write(master, joints)
            assert not stream1.buffer and not stream2.buffer
            assert not select.select([tcp1, tcp2], [], [], 0.1)[0]
            # Only the UDP socket renewing the lease should keep receiving.
            def subscribe(sock, rate):
                sock.send(siyi(1, 58, 0x25, bytes([3, rate])))
                assert sock.recv(2048)[7] == 0x25

            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as idle, \
                    socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as active:
                for sock in (idle, active):
                    sock.settimeout(1)
                    sock.connect(("127.0.0.1", port))
                    subscribe(sock, 6)
                os.write(master, joints)
                assert idle.recv(2048) == active.recv(2048) == sample
                time.sleep(1.75)
                subscribe(active, 6)
                time.sleep(1.75)
                os.write(master, joints)
                assert active.recv(2048) == sample
                assert not select.select([idle], [], [], 0.1)[0]
                subscribe(active, 0)
                os.write(master, joints)
                assert not select.select([idle, active], [], [], 0.1)[0]

            # fast client reads do not hide a stopped stream; a check runs every 2s
            requests = 0
            deadline = time.monotonic() + 4.2
            while time.monotonic() < deadline:
                tcp2.sendall(poll)
                frames = read_frames(master, 1, encoders=True)
                if not any(frame[12:-2] == poll for frame in frames):
                    frames += read_frames(master, 1, encoders=True)
                assert any(frame[12:-2] == poll for frame in frames)
                requests += sum(frame[19:22] == b"\x25\x03\x06" for frame in frames)
                os.write(master, joints)
                assert stream2.recv() == siyi(2, 51, 0x26, angles)
                time.sleep(0.02)
            assert requests, "stopped encoder stream not requested again"
            # a client which resets before its reply is sent does not crash the app
            for request in (siyi(1, 54, 0x25, bytes([3, 0])), siyi(1, 55, 0x16)):
                lost = socket.create_connection(("127.0.0.1", port), timeout=1)
                lost.sendall(siyi(1, 56, 0x16))
                assert SiyiStream(lost).recv()[7] == 0x16
                process.send_signal(signal.SIGSTOP)
                try:
                    os.waitpid(process.pid, os.WUNTRACED)
                    lost.sendall(request)
                    lost.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    lost.close()
                finally:
                    process.send_signal(signal.SIGCONT)
                tcp1.sendall(siyi(1, 57, 0x16))
                assert stream1.recv()[7] == 0x16
            tcp1.close()
            tcp2.close()

            client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            client.settimeout(1)
            client.connect(("127.0.0.1", port))
            client.send(siyi(1, 6, 0x04,
                             struct.pack("<BHH", 1, 960, 540)))
            autofocus_reply = client.recv(2048)
            assert autofocus_reply[7] == 0x04
            assert struct.unpack_from("<H", autofocus_reply, 3)[0] == 1
            assert autofocus_reply[8] == 1
            client.send(siyi(1, 37, 0x06, struct.pack("<b", -1)))
            focus_reply = client.recv(2048)
            assert focus_reply[7] == 0x06 and focus_reply[8] == 1
            client.send(siyi(1, 38, 0x06, struct.pack("<b", 0)))
            focus_reply = client.recv(2048)
            assert focus_reply[7] == 0x06 and focus_reply[8] == 1
            request = siyi(1, 7, 0x0D)
            client.send(request)
            tunneled = read_frames(master, 1)
            assert len(tunneled) == 1 and tunneled[0][11] == 0x16
            assert tunneled[0][12:-2] == request

            attitude = struct.pack("<hhhhhh", -100, -300, 0, 0, 0, 0)
            reply = siyi(2, 100, 0x0D, attitude)
            os.write(master, private(0x0A, 50, 0x2E, 0x34, 0x16, reply))
            assert client.recv(2048) == reply

            target_request = siyi(1, 51, 0x17)
            client.send(target_request)
            tunneled = read_frames(master, 1)
            assert len(tunneled) == 1 and tunneled[0][12:-2] == target_request
            target_reply = siyi(
                2, 101, 0x17, struct.pack("<ii", 1491234567, -351234567))
            os.write(master, private(
                0x0A, 52, 0x2E, 0x34, 0x16, target_reply))
            assert client.recv(2048) == target_reply

            client.send(siyi(1, 8, 0x0C, b"\x02"))
            feedback = client.recv(2048)
            assert feedback[7] == 0x0B and feedback[8] == 5
            deadline = time.monotonic() + 1
            while not os.path.exists(record) and time.monotonic() < deadline:
                time.sleep(0.01)
            assert os.path.exists(record)
            client.send(siyi(1, 9, 0x0A))
            status_reply = client.recv(2048)
            assert status_reply[7] == 0x0A and status_reply[11] == 1
            client.send(siyi(1, 10, 0x0C, b"\x02"))
            feedback = client.recv(2048)
            assert feedback[7] == 0x0B and feedback[8] == 6
            time.sleep(0.05)
            assert not os.path.exists(record)
            client.send(siyi(1, 11, 0x0A))
            status_reply = client.recv(2048)
            assert status_reply[7] == 0x0A and status_reply[11] == 0
            client.send(siyi(1, 45, 0x0B))
            feedback = client.recv(2048)
            assert feedback[7] == 0x0B and feedback[8] == 6
            client.send(siyi(1, 46, 0x0C, b"\x01"))
            feedback = client.recv(2048)
            assert feedback[7] == 0x0B and feedback[8] == 3
            client.send(siyi(1, 47, 0x0A))
            status_reply = client.recv(2048)
            assert status_reply[7] == 0x0A and status_reply[9] == 0
            client.send(siyi(1, 48, 0x0C, b"\x01"))
            feedback = client.recv(2048)
            assert feedback[7] == 0x0B and feedback[8] == 3
            client.send(siyi(1, 13, 0x30, struct.pack("<Q", 1_700_000_000_123_456)))
            settime_reply = client.recv(2048)
            assert settime_reply[7] == 0x30 and settime_reply[8] == 0
            client.send(siyi(1, 15, 0x10))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x10 and slots_reply[8:10] == b"\x01\x02"
            client.send(siyi(1, 49, 0x11, b"\x02\x00"))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x11 and slots_reply[8:10] == b"\x02\x00"
            client.send(siyi(1, 50, 0x10))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x10 and slots_reply[8:10] == b"\x02\x00"
            client.send(siyi(1, 21, 0x11, b"\x00\x02"))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x11 and slots_reply[8:10] == b"\x00\x02"
            client.send(siyi(1, 22, 0x10))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x10 and slots_reply[8:10] == b"\x00\x02"
            client.send(siyi(1, 23, 0x11, b"\x01\x02"))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x11 and slots_reply[8:10] == b"\x01\x02"
            client.send(siyi(1, 24, 0x11, b"\x03"))
            mode_reply = client.recv(2048)
            assert mode_reply[7] == 0x11 and mode_reply[8] == 3
            client.send(siyi(1, 26, 0x0F, b"\x01\x00"))
            zoom_reply = client.recv(2048)
            assert zoom_reply[7] == 0x0F and zoom_reply[8] == 1
            client.send(siyi(1, 27, 0x10))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x10 and slots_reply[8:10] == b"\x01\x02"
            client.send(siyi(1, 25, 0x11, b"\x05"))
            mode_reply = client.recv(2048)
            assert mode_reply[7] == 0x11 and mode_reply[8] == 5
            client.send(siyi(1, 16, 0x16))
            range_reply = client.recv(2048)
            assert range_reply[7] == 0x16 and range_reply[8:10] == b"\x0a\x00"
            client.send(siyi(1, 17, 0x0F, b"\x02\x05"))
            zoom_reply = client.recv(2048)
            assert zoom_reply[7] == 0x0F and zoom_reply[8] == 1
            client.send(siyi(1, 28, 0x10))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x10 and slots_reply[8:10] == b"\x01\x02"
            client.send(siyi(1, 18, 0x18))
            zoom_reply = client.recv(2048)
            assert zoom_reply[7] == 0x18 and zoom_reply[8:10] == b"\x02\x05"
            client.send(siyi(1, 19, 0x0F, b"\x03\x00"))
            assert client.recv(2048)[8] == 1
            client.send(siyi(1, 29, 0x0F, b"\x04\x00"))
            assert client.recv(2048)[8] == 1
            client.send(siyi(1, 30, 0x10))
            slots_reply = client.recv(2048)
            assert slots_reply[7] == 0x10 and slots_reply[8:10] == b"\x00\x02"
            client.send(siyi(1, 20, 0x0F, b"\x01\x00"))
            assert client.recv(2048)[8] == 1
            client.send(siyi(1, 31, 0x0C, b"\x00"))
            capture_reply = client.recv(2048)
            assert capture_reply[7] == 0x0B and capture_reply[8] == 0
            thermal = siyi(1, 14, 0x14, b"\x01")
            client.send(thermal)
            thermal_reply = client.recv(2048)
            assert thermal_reply[7] == 0x14
            assert thermal_reply[8:20] == struct.pack(
                "<HHHHHH", 4200, 1200, 100, 200, 10, 20)
            client.send(siyi(1, 32, 0x37))
            gain_reply = client.recv(2048)
            assert gain_reply[7] == 0x37 and gain_reply[8] == 1
            client.send(siyi(1, 52, 0x1A))
            palette_reply = client.recv(2048)
            assert palette_reply[7] == 0x1A and palette_reply[8] == 0
            client.send(siyi(1, 53, 0x1B, b"\x03"))
            palette_reply = client.recv(2048)
            assert palette_reply[7] == 0x1B and palette_reply[8] == 3
            client.send(siyi(1, 54, 0x1A))
            palette_reply = client.recv(2048)
            assert palette_reply[7] == 0x1A and palette_reply[8] == 3
            client.send(siyi(1, 33, 0x38, b"\x00"))
            client.send(siyi(1, 34, 0x37))
            gain_reply = client.recv(2048)
            assert gain_reply[7] == 0x37 and gain_reply[8] == 0
            client.send(siyi(1, 35, 0x38, b"\x01"))
            client.send(siyi(1, 36, 0x37))
            gain_reply = client.recv(2048)
            assert gain_reply[7] == 0x37 and gain_reply[8] == 1
            unknown = siyi(1, 12, 0x7F, b"\xde\xad")
            client.send(unknown)
            tunneled = read_frames(master, 1)
            assert len(tunneled) == 1 and tunneled[0][12:-2] == unknown
            check_lidar_telemetry(master, client, mav_port, record)
            check_vehicle_state(master, client, mav_port, config)
            client.close()
        finally:
            blocker.close()
            process.send_signal(signal.SIGTERM)
            stdout, stderr = process.communicate(timeout=3)
            captured_stderr = stderr
            if process.returncode != 0:
                raise AssertionError(f"camera-app exited {process.returncode}\n{stdout}\n{stderr}")
            os.close(master)
            os.close(slave)
            if external_master >= 0:
                os.close(external_master)
            os.close(external_slave)
        assert ("unknown SIYI command opcode=0x7f control=0x01 sequence=12 "
                "payload_length=2 payload=dead" in captured_stderr)
        assert "timezone=UTC photo_scope=thermal" in captured_stderr
        assert "thermal full-frame temperature not supported" not in captured_stderr
        assert "still capture not supported" not in captured_stderr
        assert captured_stderr.count("HDR not supported") == 1
        assert "thermal range reporting active" in captured_stderr
        assert "E5739 optical zoom movement not supported" not in captured_stderr
        assert "system time setting failed for SIYI opcode=0x30" in captured_stderr
        assert "SIYI UART disabled after I/O failure" in captured_stderr
        assert captured_stderr.startswith("[")
    print("PASS UDP/TCP/UART integration, client routing and camera control")


if __name__ == "__main__":
    main()
