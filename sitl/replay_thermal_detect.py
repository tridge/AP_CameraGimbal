#!/usr/bin/env python3
"""Play a raw thermal recording through the SITL camera's detector and list what it reports.

Starts a gimbal simulator and camera-app with the recording as the thermal
sensor, enables detection and prints each DATA96 detection report. A GCS can
connect to the printed MAVLink TCP port at the same time.

With --gcs the camera's MAVLink is passed to a ground station over UDP, and
with --tlog the flight's telemetry log is played with it on the recording's
clock, so the ground station sees the vehicle and gimbal as they were:

    sitl/replay_thermal_detect.py flight_thermal.raw.mkv --tlog flight.tlog --gcs 127.0.0.1:14550 --hold
    mavproxy.py --master udp:127.0.0.1:14550 --map --console
"""
import argparse
import bisect
import json
import math
import os
from pathlib import Path
from queue import SimpleQueue
import socket
import struct
import subprocess
import sys
import tempfile
from threading import Thread
import time

os.environ['MAVLINK20'] = '1'
REPO = Path(__file__).resolve().parents[1]
DATA96_TYPE, DATA96_LEN = 68, 80
FIELDS = '<BBHHBxQIIiif5f6f'
NAMES = ('version', 'camera_device_id', 'type', 'flags', 'level', 'time_utc', 'time_boot_ms', 'object_id',
         'lat', 'lon', 'alt', 'h_acc', 'radius', 'vel_n', 'vel_e', 'heading')


def decode(message):
    """DATA96 detection payload as a dict, or None"""
    if message.type != DATA96_TYPE or message.len != DATA96_LEN:
        return None
    values = struct.unpack(FIELDS, bytes(message.data[:DATA96_LEN]))
    if values[0] != 1:
        return None
    report = dict(zip(NAMES, values))
    report['data'] = list(values[len(NAMES):])
    return report


taken = set()


def port(kind=None, count=1):
    """the first of count ports free for the given kind of socket, or for both when not given"""
    for _ in range(100):
        with socket.socket(socket.AF_INET, kind or socket.SOCK_STREAM) as s:
            s.bind(('', 0))
            number = s.getsockname()[1]
        wanted = set(range(number, number + count))
        if wanted & taken:
            continue
        try:
            for n in wanted:
                for k in ((kind,) if kind else (socket.SOCK_STREAM, socket.SOCK_DGRAM)):
                    with socket.socket(socket.AF_INET, k) as s:
                        s.bind(('', n))
            taken.update(wanted)
            return number
        except (OSError, OverflowError):
            continue
    raise RuntimeError('no free port found')


