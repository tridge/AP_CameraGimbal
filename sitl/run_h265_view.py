#!/usr/bin/env python3
"""Start an isolated MT11 SITL for comparing native HEVC and AVC live playback."""

import configparser
import os
from pathlib import Path
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[1]
build = repo / 'build/h265-view'
runtime = build / 'runtime'
# Seed the two codecs before make prepares the runtime. Later launches preserve
# settings edited from the UI, including stream resolution and local password.
if not (runtime / 'app/camera.ini').exists():
    config = configparser.ConfigParser(interpolation=None)
    config.read(repo / 'camera_app/camera.ini')
    config['stream.main']['codec'] = 'h265'
    config['stream.sub']['codec'] = 'h264'
    config['recording']['autorecord'] = 'false'
    with tempfile.NamedTemporaryFile(mode='w', suffix='.ini') as f:
        config.write(f)
        f.flush()
        subprocess.run([sys.executable, repo / 'sitl/prepare_runtime.py', runtime, f.name],
                       check=True)

subprocess.run(['make', '-j4', 'sitl', 'CAMERA=mt11', 'MT11_FIXTURE_FPS=20', f'SITL_BUILD={build}'],
               cwd=repo, check=True)
env = dict(os.environ, CAMERA_GIMBAL_SITL_BUILD=str(build),
           CAMERA_GIMBAL_SITL_FPS='20', CAMERA_GIMBAL_SITL_BACKEND='mt11', CAMERA_GIMBAL_SITL_VIDEO='simple',
           MT11_SITL_MAVLINK_TCP_PORT='0', MT11_SITL_MAVLINK_UDP_PORT='0')
for name, value in dict(MT11_SITL_WEB_PORT='18081', MT11_SITL_RTSP_PORT='18554',
                        MT11_SITL_CAMERA_PORT='38260').items():
    env.setdefault(name, value)
os.execve('/bin/sh', ['sh', str(repo / 'sitl/run.sh')], env)
