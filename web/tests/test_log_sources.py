#!/usr/bin/env python3
"""The Debug page's logs are in the right places for every camera: the file the web server reads the camera app's log from
(its REPLACEMENT_LOG_PATH) is the one the camera's start-up script writes, and the web server's standard error, which is
its own log, goes to a file. Reads the sources and packaging scripts only. Usage: test_log_sources.py"""
import re
import sys
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
failures = []


def text(path):
    """The file without the comment lines of a script (a command that is only in a comment does not run)."""
    lines = (repo / path).read_text(encoding="utf-8").splitlines()
    return "\n".join(line for line in lines if not (path.endswith(".sh") and line.lstrip().startswith("#")))


def log_path(header):
    """The first REPLACEMENT_LOG_PATH the web server is built with."""
    found = re.search(r'#define REPLACEMENT_LOG_PATH "([^"]+)"', text(header))
    assert found, f"{header}: no REPLACEMENT_LOG_PATH"
    return found.group(1)


def needs(camera, path, *expected):
    script = text(path)
    for item in expected:
        if item not in script:
            failures.append(f"{camera}: {path} does not contain {item!r}")


# camera: where the web server looks for the app log, and what its script has to do to put it (and the web log) there.
a8 = log_path("include/apcam/target_a8.h")
needs("a8", "packaging/a8/app_init.sh", f"LOG={a8}", 'a8-web" -p 80 >>/tmp/a8-web.log 2>&1')

c11 = log_path("include/apcam/target_c11.h")
needs("c11", "packaging/c11/launch.sh", f">{c11} 2>&1")
needs("c11", "packaging/c11/service.sh", ">>/tmp/c11-web.log 2>&1")

for camera in ("zr10", "z1mini"):
    path = log_path(f"include/apcam/target_{camera}.h")
    needs(camera, f"packaging/{camera}/service.sh", f"APP_LOG={path}", f"WEB_LOG=/tmp/{camera}-web.log",
          f'{camera}-web" -p', '>>"$WEB_LOG" 2>&1', '>>"$APP_LOG" 2>&1')

# MT11 and ZT30 pipe the camera app into the web server, which writes the app log itself.
mt11 = re.search(r'#define REPLACEMENT_LOG_PATH "([^"]+)"', text("web/mt11-web.cpp")).group(1)
needs("mt11", "packaging/mt11/app_selection.sh", "--capture-app-log replacement")
needs("mt11", "packaging/mt11/app_init.sh", "mt11-web -p 80 >/run/mt11-web.log 2>&1")
if mt11 != "/run/camera_app.log":
    failures.append(f"mt11: the web server reads the app log from {mt11}, not /run/camera_app.log")

zt30 = log_path("web/zt30-paths.h")
run_dir = str(Path(zt30).parent)
needs("zt30", "packaging/zt30/app-supervisor.sh", "--capture-app-log replacement", f"run_dir=${{APCG_ZT30_RUN_DIR:-{run_dir}}}")
needs("zt30", "packaging/zt30/web-supervisor.sh", f"run_dir=${{APCG_ZT30_RUN_DIR:-{run_dir}}}", '>>"$run_dir/zt30-web.log" 2>&1')
if Path(zt30).name != "camera-app.log":
    failures.append(f"zt30: unexpected app log name {zt30}")

# The RPi logs to the journal: the unit the web server asks for exists.
unit = re.search(r"journalctl --unit=([\w.-]+)", text("include/apcam/target_rpi_libcam_caddx.h"))
if not unit or not (repo / "packaging/rpi_libcam_caddx" / f"{unit.group(1)}.service").exists():
    failures.append(f"rpi_libcam_caddx: no packaging/rpi_libcam_caddx/{unit and unit.group(1)}.service for the journal")

# The C13 has neither: its web server is started in the background with no log file and nothing captures the app. If
# that changes, move it into the checks above.
c13 = text("packaging/c13/S99apcam")
if "capture-app-log" in c13 or re.search(r"c13-web\b[^\n]*>", c13):
    failures.append("c13: packaging/c13/S99apcam now logs; add c13 to the checks in this test")

if failures:
    print("\n".join(failures))
    sys.exit(1)
print("PASS Debug page logs: every camera's log files match what its start-up script writes")
