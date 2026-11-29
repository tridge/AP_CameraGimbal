#!/usr/bin/env python3
"""Lens calibration end to end in SITL.

The renderer draws ground landmarks at known positions as a camera with a
deliberate mount and focal error would see them, while reported telemetry stays
nominal. This test finds the landmarks in the decoded video, projects them to
the ground with the metadata the camera attached to that frame, and compares
with where they really are: without a calibration the error is the injected
one, with the matching calibration loaded it is gone.
"""
import argparse
import json
import math
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time

os.environ['MAVLINK20'] = '1'
REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO/'sitl'))
import landmark_scene as scene  # noqa: E402
from test_video_telemetry import port, ready  # noqa: E402

# roll, tilt, pan in degrees and focal scale, per lens group of the renderer
ERRORS = {'rgb': (1.20, -1.70, 0.40, 1.012), 'thermal': (-0.80, 1.30, -0.60, 0.991)}
MARKER = '{"schema":"apcg.telemetry.v1"'


def telemetry(packet):
    """the APCG telemetry JSON carried in an access unit's SEI, or None"""
    data = bytes(packet).replace(b'\x00\x00\x03', b'\x00\x00')
    start = data.find(MARKER.encode())
    return json.JSONDecoder().raw_decode(data[start:].decode('utf-8', 'replace'))[0] if start >= 0 else None


def landmark_errors(image, meta):
    """{landmark index: ground distance in metres} for the landmarks seen in a frame"""
    import cv2
    pose = scene.camera_from_telemetry(meta)
    hfov = meta.get('hfov_deg')
    if pose is None or not hfov:
        return None
    height, width = image.shape
    count, _labels, stats, centroids = cv2.connectedComponentsWithStats((image > 140).astype('uint8'))
    thermal = (meta.get('optics') or {}).get('lens') == 'thermal'
    aspect = 640 / 512 if thermal else width / height
    errors = {}
    for i in range(1, count):
        if stats[i, cv2.CC_STAT_AREA] < 12:
            continue
        ground = scene.ground_point(centroids[i], pose[0], pose[1], hfov, aspect, width, height)
        if ground is None:
            continue
        distances = [math.hypot(ground[0]-n, ground[1]-e) for n, e in scene.LANDMARKS]
        nearest = min(range(len(distances)), key=distances.__getitem__)
        if nearest in errors:
            return None  # two blobs claim one landmark: not a frame to score
        errors[nearest] = distances[nearest]
    return errors


def stream_errors(url, frames=12, timeout=40):
    """(worst landmark's median error, optics object, landmarks seen) over frames of one RTSP stream

    Each landmark is scored on its own, so an error that only moves the outer landmarks, such
    as a wrong focal scale or a reversed roll, is not averaged away by the centre one."""
    import av
    import numpy as np
    container = av.open(url, options={'rtsp_transport': 'tcp', 'fflags': 'nobuffer'}, timeout=10)
    errors, optics, seen = {}, None, 0
    deadline = time.monotonic() + timeout
    try:
        stream = container.streams.video[0]
        used = 0
        for packet in container.demux(stream):
            if time.monotonic() > deadline:
                break
            meta = telemetry(packet)
            for frame in packet.decode():
                if meta is None:
                    continue
                found = landmark_errors(frame.to_ndarray(format='gray'), meta)
                if not found:
                    continue
                for landmark, distance in found.items():
                    errors.setdefault(landmark, []).append(distance)
                seen = max(seen, len(found))
                optics = meta.get('optics')
                used += 1
            if used >= frames:
                break
    finally:
        container.close()
    assert errors, f'no landmarks found in {url}'
    assert used >= frames, f'only {used} frames with landmarks from {url}'
    return max(float(np.median(v)) for v in errors.values()), optics, len(errors)


def ini(calibration):
    text = '[video]\ntelemetry=apcg\n[mavlink]\nsystem_id=1\n[recording]\nautorecord=false\n'
    if calibration:
        text += '[calibration]\n' + ''.join(f'{k} = {v}\n' for k, v in calibration.items())
    return text


def calibration_for(lenses):
    """INI settings that cancel the injected errors on the selected lenses."""
    values = {}
    for lens in lenses:
        roll, tilt, pan, focal = ERRORS['thermal' if lens == 'thermal' else 'rgb']
        values.update({f'{lens}_roll': round(roll*100), f'{lens}_tilt': round(tilt*100),
                       f'{lens}_pan': round(pan*100), f'{lens}_focal': round(focal*10000), f'{lens}_id': 12345})
    return values


