#!/usr/bin/env python3
"""Gimbal MCU status, settings and motion through the A8 web server.

Runs the SITL camera app and web server twice: with gimbal_mcu_sim.py, which
speaks the replacement firmware's messages, and with the stock gimbal_sim.py.
The browser part needs the Python playwright package and Chrome or Chromium.
"""

import argparse
import contextlib
import json
import os
import pathlib
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_sitl import request as siyi_request, reserve_port, siyi, terminate, web_form, web_request

HERE = pathlib.Path(__file__).resolve().parent


def wait_for(check, message, timeout=5):
    deadline = time.monotonic() + timeout
    while True:
        value = check()
        if value:
            return value
        assert time.monotonic() < deadline, message
        time.sleep(0.05)


def autopilot_heartbeat():
    """MAVLink 2 heartbeat of a copter, system 1. The camera is silent before it hears one."""
    body = bytes((9, 0, 0, 0, 1, 1, 0, 0, 0)) + bytes((0, 0, 0, 0, 2, 3, 0, 4, 3))
    crc = 0xFFFF
    for byte in body + b"\x32":
        byte ^= crc & 0xFF
        byte = (byte ^ byte << 4) & 0xFF
        crc = crc >> 8 ^ byte << 8 ^ byte << 3 ^ byte >> 4
    return b"\xfd" + body + crc.to_bytes(2, "little")


