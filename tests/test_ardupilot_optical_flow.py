#!/usr/bin/env python3
"""Check the camera's optical flow in flight with real ArduPilot and camera SITL.

The simulator measures the flow from its 3D terrain video. ArduCopter receives
it as FLOW_TYPE 5, and its own OPTICAL_FLOW report must match the flight.
"""

import argparse
import math
import os
from pathlib import Path
import subprocess
import sys
import time

from test_ardupilot_mavlink import (
    command,
    connect_mavlink,
    request_device_message,
    terminate,
    wait_attitude_target,
    wait_path,
    write_params,
)
from test_ardupilot_rc_mount import reserve_port
from pymavlink import mavutil

ROOT = Path(__file__).resolve().parents[1]
M = mavutil.mavlink
# Satellite imagery has no detail to track near the ground.
ALTITUDE = 80.0
SPEED = 8.0
HEADING = 90
VELOCITY_AND_YAW = 0x09C7


def wait_message(link, name, predicate, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        message = link.recv_match(type=name, blocking=True, timeout=1)
        if message is not None and predicate(message):
            return message
    raise TimeoutError(name)


def takeoff(link):
    link.set_mode("GUIDED")
    # Arming is refused until the EKF has its position estimate.
    deadline = time.monotonic() + 120
    while (
        command(link, 1, M.MAV_CMD_COMPONENT_ARM_DISARM, [1]).result
        != M.MAV_RESULT_ACCEPTED
    ):
        assert time.monotonic() < deadline, "ArduCopter did not arm"
        time.sleep(2)
    ack = command(link, 1, M.MAV_CMD_NAV_TAKEOFF, [0, 0, 0, 0, 0, 0, ALTITUDE])
    assert ack.result == M.MAV_RESULT_ACCEPTED, ack
    wait_message(
        link,
        "GLOBAL_POSITION_INT",
        lambda m: m.relative_alt > (ALTITUDE - 0.5) * 1000,
        120,
    )


def point_gimbal(link, pitch, yaw):
    ack = command(
        link,
        1,
        M.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW,
        [pitch, yaw, math.nan, math.nan, 0, 0, 0],
    )
    assert ack.result == M.MAV_RESULT_ACCEPTED, ack


def mean(samples):
    return tuple(sum(axis) / len(samples) for axis in zip(*samples))


def fly(link, north, east, seconds=14, settle=9):
    """Reported and expected flow rates (rad/s) after settling, and the qualities."""
    reported, expected, qualities = [], [], set()
    position = None
    start = time.monotonic()
    commanded = 0
    while time.monotonic() - start < seconds:
        if time.monotonic() - commanded > 0.25:
            commanded = time.monotonic()
            link.mav.set_position_target_local_ned_send(
                0,
                1,
                1,
                M.MAV_FRAME_LOCAL_NED,
                VELOCITY_AND_YAW,
                0,
                0,
                0,
                north,
                east,
                0,
                0,
                0,
                0,
                math.radians(HEADING),
                0,
            )
        message = link.recv_match(
            type=["GLOBAL_POSITION_INT", "OPTICAL_FLOW"], blocking=True, timeout=0.5
        )
        if message is None:
            continue
        if message.get_type() == "GLOBAL_POSITION_INT":
            position = message
        # The camera's own OPTICAL_FLOW is forwarded to this link too.
        elif (
            message.get_srcComponent() == 1
            and position is not None
            and time.monotonic() - start > settle
        ):
            # Forward flight turns the view about camera Y, rightward about -X.
            heading = math.radians(position.hdg * 0.01)
            vn, ve = position.vx * 0.01, position.vy * 0.01
            # The ground under this flight is within 4 m of home's height.
            height = position.relative_alt * 0.001
            forward = vn * math.cos(heading) + ve * math.sin(heading)
            right = ve * math.cos(heading) - vn * math.sin(heading)
            expected.append((-right / height, forward / height))
            reported.append((message.flow_rate_x, message.flow_rate_y))
            qualities.add(message.quality)
    assert len(reported) > 5 * (
        seconds - settle
    ), f"only {len(reported)} OPTICAL_FLOW reports from ArduPilot"
    return reported, expected, qualities


def check_leg(link, name, north, east):
    reported, expected, qualities = fly(link, north, east)
    flow, flight = mean(reported), mean(expected)
    print(
        f"{name}: flow ({flow[0]:+.3f}, {flow[1]:+.3f}) rad/s, "
        f"flight ({flight[0]:+.3f}, {flight[1]:+.3f}) rad/s, quality {qualities}",
        flush=True,
    )
    assert qualities == {255}, (name, qualities)
    assert math.hypot(*flight) > 0.08, (name, "vehicle did not reach its speed", flight)
    for axis in range(2):
        errors = [r[axis] - e[axis] for r, e in zip(reported, expected)]
        rms = math.sqrt(sum(e * e for e in errors) / len(errors))
        assert rms < 0.006, (name, flow, flight, rms)


def exercise(link, vendor_port):
    for message_id in (
        M.MAVLINK_MSG_ID_GLOBAL_POSITION_INT,
        M.MAVLINK_MSG_ID_OPTICAL_FLOW,
    ):
        ack = command(link, 1, M.MAV_CMD_SET_MESSAGE_INTERVAL, [message_id, 100000])
        assert ack.result == M.MAV_RESULT_ACCEPTED, ack
    point_gimbal(link, -90, 0)
    takeoff(link)
    # The terrain's imagery is still downloading during the climb.
    wait_message(
        link,
        "OPTICAL_FLOW",
        lambda m: m.get_srcComponent() == 1 and m.quality == 255,
        120,
    )
    check_leg(link, "left", SPEED, 0)
    check_leg(link, "forward", 0, SPEED)
    # Straight down has no yaw to pan.
    point_gimbal(link, -85, 90)
    wait_attitude_target(vendor_port, -85, 90)
    check_leg(link, "right, camera panned right", -SPEED, 0)
    check_leg(link, "backward, camera panned right", 0, -SPEED)
    # Optical flow has the image tracking frames.
    ack = command(link, 100, M.MAV_CMD_CAMERA_TRACK_RECTANGLE, [0.4, 0.4, 0.6, 0.6])
    assert ack.result == M.MAV_RESULT_UNSUPPORTED, ack
    # Flow is for the view at 1x, pointing down.
    for zoom, pitch, quality in ((50, -90, 0), (0, -45, 0), (0, -90, 255)):
        ack = command(link, 100, M.MAV_CMD_SET_CAMERA_ZOOM, [M.ZOOM_TYPE_RANGE, zoom])
        assert ack.result == M.MAV_RESULT_ACCEPTED, ack
        point_gimbal(link, pitch, 0)
        wait_attitude_target(vendor_port, pitch, 0)
        _, _, qualities = fly(link, 0, 0, seconds=8, settle=4)
        assert qualities == {quality}, (zoom, pitch, qualities)
    print(
        "PASS ArduCopter optical flow from the simulated camera matches the flight on both axes",
        flush=True,
    )


def run(arducopter, output):
    output.mkdir(parents=True, exist_ok=True)
    network_port = reserve_port()
    vendor_port = reserve_port()
    gimbal_port = reserve_port()
    telemetry_port = reserve_port()
    params = output / "ardupilot.parm"
    write_params(params, "udp", network_port)
    with params.open("a") as f:
        f.write("FLOW_TYPE 5\nFLOW_OPTIONS 1\n")
    config = output / "camera.ini"
    config.write_text("[logging]\ndisarmed=true\n[optical_flow]\nenabled=true\n")
    ready = output / "camera.ready"
    gimbal_ready = output / "gimbal.ready"
    ready.unlink(missing_ok=True)
    gimbal_ready.unlink(missing_ok=True)
    env = dict(
        os.environ,
        CAMERA_APP_BACKEND="a8",
        CAMERA_APP_UART=f"udp://127.0.0.1:{gimbal_port}",
        CAMERA_APP_PORT=str(vendor_port),
        CAMERA_APP_MAVLINK_TCP_PORT="0",
        CAMERA_APP_MAVLINK_UDP_PORT=str(network_port),
        CAMERA_APP_CONFIG=str(config),
        CAMERA_APP_READY_PATH=str(ready),
        CAMERA_APP_LOG_ROOT=str(output / "logs"),
        CAMERA_APP_RECORD_ROOT=str(output / "record"),
        CAMERA_APP_CAPTURE_ROOT=str(output / "capture"),
        CAMERA_APP_RTSP_PORT=str(reserve_port()),
        CAMERA_APP_SITL_TERRAIN=str(ROOT / "sitl/terrain_video.py"),
    )
    env.setdefault("CAMERA_GIMBAL_SITL_PYTHON", sys.executable)
    processes = []
    files = []
    link = None

    def start(argv, name):
        log = (output / name).open("w")
        files.append(log)
        p = subprocess.Popen(
            argv, cwd=output, env=env, stdout=log, stderr=subprocess.STDOUT
        )
        processes.append(p)
        return p

    try:
        g = start(
            [
                sys.executable,
                str(ROOT / "sitl/gimbal_sim.py"),
                "--backend",
                "a8",
                "--port",
                str(gimbal_port),
                "--ready-file",
                str(gimbal_ready),
            ],
            "gimbal.log",
        )
        wait_path(gimbal_ready, g)
        camera = start([str(ROOT / "build/a8-sitl/camera-app")], "camera.log")
        wait_path(ready, camera, timeout=30)
        ap = start(
            [
                str(arducopter),
                "--wipe",
                "--model",
                "quad",
                "--speedup",
                "1",
                "--home",
                f"-35.363262,149.165237,584,{HEADING}",
                "--instance",
                str(os.getpid() % 100 + 200),
                "--serial0",
                f"tcp:{telemetry_port}",
                "--serial1",
                "none",
                "--serial2",
                "none",
                "--defaults",
                str(params),
            ],
            "arducopter.log",
        )
        link = connect_mavlink(telemetry_port, ap)
        # NET and MAVLink routing initialise after the first FC heartbeat.
        for attempt in range(15):
            try:
                request_device_message(
                    link,
                    154,
                    M.MAVLINK_MSG_ID_GIMBAL_DEVICE_INFORMATION,
                    "GIMBAL_DEVICE_INFORMATION",
                    timeout=2,
                )
                break
            except TimeoutError:
                if attempt == 14:
                    raise
        exercise(link, vendor_port)
    finally:
        if link:
            link.close()
        for p in reversed(processes):
            terminate(p)
        for f in files:
            f.close()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--arducopter", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    a = p.parse_args()
    run(a.arducopter.resolve(), a.output.resolve())


if __name__ == "__main__":
    main()
