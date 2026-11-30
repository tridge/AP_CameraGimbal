"""Exercise the native sensor web entry point with a loopback camera."""

from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest


class SensorWebTest(unittest.TestCase):
    def test_readings(self):
        with tempfile.TemporaryDirectory() as directory, socket.socket() as reserve:
            binary = Path(directory) / "sensor-web"
            subprocess.run(["c++", "-std=gnu++17", "-Wall", "-Wextra", "-Werror",
                            Path(__file__).with_name("sensors.cpp"), "-o", binary], check=True)
            reserve.bind(("127.0.0.1", 0))
            port = reserve.getsockname()[1]
            reserve.close()

            def request(method, path, headers=None):
                http = HTTPConnection("127.0.0.1", port, timeout=6)
                try:
                    http.request(method, path, headers=headers or {})
                    response = http.getresponse()
                    return response.status, response.read()
                finally:
                    http.close()

            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as camera:
                camera.bind(("127.0.0.13", 5000))
                camera.settimeout(4)
                helper = Path(directory) / "frame"
                helper.write_text("#!/bin/sh\nexit 1\n")
                helper.chmod(0o700)
                app = subprocess.Popen([binary, "127.0.0.1", str(port), "127.0.0.13", helper, helper])
                try:
                    for _ in range(50):
                        try:
                            self.assertEqual(request("GET", "/")[0], 200)
                            break
                        except ConnectionRefusedError:
                            time.sleep(.02)
                    self.assertEqual(request("GET", "/range")[0], 404)
                    self.assertEqual(request("POST", "/range")[0], 403)
                    self.assertEqual(request("GET", "/thermal.png")[0], 503)
                    self.assertEqual(request("GET", "/temperatures")[0], 503)
                    helper.write_text("#!/bin/sh\nprintf garbage\n")
                    self.assertEqual(request("GET", "/thermal.png")[0], 503)
                    helper.write_text("#!/bin/sh\nprintf '\\211PNG\\r\\n\\032\\n'\n")
                    self.assertEqual(request("GET", "/thermal.png"), (200, b"\x89PNG\r\n\x1a\n"))
                    helper.write_text('#!/bin/sh\necho \'{"minimum_c":14.5}\'\n')
                    self.assertEqual(request("GET", "/temperatures"), (200, b'{"minimum_c":14.5}\n'))
                    with ThreadPoolExecutor() as pool:
                        for raw, status, body in [
                            (b"007B", 200, b'{"distance_m":12.3}'),
                            (b"0000", 200, b'{"distance_m":null}'),
                            (b"2710", 200, b'{"distance_m":1000.0}'),
                            (b"FFFF", 200, b'{"distance_m":null}'),
                            (b"BAD!", 503, b""),
                        ]:
                            result = pool.submit(request, "POST", "/range", {"X-C13-Measure": "1"})
                            packet, peer = camera.recvfrom(100)
                            self.assertEqual(packet, b"#TPUD2rSLR00" + b"%02X" % (sum(b"#TPUD2rSLR00") & 255))
                            reply = b"#TPDU2rSLR" + raw
                            camera.sendto(reply + b"%02X" % (sum(reply) & 255), peer)
                            self.assertEqual(result.result(), (status, body))
                finally:
                    app.terminate()
                    app.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()
