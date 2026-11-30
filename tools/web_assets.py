"""Storage names used by the camera webroot and release packagers."""
import hashlib
import re
from pathlib import Path

# The Z1 hardware preview always supplies H.264. Leaving the decoder out also
# lets the existing filename-list updater install the first extensible updater.
HEVC_ASSETS = {'hevc-worker.js', 'hevc-codec.js', 'hevc-codec.wasm.gz'}


def valid_asset_name(name):
    return len(name) <= 80 and re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]*(?:\.[A-Za-z0-9_-]+)*', name) is not None


def zt30_storage_name(name):
    # The separately installed slot manager validates these suffixes on stage,
    # activation and rollback. The web route supplies the actual MIME type.
    if Path(name).suffix in {'.html', '.css', '.js', '.txt'}:
        return name
    return (name if len(name) <= 76 else hashlib.sha256(name.encode()).hexdigest()) + '.txt'