class Rig:
    def __init__(self, build, work, replacement):
        self.build, self.work, self.replacement = build, work, replacement
        self.runtime = build / "runtime"
        self.ready = self.runtime / "run/camera-app.ready"
        self.settings, self.journal_path, self.control_path = (
            work / name for name in ("settings.json", "journal.jsonl", "control.json"))
        self.gimbal_port = reserve_port(socket.SOCK_DGRAM)
        self.camera_port = reserve_port(socket.SOCK_DGRAM)
        self.rtsp_port = reserve_port(socket.SOCK_STREAM, span=2)
        self.port = reserve_port(socket.SOCK_STREAM)
        self.mavlink_port = reserve_port(socket.SOCK_STREAM)
        self.processes = {}
        self.request_number = int(time.time()) % 1000000
        self.env = {
            **os.environ,
            "CAMERA_APP_BACKEND": "a8", "CAMERA_APP_UART": f"udp://127.0.0.1:{self.gimbal_port}",
            "CAMERA_APP_PORT": str(self.camera_port), "CAMERA_APP_RTSP_PORT": str(self.rtsp_port),
            "CAMERA_APP_MAVLINK_TCP_PORT": str(self.mavlink_port), "CAMERA_APP_MAVLINK_UDP_PORT": "0",
            "CAMERA_APP_CONFIG": str(self.runtime / "app/camera.ini"),
            "CAMERA_APP_READY_PATH": str(self.ready),
            "CAMERA_APP_RECORD_STATE": str(work / "recording.state"),
            "CAMERA_APP_RECORD_ROOT": str(work / "record"), "CAMERA_APP_LOG_ROOT": str(work / "logs"),
            "CAMERA_APP_CAPTURE_ROOT": str(work / "capture"),
            "CAMERA_APP_SITL_VIDEO1": str(build / "main.h264"), "CAMERA_APP_SITL_VIDEO2": str(build / "sub.h264"),
            "CAMERA_APP_SITL_PHOTO": str(build / "photo.jpg"),
            "MT11_WEB_CAMERA_PORT": str(self.camera_port), "MT11_WEB_LIVE_PORT": str(self.rtsp_port + 1),
        }

    def start(self, name):
        command = {
            "camera": [self.build / "camera-app", "--backend", "a8"],
            "web": [self.build / "a8-web", "-p", self.port],
            "gimbal": [sys.executable, HERE / "gimbal_sim.py", "--backend", "a8", "--port", self.gimbal_port],
        }[name]
        if name == "gimbal" and self.replacement:
            command[1] = HERE / "gimbal_mcu_sim.py"
            command += ["--settings", self.settings, "--journal", self.journal_path, "--control", self.control_path]
        if name == "camera":
            self.ready.unlink(missing_ok=True)
        before = self.listening()
        with open(self.work / f"{name}.log", "a", encoding="utf-8") as log:
            self.processes[name] = subprocess.Popen([str(item) for item in command], env=self.env,
                                                    stdout=log, stderr=subprocess.STDOUT)
        if name == "gimbal":
            # The camera program gives up if nothing listens on the port yet.
            wait_for(lambda: self.listening() > before, "gimbal simulator did not start")
        if name == "camera":
            wait_for(self.ready.exists, "camera-app did not become ready")
        if name == "web":
            def answers():
                with contextlib.suppress(OSError):
                    return web_request(self.port, "/gimbal/status.json").status == 200
            wait_for(answers, "web server did not start")

    def listening(self):
        log = self.work / "gimbal.log"
        return log.read_text(encoding="utf-8").count("listening on") if log.exists() else 0

    def stop(self, name):
        terminate(self.processes.pop(name, None))

    def __enter__(self):
        try:
            for name in ("gimbal", "camera", "web"):
                self.start(name)
        except BaseException:
            self.__exit__()
            raise
        return self

    def __exit__(self, *_exception):
        for name in list(self.processes)[::-1]:
            self.stop(name)

    def control(self, **conditions):
        temporary = self.control_path.with_suffix(".tmp")
        temporary.write_text(json.dumps(conditions))
        temporary.replace(self.control_path)

    def journal(self, key):
        if not self.journal_path.exists():
            return []
        return [item for item in map(json.loads, self.journal_path.read_text().splitlines()) if key in item]

    def moves(self):
        """Accepted commands which start motion: nonzero rate, centre or angle."""
        return [item for item in self.journal("motion")
                if item["accepted"] and not (item["motion"] == 7 and item["payload"] == "0000")]

    def get(self, path):
        try:
            with web_request(self.port, path) as response:
                return response.status, json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, json.load(error)

    def gimbal_heartbeat(self, state, timeout=5):
        """Wait for a MAVLink 2 heartbeat of a gimbal (type 26) with this MAV_STATE."""
        data, deadline = b"", time.monotonic() + timeout
        with socket.create_connection(("127.0.0.1", self.mavlink_port), timeout=timeout) as link:
            link.settimeout(0.5)
            while time.monotonic() < deadline:
                link.sendall(autopilot_heartbeat())
                with contextlib.suppress(TimeoutError):
                    data += link.recv(4096)
                for at in range(len(data) - 20):
                    if data[at] == 0xFD and data[at + 7:at + 10] == bytes(3) and data[at + 14] == 26 and data[at + 17] == state:
                        return True
        return False

    def status(self):
        code, data = self.get("/gimbal/status.json")
        assert code == 200
        return data

    def parameter(self, name):
        code, data = self.get("/gimbal/parameters.json")
        assert code == 200 and data["available"], data
        return next(item for item in data["parameters"] if item["name"] == name)

    def post(self, path, fields, accept="application/json", csrf=None):
        import urllib.parse
        import urllib.request
        import base64
        body = urllib.parse.urlencode({"csrf": csrf or self.status()["csrf"], **fields}).encode()
        request = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=body, headers={
            "Authorization": "Basic " + base64.b64encode(b"admin:ardupilot").decode(), "Accept": accept})
        try:
            with urllib.request.urlopen(request, timeout=8) as response:
                return response.status, json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, json.load(error)

    def save(self, name, value, request=None):
        if request is None:
            self.request_number += 1
            request = self.request_number
        return self.post("/gimbal/parameters", {"request": request, "name": name, "value": value})

    def drive(self, action, lease="", **fields):
        return self.post("/live/control", {"action": action, "lease": lease, **fields})

    def acquire(self):
        code, reply = self.drive("acquire")
        assert code == 200 and re.fullmatch("[0-9a-f]{32}", reply["lease"]), reply
        return reply["lease"]


