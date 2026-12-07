#!/usr/bin/env python3
"""RPi Network parameters: video stream 1 URI shown and saved; host-owned address fields hidden.
Cloud Upload tab: settings saved and validated, credentials stored privately and never shown."""
import base64
import html.parser
import http.client
import os
import re
import shutil
import socket
import subprocess
import sys
import time
import urllib.parse
from pathlib import Path

binary = Path(sys.argv[1]).resolve()
root = Path(sys.argv[2]).resolve()
repo = Path(__file__).resolve().parents[2]
shutil.rmtree(root, ignore_errors=True)
(root / "app").mkdir(parents=True)
(root / "mnt" / "capture").mkdir(parents=True)
shutil.copytree(repo / "web" / "webroot", root / "webroot")
(root / "app" / "web.pass").write_text("initial-password\n", encoding="utf-8")
os.chmod(root / "app" / "web.pass", 0o600)
(root / "soc-temperature").write_text("45000\n", encoding="ascii")
# Start from the installed defaults, plus legacy address keys the RPi ignores.
camera_ini = root / "app" / "camera.ini"
camera_ini.write_text(
    (repo / "packaging" / "rpi_libcam_caddx" / "camera.ini").read_text(encoding="utf-8")
    .replace("telemetry = misb\n", "")
    + "interface = eth0\nprimary_address = 192.0.2.5/24\n",
    encoding="utf-8",
)


class Form(html.parser.HTMLParser):
    """Values the browser would submit from the parameters form."""

    def __init__(self):
        super().__init__()
        self.values = {}
        self.select = None
        self.first_option = None

    def handle_starttag(self, tag, attrs):
        a = dict(attrs)
        if "form" in a:  # belongs to another form, so the browser would not submit it here
            return
        if tag == "input" and a.get("name") and a.get("type") not in ("submit", "button"):
            if a.get("type") in ("checkbox", "radio") and "checked" not in a:
                return
            self.values[a["name"]] = a.get("value") or ""
        elif tag == "select" and a.get("name"):
            self.select, self.first_option = a["name"], None
        elif tag == "option" and self.select:
            if self.first_option is None:
                self.first_option = a.get("value", "")
                self.values.setdefault(self.select, self.first_option)
            if "selected" in a:
                self.values[self.select] = a.get("value", "")

    def handle_endtag(self, tag):
        if tag == "select":
            self.select = None


listener = socket.socket()
listener.bind(("127.0.0.1", 0))
port = listener.getsockname()[1]
listener.close()
rclone_config = root / "app" / "rclone.conf"
server = subprocess.Popen([str(binary), "-p", str(port)], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True,
                          env={**os.environ, "CAMERA_APP_RCLONE_CONFIG": str(rclone_config)})


def request(method, path, body=None):
    headers = {"Authorization": "Basic " + base64.b64encode(b"admin:initial-password").decode()}
    if body is not None:
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    connection.request(method, path, body=body, headers=headers)
    response = connection.getresponse()
    result = response.status, response.read().decode("utf-8", "replace")
    connection.close()
    return result


def parameters():
    status, page = request("GET", "/parameters")
    assert status == 200, (status, page[:500])
    form = Form()
    form.feed(page)
    return page, form.values


def save(values):
    return request("POST", "/parameters", urllib.parse.urlencode(values).encode())