def expected_raw_error(lens):
    """worst landmark error, metres, that the injected error alone produces from the test pose"""
    import numpy as np
    centre = np.array([0.0, 0.0, 100.0])
    camera = scene.rotation(0, math.radians(-60), 0)
    hfov = 60.0
    actual, fov = scene.true_camera(camera, hfov, ERRORS[lens])
    errors = []
    for pixel, landmark in zip(scene.project(centre, actual, fov, 16/9, 1920, 1080), scene.LANDMARKS):
        ground = scene.ground_point(pixel, centre, camera, hfov, 16/9, 1920, 1080)
        errors.append(math.hypot(ground[0]-landmark[0], ground[1]-landmark[1]))
    return max(errors)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--backend', choices=('mt11', 'zt30', 'a8'), default='mt11')
    parser.add_argument('--build', type=Path)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    from pymavlink import mavutil
    from pymavlink.quaternion import Quaternion
    M = mavutil.mavlink
    default = {'mt11': 'build/sitl', 'zt30': 'build/zt30-sitl', 'a8': 'build/a8-sitl'}[args.backend]
    build = (args.build or REPO/default).resolve()
    root = args.output or Path(tempfile.mkdtemp(prefix='calibration-sitl-'))
    root.mkdir(parents=True, exist_ok=True)
    print('Artifacts:', root, flush=True)
    rgb_lens = 'zoom' if args.backend == 'zt30' else 'wide'
    thermal = args.backend != 'a8'
    for name in ('camera.ready', 'gimbal.ready'):
        (root/name).unlink(missing_ok=True)
    config = root/'camera.ini'
    config.write_text(ini(None))
    gp, mp, rp = port(socket.SOCK_DGRAM), port(), port()
    env = dict(os.environ, CAMERA_APP_BACKEND=args.backend, CAMERA_APP_UART=f'udp://127.0.0.1:{gp}',
               CAMERA_APP_PORT=str(port()), CAMERA_APP_RTSP_PORT=str(rp), CAMERA_APP_RAW_THERMAL_PORT=str(port()),
               CAMERA_APP_MAVLINK_TCP_PORT=str(mp), CAMERA_APP_MAVLINK_UDP_PORT='0',
               CAMERA_APP_CONFIG=str(config), CAMERA_APP_READY_PATH=str(root/'camera.ready'),
               CAMERA_APP_RECORD_STATE=str(root/'recording.state'), CAMERA_APP_RECORD_ROOT=str(root/'record'),
               CAMERA_APP_CAPTURE_ROOT=str(root/'capture'), CAMERA_APP_LOG_ROOT=str(root/'logs'),
               CAMERA_APP_SITL_TERRAIN=str(REPO/'sitl/terrain_video.py'),
               CAMERA_GIMBAL_SITL_SCENE='landmarks',
               CAMERA_GIMBAL_SITL_OPTICAL_ERROR=';'.join(
                   f'{k}:' + ','.join(str(v) for v in e) for k, e in ERRORS.items()))
    stop = threading.Event()
    camera = gimbal = feeder = None
    with (root/'camera.log').open('w') as clog, (root/'gimbal.log').open('w') as glog:
        try:
            gimbal = subprocess.Popen([sys.executable, str(REPO/'sitl/gimbal_sim.py'), '--backend', args.backend,
                                       '--port', str(gp), '--ready-file', str(root/'gimbal.ready')],
                                      stdout=glog, stderr=subprocess.STDOUT)
            ready(root/'gimbal.ready', gimbal, root/'gimbal.log')
            camera = subprocess.Popen([str(build/'camera-app')], env=env, stdout=clog, stderr=subprocess.STDOUT)
            ready(root/'camera.ready', camera, root/'camera.log')

            def feed():
                # the vehicle: 100 m above the landmark origin, level, heading north
                fc = mavutil.mavlink_connection(f'tcp:127.0.0.1:{mp}', source_system=1, source_component=1)
                started = time.monotonic()
                try:
                    while not stop.is_set():
                        t = int((time.monotonic()-started)*1000)+1000
                        fc.mav.heartbeat_send(M.MAV_TYPE_QUADROTOR, M.MAV_AUTOPILOT_ARDUPILOTMEGA, 0, 0, M.MAV_STATE_ACTIVE)
                        fc.mav.global_position_int_send(t, round(scene.ORIGIN[0]*1e7), round(scene.ORIGIN[1]*1e7),
                                                        round((scene.GROUND+100)*1000), 100000, 0, 0, 0, 0)
                        fc.mav.attitude_send(t, 0, 0, 0, 0, 0, 0)
                        fc.mav.autopilot_state_for_gimbal_device_send(1, 0, t*1000, Quaternion([0, 0, 0]).q,
                                                                      0, 0, 0, 0, 0, 0, 0, 0, angular_velocity_z=0)
                        # hold the camera on the landmarks: 60 degrees down, straight ahead
                        fc.mav.gimbal_device_set_attitude_send(1, M.MAV_COMP_ID_GIMBAL,
                                                               M.GIMBAL_DEVICE_FLAGS_YAW_IN_VEHICLE_FRAME,
                                                               Quaternion([0, math.radians(-60), 0]).q,
                                                               math.nan, math.nan, math.nan)
                        stop.wait(.05)
                finally:
                    fc.close()
            feeder = threading.Thread(target=feed)
            feeder.start()
            link = mavutil.mavlink_connection(f'tcp:127.0.0.1:{mp}', source_system=255, source_component=190)
            assert link.recv_match(type='HEARTBEAT', blocking=True, timeout=10)
            deadline = time.monotonic() + 25
            pitched = False
            while time.monotonic() < deadline and not pitched:
                link.mav.heartbeat_send(M.MAV_TYPE_GCS, M.MAV_AUTOPILOT_INVALID, 0, 0, 0)
                status = link.recv_match(type='GIMBAL_DEVICE_ATTITUDE_STATUS', blocking=True, timeout=.5)
                if status:
                    pitch = math.degrees(math.asin(max(-1, min(1, 2*(status.q[0]*status.q[2]-status.q[3]*status.q[1])))))
                    pitched = abs(pitch + 60) < 1.5
            assert pitched, 'gimbal did not reach the test pitch'
            time.sleep(1)
            streams = [('video1', 'rgb')] + ([('video2', 'thermal')] if thermal else [])
            # metres. A missing focal correction alone leaves 0.16 m and a reversed roll 0.5 m
            # on the worst landmark, so this is tight enough to catch either.
            tolerance = 0.08
            for path, group in streams:
                url = f'rtsp://127.0.0.1:{rp}/{path}'
                error, optics, seen = stream_errors(url)
                expected = expected_raw_error(group)
                assert optics and optics['state'] == 'raw', optics
                assert seen == len(scene.LANDMARKS), seen
                assert error > 0.5*expected and error > 1.0, (path, error, expected)
                print(f'PASS {args.backend} {path} uncorrected: worst landmark {error:.2f} m (injected error alone: {expected:.2f} m), '
                      f'lens {optics["lens"]}', flush=True)
            # load the matching calibration, as a web save does; it applies without a restart
            temporary = config.with_suffix('.tmp')
            temporary.write_text(ini(calibration_for((rgb_lens, 'thermal') if thermal else (rgb_lens,))))
            os.replace(temporary, config)
            time.sleep(2.5)
            for path, group in streams:
                url = f'rtsp://127.0.0.1:{rp}/{path}'
                error, optics, seen = stream_errors(url)
                assert optics and optics['state'] == 'applied' and optics['cal_id'] == 12345, optics
                assert optics['lens'] == (rgb_lens if group == 'rgb' else 'thermal'), optics
                wanted = ERRORS[group]
                assert optics['trim_cd'] == [round(v*100) for v in wanted[:3]], optics
                assert optics['focal_e4'] == round(wanted[3]*10000), optics
                assert seen == len(scene.LANDMARKS), seen
                assert error < tolerance, (path, error)
                print(f'PASS {args.backend} {path} calibrated: worst landmark {error:.3f} m, lens {optics["lens"]}', flush=True)
            if thermal:
                # The other RGB slot has identity calibration.
                other = 'wide' if rgb_lens == 'zoom' else 'zoom'
                wire = int(other == 'zoom').to_bytes(4, 'little').ljust(128, b'\0')
                link.mav.param_ext_set_send(1, M.MAV_COMP_ID_CAMERA, b'CAM_LENS', wire, M.MAV_PARAM_EXT_TYPE_INT32)
                ack = link.recv_match(type='PARAM_EXT_ACK', blocking=True, timeout=5)
                assert ack and ack.param_id == 'CAM_LENS' and ack.param_result == M.PARAM_ACK_ACCEPTED, ack
                error, optics, _ = stream_errors(f'rtsp://127.0.0.1:{rp}/video1')
                assert optics and optics['lens'] == other and optics['state'] == 'raw', optics
                assert error > 1.0, (other, error)
            # the device attitude the autopilot sees is not trimmed
            status = link.recv_match(type='GIMBAL_DEVICE_ATTITUDE_STATUS', blocking=True, timeout=3)
            pitch = math.degrees(math.asin(max(-1, min(1, 2*(status.q[0]*status.q[2]-status.q[3]*status.q[1])))))
            assert abs(pitch + 60) < 1.5, pitch
            print(f'PASS {args.backend} device attitude status unchanged by calibration', flush=True)
        finally:
            stop.set()
            if feeder:
                feeder.join()
            for process in (camera, gimbal):
                if process and process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(5)
                    except subprocess.TimeoutExpired:
                        process.kill()


if __name__ == '__main__':
    main()