def test_status(rig):
    wait_for(lambda: rig.status()["freshness"] == "fresh", "no fresh status")
    data = rig.status()
    assert data["gimbal_version"] == "sitl-mcu 1.0" and data["camera_version"], data
    assert (data["state"], data["mode"], data["control_owner"], data["health"], data["faults"]) == (
        "active", "hold", "none", "ok", []), data
    assert data["pose"]["freshness"] == "fresh" and abs(data["pose"]["pitch_deg"] + 20) < 0.3, data
    assert (data["refusal"], data["yielding"], data["stop_reason"]) == ("none", False, "none"), data
    # Every bit of the shared flags byte keeps its own meaning.
    for refusal, name, yielding in ((14, "no_heading", False), (13, "no_attitude", True), (0, "none", True)):
        rig.control(refusal=refusal, yielding=yielding)
        wait_for(lambda: (rig.status()["refusal"], rig.status()["yielding"]) == (name, yielding), "flags not shown")
        assert rig.status()["stop_reason"] == "none" and rig.status()["control_owner"] == "none"
    rig.control(refusal=0, yielding=False)
    answers = wait_for(lambda: rig.journal("answered"), "6B/64 was not answered")
    assert all(item["answered"] for item in answers), "answered with another boot_id"
    assert rig.gimbal_heartbeat(4), "the gimbal's heartbeat is not active"
    rig.control(health=2, horizon=True)
    wait_for(lambda: rig.status()["health"] == "degraded", "a doubtful horizon is not shown")
    assert rig.gimbal_heartbeat(5), "the camera does not pass on a doubtful horizon"
    rig.control(state="fault", health=3, faults=(1 << 10) | (1 << 20), owner="diagnostic")
    data = wait_for(lambda: (s := rig.status())["state"] == "fault" and s, "fault not reported")
    assert data["faults"] == ["overspeed", "bit_20"] and data["health"] == "failed"
    assert data["control_owner"] == "diagnostic"
    rig.control()
    wait_for(lambda: rig.status()["state"] == "active", "fault did not clear")


def test_parameters(rig):
    code, data = rig.get("/gimbal/parameters.json")
    assert code == 200 and data["available"] and len(data["parameters"]) == 24, data
    assert rig.parameter("yaw_rate_max") == {
        "name": "yaw_rate_max", "type": "float", "value": 60, "default": 60,
        "min": 1, "max": 60, "unit": "deg/s", "writable": True}
    code, reply = rig.save("yaw_rate_max", 50)
    assert code == 409 and rig.parameter("yaw_rate_max")["value"] == 60, ("saved while armed", reply)
    rig.control(state="ready")
    moves, writes = len(rig.journal("motion")), len(rig.journal("stored"))
    code, reply = rig.save("yaw_rate_max", "42.1", 77)
    assert code == 200 and reply["ok"] and reply["changed"] and reply["parameter"]["value"] == 42.1, reply
    for _ in range(2):  # a retry, with the same number
        code, reply = rig.save("yaw_rate_max", "42.1", 77)
        assert code == 200 and not reply["changed"], reply
    assert len(rig.journal("stored")) == writes + 1
    # A delayed retry does not undo a later change.
    assert rig.save("yaw_rate_max", 30)[0] == 200
    assert rig.save("yaw_rate_max", "42.1", 77)[0] == 200
    assert rig.parameter("yaw_rate_max")["value"] == 30
    for name, value, number, status, code in (
            ("yaw_rate_max", 61, None, 400, "out_of_range"), ("yaw_rate_max", "nan", None, 400, "invalid_value"),
            ("yaw_rate_max", "", None, 400, "invalid_value"), ("yaw_rate_max", "12x", None, 400, "invalid_value"),
            ("yaw_rate_max", "1e99", None, 400, "invalid_value"), ("yaw_reversed", 1, None, 404, "unknown_parameter"),
            ("yaw_kp", 3, None, 409, "read_only"), ("absent", 3, None, 404, "unknown_parameter"),
            ("yaw_rate_max", 20, 77, 409, "request_reused"), ("yaw_rate_max", 20, 0, 400, "invalid_request"),
            ("yaw_rate_max", 20, "-1", 400, "invalid_request"), ("a" * 17, 20, None, 400, "invalid_request")):
        reply = rig.save(name, value, number)
        assert reply[0] == status and reply[1]["error"] == code and reply[1]["message"], (name, value, reply)
    code, reply = rig.post("/gimbal/parameters", {"request": 5, "name": "yaw_rate_max", "value": 20}, csrf="0" * 64)
    assert code == 403 and reply["error"] == "csrf"
    assert rig.parameter("yaw_rate_max")["value"] == 30 and len(rig.journal("stored")) == writes + 2

    # The first reply is lost: the same write is asked again and stored once.
    rig.control(state="ready", drop_replies=1)
    code, reply = rig.save("yaw_accel_max", 500)
    assert code == 200 and reply["parameter"]["value"] == 500, reply
    assert len(rig.journal("stored")) == writes + 3
    rig.control(state="ready", storage_fails=True)
    code, reply = rig.save("yaw_accel_max", 600)
    assert code == 500 and reply["error"] == "not_saved", reply
    rig.control(state="ready", deaf=True)
    code, reply = rig.save("yaw_accel_max", 600)
    assert code == 504 and reply["error"] == "no_answer", reply
    rig.control()
    time.sleep(0.2)
    assert rig.parameter("yaw_accel_max")["value"] == 500
    assert len(rig.journal("motion")) == moves, "a setting caused a motion command"