try:
    deadline = time.monotonic() + 5
    while True:
        try:
            status, _ = request("GET", "/")
            break
        except OSError:
            if time.monotonic() > deadline or server.poll() is not None:
                raise
            time.sleep(0.05)

    page, values = parameters()
    assert values["video_telemetry"] == "misb", values
    assert "network_video1_uri" in values, sorted(values)
    assert "network_capture" in values
    # No raw thermal: neither the Detection tab, its panel nor its fields.
    assert "tab-detection" not in page and "parameters-detection" not in page and "detect_" not in page
    for hidden in ("network_interface", "network_primary_address",
                   "network_secondary_address", "network_gateway"):
        assert hidden not in values, hidden
    help_text = re.search(r"<div class=help>([^<]*)<code>\[network\] video1_uri</code>", page)
    assert help_text and "Requires camera app restart." not in help_text.group(1), help_text

    # The gimbal link offers suggestions but accepts any valid value.
    assert "network_uart_device_override" in values, sorted(values)
    assert "list=uart_device_override_choices" in page and "<datalist id=uart_device_override_choices>" in page
    for choice in ("/dev/ttyAMA0", "udp://192.168.144.15:15002"):
        assert f'<option value="{choice}">' in page, choice
    values["network_uart_device_override"] = "udp://192.168.144.15:15002"
    status, body = save(values)
    assert status in (200, 303), (status, re.sub(r"<[^>]+>", " ", body)[:600])
    link_saved = camera_ini.read_text(encoding="utf-8")
    assert re.search(r'^uart_device_override = "?udp://192\.168\.144\.15:15002"?$', link_saved, re.M), link_saved
    for invalid in ("/etc/passwd", "/dev/../etc/passwd", "udp://example.com:15002",
                    "udp://192.168.144.15", "udp://192.168.144.15:0", "tcp://example.com:1",
                    "tcp://192.168.144.15", "tcp://192.168.144.15:0", "http://192.168.144.15:1"):
        _, values = parameters()
        values["network_uart_device_override"] = invalid
        save(values)
        assert camera_ini.read_text(encoding="utf-8") == link_saved, invalid
    _, values = parameters()
    assert values["network_uart_device_override"] == "udp://192.168.144.15:15002"
    values["network_uart_device_override"] = "tcp://192.168.144.15:15002"
    assert save(values)[0] in (200, 303)
    assert re.search(r'^uart_device_override = "?tcp://192\.168\.144\.15:15002"?$', camera_ini.read_text(encoding="utf-8"), re.M)
    _, values = parameters()
    values["network_uart_device_override"] = "/dev/ttyAMA0"
    assert save(values)[0] in (200, 303)
    assert re.search(r'^uart_device_override = "?/dev/ttyAMA0"?$', camera_ini.read_text(encoding="utf-8"), re.M)

    _, values = parameters()
    values["network_video1_uri"] = "rtsp://10.0.2.100:9000/camera/main"
    status, body = save(values)
    assert status in (200, 303), (status, body[:500])
    saved = camera_ini.read_text(encoding="utf-8")
    assert re.search(r'^telemetry = "?misb"?$', saved, re.M), saved
    assert re.search(r"^video1_uri = \"?rtsp://10\.0\.2\.100:9000/camera/main\"?$", saved, re.M), saved
    # Hidden fields are not rewritten: the ignored legacy values stay as they were.
    assert "primary_address = 192.0.2.5/24" in saved, saved

    for invalid in ("10.0.2.100", "ftp://10.0.2.100/video1", "rtsp://user:pw@10.0.2.100/video1",
                    "rtsp://10.0.2.100/has space", "rtsp://10.0.2.100:99999/video1",
                    "rtsp://h/" + "a" * 151):
        _, values = parameters()
        values["network_video1_uri"] = invalid
        save(values)
        assert camera_ini.read_text(encoding="utf-8") == saved, invalid

    _, values = parameters()
    assert values["network_video1_uri"] == "rtsp://10.0.2.100:9000/camera/main"
    values["network_video1_uri"] = ""
    save(values)
    assert re.search(r'^video1_uri = ("")?$', camera_ini.read_text(encoding="utf-8"), re.M)

    # Cloud upload: its own tab, saved like the other parameters, remote checked.
    page, values = parameters()
    names = ("upload_enable", "upload_service", "upload_folder", "upload_what", "upload_after",
             "upload_low_space", "upload_bandwidth", "upload_scan")
    for name in names:
        assert name in values, name
    assert "id=tab-upload" in page and "id=upload-status" in page
    # The status comes first in the tab, then the credentials, then the settings.
    # The status comes first, then Cloud service (left) and Upload to cloud (right), then the
    # credentials for the selected service, then the rest.
    assert page.index("id=upload-status") < page.index('name="upload_service"') < page.index('name="upload_enable"')
    assert page.index('name="upload_enable"') < page.index("id=google-sign-in>") < page.index('name="upload_folder"')
    # Upload now is a button for a form outside the parameters form (forms cannot be nested).
    assert "<button type=submit form=upload-now" in page
    assert page.index("<form id=upload-now") < page.index("<form method=post action=/parameters>") < page.index("form=upload-now")
    assert ">What to upload<" in page
    assert "client_id" not in values and "token" not in values  # in the credentials form
    values.update(upload_enable="true", upload_service="dropbox", upload_folder="AP Cam", upload_what="photos",
                  upload_after="delete_when_low", upload_low_space="30", upload_bandwidth="500",
                  upload_scan="10")
    status, body = save(values)
    assert status in (200, 303), (status, body[:500])
    saved = camera_ini.read_text(encoding="utf-8")
    for pattern in (r'^enable = true$', r'^service = dropbox$', r'^folder = "?AP Cam"?$', r'^what = photos$',
                    r'^after_upload = delete_when_low$', r'^low_space_percent = 30$',
                    r'^bandwidth_kib_s = 500$', r'^scan_minutes = 10$'):
        assert re.search(pattern, saved, re.M), (pattern, saved)
    for invalid in ("gdrive:Cam", "-x", "/folder", "a:b", 'a"x', "a\\b", "..", "a//b", " x"):
        _, values = parameters()
        values["upload_folder"] = invalid
        save(values)
        assert camera_ini.read_text(encoding="utf-8") == saved, invalid

    # Credentials go to their own file (0600), other remotes there are kept, and
    # nothing secret is shown again.
    csrf = values["csrf"]
    token = '{"access_token":"ya29.SECRET","token_type":"Bearer","refresh_token":"1//REFRESH","expiry":"2026-10-28T11:00:00Z"}'

    def credentials(**fields):
        body = {"csrf": csrf, **fields}
        return request("POST", "/upload-credentials", urllib.parse.urlencode(body).encode())

    # Refreshing the address left after saving credentials goes back to the page, not a 404.
    assert request("GET", "/upload-credentials")[0] in (302, 303)
    assert request("GET", "/upload-now")[0] in (302, 303)
    status, body = request("GET", "/upload-status")  # polled by the page; the camera app is stopped here
    assert status == 200 and body.startswith("none\n<p class=help id=upload-status>"), (status, body[:200])
    # Without a session the poll gets a plain 401, not a Basic challenge that would raise a login prompt.
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    connection.request("GET", "/upload-status", headers={"Accept": "*/*"})
    response = connection.getresponse()
    response.read()
    assert response.status == 401 and response.getheader("WWW-Authenticate") is None, (response.status, response.getheaders())
    connection.close()
    # "Upload now" with the camera app stopped says so and changes nothing.
    status, body = request("POST", "/upload-now", urllib.parse.urlencode({"csrf": csrf}).encode())
    assert status == 400 and "Not available" in body, (status, body[:300])
    # Each page marks its own menu link, and only that one (the CSS shows it highlighted).
    for route, link in (("/", "/"), ("/parameters", "/parameters"), ("/raw", "/raw"), ("/users", "/users"),
                        ("/live", "/live"), ("/sensors", "/sensors"), ("/log", "/log")):
        status, page = request("GET", route)
        marked = re.findall(r'<a href="([^"]*)" aria-current=page>', page)
        assert status == 200 and marked == [link], (route, status, marked)
    this_file = urllib.parse.quote(os.path.abspath(__file__))
    media_file = root / "mnt" / "nav-test.txt"  # only files in the media area can be deleted
    media_file.parent.mkdir(parents=True, exist_ok=True)
    media_file.write_text("x", encoding="utf-8")
    for route in ("/files?path=" + urllib.parse.quote(str(rclone_config.parent)), "/view?path=" + this_file,
                  "/delete-confirm?path=" + urllib.parse.quote(str(media_file))):
        status, page = request("GET", route)
        marked = re.findall(r'<a href="([^"]*)" aria-current=page>', page)
        assert status == 200 and len(marked) == 1 and marked[0].startswith("/files?path="), (route, status, marked)
    page, _ = parameters()
    assert "No credentials saved yet" in page and not rclone_config.exists()
    # Google Drive is signed in to on the page (test_google_sign_in.py), so its block has a button, not boxes,
    # and its credentials cannot be pasted in.
    google_block = page[page.index("data-service=gdrive"):page.index("data-service=dropbox")]
    assert "id=google-sign-in>" in google_block and "id=google-sign-in-steps hidden" in google_block, google_block
    assert "name=client_id" not in google_block and "name=token" not in google_block, google_block
    assert "formnovalidate hidden>Sign out<" in google_block  # nothing to sign out of yet: the button is hidden
    rclone_config.write_text("[other]\ntype = sftp\ntoken = keepme\n", encoding="utf-8")
    status, _ = credentials(action="save", client_id="123-abc.apps.googleusercontent.com",
                            client_secret="GOCSPX-abc_DEF", token=token)
    assert status == 400 and "[gdrive]" not in rclone_config.read_text(encoding="utf-8"), status
    # Once signed in, the page says so, shows nothing secret, and offers to sign out, which keeps other remotes.
    google_section = ("[gdrive]\ntype = drive\nclient_id = 123-abc\nclient_secret = GOCSPX-abc_DEF\n"
                      "token = " + token + "\n\n")
    rclone_config.write_text("[other]\ntype = sftp\ntoken = keepme\n" + google_section, encoding="utf-8")
    page, _ = parameters()
    assert "Signed in to Google Drive." in page and ">Sign out<" in page
    for secret in ("GOCSPX", "ya29", "REFRESH", "keepme"):
        assert secret not in page, secret
    status, _ = request("POST", "/upload-credentials", urllib.parse.urlencode({"action": "remove"}).encode())
    assert status != 200 and "[gdrive]" in rclone_config.read_text(encoding="utf-8")  # no CSRF token
    status, _ = credentials(action="remove")
    config = rclone_config.read_text(encoding="utf-8")
    assert status == 200 and "[gdrive]" not in config and "[other]" in config

    # Only the selected service's credentials are shown (the script switches them with the dropdown).
    # The saved setting here is Dropbox.
    page, _ = parameters()
    assert 'data-service=gdrive style="grid-column:1/-1" hidden>' in page, page[page.index("upload-credentials"):][:300]
    assert 'data-service=dropbox style="grid-column:1/-1">' in page
    assert re.search(r'<option value="dropbox"[^>]*selected', page) and not re.search(r'<option value="gdrive"[^>]*selected', page)
    # Changing the other service's credentials keeps that service shown, without changing the saved setting.
    status, page = credentials(action="remove", service="gdrive")
    assert status == 200 and 'data-service=gdrive style="grid-column:1/-1">' in page and \
        'data-service=dropbox style="grid-column:1/-1" hidden>' in page, page[page.index("upload-credentials"):][:300]
    assert re.search(r'<option value="gdrive"[^>]*selected', page)
    assert re.search(r'^service = dropbox$', camera_ini.read_text(encoding="utf-8"), re.M)
    # Dropbox has its own form and section; Google's is untouched by it, and the page names both. Dropbox is also
    # signed in to on the page (test_dropbox_sign_in.py): a button, not boxes, and nothing can be pasted in.
    with rclone_config.open("a", encoding="utf-8") as config_file:
        config_file.write(google_section.replace("GOCSPX-abc_DEF", "GOCSPX-g"))
    page, _ = parameters()
    assert "id=upload-credentials-dropbox-status" in page and ">Dropbox<" in page
    assert page.count("No credentials saved yet") == 1 and "Signed in to Google Drive." in page
    dropbox_block = page[page.index("data-service=dropbox"):]
    dropbox_block = dropbox_block[:dropbox_block.index("</div></div>")]
    assert "id=dropbox-sign-in>" in dropbox_block and "id=dropbox-sign-in-steps hidden" in dropbox_block, dropbox_block
    assert "name=client_id" not in dropbox_block and "name=token" not in dropbox_block
    # The pasted-code box has no name, so the parameters form never sends it.
    assert re.search(r"<input id=dropbox-sign-in-code [^>]*>", dropbox_block) and \
        not re.search(r"<input id=dropbox-sign-in-code [^>]*name=", dropbox_block)
    dropbox_token = '{"access_token":"sl.SECRETDBX","token_type":"bearer","refresh_token":"DBXREFRESH","expiry":"2026-10-28T11:00:00Z"}'
    before = rclone_config.read_text(encoding="utf-8")
    for fields in ({"service": "dropbox", "client_id": "appkey123", "client_secret": "appsecret456", "token": dropbox_token},
                   {"service": "onedrive", "action": "remove"}):
        status, _ = credentials(**{"action": "save", **fields})
        assert status == 400 and rclone_config.read_text(encoding="utf-8") == before, fields
    with rclone_config.open("a", encoding="utf-8") as config_file:
        config_file.write("[dropbox]\ntype = dropbox\nclient_id = appkey123\ntoken = " + dropbox_token + "\n\n")
    page, _ = parameters()
    assert "Signed in to Dropbox." in page and page.count(">Sign out<") == 2
    for secret in ("SECRETDBX", "DBXREFRESH", "GOCSPX-g"):
        assert secret not in page, secret
    status, _ = credentials(action="remove", service="dropbox")
    config = rclone_config.read_text(encoding="utf-8")
    assert status == 200 and "[dropbox]" not in config and "[gdrive]" in config and "[other]" in config
finally:
    server.terminate()
    try:
        server.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        server.kill()
print("PASS RPi network parameters: video stream 1 URI saved and validated, host-owned fields hidden;\n"
      "     cloud upload settings and credentials")
