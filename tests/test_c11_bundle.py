"""Check the release builder against the C++ verifier."""
import hashlib
import io
from pathlib import Path
import subprocess
import signal
import sys
import tarfile
import tempfile
import zipfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import build_c11_package as package


def test_c11_release(tmp_path):
    unpack = tmp_path / "unpack"
    subprocess.run(["c++", "-O2", ROOT / "tools/c11_unpack.cpp", "-o", unpack], check=True)
    release = tmp_path / "update.zip"
    payload = io.BytesIO()
    with tarfile.open(fileobj=payload, mode="w:gz") as tar:
        tar.addfile(tarfile.TarInfo("VERSION"))
    stock = b"stock-image-fixture"
    with patch.object(package, "ROOT", tmp_path), patch.object(package, "application", return_value=payload.getvalue()), \
            patch.object(package, "stock_image", return_value=stock):
        package.build("test", release, None, None)

    extracted = tmp_path / "payload.tgz"

    def verify(path, valid):
        result = subprocess.run([unpack, path, extracted], check=False)
        assert (result.returncode == 0) == valid
        assert extracted.exists() == valid
        if valid:
            assert extracted.read_bytes() == payload.getvalue()

    verify(release, True)
    # The native web server ignores SIGCHLD. Exercise its verifier in that mode.
    subprocess.run([unpack, release, extracted], check=True,
                   preexec_fn=lambda: signal.signal(signal.SIGCHLD, signal.SIG_IGN))
    with zipfile.ZipFile(release) as archive:
        assert archive.read(package.FLASH_IMAGE + ".md5").strip() == hashlib.md5(stock).hexdigest().encode()
        assert archive.testzip() is None
        inner = tmp_path / "recovery.bundle"
        inner.write_bytes(archive.read("c11-application.bin"))
        verify(inner, True)
    raw = release.read_bytes()
    changed = bytearray(raw)
    changed[raw.index(stock)] ^= 1
    release.write_bytes(changed)
    verify(release, False)
    inner.write_bytes(inner.read_bytes()[:-1])
    verify(inner, False)
    # A correct outer checksum must not mask a damaged inner record.
    changed = bytearray(raw)
    changed[raw.index(payload.getvalue())] ^= 1
    changed[-32:] = hashlib.md5(changed[:-32]).hexdigest().encode()
    release.write_bytes(changed)
    verify(release, False)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        test_c11_release(Path(tmp))