def test_motion(rig):
    lease = rig.acquire()
    assert rig.status()["camera_control"] == "web"
    assert rig.drive("acquire")[1]["error"] == "in_use"
    before = len(rig.moves())
    for _ in range(3):
        assert rig.drive("right", lease, value=30, seq=1)[0] == 200
    assert len(rig.moves()) == before + 1, "a retry repeated a motion command"
    for _ in range(3):
        assert rig.drive("center", lease, seq=2)[0] == 200
    assert len(rig.moves()) == before + 2
    assert rig.drive("right", lease, value=61, seq=3)[1]["error"] == "invalid_request"

    # Another client's motion does not pass the web lease.
    rig.drive("stop", lease, seq=4)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as pilot:
        pilot.connect(("127.0.0.1", rig.camera_port))
        pilot.send(siyi(90, 0x07, bytes((50, 0))))
        siyi_request(pilot, 91, 0x0D)
    assert len(rig.moves()) == before + 2
    # Not active: refused with a reason, and the lease stays usable for zoom.
    rig.control(state="ready")
    wait_for(lambda: rig.status()["state"] == "ready", "state not reported")
    code, reply = rig.drive("right", lease, value=30, seq=5)
    assert code == 409 and reply["error"] == "not_active", reply
    assert rig.drive("zoom", lease, value=2)[0] == 200
    rig.control()
    wait_for(lambda: rig.status()["state"] == "active", "state not reported")
    assert rig.drive("right", lease, value=30, seq=5)[0] == 409, "a retry of a refused motion moved the gimbal"
    assert len(rig.moves()) == before + 2

    # The vehicle takes over: the lease ends and no later command reaches the gimbal.
    assert rig.drive("right", lease, value=30, seq=6)[0] == 200
    rig.control(owner="vehicle")
    wait_for(lambda: rig.status()["camera_control"] == "none", "web kept control after a takeover")
    commands = len(rig.journal("motion"))
    assert rig.drive("right", lease, value=30, seq=7)[1]["error"] == "lease_lost"
    code, reply = rig.drive("acquire")
    assert code == 409 and reply["error"] == "owned_elsewhere", reply
    time.sleep(0.4)
    assert len(rig.journal("motion")) == commands, "web commanded a gimbal owned by the vehicle"
    rig.control()
    wait_for(lambda: rig.status()["control_owner"] == "none", "owner not released")

    # The client disappears in the middle of a move.
    lease = rig.acquire()
    rig.drive("right", lease, value=30, seq=1)
    time.sleep(0.5)
    assert rig.journal("motion")[-1]["payload"] == "0000", "motion did not expire"
    wait_for(lambda: rig.status()["camera_control"] == "none", "lease did not expire", 7)
    assert rig.drive("right", lease, value=30, seq=2)[1]["error"] == "lease_lost"


