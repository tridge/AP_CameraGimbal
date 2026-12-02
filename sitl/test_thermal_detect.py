#!/usr/bin/env python3
"""Thermal detection end to end in SITL: a synthetic hot target in, DATA96 reports out."""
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
import threading
import time

os.environ['MAVLINK20'] = '1'
REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO/'sitl'))
from replay_thermal_detect import decode, port, ready  # noqa: E402
from thermal_replay import SyntheticReplay as S  # noqa: E402


def expected_position(second=False):
    """ground point of the target pixel: camera looking straight down, image top to the north"""
    h = math.tan(math.radians(S.HFOV/2))
    pixel = S.PIXEL2 if second else S.PIXEL
    east = ((pixel[0]+.5)/640*2-1)*h*(S.ALT-S.GROUND)
    north = -((pixel[1]+.5)/512*2-1)*h*512/640*(S.ALT-S.GROUND) + (200 if second else 0)
    lat = S.LAT*1e-7 + north/111319.5
    return lat, S.LON*1e-7 + east/(111319.5*math.cos(math.radians(lat)))


def distance(report, position):
    north = (report['lat']*1e-7-position[0])*111319.5
    east = (report['lon']*1e-7-position[1])*111319.5*math.cos(math.radians(position[0]))
    return math.hypot(north, east)


