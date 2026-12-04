#!/usr/bin/env python3
"""Google Drive sign-in on the Cloud Upload tab (web/APC_CloudSignIn.h), against a fake Google sign-in server on
loopback TLS: the code shown, waiting for the user, Google's pace, the token saved for the uploader, refusals,
cancelling, and a camera that cannot reach Google.
Usage: test_google_sign_in.py <RPi web host binary> <its test root>"""
import base64
import http.client
import http.server
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(repo / "camera_app" / "tests"))
import test_gdrive as fake  # noqa: E402  (its loopback TLS server)

binary = Path(sys.argv[1]).resolve()
root = Path(sys.argv[2]).resolve()
CLIENT_ID = "test-client.apps.googleusercontent.com"  # what the test build is compiled with
CLIENT_SECRET = "GOCSPX-test"

lock = threading.Lock()
google = {}


def reset_google(**changes):
    with lock:
        google.clear()
        google.update(start="ok", token=["authorization_pending"], requests=[], interval=1, device="dev-code/1+2=")
        google.update(changes)


class Google(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, status, obj):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        form = urllib.parse.parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
        form = {key: value[0] for key, value in form.items()}
        with lock:
            google["requests"].append((self.path, form))
            if self.path == "/device/code":
                if google["start"] == "invalid_client":
                    return self.reply(401, {"error": "invalid_client", "error_description": "The OAuth client was not found."})
                assert form == {"client_id": CLIENT_ID, "scope": "https://www.googleapis.com/auth/drive.file"}, form
                return self.reply(200, {"device_code": google["device"], "user_code": "ABCD-EFGH",
                                        "verification_url": "https://www.google.com/device",
                                        "expires_in": 1800, "interval": google["interval"]})
            if self.path == "/token":
                assert form == {"client_id": CLIENT_ID, "client_secret": CLIENT_SECRET, "device_code": google["device"],
                                "grant_type": "urn:ietf:params:oauth:grant-type:device_code"}, form
                answer = google["token"].pop(0) if len(google["token"]) > 1 else google["token"][0]
                if answer == "allow":
                    return self.reply(200, {"access_token": "ya29.ACCESS", "expires_in": 3599, "refresh_token": "1//REFRESH",
                                            "scope": "https://www.googleapis.com/auth/drive.file", "token_type": "Bearer"})
                return self.reply(428 if answer == "authorization_pending" else 403 if answer == "slow_down" else 400,
                                  {"error": answer})
        self.reply(404, {"error": "not_found"})


def token_requests():
    with lock:
        return sum(1 for path, _ in google["requests"] if path == "/token")


shutil.rmtree(root, ignore_errors=True)
(root / "app").mkdir(parents=True)
(root / "mnt" / "capture").mkdir(parents=True)
shutil.copytree(repo / "web" / "webroot", root / "webroot")
(root / "app" / "web.pass").write_text("initial-password\n", encoding="utf-8")
os.chmod(root / "app" / "web.pass", 0o600)
(root / "soc-temperature").write_text("45000\n", encoding="ascii")
shutil.copy(repo / "packaging" / "rpi_libcam_caddx" / "camera.ini", root / "app" / "camera.ini")
rclone_config = root / "app" / "rclone.conf"
state_file = Path(str(rclone_config) + ".google-signin")

directory = tempfile.mkdtemp(prefix="google-sign-in-")
reset_google()
server, cert = fake.start_server(directory, Google)
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    port = listener.getsockname()[1]
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    closed_port = listener.getsockname()[1]
environment = {**os.environ, "CAMERA_APP_RCLONE_CONFIG": str(rclone_config), "CAMERA_APP_UPLOAD_CA_FILE": cert,
               "CAMERA_APP_UPLOAD_TEST_ENDPOINT": f"localhost:{server.server_address[1]}"}
web = None