def test_reconnection(rig):
    rig.control(state="ready")
    assert rig.save("pitch_accel_max", 400)[0] == 200
    rig.control()
    wait_for(lambda: rig.status()["state"] == "active", "state not reported")
    lease = rig.acquire()
    assert rig.drive("right", lease, value=30, seq=1)[0] == 200
    boot = rig.status()["boot_id"]
    rig.stop("gimbal")
    data = wait_for(lambda: (s := rig.status())["freshness"] == "stale" and s, "status did not become stale")
    assert data["gimbal_version"] == "sitl-mcu 1.0" and data["age_ms"] > 1000 and data["state"] == "active"
    wait_for(lambda: rig.status()["pose"]["freshness"] == "stale", "pose did not become stale")
    assert rig.drive("right", lease, value=30, seq=2)[1]["error"] == "stale"
    for code, reply in (rig.save("yaw_accel_max", 700), rig.get("/gimbal/parameters.json")):
        assert code == 503 and reply["error"] == "stale", reply
    moves = len(rig.moves())
    rig.start("gimbal")
    data = wait_for(lambda: (s := rig.status())["freshness"] == "fresh" and s, "status did not return")
    time.sleep(0.5)
    assert data["boot_id"] != boot and len(rig.moves()) == moves, "reconnection replayed motion"
    assert rig.parameter("pitch_accel_max")["value"] == 400 and rig.parameter("yaw_accel_max")["value"] == 500
    rig.drive("release", lease)
    for name in ("camera", "web"):
        rig.stop(name)
    rig.start("camera")
    rig.start("web")
    wait_for(lambda: rig.status()["freshness"] == "fresh", "status did not return after the camera restarted")
    assert rig.parameter("pitch_accel_max")["value"] == 400 and len(rig.moves()) == moves
    rig.stop("camera")
    data = rig.status()
    assert not data["camera_running"] and data["freshness"] == data["pose"]["freshness"] == "unavailable", data
    assert data["gimbal_version"] is data["state"] is data["control_owner"] is data["faults"] is None
    assert rig.save("yaw_accel_max", 700)[1]["error"] == "camera_unavailable"
    rig.start("camera")
    wait_for(lambda: rig.status()["freshness"] == "fresh", "status did not return")


def test_motors_off(rig):
    off = lambda **extra: rig.post("/gimbal/motors-off", {}, **extra)
    sent = lambda: len(rig.journal("disarmed"))
    rig.control(owner="vehicle")
    wait_for(lambda: rig.status()["control_owner"] == "vehicle" and rig.status()["state"] == "active", "no owner")
    assert rig.status()["motors_off_supported"] is True and sent() == 0
    moves = len(rig.journal("motion"))
    # Without the token nothing is sent.
    code, reply = off(csrf="0" * 64)
    assert code == 403 and reply["error"] == "csrf"
    with contextlib.suppress(urllib.error.HTTPError):
        web_request(rig.port, "/gimbal/motors-off").close()
    time.sleep(0.4)
    assert sent() == 0 and rig.status()["state"] == "active"
    # It stops the vehicle's gimbal too. A lost answer is no confirmation, and is asked for again.
    rig.control(owner="vehicle", drop_replies=1)
    code, reply = off()
    assert code == 200 and reply == {"ok": True, "confirmed": True}, reply
    assert sent() == 2
    wait_for(lambda: rig.status()["state"] == "ready" and rig.status()["stop_reason"] == "disarmed", "still active")
    wait_for(lambda: rig.status()["motors_latched_off"] is True, "the latch is not shown")
    code, reply = rig.drive("acquire")
    assert code == 409 and reply["error"] == "motors_latched_off" and "power" in reply["message"], reply
    rig.control(rearm=True, deaf=True)
    wait_for(lambda: rig.status()["state"] == "active", "not active again")
    code, reply = off()
    assert code == 504 and reply["error"] == "no_answer" and "may still be on" in reply["message"], reply
    rig.control(old=True)
    wait_for(lambda: rig.status()["motors_off_supported"] is False, "support still reported")
    code, reply = off()
    assert code == 503 and reply["error"] == "unsupported" and "too old" in reply["message"], reply
    rig.control(status=False)
    wait_for(lambda: rig.status()["freshness"] == "stale", "status did not become stale")
    code, reply = off()
    assert code == 503 and reply["error"] == "stale" and "lost" in reply["message"], reply
    rig.control()
    wait_for(lambda: rig.status()["freshness"] == "fresh", "status did not return")
    time.sleep(0.5)
    assert sent() == 2 and rig.status()["state"] == "active", "an old request was carried out later"
    assert len(rig.journal("motion")) == moves, "switching off caused a motion command"