class Camera:
    def __init__(self, backend, build, root, detect, scene='synthetic'):
        from pymavlink import mavutil
        self.M = mavutil.mavlink
        self.root = root
        root.mkdir(parents=True, exist_ok=True)
        for name in ('camera.ready', 'gimbal.ready', 'replay.go'):
            (root/name).unlink(missing_ok=True)
        self.config = root/'camera.ini'
        self.config.write_text('[mavlink]\nsystem_id=1\n[recording]\nautorecord=false\n[logging]\ndisarmed=true\n' + detect)
        gp, mp, self.thermal_port = port(socket.SOCK_DGRAM), port(), port()
        env = dict(os.environ, CAMERA_APP_BACKEND=backend, CAMERA_APP_UART=f'udp://127.0.0.1:{gp}',
                   CAMERA_APP_PORT=str(port()), CAMERA_APP_RTSP_PORT=str(port(count=2)),
                   CAMERA_APP_RAW_THERMAL_PORT=str(self.thermal_port),
                   CAMERA_APP_MAVLINK_TCP_PORT=str(mp), CAMERA_APP_MAVLINK_UDP_PORT='0',
                   CAMERA_APP_CONFIG=str(self.config), CAMERA_APP_READY_PATH=str(root/'camera.ready'),
                   CAMERA_APP_RECORD_STATE=str(root/'recording.state'), CAMERA_APP_RECORD_ROOT=str(root/'record'),
                   CAMERA_APP_CAPTURE_ROOT=str(root/'capture'), CAMERA_APP_LOG_ROOT=str(root/'logs'),
                   CAMERA_APP_SITL_RENDERER=str(REPO/'sitl/terrain_video.py'),
                   CAMERA_APP_SITL_VIDEO1=str(build/'rgb.h264'), CAMERA_APP_SITL_VIDEO2=str(build/'thermal.h264'),
                   CAMERA_APP_SITL_THERMAL_REPLAY=scene, CAMERA_APP_SITL_REPLAY_GO=str(root/'replay.go'))
        env.pop('CAMERA_APP_SITL_TERRAIN', None)
        self.logs = [(root/'gimbal.log').open('w'), (root/'camera.log').open('w')]
        self.gimbal = subprocess.Popen([sys.executable, str(REPO/'sitl/gimbal_sim.py'), '--backend', backend,
                                        '--port', str(gp), '--ready-file', str(root/'gimbal.ready')],
                                       stdout=self.logs[0], stderr=subprocess.STDOUT)
        self.camera = None
        try:
            ready(root/'gimbal.ready', self.gimbal)
            self.camera = subprocess.Popen([str(build/'camera-app')], env=env, stdout=self.logs[1], stderr=subprocess.STDOUT)
            ready(root/'camera.ready', self.camera)
            self.link = mavutil.mavlink_connection(f'tcp:127.0.0.1:{mp}', source_system=255, source_component=190)
            self.began = time.monotonic()
            self.beat = 0
            # the scene starts once this link is listening
            self.poll(timeout=1)
            (root/'replay.go').touch()
        except Exception:
            self.close()
            raise

    def poll(self, kind='DATA96', timeout=.2):
        now = time.monotonic()
        if now-self.beat >= 1:
            self.beat = now
            self.link.mav.heartbeat_send(self.M.MAV_TYPE_GCS, self.M.MAV_AUTOPILOT_INVALID, 0, 0, 0)
        return self.link.recv_match(type=kind, blocking=True, timeout=timeout)

    def reports(self, seconds):
        """detection reports received over the next seconds, with receive times"""
        found, deadline = [], time.monotonic()+seconds
        while time.monotonic() < deadline:
            message = self.poll()
            report = decode(message) if message else None
            if report:
                report['at'] = time.monotonic()-self.began
                found.append(report)
        return found

    def watch_stream(self):
        """collect the detections in the raw thermal stream's frame metadata, by sequence number"""
        self.streamed = {}
        self.stream_error = None

        def read():
            data, decoder, started = b'', json.JSONDecoder(), False
            try:
                with socket.create_connection(('127.0.0.1', self.thermal_port), timeout=5) as s:
                    s.sendall(b'GET /thermal.mkv HTTP/1.1\r\nHost: test\r\n\r\n')
                    while True:
                        more = s.recv(65536)
                        if not more:
                            break
                        data += more
                        # each frame's metadata is searched once, when the next frame's has begun
                        *frames, data = data.split(b'{"schema":"apcg.thermal.v1"')
                        # what comes before the first frame's metadata is not one
                        if frames and not started:
                            started = True
                            del frames[0]
                        for frame in frames:
                            # the whole of the frame's metadata must be valid JSON
                            meta, _ = decoder.raw_decode('{"schema":"apcg.thermal.v1"'+frame.decode('latin-1'))
                            at = meta['capture_monotonic_us']
                            for d in meta.get('detections', ()):
                                seen = self.streamed.setdefault(d['seq'], dict(d, frames=0, since=at))
                                seen['frames'] += 1
                                seen['until'] = at
            except OSError as e:
                # the camera closing the stream at the end is expected
                print('thermal stream:', e, flush=True)
            except Exception as e:
                self.stream_error = e
        self.watcher = threading.Thread(target=read, daemon=True)
        self.watcher.start()

    def param_set(self, name, value, extended=False):
        if extended:
            self.link.mav.param_ext_set_send(1, 100, name.encode(), struct.pack('<i', value), self.M.MAV_PARAM_EXT_TYPE_INT32)
            kind, done = 'PARAM_EXT_ACK', lambda m: m.param_id == name and m.param_result == self.M.PARAM_ACK_ACCEPTED
        else:
            self.link.mav.param_set_send(1, 100, name.encode(), value, self.M.MAV_PARAM_TYPE_REAL32)
            kind, done = 'PARAM_VALUE', lambda m: m.param_id == name and m.param_value == value
        deadline = time.monotonic()+5
        while time.monotonic() < deadline:
            message = self.poll(kind)
            if message and done(message):
                return
        raise AssertionError(f'{name} not accepted')

    def close(self):
        for process in (self.camera, self.gimbal):
            if process and process.poll() is None:
                process.terminate()
                try:
                    process.wait(5)
                except subprocess.TimeoutExpired:
                    process.kill()
        for log in self.logs:
            log.close()


