#!/usr/bin/env python3
"""Build one update.zip for the stock C11 SD installer and the AP web UI."""
import argparse
import gzip
import hashlib
import shutil
import subprocess
import zipfile
import io
from pathlib import Path
import re
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
APP_TAG = b'APCAM-C11-APP3\n'
ZIP_TAG = b'APCAM-C11-ZIP3\n'
STOCK_APP_SHA256 = 'ace36198085841b74531f507c738f2726e7fb439d5fc186f4bbb567cc6ab3a97'
FLASH_IMAGE = 'appfs.jffs2.nor.bin.raw'
APP_BYTES = 0x730000


def application(version, camera_app):
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', version):
        raise ValueError('invalid release version')
    files = {'VERSION': ((version + '\n').encode(), 0o644)}
    files['launch.sh'] = ((ROOT / 'packaging/c11/launch.sh').read_bytes(), 0o755)
    binaries = [('c11-web', ROOT / 'web/c11-web'), ('camera-app', camera_app)]
    for name, path in binaries:
        data = path.read_bytes()
        if data[:6] != b'\x7fELF\x01\x01' or data[18:20] != b'\x28\x00':
            raise ValueError(f'{path} is not an ARM ELF')
        files[name] = (data, 0o755)
    for path in sorted((ROOT / 'web/webroot').rglob('*')):
        if path.is_file():
            files[str(path.relative_to(ROOT / 'web'))] = (path.read_bytes(), 0o644)
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode='w', format=tarfile.USTAR_FORMAT) as tar:
        for name, (data, mode) in sorted(files.items()):
            item = tarfile.TarInfo(name)
            item.size, item.mode = len(data), mode
            tar.addfile(item, io.BytesIO(data))
    return gzip.compress(raw.getvalue(), mtime=0)


def stock_image(appfs, temp, record):
    if hashlib.sha256(appfs.read_bytes()).hexdigest() != STOCK_APP_SHA256:
        raise ValueError('expected the original C11 0.3.6 appfs image')
    tree = temp / 'app'
    subprocess.run(['jefferson', str(appfs), '-d', str(tree)], check=True, stdout=subprocess.DEVNULL)
    ap = tree / 'ap'
    ap.mkdir()
    for name, data, mode in (
        ('camera.ini', (ROOT / 'packaging/c11/camera.ini').read_bytes(), 0o644), ('recovery.bundle', record, 0o644),
        ('web.pass', b'ardupilot\n', 0o600),
        ('service.sh', (ROOT / 'packaging/c11/service.sh').read_bytes(), 0o755),
        ('c11-unpack', (ROOT / 'build/c11/c11-unpack').read_bytes(), 0o755),
    ):
        dest = ap / name
        dest.write_bytes(data)
        dest.chmod(mode)
    start = tree / 'start.sh'
    shutil.copy2(start, ap / 'start.sh.before-c11')
    with start.open('ab') as f:
        f.write(b'\n/mnt/app/ap/service.sh </dev/null >>/tmp/c11-service.log 2>&1 &\n')
    image = temp / FLASH_IMAGE
    subprocess.run(['mkfs.jffs2', '-l', '-e', '0x10000', '-n', '-p', '-f', '-U',
                    '-r', str(tree), '-o', str(image)], check=True)
    if image.stat().st_size > APP_BYTES - 2 * 65536:
        raise ValueError('image leaves fewer than two free eraseblocks in mtd7')
    return image.read_bytes()


def build(version, output, appfs, camera_app):
    payload = APP_TAG + application(version, camera_app)
    record = payload + hashlib.md5(payload).hexdigest().encode("ascii")
    directory = output.parent
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        temp = Path(tmp)
        image = stock_image(appfs, temp, record)
        target = temp / 'update.zip'
        with zipfile.ZipFile(target, 'w') as archive:
            for name, data in [('c11-application.bin', record), (FLASH_IMAGE, image),
                               (FLASH_IMAGE + '.md5', hashlib.md5(image).hexdigest().encode() + b'\n')]:
                entry = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
                entry.external_attr = 0o100644 << 16
                archive.writestr(entry, data, compress_type=zipfile.ZIP_STORED)
            archive.comment = ZIP_TAG + bytes(32)
        contents = target.read_bytes()
        if len(contents) > 20 * 1024 * 1024:
            raise ValueError('release exceeds 20 MiB')
        with target.open('r+b') as f:
            f.seek(-32, 2)
            f.write(hashlib.md5(contents[:-32]).hexdigest().encode("ascii"))
        with zipfile.ZipFile(target) as archive:
            if archive.testzip() is not None:
                raise ValueError('release ZIP failed CRC verification')
        target.replace(output)
    print(output)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('version')
    parser.add_argument('--appfs', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--camera-app', type=Path, default=ROOT / 'build/c11/camera-app', help='native C11 camera service')
    args = parser.parse_args()
    build(args.version, args.output, args.appfs, args.camera_app)
