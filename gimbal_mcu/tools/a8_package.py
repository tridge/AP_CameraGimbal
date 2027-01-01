#!/usr/bin/env python3
"""Identity of a replacement A8 gimbal image, and the package a8_update.py installs.

    a8_package.py stamp LINKED.elf OUT.elf     called by the build
    a8_package.py make APP.bin FOLDER          writes gimbal.bin and manifest.json
"""
import hashlib
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import a8_update as up  # noqa: E402

NOTE = bytes.fromhex("040000001400000003000000474e5500")     # header of a SHA-1 build ID note


def find_once(data, pattern, what):
    offset = data.find(pattern)
    if offset < 0 or data.find(pattern, offset + 1) >= 0:
        raise SystemExit(f"a8_package: the file must contain one {what}")
    return offset


def stamp(elf: bytes) -> bytes:
    """Copy the first 16 bytes of the linker's build ID into the identity block."""
    note = find_once(elf, NOTE, "build ID") + len(NOTE)
    block = find_once(elf, up.BLOCK_MAGIC, "identity block")
    values = list(up.BLOCK.unpack_from(elf, block))
    if any(values[6]):
        raise SystemExit("a8_package: the identity block is already stamped")
    values[6] = elf[note:note + 16]
    return elf[:block] + up.BLOCK.pack(*values) + elf[block + up.BLOCK.size:]


def manifest(image: bytes, **more) -> dict:
    """Describes the image from its own identity block."""
    block = find_once(image, up.BLOCK_MAGIC, "identity block")
    _, _, kind, motors, _, word, build, _ = up.BLOCK.unpack_from(image, block)
    over = up.proto.APP_LINK_ADDR + len(image) - up.proto.IMAGE_END
    if over > 0:
        raise SystemExit(f"a8_package: the image is {over} bytes too long, it would reach its saved settings")
    return dict(schema=1, product="SIYI A8 mini", mcu="N32G4FR",
                kind={v: k for k, v in up.KINDS.items()}[kind], motors_enabled=bool(motors),
                version=up.version_text(word), build_id=build.hex(), link_address="0x08003800",
                bases=["0.4.9", "0.4.12", "replacement"], file="gimbal.bin", size=len(image),
                sha256=hashlib.sha256(image).hexdigest(), **more)


def make(image: bytes, folder: str, **more) -> str:
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, "gimbal.bin"), "wb") as handle:
        handle.write(image)
    with open(os.path.join(folder, "manifest.json"), "w", encoding="utf-8") as handle:
        json.dump(manifest(image, **more), handle, indent=1)
    return folder


def main(arguments):
    if len(arguments) != 3 or not re.fullmatch("stamp|make", arguments[0]):
        raise SystemExit(__doc__)
    with open(arguments[1], "rb") as handle:
        data = handle.read()
    if arguments[0] == "make":
        make(data, arguments[2])
        return
    with open(arguments[2], "wb") as handle:
        handle.write(stamp(data))
    os.chmod(arguments[2], 0o755)


if __name__ == "__main__":
    main(sys.argv[1:])