def start_web(env):
    """(Re)starts the web service; returns the page's CSRF token."""
    global web
    if web is not None:
        web.terminate()
        web.communicate(timeout=5)
    web = subprocess.Popen([str(binary), "-p", str(port)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    deadline = time.monotonic() + 5
    while True:
        try:
            _, page = request("GET", "/parameters")
            return re.search(r'name=csrf value="([^"]+)"', page).group(1)
        except OSError:
            if time.monotonic() > deadline or web.poll() is not None:
                raise
            time.sleep(0.05)


def request(method, path, body=None):
    headers = {"Authorization": "Basic " + base64.b64encode(b"admin:initial-password").decode()}
    if body is not None:
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    connection.request(method, path, body=body, headers=headers)
    response = connection.getresponse()
    result = response.status, response.read().decode("utf-8", "replace")
    connection.close()
    return result


def post(path, csrf, **fields):
    status, body = request("POST", path, urllib.parse.urlencode({"csrf": csrf, **fields}).encode())
    assert status == 200, (path, status, body[:300])
    return json.loads(body)


attempt = ""  # which sign-in this "page" started: the start reply gives it, and every later request sends it back


def google_start(csrf):
    global attempt
    reply = post("/upload-google-start", csrf)
    attempt = reply.get("attempt", "")
    return reply


def page_post(path, csrf):
    return post(path, csrf, attempt=attempt)


def wait_for_google(csrf, interval=1):
    """Polls as the page does, once Google's interval has passed."""
    time.sleep(interval + 0.1)
    return page_post("/upload-google-poll", csrf)


try:
    csrf = start_web(environment)
    _, page = request("GET", "/parameters")
    assert "id=google-sign-in>Sign in with Google<" in page

    # Without the page's CSRF token nothing happens, and the page script gets a plain refusal.
    status, _ = request("POST", "/upload-google-start", b"")
    assert status == 403 and not google["requests"], status

    # The code and Google's address for the page; the device code stays on the camera, readable only by it.
    reply = google_start(csrf)
    assert re.fullmatch(r"[0-9a-f]{32}", reply.pop("attempt")), reply
    assert reply == {"state": "code", "code": "ABCD-EFGH", "url": "https://www.google.com/device", "interval": 1}, reply
    assert oct(state_file.stat().st_mode & 0o777) == "0o600" and "dev-code/1+2=" in state_file.read_text()
    # Google is not asked again before its interval has passed.
    assert page_post("/upload-google-poll", csrf) == {"state": "pending"} and token_requests() == 0
    # Waiting for the user.
    assert wait_for_google(csrf) == {"state": "pending"} and token_requests() == 1
    # "Slow down" makes the camera wait 5 s longer between questions.
    with lock:
        google["token"] = ["slow_down", "authorization_pending"]
    assert wait_for_google(csrf) == {"state": "pending"} and token_requests() == 2
    assert wait_for_google(csrf) == {"state": "pending"} and token_requests() == 2
    assert "interval=6\n" in state_file.read_text()

    # A new sign-in replaces the old; once the user allows access, the token is saved for the uploader.
    rclone_config.write_text("[other]\ntype = sftp\ntoken = keepme\n", encoding="utf-8")
    reset_google(token=["authorization_pending", "allow"])
    assert google_start(csrf)["state"] == "code"
    assert wait_for_google(csrf) == {"state": "pending"}
    reply = wait_for_google(csrf)
    assert reply["state"] == "done" and "Signed in to Google Drive" in reply["message"], reply
    config = rclone_config.read_text(encoding="utf-8")
    section = config[config.index("[gdrive]"):]
    assert section.startswith(f"[gdrive]\ntype = drive\nclient_id = {CLIENT_ID}\nclient_secret = {CLIENT_SECRET}\n"
                              "scope = drive.file\n"), section
    token = json.loads(re.search(r"^token = (.*)$", section, re.M).group(1))
    assert token["access_token"] == "ya29.ACCESS" and token["refresh_token"] == "1//REFRESH" and \
        token["token_type"] == "Bearer" and re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ", token["expiry"]), token
    assert "[other]\ntype = sftp\ntoken = keepme" in config
    assert oct(rclone_config.stat().st_mode & 0o777) == "0o600"
    assert not state_file.exists() and page_post("/upload-google-poll", csrf)["state"] == "failed"
    _, page = request("GET", "/parameters")
    assert "Signed in to Google Drive." in page and ">Sign out<" in page
    for secret in ("ya29", "REFRESH", CLIENT_SECRET):
        assert secret not in page, secret

    # The user says no, or takes too long: the page is told, and the saved sign-in is untouched.
    for answer, words in (("access_denied", "not allowed"), ("expired_token", "expired")):
        reset_google(token=[answer])
        assert google_start(csrf)["state"] == "code"
        reply = wait_for_google(csrf)
        assert reply["state"] == "failed" and words in reply["message"], reply
        assert not state_file.exists() and rclone_config.read_text(encoding="utf-8") == config

    # Cancelling forgets the code.
    reset_google()
    assert google_start(csrf)["state"] == "code" and state_file.exists()
    assert page_post("/upload-google-cancel", csrf) == {"state": "none"} and not state_file.exists()
    assert page_post("/upload-google-poll", csrf)["state"] == "failed" and token_requests() == 0

    # Two pages (two tabs): the sign-in started last is the camera's. The older page is told and cannot take its
    # code, or cancel it, or sign the camera in to the wrong account.
    reset_google(token=["allow"])
    google_start(csrf)
    first = attempt
    google_start(csrf)
    assert attempt != first
    time.sleep(1.1)
    stale = post("/upload-google-poll", csrf, attempt=first)
    assert stale["state"] == "failed" and "Another sign-in was started" in stale["message"] and token_requests() == 0, stale
    assert post("/upload-google-poll", csrf)["state"] == "failed" and token_requests() == 0  # no attempt at all
    assert post("/upload-google-cancel", csrf, attempt=first) == {"state": "none"} and state_file.exists()
    assert page_post("/upload-google-poll", csrf)["state"] == "done"  # the newer page still completes
    # Signing out ends a sign-in still waiting, so a page left open cannot sign the camera in again.
    reset_google(token=["allow"])
    google_start(csrf)
    status, _ = request("POST", "/upload-credentials", urllib.parse.urlencode(
        {"csrf": csrf, "action": "remove", "service": "gdrive"}).encode())
    assert status == 200 and not state_file.exists() and "[gdrive]" not in rclone_config.read_text(encoding="utf-8")
    time.sleep(1.1)
    assert page_post("/upload-google-poll", csrf)["state"] == "failed" and token_requests() == 0

    # The credentials and the sign-in beside them cannot be downloaded through the file pages.
    google_start(csrf)
    for name in (rclone_config, state_file):
        status, body = request("GET", "/file?download=1&path=" + urllib.parse.quote(str(name)))
        assert status == 403 and "dev-code" not in body and "token" not in body, (name, status, body[:200])
    assert post("/upload-google-cancel", csrf, attempt=attempt) == {"state": "none"}

    # Google refuses the firmware's client: its reason is shown.
    reset_google(start="invalid_client")
    reply = google_start(csrf)
    assert reply["state"] == "failed" and "invalid_client: The OAuth client was not found." in reply["message"], reply

    # A camera that cannot reach Google says so.
    csrf = start_web({**environment, "CAMERA_APP_UPLOAD_TEST_ENDPOINT": f"localhost:{closed_port}"})
    reply = google_start(csrf)
    assert reply["state"] == "failed" and "cannot reach Google" in reply["message"], reply
    # And while waiting for the user, a lost connection only delays: the code is kept.
    csrf = start_web(environment)
    reset_google()
    assert google_start(csrf)["state"] == "code"
    csrf = start_web({**environment, "CAMERA_APP_UPLOAD_TEST_ENDPOINT": f"localhost:{closed_port}"})
    reply = wait_for_google(csrf)
    assert reply["state"] == "pending" and "cannot reach Google" in reply["message"] and state_file.exists(), reply
finally:
    if web is not None:
        web.terminate()
        try:
            web.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            web.kill()
    server.shutdown()
    shutil.rmtree(directory, ignore_errors=True)
print("PASS Google Drive sign-in: code shown, Google's pace kept, token saved privately, refusals, cancel and no internet")
