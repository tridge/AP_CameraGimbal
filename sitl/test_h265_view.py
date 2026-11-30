#!/usr/bin/env python3
"""Decode concurrent live feeds from the MT11 HEVC test launcher with ffprobe."""

import base64
from concurrent.futures import ThreadPoolExecutor
import json
import os
import subprocess


def check(source):
    url, codec, options = source
    command = ['ffprobe', '-v', 'error', *options, '-select_streams', 'v:0',
               '-read_intervals', '%+#12', '-show_frames', '-show_streams',
               '-show_entries', 'stream=codec_name,codec_tag_string:frame=width,height',
               '-of', 'json', url]
    data = json.loads(subprocess.check_output(command, timeout=25))
    stream, = data['streams']
    assert stream['codec_name'] == codec, (url, stream)
    if url.startswith('http'):
        assert stream['codec_tag_string'] == {'hevc': 'hvc1', 'h264': 'avc1'}[codec], stream
    frames = data['frames']
    assert len(frames) >= 8 and all(f['width'] and f['height'] for f in frames), url
    return f"{url}  {codec}  {frames[0]['width']}x{frames[0]['height']}  {len(frames)} frames"


if __name__ == '__main__':
    web = os.getenv('MT11_SITL_WEB_PORT', '18081')
    rtsp = os.getenv('MT11_SITL_RTSP_PORT', '18554')
    password = os.getenv('CAMERA_WEB_PASSWORD', 'ardupilot')
    token = base64.b64encode(f'admin:{password}'.encode()).decode()
    auth = ['-headers', f'Authorization: Basic {token}\r\n']
    feeds = [(f'http://127.0.0.1:{web}/live/video1.mp4', 'hevc', auth),
             (f'http://127.0.0.1:{web}/live/video2.mp4', 'h264', auth),
             (f'rtsp://127.0.0.1:{rtsp}/video1', 'hevc', ['-rtsp_transport', 'tcp'])]
    with ThreadPoolExecutor(max_workers=len(feeds)) as pool:
        for result in pool.map(check, feeds):
            print(result)
