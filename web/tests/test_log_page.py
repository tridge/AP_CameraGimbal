#!/usr/bin/env python3
"""The Debug page shows one log at a time, chosen from a drop-down (the camera app's, or the web server's), with a plain text
and a download link. The web server's log is the file its standard error goes to.
Usage: test_log_page.py <RPi web host binary> <its test root>"""
import base64
import http.client
import os
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

binary = Path(sys.argv[1]).resolve()
root = Path(sys.argv[2]).resolve()
repo = Path(__file__).resolve().parents[2]
shutil.rmtree(root, ignore_errors=True)
(root / "app").mkdir(parents=True)
shutil.copytree(repo / "web" / "webroot", root / "webroot")
(root / "app" / "web.pass").write_text("initial-password\n", encoding="utf-8")
os.chmod(root / "app" / "web.pass", 0o600)
(root / "soc-temperature").write_text("45000\n", encoding="ascii")
(root / "app" / "camera.ini").write_text("[mavlink]\n", encoding="utf-8")
web_log = root / "web.log"
JOURNAL = {"app"}  # logs this build reads from the journal, not from a file


def free_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def stop(web):
    web.terminate()
    try:
        web.wait(timeout=5)
    except subprocess.TimeoutExpired:
        web.kill()
        web.wait()


def run(stderr):
    port = free_port()
    web = subprocess.Popen([str(binary), "-p", str(port)], stdout=subprocess.DEVNULL, stderr=stderr)

    def get(path):
        headers = {"Authorization": "Basic " + base64.b64encode(b"admin:initial-password").decode()}
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        connection.request("GET", path, headers=headers)
        response = connection.getresponse()
        result = response.status, dict((k.lower(), v) for k, v in response.getheaders()), response.read().decode()
        connection.close()
        return result

    deadline = time.monotonic() + 5
    while True:
        try:
            get("/log")
            return web, get
        except OSError:
            if web.poll() is not None or time.monotonic() >= deadline:
                stop(web)
                raise
            time.sleep(0.05)


# The web server's standard error is a file: its log can be chosen, read, and downloaded.
with open(web_log, "wb") as stderr:
    web, get = run(stderr)
try:
    status, _, page = get("/log")
    assert status == 200 and '<select id=log-file name=file aria-label="Debug">' in page, page[:300]
    assert '<option value=app selected>Camera app</option>' in page and '<option value=web>Web server</option>' in page
    (root / "web.log.1").write_text("OLD-SEGMENT\n")  # what the start-up script keeps of the log when it truncates it
    status, _, page = get("/log?file=web")
    assert status == 200 and '<option value=web selected>Web server</option>' in page, page[:300]
    assert page.index("OLD-SEGMENT") < page.index("listening on")  # the older part first
    status, _, text = get("/log.txt?file=web")
    assert text.index("OLD-SEGMENT") < text.index("listening on")
    secret_file = root / "elsewhere.txt"
    secret_file.write_text("NOT-A-LOG\n")
    (root / "web.log.1").unlink()
    (root / "web.log.1").symlink_to(secret_file)  # an older part that is a link to another file is not read
    status, _, text = get("/log.txt?file=web")
    assert status == 200 and "NOT-A-LOG" not in text and "listening on" in text, text[:200]
    (root / "web.log.1").unlink()
    (root / "web.log.1").write_text("OLD-SEGMENT\n")
    assert f"<code>{web_log}</code>" in page and "listening on" in page, page[:600]
    assert 'name=next value="/log?file=web"' in page  # changing the language keeps this log
    assert "<button type=submit>Apply</button>" in page
    assert "/log.txt?file=web" in page and "/log.txt?file=web&amp;download=1" in page
    status, headers, text = get("/log.txt?file=web")
    assert status == 200 and headers["content-type"].startswith("text/plain") and "listening on" in text
    assert "content-disposition" not in headers
    status, headers, text = get("/log.txt?file=web&download=1")
    assert status == 200 and "listening on" in text
    assert headers["content-disposition"] == 'attachment; filename="web.log"', headers  # the file's own name
    status, _, page = get("/log?file=nonsense")  # an unknown log shows the camera app's
    assert status == 200 and '<option value=app selected>' in page
    # Only the logs in the table can be chosen: nothing in the address names another file (a path, "..", or another
    # parameter) and nothing but the table's files is ever sent, as a page, as text or as a download.
    secret = Path("/etc/passwd").read_text()[:40]
    for query in ("file=/etc/passwd", "file=../../etc/passwd", "file=web/../../etc/passwd", "file=app&path=/etc/passwd",
                  "file=web&path=/etc/passwd&download=1", "path=/etc/passwd&file=/etc/passwd&download=1",
                  "file=%2Fetc%2Fpasswd", "file=app%00/etc/passwd", "file[]=/etc/passwd"):
        for route in ("/log?", "/log.txt?"):
            status, headers, body = get(route + query)
            assert status == 200 and secret not in body, (route + query, status, body[:200])
            if route == "/log?":  # always one of the two logs, the camera app's when the name is not one of them
                assert re.search(r"<option value=(app|web) selected>", body), (query, body[:300])
            if "download=1" in query and route == "/log.txt?":
                assert headers.get("content-disposition", "").startswith('attachment; filename="') and \
                    re.fullmatch(r"[\w.-]+", headers["content-disposition"].split('"')[1]), headers
    # Every log in the drop-down is a file that exists (the RPi's camera app log is the journal's, not a file).
    status, _, page = get("/log")
    ids = re.findall(r"<option value=(\w+)", re.search(r"<select id=log-file.*?</select>", page, re.S).group(0))
    assert ids[:2] == ["app", "web"], ids
    for log_id in ids:
        status, _, shown = get("/log?file=" + log_id)
        files = re.findall(r"<code>([^<]+)</code>", shown)
        if log_id in JOURNAL:
            assert not files, (log_id, files)
            continue
        assert status == 200 and len(files) == 1 and Path(files[0]).is_file(), (log_id, files)
        assert "Unable to read log" not in shown, log_id
    status, headers, script = get("/log.js")
    assert status == 200 and "javascript" in headers["content-type"] and "log-file" in script
    web_log.rename(root / "web-renamed.log")  # the page reads the file the web server writes, not a name
    status, _, page = get("/log?file=web")
    assert status == 200 and "listening on" in page and "Unable to read log" not in page, page[:300]
    if sys.platform != "darwin":  # macOS reads the log by name, so not once it is deleted
        (root / "web-renamed.log").unlink()
        status, _, page = get("/log?file=web")
        assert status == 200 and "listening on" in page, page[:300]
        status, headers, _ = get("/log.txt?file=web&download=1")  # a deleted log has no name to download as
        assert headers["content-disposition"] == 'attachment; filename="web.log"', headers
finally:
    stop(web)

# Standard error that is not a file (here /dev/null, as with the systemd journal): the web server's log is not offered.
web, get = run(subprocess.DEVNULL)
try:
    status, _, page = get("/log?file=web")
    assert status == 200 and "<option value=web" not in page and "<option value=app selected>" in page, page[:600]
    status, headers, _ = get("/log.txt?file=web&download=1")
    assert status != 200 or "web" not in headers.get("content-disposition", ""), headers
finally:
    stop(web)
print("PASS Debug page: log chosen from a drop-down, web server log shown and downloadable")