def check_lifecycle(backend, build, root):
    camera = Camera(backend, build, root/'lifecycle', '[detect]\nenable=true\nlog=true\nrate_hz=10\n')
    try:
        # ZT30 SITL has no raw thermal stream
        if backend == 'mt11':
            camera.watch_stream()
        reports = camera.reports(32)
    finally:
        camera.close()
    if backend == 'mt11':
        # the stream ends when the camera does
        camera.watcher.join(5)
        assert not camera.watcher.is_alive() and camera.stream_error is None, camera.stream_error
        check_stream(reports, camera.streamed)
    assert reports, 'no detection reports'
    ids = sorted({r['object_id'] for r in reports})
    assert ids == [1, 2], ids
    for object_id, second in ((1, False), (2, True)):
        mine = [r for r in reports if r['object_id'] == object_id]
        assert mine[0]['flags'] == 1 and mine[-1]['flags'] == 2, [r['flags'] for r in mine]
        assert all(r['flags'] == 0 for r in mine[1:-1])
        updates = mine[:-1]
        # the first object is seen for 10 s, the second for 6 s
        assert (6 if not second else 3) <= len(updates) <= (11 if not second else 7), len(updates)
        # The 1 Hz spacing is checked on the camera's own send times in the BIN log.
        # Image times advance with it, less the jitter of when each frame was scanned.
        times = [r['time_boot_ms'] for r in updates]
        assert all(b-a >= 600 for a, b in zip(times, times[1:])), times
        # the lost report repeats the last detection, which may be newer than the last update
        assert 0 <= mine[-1]['time_boot_ms']-times[-1] < 1000, (mine[-1]['time_boot_ms'], times[-1])
        position = expected_position(second)
        for r in mine:
            assert r['version'] == 1 and r['type'] == 1 and r['level'] == 255 and r['camera_device_id'] == 0
            assert distance(r, position) < 1.0, (distance(r, position), r)
            assert abs(r['alt']-S.GROUND) < .01
            assert abs(r['data'][0]-60) < .1 and 35 < r['data'][1] < 45, r['data']
            assert all(math.isnan(v) for v in r['data'][2:]) and math.isnan(r['h_acc']) and math.isnan(r['radius'])
            assert r['time_utc'] >= 1795000000000000
        # lost about DET_LOST_MS after the last detection
        assert 2.0 < mine[-1]['at']-updates[-1]['at'] < 6.0, mine[-1]['at']-updates[-1]['at']
    print(f'PASS {backend} first, 1 Hz updates, lost, position and payload', flush=True)
    check_binlog(root/'lifecycle', len(reports))


def check_stream(reports, streamed):
    """every report sent to the ground station is in the thermal stream's metadata, once"""
    streamed = [streamed[seq] for seq in sorted(streamed)]
    assert [d['seq'] for d in streamed] == list(range(1, len(reports)+1)), ([d['seq'] for d in streamed], len(reports))
    for sent, d in zip(reports, streamed):
        assert (d['id'], d['flags'], d['utc_us']) == (sent['object_id'], sent['flags'], sent['time_utc']), (d, sent)
        assert abs(d['lat']*1e7-sent['lat']) < 1.5 and abs(d['lon']*1e7-sent['lon']) < 1.5, (d, sent)
        assert abs(d['alt_m']-sent['alt']) < .06 and abs(d['peak_c']-sent['data'][0]) < .006, (d, sent)
        assert abs(d['gap_c']-sent['data'][1]) < .006, (d, sent)
        pixel = S.PIXEL if d['id'] == 1 else S.PIXEL2
        assert abs(d['x']-pixel[0]) < .01 and abs(d['y']-pixel[1]) < .01, (d, pixel)
        # repeated in the frames of two seconds, by their capture times, then dropped
        assert d['frames'] >= 3 and 1e6 < d['until']-d['since'] <= 2.1e6, d
    # the image time is the one sent to the ground station, on another clock's origin
    offsets = [d['image_ms']-sent['time_boot_ms'] for sent, d in zip(reports, streamed)]
    assert max(offsets)-min(offsets) <= 1 and min(offsets) >= 0, offsets
    # and on the clock of the frames: an update is in a frame captured soon after its image
    for d in streamed:
        if not d['flags'] & 2:
            assert 0 <= d['since']-d['image_ms']*1000 < 1.5e6, d
    print(f'PASS {len(streamed)} reports in the raw thermal stream metadata', flush=True)


