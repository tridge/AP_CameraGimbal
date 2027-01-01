#!/usr/bin/env python3
"""Generate firmware build identity, updating the header only when values change."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[1]
version = os.environ.get('MT11_VERSION') or 'unknown'
git_hash = os.environ.get('MT11_GIT_HASH') or 'unknown'
try:
    dirty = subprocess.run(['git', 'diff', '--quiet', 'HEAD', '--'], cwd=repo,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 1
except OSError:
    dirty = False
if dirty:
    git_hash += '-dirty'
# SIYI/UniGCS camera versions carry three numeric bytes, not a string.
# Unknown or unrepresentable versions must not wrap or impersonate stock FW.
numeric = (0, 0, 0)
release = bool(re.fullmatch(r'v[0-9]+\.[0-9]+(\.[0-9]+)?', version))
match = re.fullmatch(r'v?([0-9]+)\.([0-9]+)(?:\.([0-9]+))?', version)
if match:
    parts = tuple(int(part or 0) for part in match.groups())
    if all(part <= 255 for part in parts):
        numeric = parts
given = '.'.join(map(str, numeric))
if sys.argv[1] == '--check-package':
    # A camera that reports 0.0.0 can never become healthy in ArduPilot, which takes zero as
    # "not known yet" and asks again for ever (AP_Mount_Siyi::process_packet).
    if not release or numeric == (0, 0, 0):
        sys.exit(f'Cannot package a camera build with version {version!r}. '
                 + ('' if any(numeric) else "It would report 0.0.0, and ArduPilot's SIYI mount would never become healthy.")
                 + '\n'
                 'Give the release version, vX.Y or vX.Y.Z with parts up to 255 and not all zero: '
                 'make <camera> MT11_VERSION=vX.Y.Z (see "Release version" in README.md).')
    if numeric < (0, 2, 1):
        print(f"warning: ArduPilot calls A8 camera firmware before 0.2.1 old, and this is {given}", file=sys.stderr)
    sys.exit()
if numeric == (0, 0, 0):
    print(f'Developer build without a version ({version}): it reports 0.0.0, so ArduPilot SIYI mounts '
          'will not become healthy. Set MT11_VERSION=vX.Y.Z to give one.', file=sys.stderr)
text = ('/* Generated at build time; do not edit. */\n'
        '#define CA_FIRMWARE_VERSION ' + json.dumps(version) + '\n'
        '#define CA_FIRMWARE_GIT_HASH ' + json.dumps(git_hash) + '\n'
        '#define CA_FIRMWARE_VERSION_MAJOR ' + str(numeric[0]) + '\n'
        '#define CA_FIRMWARE_VERSION_MINOR ' + str(numeric[1]) + '\n'
        '#define CA_FIRMWARE_VERSION_PATCH ' + str(numeric[2]) + '\n')
output = Path(sys.argv[1])
output.parent.mkdir(parents=True, exist_ok=True)
if not output.exists() or output.read_text() != text:
    with tempfile.NamedTemporaryFile(mode='w', dir=output.parent, delete=False) as temporary:
        temporary.write(text)
    os.replace(temporary.name, output)
