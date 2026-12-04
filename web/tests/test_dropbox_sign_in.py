#!/usr/bin/env python3
"""Dropbox sign-in on the Cloud Upload tab (web/APC_CloudSignIn.h), against a fake Dropbox token server on loopback
TLS: the link to Dropbox's page (PKCE, no redirect), the pasted code exchanged with the verifier, the token saved for
the uploader with no app secret, mistyped and used codes, cancelling, and a camera that cannot reach Dropbox.
Usage: test_dropbox_sign_in.py <RPi web host binary> <its test root>"""
import base64
import hashlib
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
APP_KEY = "test-app-key"  # what the test build is compiled with

lock = threading.Lock()
dropbox = {}


def reset_dropbox(**changes):
    with lock:
        dropbox.clear()
        dropbox.update(challenge=None, requests=[], answer="ok")
        dropbox.update(changes)


class Dropbox(http.server.BaseHTTPRequestHandler):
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
            dropbox["requests"].append((self.path, form))
            if self.path != "/oauth2/token":
                return self.reply(404, {"error": "not_found"})
            if dropbox["answer"] == "invalid_client":
                return self.reply(400, {"error": "invalid_client", "error_description": "Invalid client_id"})
            assert set(form) == {"code", "grant_type", "code_verifier", "client_id"}, form  # no app secret
            assert form["grant_type"] == "authorization_code" and form["client_id"] == APP_KEY, form
            # The verifier must be the one whose hash was in the link the user opened.
            digest = hashlib.sha256(form["code_verifier"].encode()).digest()
            challenge = base64.urlsafe_b64encode(digest).decode().rstrip("=")
            if form["code"] != "GOOD-code_123" or challenge != dropbox["challenge"]:
                return self.reply(400, {"error": "invalid_grant", "error_description": "code doesn't exist or has expired"})
            return self.reply(200, {"access_token": "sl.u.ACCESS", "token_type": "bearer", "expires_in": 14400,
                                    "refresh_token": "DBX-REFRESH", "scope": "files.content.write files.metadata.read",
                                    "uid": "1", "account_id": "dbid:x"})


def token_requests():
    with lock:
        return len(dropbox["requests"])


shutil.rmtree(root, ignore_errors=True)
(root / "app").mkdir(parents=True)
(root / "mnt" / "capture").mkdir(parents=True)
shutil.copytree(repo / "web" / "webroot", root / "webroot")
(root / "app" / "web.pass").write_text("initial-password\n", encoding="utf-8")
os.chmod(root / "app" / "web.pass", 0o600)
(root / "soc-temperature").write_text("45000\n", encoding="ascii")
shutil.copy(repo / "packaging" / "rpi_libcam_caddx" / "camera.ini", root / "app" / "camera.ini")
rclone_config = root / "app" / "rclone.conf"
state_file = Path(str(rclone_config) + ".dropbox-signin")

directory = tempfile.mkdtemp(prefix="dropbox-sign-in-")
reset_dropbox()
server, cert = fake.start_server(directory, Dropbox)
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    port = listener.getsockname()[1]
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    closed_port = listener.getsockname()[1]
environment = {**os.environ, "CAMERA_APP_RCLONE_CONFIG": str(rclone_config), "CAMERA_APP_UPLOAD_CA_FILE": cert,
               "CAMERA_APP_UPLOAD_TEST_ENDPOINT": f"localhost:{server.server_address[1]}"}
web = None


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


def post(path, csrf, **fields):
    status, body = request("POST", path, urllib.parse.urlencode({"csrf": csrf, **fields}).encode())
    assert status == 200, (path, status, body[:300])
    return json.loads(body)


attempt = ""  # which sign-in this "page" started: the start reply gives it, and every later request sends it back