@contextlib.contextmanager
def browser_page(rig):
    from playwright.sync_api import sync_playwright
    with sync_playwright() as playwright:
        chrome = os.environ.get("CHROME") or shutil.which("google-chrome") or shutil.which("chromium")
        browser = playwright.chromium.launch(executable_path=chrome)
        try:
            context = browser.new_context()
            page = context.new_page()
            page.goto(f"http://127.0.0.1:{rig.port}/login")
            page.fill("input[name=username]", "admin")
            page.fill("input[type=password]", "ardupilot")
            with page.expect_navigation():
                page.press("input[type=password]", "Enter")
            errors = []
            page.on("pageerror", lambda error: errors.append(str(error)))
            yield context, page, f"http://127.0.0.1:{rig.port}"
            assert not errors, errors
        finally:
            browser.close()


def expect_text(page, selector, text, timeout=6000):
    from playwright.sync_api import expect
    expect(page.locator(selector)).to_contain_text(text, timeout=timeout)


def test_browser(rig):
    from playwright.sync_api import expect
    with browser_page(rig) as (context, page, url):
        page.goto(url + "/")
        for selector, text in (("#gimbal-version", "sitl-mcu 1.0"), ("#gimbal-mode", "active / hold"),
                               ("#gimbal-owner", "none"), ("#gimbal-health", "ok"), ("#gimbal-faults", "none"),
                               ("#gimbal-pose", "Roll 0.0°, pitch"), ("#gimbal-freshness", "current")):
            expect_text(page, selector, text)
        rig.control(status=False)
        expect_text(page, "#gimbal-mode", "(stale)")
        expect_text(page, "#gimbal-freshness", "stale, ")
        rig.control()
        expect_text(page, "#gimbal-freshness", "current")
        # The page marks its own readings stale when the web server disappears.
        rig.stop("web")
        expect_text(page, "#gimbal-version", "(stale)")
        rig.start("web")
        expect_text(page, "#gimbal-freshness", "current")

        rig.control(state="ready")
        page.goto(url + "/parameters")
        page.click("#gimbal-parameters summary")
        field = page.locator(".field", has=page.locator("#gimbal-param-pitch_rate_max"))
        field.locator("input").fill("25")
        field.locator("button").click()
        expect_text(page, ".field:has(#gimbal-param-pitch_rate_max) output", "Saved and read back: 25")
        assert rig.parameter("pitch_rate_max")["value"] == 25, "script does not see the browser's setting"
        field.locator("input").fill("99")
        field.locator("button").click()
        expect_text(page, ".field:has(#gimbal-param-pitch_rate_max) output", "within the limits")
        assert rig.parameter("pitch_rate_max")["value"] == 25
        assert page.locator("#gimbal-param-yaw_kp").is_disabled()
        # Only the reply is lost: the page retries and the setting is stored once.
        writes, lost = len(rig.journal("stored")), []
        def lose_reply(route):
            if lost:
                route.continue_()
            else:
                lost.append(route.fetch())
                route.abort()
        page.route("**/gimbal/parameters", lose_reply)
        field.locator("input").fill("35")
        field.locator("button").click()
        expect_text(page, ".field:has(#gimbal-param-pitch_rate_max) output", "Saved and read back: 35")
        assert lost and len(rig.journal("stored")) == writes + 1
        assert rig.save("pitch_rate_max", 45)[0] == 200
        page.reload()
        page.click("#gimbal-parameters summary")
        expect(page.locator("#gimbal-param-pitch_rate_max")).to_have_value("45")

        rig.control()
        wait_for(lambda: rig.status()["state"] == "active", "state not reported")
        page.goto(url + "/live", wait_until="domcontentloaded")
        expect_text(page, "#gimbal-control", "Control owner: none")
        page.check("#manual-enable")
        expect_text(page, "#control-status", "enabled")
        moves = len(rig.moves())
        def hold():
            button = page.locator("[data-direction=right]")
            button.scroll_into_view_if_needed()
            box = button.bounding_box()
            page.mouse.move(box["x"] + 5, box["y"] + 5)
            page.mouse.down()
        hold()
        wait_for(lambda: len(rig.moves()) > moves + 2, "holding the button did not move the gimbal")
        page.mouse.up()
        wait_for(lambda: rig.journal("motion")[-1]["payload"] == "0000", "release did not stop the gimbal", 1)
        rig.control(owner="vehicle")
        expect_text(page, "#gimbal-control", "vehicle")
        expect(page.locator("#manual-enable")).not_to_be_checked()
        page.locator("#manual-enable").click()
        expect_text(page, "#control-status", "Another controller")
        rig.control()
        expect_text(page, "#gimbal-control", "Control owner: none")
        page.check("#manual-enable")
        expect(page.locator("#live-center")).to_be_enabled()
        moves = len(rig.moves())
        hold()
        wait_for(lambda: len(rig.moves()) > moves, "holding the button did not move the gimbal")
        context.set_offline(True)
        time.sleep(0.6)
        assert rig.journal("motion")[-1]["payload"] == "0000", "motion continued after the browser disconnected"
        moves = len(rig.moves())
        wait_for(lambda: rig.status()["camera_control"] == "none", "lease did not expire", 8)
        context.set_offline(False)
        time.sleep(0.6)
        assert len(rig.moves()) == moves, "motion was replayed after reconnecting"
        page.mouse.up()
    print("PASS browser status, settings, motion and disconnect")


