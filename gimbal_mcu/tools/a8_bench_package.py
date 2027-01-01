#!/usr/bin/env python3
"""Build the motor-locked bench package of the A8 gimbal MCU from the committed sources.

    A8_MCU_IMAGE=full-512KiB.bin a8_bench_package.py [OUTPUT]        default build/a8-mcu-bench

Exports HEAD twice, builds each copy in its own folder, and stops unless every byte agrees.
It also stops if any file holds a number from the saved pages of the captured gimbal, A8_MCU_IMAGE.
Uncommitted changes are never in the package. The same commit and compiler give the same zip.
"""
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import a8_package  # noqa: E402
import a8_update as up  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
ARM = os.environ.get("A8_ARM", "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-")
SOURCES = ("gimbal_mcu", "include", "COPYING.txt", "THIRD_PARTY.md")
TOOLS = ("a8_update.py", "a8_usb_serial.py", "a8_loader_protocol.py", "a8_status.py")
NOTICES = """The firmware, its tools and its documents are part of AP_CameraGimbal and are licensed under the
GNU General Public License, version 3. See COPYING.txt. The exact sources are in source.tar.gz.

The image also contains parts of the compiler's run-time libraries: libgcc and libstdc++ (GNU
GPL version 3 with the GCC Runtime Library Exception) and newlib (several permissive licences). The
compiler's own licence file follows.

It contains no vendor firmware and no calibration value of the gimbal that was studied. The program that
makes this package searches every file for those values, also in the sources, and stops if it finds one.

"""


class Problem(Exception):
    pass


def git(*arguments, **options):
    return subprocess.run(["git", "-C", str(ROOT), *arguments], capture_output=True, check=True, **options).stdout


def build(archive, folder):
    """A clean build in a folder of its own, with nothing from the caller's environment."""
    folder.mkdir()
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(folder, filter="data")
    environment = {"PATH": "/usr/bin:/bin", "LC_ALL": "C", "HOME": "/nonexistent"}
    result = subprocess.run(["make", "-j4", "-f", "gimbal_mcu/boards/siyi_a8/build.mk", "OUT=build/locked", f"ARM_PREFIX={ARM}",
                             "DEFINES="], cwd=folder, env=environment, capture_output=True, text=True)
    if result.returncode:
        raise Problem("the build failed:\n" + result.stderr[-3000:])
    return tuple((folder / "build/locked" / name).read_bytes() for name in ("app.bin", "app.elf"))


def check_image(image):
    """Only the locked image may go into this package."""
    values = up.BLOCK.unpack_from(image, a8_package.find_once(image, up.BLOCK_MAGIC, "identity block"))
    if values[2] != up.KINDS["diagnostic"] or values[3]:
        raise Problem("this is not the image with locked motors")


SAVED = range(0x7D800, 0x7F800, 4)      # calibration and saved settings in a capture
NUMBER = re.compile(rb"(?<![\w.])\d+(?:\.\d*)?(?:[eE][-+]?\d+)?|(?<![\w.])\.\d+(?:[eE][-+]?\d+)?")
# The camera's headers and the licences are full of ordinary numbers. One that agrees is chance there.
ORDINARY = ("source/include/", "source/COPYING", "source/THIRD_PARTY", "COPYING", "LICENSES")


def unit_words(capture):
    """The words in the saved pages that are not in the stock program, so not its defaults."""
    stock = capture[0x3800:0x3800 + 258048]
    words = {capture[a:a + 4] for a in SAVED}
    return {w for w in words if len(set(w)) > 1 and w not in stock}


def unit_data(files, capture):
    """Names of the files that hold a number of the captured unit, as bytes or as text."""
    words = unit_words(capture)
    values = {abs(v) for w in words for v in struct.unpack("<f", w) if 1e-6 < abs(v) < 1e7}
    if not values:
        raise Problem("the captured image holds no calibration, so nothing could be compared")
    raw = words | {struct.pack(f, v) for v in values for f in (">f", "<d", ">d")}
    hexadecimal = {text for w in words for text in (w.hex().encode(), w[::-1].hex().encode())}
    whole = {v for v in values if v.is_integer()}
    rounded = {n: {float(f"{v:.{n - 1}e}") for v in values} for n in range(5, 10)}
    found = []
    for name, data in files.items():
        hits = {w for w in raw if w in data}
        if b"\0" not in data:
            hits |= {h for h in hexadecimal if h in data.lower()}
            for text in set(NUMBER.findall(data)):
                digits = len(re.sub(rb"[eE].*|\.", b"", text).lstrip(b"0"))
                number = float(text)
                if number in whole or digits >= 5 and number in rounded[min(digits, 9)]:
                    hits.add(number)
        if len(hits) > name.startswith(ORDINARY):
            found.append(name)
    return found


