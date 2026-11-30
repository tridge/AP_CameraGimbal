#!/usr/bin/env python3
"""Package the C13 HW1.0 application. The OEM boot hook and SSH are installed independently."""
import argparse
import gzip
import hashlib
import shutil
import os
import re
from pathlib import Path
import struct
import tempfile

PROGRAMS = ('camera-app', 'c13-web', 'c13-sensor-web', 'c13-temperatures', 'c13-thermal-frame')
ROOT = Path(__file__).resolve().parents[1]


def web_assets():
    # The software HEVC decoder exceeds the flash budget; H.265 needs a native browser decoder.
    return sorted(p for p in (ROOT / 'web/webroot').iterdir()
                  if p.is_file() and not p.name.startswith('hevc-'))


def build(programs, output):
    files = [(name, programs / name) for name in PROGRAMS]
    files.extend(('webroot/' + p.name, p) for p in web_assets())
    names = {name for name, _ in files}
    if len(files) > 128 or not {'webroot/live.js', 'webroot/style.css', 'webroot/status-actions.html'} <= names:
        raise ValueError('invalid C13 application file list')
    total = 0
    for name, path in files:
        if name not in PROGRAMS and (not re.fullmatch(r'webroot/[A-Za-z0-9][A-Za-z0-9._-]*\.(js|css|html|txt)', name) or '..' in name):
            raise ValueError(f'unsupported asset: {name}')
        size = path.stat().st_size
        total += size
        if len(name) >= 96 or not 0 < size <= 2*1024*1024 or total > 4*1024*1024:
            raise ValueError(f'C13 package limit exceeded at {name}')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as out:
        try:
            with gzip.GzipFile(filename='', mode='wb', fileobj=out, mtime=0) as stream:
                stream.write(b'APCAM-C13-HW1.0\x01')
                for name, path in files:
                    data = path.read_bytes()
                    if name in PROGRAMS and (data[:6] != b'\x7fELF\x01\x01' or data[18:20] != b'\x28\x00'):
                        raise ValueError(f'{name}: expected ARM32 program')
                    encoded = name.encode('ascii')
                    stream.write(struct.pack('<BI', len(encoded), len(data)) + encoded + data)
                stream.write(bytes(5))
            out.flush()
            if out.tell() > 1024*1024:
                raise ValueError('C13 package exceeds the web upload limit')
            os.chmod(out.name, 0o644)
            os.replace(out.name, output)
        finally:
            Path(out.name).unlink(missing_ok=True)


def prepare_install(programs, package, launcher, dest):
    """Prepare a first-install directory on the workstation from this unit's launcher."""
    original = launcher.read_bytes()
    if hashlib.md5(original).hexdigest() not in {
        'aa68f896317271d80531706852071946', '90cb9b55d3d7f1421db9f17b235391da'
    }:
        raise ValueError('unrecognized C13 launcher')
    marker = b'\tmain_yz &\n'
    assert original.count(marker) == 1
    hook = (b'\tif grep -Eq \'"HARDWAREVER"[[:space:]]*:[[:space:]]*"1\\.0\\.0"\' /oem/usr/etc/options.cfg; then\n'
            b'\t\tif sh /oem/apcam-update/boot-overlay.sh || [ $? -ne 2 ]; then return; fi\n\tfi\n')
    dest.mkdir(parents=True, exist_ok=False)
    store = dest / 'apcam-update'
    store.mkdir()
    for name in ('c13-overlay', 'dropbear', 'dropbearkey'):
        shutil.copy2(programs / name, store / name)
    for name in ('boot-overlay.sh', 'S99apcam'):
        shutil.copy2(ROOT / 'packaging/c13' / name, store / name)
    shutil.copy2(package, store / 'active.c13')
    patched = dest / 'DVP-RkLunch.sh'
    patched.write_bytes(original.replace(marker, hook + marker))
    patched.chmod(0o755)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--programs', type=Path, default=ROOT / 'build/c13')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--launcher', type=Path, help='original DVP-RkLunch.sh from the target unit')
    parser.add_argument('--install-dir', type=Path, help='new workstation directory for first-install files')
    args = parser.parse_args()
    if bool(args.launcher) != bool(args.install_dir):
        parser.error('--launcher and --install-dir must be supplied together')
    build(args.programs, args.output)
    if args.install_dir:
        prepare_install(args.programs, args.output, args.launcher, args.install_dir)