def test_browser_motors_off(rig):
    from playwright.sync_api import expect
    sent = lambda: len(rig.journal("disarmed"))
    with browser_page(rig) as (_context, page, url):
        posts = []
        page.on("request", lambda item: posts.append(item.url) if "motors-off" in item.url else None)
        rig.control(rearm=True, owner="vehicle")
        before, moves = sent(), len(rig.journal("motion"))
        page.goto(url + "/")
        button, result = page.locator("#gimbal-off"), "#gimbal-off-result"
        expect(button).to_be_enabled()
        time.sleep(1.5)
        page.reload()
        expect(button).to_be_enabled()
        assert not posts and sent() == before, "loading the page switched the motors off"

        # Sent is not confirmed. A double click is one request.
        rig.control(owner="vehicle", deaf=True)
        time.sleep(0.3)
        button.dblclick()
        expect_text(page, result, "Waiting for the gimbal")
        expect(button).to_be_disabled()
        rig.control(owner="vehicle")
        expect_text(page, result, "confirmed that its motors are off")
        assert len(posts) == 1 and sent() == before + 1, (posts, sent())
        expect_text(page, "#gimbal-mode", "Motors off until the power is switched off and on")
        expect(button).to_be_enabled()
        time.sleep(2.5)
        expect_text(page, result, "confirmed that its motors are off")
        # The message ends when something else switches the motors on.
        rig.control(rearm=True)
        expect(page.locator(result)).to_have_text("", timeout=6000)

        rig.control(deaf=True)
        time.sleep(0.3)
        button.click()
        expect_text(page, result, "may still be on. Press again")
        expect(button).to_be_enabled()
        rig.control()
        time.sleep(2.5)
        assert len(posts) == 2 and sent() == before + 1, "the page tried again by itself"
        # The connection to the camera fails during the request.
        page.route("**/gimbal/motors-off", lambda route: route.abort())
        button.click()
        expect_text(page, result, "may still be on. Press again")
        page.unroute("**/gimbal/motors-off")
        time.sleep(1.5)
        assert sent() == before + 1
        rig.control(old=True)
        expect_text(page, result, "too old")
        expect(button).to_be_disabled()
        rig.control(status=False)
        expect_text(page, result, "link to the gimbal is lost")
        expect(button).to_be_disabled()
        rig.control()
        expect(button).to_be_enabled()
        expect(page.locator(result)).to_have_text("")
        # A new web server has a new token, and the open page still works.
        rig.stop("web")
        expect_text(page, result, "link to the gimbal is lost")
        rig.start("web")
        expect(button).to_be_enabled(timeout=6000)

        # Every language, on phones.
        for width in (320, 390):
            page.set_viewport_size({"width": width, "height": 640})
            for language, label in (("en", "Motors off"), ("zh", "关闭电机"), ("ja", "モーターを切る")):
                _context.add_cookies([{"name": "lang", "value": language, "url": url}])
                page.goto(url + "/")
                expect(button).to_have_text(label)
                expect(button).to_be_enabled()
                box = button.bounding_box()
                assert box["height"] >= 44 and box["x"] >= 0 and box["x"] + box["width"] <= width, (width, language, box)
                texts = page.evaluate("[GimbalText.offSending,GimbalText.offDone,GimbalText.offOld,GimbalText.offLost,GimbalText.offNoAnswer]")
                assert len(set(texts)) == 5 and (language == "en" or not any(text.isascii() for text in texts)), texts
                page.evaluate("t => { document.getElementById('gimbal-off-result').textContent = t }", max(texts, key=len))
                box = page.locator(result).bounding_box()
                assert box["x"] >= 0 and box["x"] + box["width"] <= width, (width, language, box)
        assert len(rig.journal("motion")) == moves, "switching off caused a motion command"
    print("PASS browser motors off")