def start(csrf):
    """Starts a sign-in; returns the link's query, and tells the fake Dropbox the challenge in it."""
    global attempt
    reply = post("/upload-dropbox-start", csrf)
    assert reply["state"] == "link" and set(reply) == {"state", "url", "attempt"}, reply
    assert re.fullmatch(r"[0-9a-f]{32}", reply["attempt"]), reply
    attempt = reply["attempt"]
    url = urllib.parse.urlsplit(reply["url"])
    assert (url.scheme, url.netloc, url.path) == ("https", "www.dropbox.com", "/oauth2/authorize"), reply
    query = dict(urllib.parse.parse_qsl(url.query, strict_parsing=True))
    with lock:
        dropbox["challenge"] = query["code_challenge"]
    return query


try:
    csrf = start_web(environment)
    _, page = request("GET", "/parameters")
    assert "id=dropbox-sign-in>Sign in with Dropbox<" in page

    # Without the page's CSRF token nothing happens, and the page script gets a plain refusal.
    for path in ("/upload-dropbox-start", "/upload-dropbox-finish"):
        status, _ = request("POST", path, b"code=GOOD-code_123")
        assert status == 403 and not state_file.exists(), (path, status)

    # The link to Dropbox's page asks for a code shown to the user (no redirect), a refresh token, only the
    # permissions the uploader needs, and carries only the hash of the verifier, which stays on the camera.
    query = start(csrf)
    assert query == {"client_id": APP_KEY, "response_type": "code", "token_access_type": "offline",
                     "scope": "files.metadata.read files.content.write", "code_challenge": query["code_challenge"],
                     "code_challenge_method": "S256"}, query
    assert re.fullmatch(r"[A-Za-z0-9_-]{43}", query["code_challenge"]), query
    verifier = re.search(r"^verifier=(.*)$", state_file.read_text(), re.M).group(1)
    assert re.fullmatch(r"[A-Za-z0-9_-]{43}", verifier) and oct(state_file.stat().st_mode & 0o777) == "0o600"
    # A new sign-in makes a new verifier.
    assert start(csrf)["code_challenge"] != query["code_challenge"]

    # Nothing pasted, or something that is not a code: asked again, without bothering Dropbox.
    for code in ("", "  ", "a b", "<script>", "x" * 300):
        reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code=code)
        assert reply["state"] == "retry" and "Paste the code" in reply["message"], (code, reply)
    assert token_requests() == 0
    # A mistyped (or used, or old) code: Dropbox refuses it, and the sign-in is kept for a correct copy.
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code="WRONG-code")
    assert reply["state"] == "retry" and "did not accept" in reply["message"] and state_file.exists(), reply

    # The right code, pasted with the spaces and line break a copy often brings: the token is saved for the uploader,
    # with the app key and no app secret, and other remotes are kept.
    rclone_config.write_text("[other]\ntype = sftp\ntoken = keepme\n", encoding="utf-8")
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code=" GOOD-code_123\r\n")
    assert reply["state"] == "done" and "Signed in to Dropbox" in reply["message"], reply
    config = rclone_config.read_text(encoding="utf-8")
    section = config[config.index("[dropbox]"):]
    assert section.startswith(f"[dropbox]\ntype = dropbox\nclient_id = {APP_KEY}\ntoken = ") and "client_secret" not in section, section
    token = json.loads(re.search(r"^token = (.*)$", section, re.M).group(1))
    assert token["access_token"] == "sl.u.ACCESS" and token["refresh_token"] == "DBX-REFRESH" and \
        token["token_type"] == "bearer" and re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ", token["expiry"]), token
    assert "[other]\ntype = sftp\ntoken = keepme" in config and oct(rclone_config.stat().st_mode & 0o777) == "0o600"
    assert not state_file.exists()
    _, page = request("GET", "/parameters")
    assert "Signed in to Dropbox." in page and ">Sign out<" in page
    for secret in ("sl.u.ACCESS", "DBX-REFRESH", verifier):
        assert secret not in page, secret
    # The same code again: that sign-in is over.
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code="GOOD-code_123")
    assert reply["state"] == "failed" and "expired or was cancelled" in reply["message"], reply

    # Cancelling forgets the verifier, so a code from that sign-in is no use.
    reset_dropbox()
    start(csrf)
    assert post("/upload-dropbox-cancel", csrf, attempt=attempt) == {"state": "none"} and not state_file.exists()
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code="GOOD-code_123")
    assert reply["state"] == "failed" and token_requests() == 0, reply

    # The longest code the page accepts, percent-encoding and all, reaches Dropbox whole, with the verifier and app key.
    reset_dropbox()
    start(csrf)
    long_code = "a-_" * 85 + "b"
    assert len(long_code) == 256
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code=long_code)
    path, form = dropbox["requests"][-1]
    assert path == "/oauth2/token" and form["code"] == long_code and form["client_id"] == APP_KEY and \
        form["grant_type"] == "authorization_code" and len(form["code_verifier"]) == 43, (path, form)

    # Two pages (two tabs): the sign-in started last is the camera's. A code for the older one is not exchanged, and
    # the older page cannot cancel the newer sign-in.
    reset_dropbox()
    start(csrf)
    first = attempt
    start(csrf)
    stale = post("/upload-dropbox-finish", csrf, attempt=first, code="GOOD-code_123")
    assert stale["state"] == "failed" and "Another sign-in was started" in stale["message"] and token_requests() == 0, stale
    assert post("/upload-dropbox-finish", csrf, code="GOOD-code_123")["state"] == "failed" and token_requests() == 0  # none
    assert post("/upload-dropbox-cancel", csrf, attempt=first) == {"state": "none"} and state_file.exists()
    # Signing out ends a sign-in still waiting.
    status, _ = request("POST", "/upload-credentials", urllib.parse.urlencode(
        {"csrf": csrf, "action": "remove", "service": "dropbox"}).encode())
    assert status == 200 and not state_file.exists() and "[dropbox]" not in rclone_config.read_text(encoding="utf-8")
    rclone_config.write_text(config, encoding="utf-8")  # signed in again, for what follows
    # The credentials and the sign-in beside them cannot be downloaded through the file pages.
    start(csrf)
    for name in (rclone_config, state_file):
        status, body = request("GET", "/file?download=1&path=" + urllib.parse.quote(str(name)))
        assert status == 403 and "verifier" not in body and "token" not in body, (name, status, body[:200])
    assert post("/upload-dropbox-cancel", csrf, attempt=attempt) == {"state": "none"}

    # Dropbox refuses the firmware's app: its reason is shown, and the saved sign-in is untouched.
    reset_dropbox(answer="invalid_client")
    start(csrf)
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code="GOOD-code_123")
    assert reply["state"] == "failed" and "invalid_client: Invalid client_id" in reply["message"], reply
    assert rclone_config.read_text(encoding="utf-8") == config

    # A camera that cannot reach Dropbox says so, and keeps the sign-in so Finish can be pressed again.
    reset_dropbox()
    start(csrf)
    csrf = start_web({**environment, "CAMERA_APP_UPLOAD_TEST_ENDPOINT": f"localhost:{closed_port}"})
    reply = post("/upload-dropbox-finish", csrf, attempt=attempt, code="GOOD-code_123")
    assert reply["state"] == "retry" and "cannot reach Dropbox" in reply["message"] and state_file.exists(), reply
    csrf = start_web(environment)
    assert post("/upload-dropbox-finish", csrf, attempt=attempt, code="GOOD-code_123")["state"] == "done"
finally:
    if web is not None:
        web.terminate()
        try:
            web.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            web.kill()
    server.shutdown()
    shutil.rmtree(directory, ignore_errors=True)
print("PASS Dropbox sign-in: PKCE link, pasted code exchanged, token saved privately without a secret, "
      "wrong codes, cancel and no internet")
