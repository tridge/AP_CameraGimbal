"""Select the C11 in the real Qt launcher and exercise its media services."""
import json
import math
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
from unittest.mock import patch

from test_mavlink_parameters import CAMERA, GIMBAL, M, connect, drain, heartbeat, read, receive
from test_launch import MultiLauncher, QtWidgets, until
from test_sitl import reserve_port, web_form, web_request


def video_info(source, *options):
    data = subprocess.check_output(["ffprobe", "-v", "error", *options, "-select_streams", "v:0",
                                    "-show_entries", "stream=codec_name,width,height,nb_read_frames",
                                    "-of", "json", str(source)], timeout=12)
    return json.loads(data)["streams"][0]


def left_edge_rgb(path):
    # The fixture has a red stripe on the left and cyan on the right.
    raw = subprocess.check_output(["ffmpeg", "-loglevel", "error", "-i", str(path),
                                   "-frames:v", "1", "-vf", "scale=20:12", "-pix_fmt", "rgb24",
                                   "-f", "rawvideo", "-"], timeout=12)
    offset = 3 * (6 * 20 + 1)
    return tuple(raw[offset:offset + 3])


def test_gimbal(link):
    receive(link, "HEARTBEAT", lambda m: m.get_srcComponent() == GIMBAL and m.type == M.MAV_TYPE_GIMBAL)
    for component, name in ((CAMERA, "CAMERA_INFORMATION"), (GIMBAL, "GIMBAL_DEVICE_INFORMATION")):
        link.mav.command_long_send(42, component, M.MAV_CMD_REQUEST_MESSAGE, 0,
                                   getattr(M, "MAVLINK_MSG_ID_" + name), 0, 0, 0, 0, 0, 0)
        info = receive(link, name)
        assert info.get_srcComponent() == component
        if component == CAMERA:
            assert info.gimbal_device_id == GIMBAL
        else:
            assert tuple(round(math.degrees(v)) for v in
                         (info.pitch_min, info.pitch_max, info.yaw_min, info.yaw_max)) == (-90, 10, -90, 90)

    def angles(message):
        w, x, y, z = message.q
        return (math.degrees(math.asin(max(-1, min(1, 2 * (w*y - z*x))))),
                math.degrees(math.atan2(2 * (w*z + x*y), 1 - 2 * (y*y + z*z))))

    flags = M.GIMBAL_DEVICE_FLAGS_YAW_IN_VEHICLE_FRAME
    nan = math.nan
    def demand(q, pitch_rate=nan, yaw_rate=nan):
        link.mav.gimbal_device_set_attitude_send(42, GIMBAL, flags, q, nan, pitch_rate, yaw_rate)

    # Demand beyond both positive limits and wait for measured attitude.
    p, y = math.radians(30)/2, math.radians(120)/2
    demand([math.cos(p)*math.cos(y), -math.sin(p)*math.sin(y),
            math.sin(p)*math.cos(y), math.cos(p)*math.sin(y)])
    status = receive(link, "GIMBAL_DEVICE_ATTITUDE_STATUS",
                     lambda m: all(abs(a-b) < .2 for a, b in zip(angles(m), (10, 90))))
    assert math.isnan(status.angular_velocity_z)
    demand([nan]*4, -0.5, -0.5)
    moved = receive(link, "GIMBAL_DEVICE_ATTITUDE_STATUS", lambda m: angles(m)[0] < 8)
    time.sleep(.6)
    drain(link)
    stopped = angles(receive(link, "GIMBAL_DEVICE_ATTITUDE_STATUS"))
    assert 0 < stopped[0] <= angles(moved)[0] and 79 < stopped[1] < 89, stopped
    time.sleep(.4)
    drain(link)
    assert angles(receive(link, "GIMBAL_DEVICE_ATTITUDE_STATUS")) == stopped


