"""Decode the KLV writer's identity and trimmed golden poses with the recording reader."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/GaussianSplat"))
from extract_ts_frames import camera_rotation, parse_klv


def main(writer, fixture):
    golden = json.loads(Path(fixture).read_text())
    identity, trimmed = subprocess.check_output([writer, fixture], text=True).splitlines()
    # Whole ST 0601 packet from the pre-calibration writer at 5725a875.
    assert hashlib.sha256(bytes.fromhex(identity)).hexdigest() == (
        "ef1ef65c41ebcaf297021b46dcfe13ec80f25d994e60b928267c306c2294c419"
    )
    for packet, key in ((identity, "reported_enu_from_rdf"), (trimmed, "corrected_enu_from_rdf")):
        decoded = parse_klv(bytes.fromhex(packet))
        assert decoded["measured_angles"]
        # Tag 5 carries platform heading in 16 bits over 360 degrees.
        np.testing.assert_allclose(camera_rotation(decoded), golden[key],
                                   atol=np.pi / 65535 + 1e-6, rtol=0)
        assert abs(decoded["hfov"] - 60) <= 90 / 65535


if __name__ == "__main__":
    main(*sys.argv[1:])