class Telemetry:
    """A flight's telemetry log, played on the clock of its recording.

    The autopilot's messages and the gimbal's attitude are passed on. Replies to
    the flight's ground station are not, and the camera's messages come from the
    camera being run.
    """
    # of other components: the camera's view and the gimbal's attitude, as they were in the flight
    POSE = {271, 285}
    GIMBAL_IDS = (154, 171, 172, 173, 174, 175)
    # commands, their replies, parameters, missions, logs, file transfer and time sync
    SKIP = {22, 39, 40, 44, 45, 47, 51, 73, 75, 76, 77, 110, 111, 118, 120, 284, 322, 324}

    def __init__(self, path, offset, positions, camera_component=None):
        from pymavlink import mavutil
        data = Path(path).read_bytes()
        packets, where, sources = [], {}, {}
        cameras, pose_sources = {}, set()
        recent = {}
        at = 0
        # where the log stops being one, if it does
        self.damaged = None
        while at + 16 <= len(data):
            stamp = int.from_bytes(data[at:at+8], 'big') * 1e-6
            start = at + 8
            if data[start] == 0xFD and start + 12 > len(data):
                break
            if data[start] == 0xFD:
                size = 12 + data[start+1] + (13 if data[start+2] & 1 else 0)
                system, component = data[start+5], data[start+6]
                msgid, body = int.from_bytes(data[start+7:start+10], 'little'), start + 10
            elif data[start] == 0xFE:
                size = 8 + data[start+1]
                system, component, msgid, body = data[start+3], data[start+4], data[start+5], start + 6
            elif at:
                self.damaged = at
                break
            else:
                raise SystemExit(f'{path} is not a telemetry log')
            if start + size > len(data):
                break  # the log ends part way through a packet
            at = start + size
            packet = data[start:at]
            if component == 1 and msgid == 33:
                end = body - start + packet[1]
                crc = mavutil.x25crc(packet[1:end])
                crc.accumulate(bytes([mavutil.mavlink.MAVLink_global_position_int_message.crc_extra]))
                if crc.crc != int.from_bytes(packet[end:end+2], 'little'):
                    continue
            seq = packet[4 if packet[0] == 0xfd else 2]
            key = system, component, seq
            # Copies from parallel links can arrive with other packets in between.
            previous = recent.get(key)
            if previous and previous[1] == packet and abs(stamp - previous[0]) < 0.25:
                continue
            recent[key] = stamp, packet
            camera = component
            if component in self.GIMBAL_IDS:
                camera = 100 + self.GIMBAL_IDS.index(component)
            if 100 <= camera <= 105:
                cameras.setdefault(system, set()).add(camera)
            if msgid in self.POSE:
                pose_sources.add((system, camera, msgid))
            if component == 1:
                sources[system] = sources.get(system, 0) + 1
                if msgid == 33 and data[start+1] >= 12:
                    # GLOBAL_POSITION_INT: latitude and longitude
                    key = system, data[body+4:body+12]
                    first, last = where.get(key, (stamp, stamp))
                    where[key] = min(first, stamp), max(last, stamp)
            if (component == 1 and msgid not in self.SKIP) or (component != 1 and msgid in self.POSE):
                packets.append((stamp, system, camera, packet))
        if not sources:
            raise SystemExit(f'{path} has no autopilot messages')
        self.system = max(sources, key=sources.get)
        # The camera recorded the position it had from the autopilot with each frame, and the
        # log has the same message as the ground station received it. A position the log has
        # more than once, as when parked, does not say which of them the frame had.
        found = {}
        for utc, lat, lon in positions:
            try:
                position = struct.pack('<ii', lat, lon)
            except struct.error:
                raise SystemExit(f'invalid lat_e7/lon_e7 in recording at UTC {utc}: expected int32 coordinates')
            for system in sources:
                stamps = where.get((system, position), ())
                if stamps and stamps[1] - stamps[0] < 0.25:
                    found.setdefault(system, {}).setdefault(stamps[0], stamps[0] - utc)
        best = None
        self.offset = offset
        for system, fixes in found.items():
            matches = sorted(fixes.values())
            middle = matches[len(matches) // 2]
            clock = middle if offset is None else offset
            agree = sum(abs(match - clock) < 1 for match in matches)
            if offset is None and (len(matches) < 10 or agree * 2 <= len(matches)):
                continue
            score = agree, len(matches)
            if best is None or score > best:
                best = score
                self.system = system
                self.offset = clock
        if self.offset is None:
            raise SystemExit(f'{path} does not have the positions of the recording; give --tlog-offset to use it')
        candidates = {camera for system, camera, _ in pose_sources if system == self.system and 100 <= camera <= 105}
        candidates = candidates or cameras.get(self.system) or {100}
        if camera_component is None and len(candidates) > 1:
            choices = ', '.join(map(str, sorted(candidates)))
            raise SystemExit(f'{path} has multiple cameras ({choices}); give --camera-component-id for the recording')
        self.camera = camera_component if camera_component is not None else next(iter(candidates))
        pose = {msgid for system, camera, msgid in pose_sources if system == self.system and camera in (1, self.camera)}
        self.gimbal = 285 in pose
        self.fov = 271 in pose
        packets = [(stamp - self.offset, packet) for stamp, system, camera, packet in packets
                   if system == self.system and camera in (1, self.camera)]
        packets.sort(key=lambda item: item[0])
        self.times = [item[0] for item in packets]
        self.packets = [item[1] for item in packets]
        self.next = 0

    def begin(self, utc):
        """play from this time"""
        self.next = bisect.bisect_left(self.times, utc)

    def due(self, utc):
        """packets not yet played, up to this time"""
        end = max(self.next, bisect.bisect_right(self.times, utc))
        packets = self.packets[self.next:end]
        self.next = end
        return packets


class Gcs:
    """UDP link to a ground station that listens on the given address"""
    def __init__(self, address, resequence=False):
        host, _, number = address.rpartition(':')
        if not number.isdigit() or not 0 < int(number) < 65536:
            raise ValueError('--gcs needs HOST:PORT')
        try:
            self.address = (socket.gethostbyname(host or '127.0.0.1'), int(number))
        except OSError:
            raise ValueError(f'--gcs host {host} is not known')
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.connect(self.address)
        self.local_host = self.socket.getsockname()[0]
        self.socket.setblocking(False)
        self.sequences = {} if resequence else None

    def _resequence(self, packet):
        from pymavlink.mavutil import x25crc
        seq = 4 if packet[0] == 0xfd else 2
        source = tuple(packet[seq+1:seq+3])
        number = self.sequences.get(source, packet[seq])
        signed = seq == 4 and packet[2] & 1
        if signed or number != packet[seq]:
            # The original signature authenticates the flight's header. The replay
            # emits its own unsigned sequence, including when the numbers coincide.
            packet = bytearray(packet[:-13] if signed else packet)
            # Apply the header changes to the CRC. The unchanged payload and
            # dialect-specific CRC extra contribute zero to the CRC difference.
            delta = x25crc()
            delta.crc = 0
            if signed:
                packet[2] &= ~1
                delta.accumulate(b'\x01\x00')  # signed bit changed, compat flags unchanged
            delta.accumulate(bytes([number ^ packet[seq]]) + bytes(len(packet) - seq - 2))
            packet[seq] = number
            crc = int.from_bytes(packet[-2:], 'little') ^ delta.crc
            packet[-2:] = crc.to_bytes(2, 'little')
        self.sequences[source] = (number + 1) % 256
        return packet

    def send(self, packet):
        if self.sequences is not None:
            packet = self._resequence(packet)
        try:
            self.socket.send(packet)
        except OSError:
            if self.sequences is not None:
                seq = 4 if packet[0] == 0xfd else 2
                self.sequences[tuple(packet[seq+1:seq+3])] = packet[seq]

    def receive(self):
        while True:
            try:
                packet = self.socket.recv(65535)
            except OSError:
                return
            yield packet


def replay_clock(path, speed):
    """Recording time now, UTC seconds, from the clock file the replay keeps; None before it starts."""
    try:
        now = time.monotonic()
        for line in reversed(path.read_text().splitlines()):
            utc, served, limit = map(float, line.split())
            if served <= now:
                return utc + min((now - served) * speed, limit)
    except (OSError, ValueError):
        return None
    return None


def first_frame(path, start, *, rgb, tlog, whole):
    """Of a recording: UTC seconds of the first frame played that has a time, frame count,
    length in seconds, and the (UTC, lat_e7, lon_e7) of the vehicle positions recorded with
    its frames. Short RGB-only runs stop at the first eligible UTC."""
    import av
    utc, positions = None, []
    with av.open(str(path)) as container:
        # the camera's own recordings carry no duration: take it from the frames
        stream = container.streams.video[0]
        stamps = []
        for packet in container.demux(stream):
            if packet.pts is None or not packet.size:
                continue
            stamps.append(packet.pts)
            if not tlog and (not rgb or utc):
                continue
            blob = bytes(packet.get_sidedata('matroska_block_additional'))
            if len(blob) <= 8 or int.from_bytes(blob[:8], 'big') != 0x41504347:
                raise SystemExit(f'{path} has no per-frame thermal metadata')
            meta = json.loads(blob[8:]).get('telemetry') or {}
            taken = (meta.get('utc_us') or 0) * 1e-6
            # as the replay finds its first frame
            if not utc and float((packet.pts - stamps[0]) * stream.time_base) >= start:
                utc = taken
                if utc and not whole and not tlog:
                    break
            position = meta.get('position') or {}
            if tlog and taken and 'lat_e7' in position and 'lon_e7' in position:
                positions.append((taken - (position.get('age_ms') or 0) * 1e-3, position['lat_e7'], position['lon_e7']))
        length = float((max(stamps) - min(stamps)) * stream.time_base) if stamps else 0
    return utc, len(stamps), length, positions


def ready(path, process, timeout=30):
    deadline = time.monotonic() + timeout
    while not path.exists():
        if process.poll() is not None or time.monotonic() > deadline:
            error = path.with_name('replay.error')
            raise RuntimeError(error.read_text().strip() if error.exists() else f'{path.name} not ready')
        time.sleep(.05)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recording', type=Path, help="recording, or 'synthetic' or 'synthetic:steady' for a test scene")
    parser.add_argument('--backend', choices=('mt11', 'zt30'), default='mt11')
    parser.add_argument('--build', type=Path, help='SITL build directory')
    parser.add_argument('--start', type=float, default=0, help='seconds into the recording')
    parser.add_argument('--duration', type=float, default=0, help='seconds to run; 0 for the whole recording')
    parser.add_argument('--speed', type=float, default=1,
                        help='playback speed, 0.1 to 4; frames are never skipped, so the camera\'s\n'
                             'video rate bounds how fast a recording can be played')
    parser.add_argument('--ground', type=float,
                        help='ground height to use, m AMSL (default: terrain data, else the take-off height)')
    parser.add_argument('--set', action='append', default=[], metavar='KEY=VALUE', help='[detect] setting')
    parser.add_argument('--mavlink-port', type=int, default=0, help='camera MAVLink TCP port for a GCS')
    parser.add_argument('--gcs', metavar='HOST:PORT', help='pass the MAVLink to a ground station listening on this UDP address;\n'
                             'the video addresses it is given are of this machine')
    parser.add_argument('--tlog', type=Path, help="the flight's telemetry log, played to --gcs with the recording")
    parser.add_argument('--tlog-offset', type=float,
                        help="seconds the log's clock is ahead of the recording's (default: from the positions in both)")
    parser.add_argument('--camera-component-id', type=int, choices=range(100, 106),
                        help='camera component that made the recording (required for ambiguous telemetry logs)')
    parser.add_argument('--hold', action='store_true', help='start the recording when Enter is pressed')
    parser.add_argument('--rgb', type=Path,
                        help="the flight's visible video with MISB KLV, shown on the visible stream in time with the recording")
    parser.add_argument('--output', type=Path, help='directory for logs and reports.json')
    args = parser.parse_args()
    if not 0.1 <= args.speed <= 4:
        parser.error('--speed must be between 0.1 and 4')
    synthetic = str(args.recording) in ('synthetic', 'synthetic:steady')
    if synthetic and (args.start or args.speed != 1 or args.ground is not None):
        parser.error('--start, --speed and --ground apply to a recording, not to a synthetic scene')
    if args.tlog and (synthetic or not args.gcs):
        parser.error('--tlog needs a recording and --gcs')
    if args.tlog_offset is not None and not args.tlog:
        parser.error('--tlog-offset needs --tlog')
    if args.rgb and synthetic:
        parser.error('--rgb needs a recording')
    for path in (args.tlog, args.rgb):
        if path and not path.is_file():
            parser.error(f'{path} is not a file')
    try:
        gcs = Gcs(args.gcs, resequence=bool(args.tlog)) if args.gcs else None
    except ValueError as error:
        parser.error(str(error))
    from pymavlink import mavutil
    build = (args.build or REPO/('build/sitl' if args.backend == 'mt11' else 'build/zt30-sitl')).resolve()
    root = args.output or Path(tempfile.mkdtemp(prefix='thermal-detect-replay-'))
    root.mkdir(parents=True, exist_ok=True)
    for name in ('camera.ready', 'gimbal.ready', 'replay.done', 'replay.go', 'replay.error', 'replay.clock'):
        (root/name).unlink(missing_ok=True)
    settings = dict(enable='true', log='true')
    settings.update(item.split('=', 1) for item in args.set)
    utc, positions = 0, []
    whole = not args.duration and not synthetic
    if whole or args.tlog or args.rgb:
        utc, frames, length, positions = first_frame(
            args.recording, args.start, rgb=args.rgb, tlog=args.tlog, whole=whole)
        if frames and args.start > length:
            parser.error(f'--start {args.start:g} s is past the last frame at {length:g} s')
    if args.rgb and not utc:
        raise SystemExit('the recording has no UTC time to place the visible video by')
    flight = Telemetry(args.tlog, args.tlog_offset, positions, args.camera_component_id) if args.tlog else None
    config = root/'camera.ini'
    config.write_text(f'[mavlink]\nsystem_id={flight.system if flight else 1}\n'
                      f'camera_component_id={flight.camera if flight else args.camera_component_id or 100}\n'
                      '[recording]\nautorecord=false\n[logging]\ndisarmed=true\n[detect]\n' +
                      ''.join(f'{k}={v}\n' for k, v in settings.items()))
    if args.mavlink_port:
        taken.add(args.mavlink_port)
    gp, mp, rp = port(socket.SOCK_DGRAM), args.mavlink_port or port(), port(count=2)
    env = dict(os.environ, CAMERA_APP_BACKEND=args.backend, CAMERA_APP_UART=f'udp://127.0.0.1:{gp}',
               CAMERA_APP_PORT=str(port()), CAMERA_APP_RTSP_PORT=str(rp), CAMERA_APP_RAW_THERMAL_PORT=str(port()),
               CAMERA_APP_MAVLINK_TCP_PORT=str(mp), CAMERA_APP_MAVLINK_UDP_PORT='0',
               CAMERA_APP_CONFIG=str(config), CAMERA_APP_READY_PATH=str(root/'camera.ready'),
               CAMERA_APP_RECORD_STATE=str(root/'recording.state'), CAMERA_APP_RECORD_ROOT=str(root/'record'),
               CAMERA_APP_CAPTURE_ROOT=str(root/'capture'), CAMERA_APP_LOG_ROOT=str(root/'logs'),
               CAMERA_APP_SITL_RENDERER=str(REPO/'sitl/terrain_video.py'),
               CAMERA_APP_SITL_VIDEO1=str(build/'rgb.h264'), CAMERA_APP_SITL_VIDEO2=str(build/'thermal.h264'),
               CAMERA_APP_SITL_THERMAL_REPLAY=str(args.recording) if synthetic else str(args.recording.resolve()),
               CAMERA_APP_SITL_REPLAY_START=str(args.start), CAMERA_APP_SITL_REPLAY_SPEED=str(args.speed),
               CAMERA_APP_SITL_REPLAY_DONE=str(root/'replay.done'),
               CAMERA_APP_SITL_REPLAY_GO=str(root/'replay.go'),
               CAMERA_APP_SITL_REPLAY_ERROR=str(root/'replay.error'),
               CAMERA_APP_SITL_REPLAY_CLOCK=str(root/'replay.clock'))
    env.pop('CAMERA_APP_SITL_TERRAIN', None)
    # the renderer needs the same modules as this script
    env.setdefault('CAMERA_GIMBAL_SITL_PYTHON', sys.executable)
    if args.ground is not None:
        env['CAMERA_APP_SITL_REPLAY_GROUND'] = str(args.ground)
    env.pop('CAMERA_APP_SITL_RGB_REPLAY', None)
    if args.rgb:
        env['CAMERA_APP_SITL_RGB_REPLAY'] = str(args.rgb.resolve())
    # A whole recording is played until the renderer says it has served the last frame and every
    # object has had time to be reported lost. The estimate from its length only bounds the wait.
    duration = args.duration or 30.0
    lost_s = float(settings.get('lost_ms', 3000)) / 1000 + 5
    if flight:
        if not utc:
            raise SystemExit('the recording has no UTC time to play the telemetry log by')
        flight.begin(utc)
        span = length - args.start
        if args.duration:
            span = min(span, args.duration * args.speed)
        if flight.next == len(flight.times) or flight.times[flight.next] > utc + span:
            raise SystemExit('the telemetry log is not of the time of the recording')
        print(f'Telemetry log: system {flight.system}, clock {flight.offset:+.3f} s from the recording')
        if flight.damaged is not None:
            print(f'The telemetry log is damaged at byte {flight.damaged}: what follows that is not played')
        if not flight.fov:
            print('The telemetry log has no camera field of view for the recording: no footprint will be replayed')
        if not flight.gimbal:
            print('The telemetry log has no gimbal attitude: the ground station will not be given one')
    if whole:
        # Frames are served one per video request and never skipped, so a fast replay of a
        # high-rate recording takes as long as its frame count needs, at a video rate that may
        # be as low as one a second.
        duration = max(3 * max(length - args.start, 0) / args.speed, frames * 1.5) + lost_s + 60
    run_time = 'Playing the whole recording' if whole else f'Running for {duration:.0f} s'
    print(f'Artifacts: {root}\nMAVLink: tcp:127.0.0.1:{mp}\n'
          f'Video: rtsp://127.0.0.1:{rp}/video1 and /video2\n{run_time}', flush=True)
    reports = []
    began = time.monotonic()
    ended = None
    camera = gimbal = None
    with (root/'camera.log').open('w') as clog, (root/'gimbal.log').open('w') as glog:
        try:
            gimbal = subprocess.Popen([sys.executable, str(REPO/'sitl/gimbal_sim.py'), '--backend', args.backend,
                                       '--port', str(gp), '--ready-file', str(root/'gimbal.ready')],
                                      stdout=glog, stderr=subprocess.STDOUT)
            ready(root/'gimbal.ready', gimbal)
            camera = subprocess.Popen([str(build/'camera-app')], env=env, stdout=clog, stderr=subprocess.STDOUT)
            ready(root/'camera.ready', camera)
            # The camera advertises the local address of this TCP connection.
            host = gcs.local_host if gcs else '127.0.0.1'
            link = mavutil.mavlink_connection(f'tcp:{host}:{mp}', source_system=255, source_component=190)
            # connected and listening: the recording may start
            link.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_GCS,
                                    mavutil.mavlink.MAV_AUTOPILOT_INVALID, 0, 0, 0)
            time.sleep(1)
            held = args.hold
            if held:
                print('Press Enter to start the recording', flush=True)
                entered = SimpleQueue()
                Thread(target=lambda: entered.put(sys.stdin.readline()), daemon=True).start()
            else:
                (root/'replay.go').touch()
            began = time.monotonic()
            beat = 0
            ended = None
            while camera.poll() is None:
                now = time.monotonic()
                if held and not entered.empty():
                    if not entered.get():
                        raise SystemExit('--hold needs Enter from standard input')
                    held = False
                    (root/'replay.go').touch()
                    began = now
                    print('Started', flush=True)
                if now - beat >= 1:
                    beat = now
                    link.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_GCS,
                                            mavutil.mavlink.MAV_AUTOPILOT_INVALID, 0, 0, 0)
                if gcs:
                    for packet in gcs.receive():
                        link.write(packet)
                    # the log follows the frames the camera has been given, however fast that is
                    clock = replay_clock(root/'replay.clock', args.speed) if flight else None
                    if clock is not None:
                        for packet in flight.due(clock):
                            gcs.send(packet)
                message = link.recv_match(type=None if gcs else 'DATA96', blocking=True, timeout=.02 if gcs else .2)
                now = time.monotonic()
                if held:
                    began = now
                # the camera's view and the gimbal's attitude come from the flight's log, not the simulation
                if gcs and message and message.get_type() != 'BAD_DATA' and not (
                        flight and message.get_type() in ('GIMBAL_DEVICE_ATTITUDE_STATUS', 'CAMERA_FOV_STATUS')):
                    gcs.send(message.get_msgbuf())
                report = decode(message) if message and message.get_type() == 'DATA96' else None
                if report:
                    report['received_s'] = round(now - began, 3)
                    reports.append(report)
                    flags = {0: 'update', 1: 'FIRST', 2: 'LOST'}.get(report['flags'], str(report['flags']))
                    print('%7.2f id %-3u %-6s %.7f %.7f alt %.1f peak %.1f gap %.2f' % (
                        report['received_s'], report['object_id'], flags, report['lat']*1e-7, report['lon']*1e-7,
                        report['alt'], report['data'][0], report['data'][1]), flush=True)
                if whole and ended is None and (root/'replay.done').exists():
                    ended = now
                if (root/'replay.error').exists() or now - began >= duration or (
                        ended is not None and now - ended >= lost_s):
                    break
        finally:
            # whether the camera was still running when the replay finished
            exited = camera.poll() if camera else None
            for process in (camera, gimbal):
                if process and process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(5)
                    except subprocess.TimeoutExpired:
                        process.kill()
    if exited is not None:
        raise SystemExit(f'camera-app exited early with status {exited}; see {root}/camera.log')
    if (root/'replay.error').exists():
        raise SystemExit('replay failed: ' + (root/'replay.error').read_text().strip())
    if (root/'replay.done').exists() and not int((root/'replay.done').read_text() or 0):
        raise SystemExit('the recording gave no frames to play')
    if whole and not (root/'replay.done').exists():
        raise SystemExit(f'the recording was not played to its end; see {root}/camera.log')
    clean = [{k: (None if isinstance(v, float) and math.isnan(v) else v) for k, v in r.items() if k != 'data'} |
             {'data': [None if math.isnan(v) else v for v in r['data']]} for r in reports]
    (root/'reports.json').write_text(json.dumps(clean, indent=1))
    objects = {r['object_id'] for r in reports}
    print(f'{len(reports)} reports, {len(objects)} objects; reports.json in {root}')


if __name__ == '__main__':
    main()