def check_binlog(root, sent):
    from pymavlink import mavutil
    log = mavutil.mavlink_connection(str(sorted((root/'logs').glob('*.BIN'))[-1]))
    count = {}
    detected = 0
    sent_us = {}
    while True:
        m = log.recv_match(type=['TDET', 'TDOT', 'TDOB', 'TDCF', 'TDST'])
        if m is None:
            break
        count[m.get_type()] = count.get(m.get_type(), 0)+1
        if m.get_type() == 'TDOB' and m.Flg != 2:
            # an object is reported at most once a second
            assert m.TimeUS-sent_us.get(m.Id, -10**9) >= 990000, m  # the limit is kept on a millisecond clock read before the send
            sent_us[m.Id] = m.TimeUS
        if m.get_type() == 'TDET' and m.Flg & 4:
            detected += 1
            assert m.Flg & 8 and m.Pos == 0 and m.Mask == 25, m
            assert any(abs(m.X-x) < .01 and abs(m.Y-y) < .01 for x, y in (S.PIXEL, S.PIXEL2)), m
    assert count.get('TDCF', 0) >= 1 and count.get('TDST', 0) >= 20, count
    assert count.get('TDET', 0) >= 100 and count['TDOT'] == count['TDET'], count
    # 160 frames hold a target; a loaded machine renders fewer
    assert 60 <= detected <= 165, detected
    assert count.get('TDOB', 0) == sent, (count, sent)
    print('PASS BIN log records', flush=True)


def check_live(backend, build, root):
    camera = Camera(backend, build, root/'live', '', 'synthetic:steady')
    try:
        # off by default
        assert not camera.reports(4), 'reports with detection disabled'
        camera.param_set('DET_RATE_HZ', 10)
        camera.param_set('DET_ENABLE', 1)
        first = camera.reports(3)
        assert first and first[0]['flags'] == 1, 'PARAM_SET DET_ENABLE did not start detection'
        # a threshold above the target's gap stops detection: the object is lost
        camera.param_set('DET_GAP', 200, extended=True)
        after = camera.reports(5)
        assert after and after[-1]['flags'] == 2, [r['flags'] for r in after]
        assert not camera.reports(2)
        # saving the file, as the web page does, applies without a restart
        text = camera.config.read_text()
        assert 'gap = 200' in text, text
        text = text.replace('gap = 200', 'gap = 32')
        temporary = camera.config.with_suffix('.tmp')
        temporary.write_text(text)
        os.replace(temporary, camera.config)
        again = camera.reports(8)  # the file is polled twice a second; allow for a loaded machine
        # the object is remembered: it comes back under its ID, not as a new one
        assert again and again[0]['flags'] == 0 and again[0]['object_id'] == first[0]['object_id'], again[:1]
        # disabling reports the object lost at once
        camera.param_set('DET_ENABLE', 0)
        final = camera.reports(2)
        assert final and final[-1]['flags'] == 2, [r['flags'] for r in final]
        assert not camera.reports(2)
    finally:
        camera.close()
    print(f'PASS {backend} live parameter changes by PARAM_SET, PARAM_EXT_SET and saved file', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--backend', choices=('mt11', 'zt30'), default='mt11')
    parser.add_argument('--build', type=Path)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    build = (args.build or REPO/('build/sitl' if args.backend == 'mt11' else 'build/zt30-sitl')).resolve()
    root = args.output or Path(tempfile.mkdtemp(prefix='thermal-detect-sitl-'))
    print('Artifacts:', root, flush=True)
    check_lifecycle(args.backend, build, root)
    check_live(args.backend, build, root)


if __name__ == '__main__':
    main()
