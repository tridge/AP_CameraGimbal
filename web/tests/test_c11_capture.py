"""Exercise the C11 Photos forms across HTTP and the private camera socket."""
import base64
import concurrent.futures
import http.client
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import time

binary, root = map(Path, sys.argv[1:])
root.mkdir(parents=True, exist_ok=True)
(root / "web.pass").write_text("test-password\n")
auth = base64.b64encode(b"admin:test-password").decode()
packet = struct.Struct("=II16sfi")
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    port = listener.getsockname()[1]


def request(path, token=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=8)
    try:
        headers = {"Authorization": "Basic " + auth}
        if token is not None:
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        conn.request("GET" if token is None else "POST", path,
                     None if token is None else "csrf=" + token, headers)
        response = conn.getresponse()
        return response.status, response.read()
    finally:
        conn.close()


with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as camera:
    camera.bind(("127.0.0.1", 0))
    (root / "ready").write_text(f"backend=c11\nmanual_port={camera.getsockname()[1]}\n")
    server = subprocess.Popen([binary.resolve(), "-p", str(port)],
                              env=dict(os.environ, CAMERA_APP_WEBROOT=str(Path("webroot").resolve())))
    try:
        for _ in range(100):
            try:
                status, html = request("/sensors")
                break
            except ConnectionRefusedError:
                time.sleep(0.02)
        else:
            raise RuntimeError("web service did not start")
        assert status == 200
        csrf = re.search(rb'name=csrf value="([0-9a-f]+)"', html)[1].decode()
        for suffix, action in (("capture", 10), ("record/start", 11), ("record/stop", 12)):
            path = "/sensors/" + suffix
            assert path.encode() in html
            if suffix != "capture":
                assert request(path, "invalid")[0] == 403
                camera.setblocking(False)
                try:
                    camera.recv(128)
                except BlockingIOError:
                    pass
                else:
                    raise AssertionError("invalid form reached the camera")
            camera.settimeout(3)
            with concurrent.futures.ThreadPoolExecutor(1) as executor:
                response = executor.submit(request, path, csrf)
                data, peer = camera.recvfrom(128)
                magic, requested, *_ = packet.unpack(data)
                assert (magic, requested) == (0x4D434131, action)
                camera.sendto(data, peer)
                assert response.result()[0] == 200
    finally:
        server.terminate()
        server.wait(timeout=5)
