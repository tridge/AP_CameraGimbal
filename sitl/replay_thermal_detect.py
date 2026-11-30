#!/usr/bin/env python3
"""Play a raw thermal recording through the SITL camera's detector and list what it reports.

Starts a gimbal simulator and camera-app with the recording as the thermal
sensor, enables detection and prints each DATA96 detection report. A GCS can
connect to the printed MAVLink TCP port at the same time.
"""
import argparse
import json
import math
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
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


def port(kind=None):
    """a port free for the given kind of socket, or for both when not given"""
    while True:
        with socket.socket(socket.AF_INET, kind or socket.SOCK_STREAM) as s:
            s.bind(('127.0.0.1', 0))
            number = s.getsockname()[1]
            if kind:
                return number
            try:
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as u:
                    u.bind(('127.0.0.1', number))
                return number
            except OSError:
                continue


def ready(path, process, timeout=30):
    deadline = time.monotonic() + timeout
    while not path.exists():
        if process.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f'{path.name} not ready')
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
    parser.add_argument('--output', type=Path, help='directory for logs and reports.json')
    args = parser.parse_args()
    if not 0.1 <= args.speed <= 4:
        parser.error('--speed must be between 0.1 and 4')
    synthetic = str(args.recording) in ('synthetic', 'synthetic:steady')
    if synthetic and (args.start or args.speed != 1 or args.ground is not None):
        parser.error('--start, --speed and --ground apply to a recording, not to a synthetic scene')
    from pymavlink import mavutil
    build = (args.build or REPO/('build/sitl' if args.backend == 'mt11' else 'build/zt30-sitl')).resolve()
    root = args.output or Path(tempfile.mkdtemp(prefix='thermal-detect-replay-'))
    root.mkdir(parents=True, exist_ok=True)
    for name in ('camera.ready', 'gimbal.ready', 'replay.done', 'replay.go', 'replay.error'):
        (root/name).unlink(missing_ok=True)
    settings = dict(enable='true', log='true')
    settings.update(item.split('=', 1) for item in args.set)
    config = root/'camera.ini'
    config.write_text('[mavlink]\nsystem_id=1\n[recording]\nautorecord=false\n[logging]\ndisarmed=true\n[detect]\n' +
                      ''.join(f'{k}={v}\n' for k, v in settings.items()))
    gp, mp = port(socket.SOCK_DGRAM), args.mavlink_port or port()
    env = dict(os.environ, CAMERA_APP_BACKEND=args.backend, CAMERA_APP_UART=f'udp://127.0.0.1:{gp}',
               CAMERA_APP_PORT=str(port()), CAMERA_APP_RTSP_PORT=str(port()), CAMERA_APP_RAW_THERMAL_PORT=str(port()),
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
               CAMERA_APP_SITL_REPLAY_ERROR=str(root/'replay.error'))
    env.pop('CAMERA_APP_SITL_TERRAIN', None)
    # the renderer needs the same modules as this script
    env.setdefault('CAMERA_GIMBAL_SITL_PYTHON', sys.executable)
    if args.ground is not None:
        env['CAMERA_APP_SITL_REPLAY_GROUND'] = str(args.ground)
    # A whole recording is played until the renderer says it has served the last frame and every
    # object has had time to be reported lost. The estimate from its length only bounds the wait.
    whole = not args.duration and not synthetic
    duration = args.duration or 30.0
    lost_s = float(settings.get('lost_ms', 3000)) / 1000 + 5
    if whole:
        import av
        with av.open(str(args.recording)) as container:
            # the camera's own recordings carry no duration: take it from the frames
            stream = container.streams.video[0]
            stamps = [p.pts for p in container.demux(stream) if p.pts is not None]
            length = float((max(stamps) - min(stamps)) * stream.time_base) if stamps else 0
        # Frames are served one per video request and never skipped, so a fast replay of a
        # high-rate recording takes as long as its frame count needs, at a video rate that may
        # be as low as one a second.
        duration = max(3 * max(length - args.start, 0) / args.speed, len(stamps) * 1.5) + lost_s + 60
    print(f'Artifacts: {root}\nMAVLink: tcp:127.0.0.1:{mp}\n{"Playing the whole recording" if whole else f"Running for {duration:.0f} s"}', flush=True)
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
            link = mavutil.mavlink_connection(f'tcp:127.0.0.1:{mp}', source_system=255, source_component=190)
            # connected and listening: the recording may start
            link.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_GCS,
                                    mavutil.mavlink.MAV_AUTOPILOT_INVALID, 0, 0, 0)
            time.sleep(1)
            (root/'replay.go').touch()
            began = time.monotonic()
            beat = 0
            ended = None
            while camera.poll() is None:
                now = time.monotonic()
                if now - beat >= 1:
                    beat = now
                    link.mav.heartbeat_send(mavutil.mavlink.MAV_TYPE_GCS,
                                            mavutil.mavlink.MAV_AUTOPILOT_INVALID, 0, 0, 0)
                message = link.recv_match(type='DATA96', blocking=True, timeout=.2)
                now = time.monotonic()
                report = decode(message) if message else None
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