def check_no_unit_data(files):
    path = Path(os.environ.get("A8_MCU_IMAGE", ""))
    if not path.is_file() or path.stat().st_size != up.CAPTURE_SIZE:
        raise Problem("set A8_MCU_IMAGE to the captured 512 KiB image, so that its calibration can be searched for")
    capture = path.read_bytes()
    with tarfile.open(fileobj=io.BytesIO(files["source.tar.gz"])) as tar:
        sources = {f"source/{m.name}": tar.extractfile(m).read() for m in tar.getmembers() if m.isfile()}
    if found := unit_data({**{n: d for n, d in files.items() if n != "source.tar.gz"}, **sources}, capture):
        raise Problem("these files hold calibration values of the captured gimbal: " + ", ".join(found))


def write_zip(path, files):
    """Everything in one top folder with the name of the zip."""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, data in sorted(files.items()):
            entry = zipfile.ZipInfo(f"{path.stem}/{name}", (1980, 1, 1, 0, 0, 0))
            entry.compress_type, entry.create_system = zipfile.ZIP_DEFLATED, 3
            entry.external_attr = (0o755 if name.endswith((".py",)) else 0o644) << 16
            archive.writestr(entry, data)


def make(output):
    revision = git("rev-parse", "HEAD", text=True).strip()
    if git("status", "--porcelain", "--", *SOURCES):
        print("NOTE: uncommitted changes in the sources are NOT in this package.")
    archive = git("archive", "--format=tar", revision, *SOURCES)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output, prefix="building-") as temporary:
        first = build(archive, Path(temporary) / "a")
        second = build(archive, Path(temporary) / "another-folder-name")
    if first != second:
        raise Problem("two clean builds differ, so this package cannot be reproduced")
    image, elf = first
    check_image(image)
    compiler = subprocess.run([ARM + "g++", "--version"], capture_output=True, text=True, check=True).stdout.splitlines()[0]
    licence = Path(ARM).resolve().parent.parent / "share/doc/gcc-arm-none-eabi/license.txt"
    if not licence.is_file():
        raise Problem(f"the compiler's licence file is missing: {licence}")

    def committed(name):
        return git("show", f"{revision}:{name}")
    text = json.dumps(a8_package.manifest(image, source_revision=revision), indent=1) + "\n"
    manifest = json.loads(text)
    packed = io.BytesIO()
    with gzip.GzipFile("", "wb", 9, packed, mtime=0) as stream:
        stream.write(archive)
    info = dict(source_revision=revision, build_id=manifest["build_id"], compiler=compiler,
                command="make -f tools/dev.mk gimbal-mcu-bench-package", elf_sha256=hashlib.sha256(elf).hexdigest(),
                motors="locked: the image contains no motor code", tested_on_hardware=False)
    files = {
        "gimbal.bin": image, "manifest.json": text.encode(), "build-info.json": (json.dumps(info, indent=1) + "\n").encode(),
        "first-bench-test.md": committed("gimbal_mcu/docs/first-bench-test.md"),
        "install.md": committed("gimbal_mcu/docs/install.md"),
        "COPYING.txt": committed("COPYING.txt"), "LICENSES.txt": NOTICES.encode() + licence.read_bytes(),
        "source.tar.gz": packed.getvalue(),
        **{f"tools/{name}": committed(f"gimbal_mcu/tools/{name}") for name in TOOLS}}
    check_no_unit_data(files)
    files["SHA256SUMS"] = "".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n"
                                  for name, data in sorted(files.items())).encode()
    name = f"a8-gimbal-mcu-{manifest['version']}-motors-locked-{manifest['build_id'][:12]}"
    folder = output / name
    shutil.rmtree(folder, ignore_errors=True)
    for member, data in files.items():
        path = folder / member
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        if member.endswith(".py"):
            path.chmod(0o755)
    write_zip(output / f"{name}.zip", files)
    (output / f"{name}.elf").write_bytes(elf)       # for the tests and a debugger, not in the package
    for path in (folder, output / f"{name}.zip"):
        up.load_package(str(path), ["diagnostic"])
    return output / f"{name}.zip"


def main(arguments):
    try:
        package = make(Path(arguments[0] if arguments else ROOT / "build/a8-mcu-bench").resolve())
    except (Problem, up.Refused, subprocess.CalledProcessError, OSError) as error:
        detail = getattr(error, "stderr", "") or ""
        print(f"gimbal-mcu-bench-package: BLOCKED, no package was made: {error} {detail}")
        return 2
    print(f"Two clean builds are identical.\nPackage: {package}\n"
          f"SHA-256: {hashlib.sha256(package.read_bytes()).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