def data_off(rig):
    code, reply = rig.post("/gimbal/motors-off", {})
    return rig.status()["motors_off_supported"], code, reply["error"]


def test_stock(rig, browser):
    wait_for(lambda: rig.status()["pose"]["freshness"] == "fresh", "no pose from the stock gimbal")
    data = rig.status()
    assert data["camera_running"] and data["freshness"] == "unavailable", data
    for name in ("age_ms", "state", "mode", "control_owner", "health", "faults", "boot_id", "uptime_ms"):
        assert data[name] is None, (name, data)
    code, data = rig.get("/gimbal/parameters.json")
    assert code == 200 and not data["available"] and data["error"] == "unavailable" and data["parameters"] == []
    code, reply = rig.save("yaw_rate_max", 20)
    assert code == 503 and reply["error"] == "unavailable"
    assert data_off(rig) == (False, 503, "unsupported")
    lease = rig.acquire()
    before = rig.status()["pose"]["yaw_deg"]
    assert rig.drive("right", lease, value=30, seq=1)[0] == 200
    wait_for(lambda: rig.status()["pose"]["yaw_deg"] > before + 2, "stock gimbal did not move")
    with web_form(rig.port, "/live/control", rig.status()["csrf"], {"action": "release", "lease": lease}) as response:
        assert response.headers.get_content_type() == "text/plain"
    if browser:
        with browser_page(rig) as (_context, page, url):
            page.goto(url + "/")
            for name in ("mode", "owner", "health", "faults", "freshness"):
                expect_text(page, f"#gimbal-{name}", "Unavailable")
            expect_text(page, "#gimbal-pose", "Roll 0.0°")
            expect_text(page, "#gimbal-off-result", "too old")
            assert page.locator("#gimbal-off").is_disabled()
            page.goto(url + "/parameters")
            page.click("#gimbal-parameters summary")
            expect_text(page, "#gimbal-parameters-status", "does not offer settings")
    # A gimbal that is gone is not called old.
    rig.stop("gimbal")
    wait_for(lambda: rig.status()["pose"]["freshness"] == "stale", "pose did not become stale")
    assert data_off(rig) == (None, 503, "stale")
    log = (rig.work / "gimbal.log").read_text()
    assert "rejected" not in log, log


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=pathlib.Path, help="A8 SITL build directory")
    parser.add_argument("--no-browser", action="store_true", help="skip the browser part, and say so")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    if not args.no_browser:
        try:
            import playwright.sync_api  # noqa: F401
        except ImportError:
            sys.exit("BLOCKED: the browser part needs the Python playwright package (or use --no-browser)")
    for replacement in (True, False):
        work = pathlib.Path(tempfile.mkdtemp(prefix="gimbal-mcu-web-"))
        print(f"{'replacement messages' if replacement else 'stock'}: logs in {work}", flush=True)
        with Rig(args.build.resolve(), work, replacement) as rig:
            if not replacement:
                test_stock(rig, not args.no_browser)
                continue
            for test in (test_status, test_parameters, test_motion, test_motors_off, test_reconnection):
                test(rig)
                print("PASS", test.__name__, flush=True)
            if not args.no_browser:
                test_browser(rig)
                test_browser_motors_off(rig)
        shutil.rmtree(work)
    print("PASS gimbal MCU web: " + ("browser part NOT RUN" if args.no_browser else "scripts and browser"))


if __name__ == "__main__":
    main()