def main():
    app = QtWidgets.QApplication([])
    with tempfile.TemporaryDirectory(prefix="c11-sitl-") as directory:
        config = Path(directory) / "runtime/app/camera.ini"
        config.parent.mkdir(parents=True)
        template = Path(__file__).resolve().parents[1] / "packaging/c11/camera.ini"
        config.write_text(template.read_text() + "\n[mount]\norientation = inverted\n")
        port = reserve_port(socket.SOCK_STREAM)
        tcp = reserve_port(socket.SOCK_STREAM)
        rtsp = reserve_port(socket.SOCK_STREAM, span=2)
        with patch.dict(os.environ, {"CAMERA_GIMBAL_SITL_BUILD": directory,
                                     "C11_SITL_WEB_PORT": str(port), "C11_SITL_RTSP_PORT": str(rtsp),
                                     "C11_SITL_MAVLINK_TCP_PORT": str(tcp), "C11_SITL_MAVLINK_UDP_PORT": "0"}):
            window = MultiLauncher()
            panel = window.simulators[0]
            try:
                window.count.setValue(1)
                index = panel.camera.findData("c11")
                assert index >= 0
                panel.camera.setCurrentIndex(index)
                panel.video.setCurrentIndex(panel.video.findData("simple"))
                window.start()
                until(app, lambda: window.phase in ("running", "idle"), timeout=120)
                assert window.phase == "running", window.status.text() + panel.log.toPlainText()
                with web_request(port, "/live/video1.mp4") as response:
                    assert b"ftyp" in response.read(16)
                live = video_info(f"rtsp://127.0.0.1:{rtsp}/stream=0", "-rtsp_transport", "tcp")
                assert (live["codec_name"], live["width"], live["height"]) == ("h264", 1280, 720)
                with web_request(port, "/sensors") as response:
                    csrf = re.search(rb'name=csrf value="([0-9a-f]+)"', response.read())[1].decode()
                with web_request(port, "/live") as response:
                    html = response.read()
                    assert b'id=live-zoom' in html and b'id=live-center' in html
                with web_form(port, "/live/control", csrf, {"action": "acquire"}) as response:
                    lease = response.read().decode().strip()
                with web_form(port, "/live/control", csrf, {"action": "center", "lease": lease}) as response:
                    assert response.status == 200
                time.sleep(1)
                with web_request(port, "/live/attitude.json") as response:
                    pose = json.load(response)
                    assert pose["yaw_deg"] == pose["pitch_deg"] == 0 and pose["yaw_rate_dps"] is None, pose
                for requested, expected in ((4, 4.1), (1, 1), (8, 8)):
                    with web_form(port, "/live/control", csrf, {"action": "zoom", "lease": lease,
                                                                "value": requested}) as response:
                        assert response.status == 200
                    with web_request(port, "/live/attitude.json") as response:
                        assert json.load(response)["zoom"] == expected
                with web_form(port, "/live/control", csrf, {"action": "release", "lease": lease}) as response:
                    assert response.status == 200
                for command in ("capture", "record/start", "record/stop"):
                    with web_form(port, "/sensors/" + command, csrf, {}) as response:
                        assert response.status == 200
                    if command == "record/start":
                        time.sleep(2)
                media = Path(directory) / "runtime/mnt/DCIM"
                assert video_info(next((media / "capture").rglob("*.jpg")))["codec_name"] == "mjpeg"
                still = next((media / "capture").rglob("*.jpg"))
                clip = next((media / "record").glob("*.mp4"))
                r, g, b = left_edge_rgb(still)
                assert r < 75 and g > 160 and b > 160, ("inverted wide still", r, g, b)
                r, g, b = left_edge_rgb(clip)
                assert b > 130 and r < 100 and g < 100, ("inverted zoomed video", r, g, b)
                with web_request(port, "/parameters") as response:
                    params = response.read()
                    options = re.search(rb'<select[^>]+name=["\']?orientation[^>]*>(.*?)</select>', params, re.S)[1]
                    assert b'inverted' in options and b'upright' in options and b'auto' not in options
                link = connect(f"tcp:127.0.0.1:{tcp}")
                try:
                    heartbeat(link, 42)
                    test_gimbal(link)
                    assert read(link, "MOUNT_ORIENT").param_value == 2
                    link.mav.command_long_send(42, CAMERA, M.MAV_CMD_REQUEST_MESSAGE, 0,
                                               M.MAVLINK_MSG_ID_CAMERA_FOV_STATUS, 0, 0, 0, 0, 0, 0)
                    fov = receive(link, "CAMERA_FOV_STATUS")
                    tangent = math.tan(math.radians(105 / 2))
                    assert abs(fov.hfov - math.degrees(2 * math.atan(tangent / 8))) < .01
                    assert abs(fov.vfov - math.degrees(2 * math.atan(tangent / 16))) < .01
                    for mode, value in ((2, 100), (0, -1), (0, -1), (0, -1), (0, -1), (1, -1)):
                        if mode == 1:
                            with web_request(port, "/live/attitude.json") as response:
                                assert json.load(response)["zoom"] < 8
                        link.mav.command_long_send(42, CAMERA, M.MAV_CMD_SET_CAMERA_ZOOM, 0,
                                                   mode, value, 0, 0, 0, 0, 0)
                        ack = receive(link, "COMMAND_ACK", lambda m: m.command == M.MAV_CMD_SET_CAMERA_ZOOM)
                        assert ack.result == M.MAV_RESULT_ACCEPTED
                    time.sleep(1)
                    link.mav.command_long_send(42, CAMERA, M.MAV_CMD_SET_CAMERA_ZOOM, 0, 1, 0, 0, 0, 0, 0, 0)
                    receive(link, "COMMAND_ACK", lambda m: m.command == M.MAV_CMD_SET_CAMERA_ZOOM)
                    with web_request(port, "/live/attitude.json") as response:
                        assert 1 < json.load(response)["zoom"] < 8
                finally:
                    link.close()
                movie = video_info(clip, "-count_frames")
                assert movie["codec_name"] == "h264" and int(movie["nb_read_frames"]) > 1
            finally:
                if window.phase != "idle":
                    window.stop()
                    until(app, lambda: window.phase == "idle")
                window.close()
    print("C11 gimbal discovery, travel limits, rate timeout, web centre, zoom, RTSP, JPEG and recording passed")


if __name__ == "__main__":
    main()
