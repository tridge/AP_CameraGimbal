#!/usr/bin/env python3
"""Generate the private webroot manifest and Z1 recovery script."""
from pathlib import Path
import json
import sys
from web_assets import HEVC_ASSETS, valid_asset_name, zt30_storage_name

root, output = map(Path, sys.argv[1:])
names = sorted(path.name for path in root.iterdir() if path.is_file())
if not names or any(not valid_asset_name(name) for name in names):
    raise SystemExit("invalid webroot asset name")
if len({zt30_storage_name(name) for name in names}) != len(names):
    raise SystemExit("duplicate ZT30 storage name in webroot")
text = "#pragma once\nstatic const char *const apcam_web_assets[] = {\n"
for name in names:
    if name in HEVC_ASSETS:
        text += ("#if (!defined(APCAM_TARGET_Z1_MINI) || APCAM_TARGET != APCAM_TARGET_Z1_MINI) && "
                 "(!defined(APCAM_TARGET_C13) || APCAM_TARGET != APCAM_TARGET_C13) && "
                 "(!defined(APCAM_TARGET_ZT30) || APCAM_TARGET != APCAM_TARGET_ZT30 || defined(MT11_WEB_SITL))\n")
    text += "    " + json.dumps(name) + ",\n"
    if name in HEVC_ASSETS:
        text += "#endif\n"
text += "};\n"
text += "static const struct { const char *name, *storage; } apcam_zt30_web_aliases[] = {\n"
for name in names:
    storage = zt30_storage_name(name)
    if name != storage:
        text += "    {" + json.dumps(name) + ", " + json.dumps(storage) + "},\n"
text += "    {nullptr, nullptr}\n};\n"
# Z1 can receive a new web binary through an older updater that cannot install
# asset entries. Keep only its recovery uploader in the binary, generated from
# the same source as the normal UI to avoid a second upload implementation.
text += "static const char apcam_recovery_upgrade_js[] =\n" + \
        "\n".join(json.dumps(line, ensure_ascii=True) for line in
                  (root / "upgrade.js").read_text().splitlines(keepends=True)) + ";\n"
output.parent.mkdir(parents=True, exist_ok=True)
if not output.exists() or output.read_text() != text:
    output.write_text(text)
