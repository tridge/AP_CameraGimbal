#!/usr/bin/env python3
"""Apply a calibration file's trim and focal scale to the telemetry poses of an
extracted work directory, as a camera with the calibration loaded would have
recorded them. Run it between extract_frames.py and sfm.py: corrected poses let
`sfm.py --mapper prior` get by with a single round.

Frames the camera had already corrected are left alone. Corrected frames are
marked, so a later `telemetry_trim.py --fit` still gives the total trim. Only
frames known to be uncorrected are accepted. The lens ID must match the
calibration values.
"""
import argparse
import json
import math
from pathlib import Path
import sys
import tempfile

import numpy as np
from scipy.spatial.transform import Rotation

sys.path.insert(0, str(Path(__file__).resolve().parent))
from splat_common import trim_in_camera_basis  # noqa: E402
from telemetry_trim import lens_id  # noqa: E402


IDENTITY = 'calibration is the identity: frames left as they are'


def quantise(value, scale, low, high):
    """Round half away from zero to 1/scale, as the camera stores a calibration."""
    value = float(value)
    if not low <= value <= high:
        raise ValueError('calibration is outside the range a camera accepts')
    return int(math.copysign(math.floor(abs(value) * scale + 0.5), value))


def apply(doc, cal, lens_name):
    """Correct doc (a frames.json) in place. Returns a message, or None if nothing was done."""
    if cal.get('schema') != 'apcg.calibration.v1' or cal.get('semantics') != 'total':
        raise ValueError('not a total apcg.calibration.v1 file')
    lens = (cal.get('lenses') or {}).get(lens_name)
    if lens is None:
        raise ValueError(f'calibration has no {lens_name} lens')
    if doc.get('lens') not in (None, lens_name):
        raise ValueError(f"frames are from the {doc['lens']} lens")
    model = doc.get('camera_model')
    if model and cal.get('camera_model') and model != cal['camera_model']:
        raise ValueError(f"calibration is for {cal['camera_model']}, frames are from {model}")
    if doc.get('pose_source') not in (None, 'telemetry'):
        raise ValueError(f"poses are {doc['pose_source']}, not telemetry")
    frames = doc['frames']
    if not frames:
        raise ValueError('frames.json contains no frames')
    lenses = {(f.get('provenance') or {}).get('lens') for f in frames} - {None, lens_name}
    if lenses:
        raise ValueError('frames are from the %s lens' % ', '.join(sorted(lenses)))
    states = {(f.get('provenance') or {}).get('optics_state', 'unknown') for f in frames}
    if states == {'applied'}:
        return None
    if states != {'raw'}:
        # one K serves the whole directory, and unknown poses may already be corrected
        raise ValueError('frames are not all uncorrected: optics state ' + ', '.join(sorted(states)))
    size = lens.get('image') or {}
    if any(size.get(k) not in (None, doc.get(k)) for k in ('width', 'height')):
        raise ValueError('calibration is for a different image size')
    try:
        # centidegrees and 1e-4, as a camera reports its applied calibration
        cd = [quantise(lens['trim_deg'][k], 100, -10, 10) for k in ('roll', 'tilt', 'pan')]
        scale = quantise(lens['focal_scale'], 10000, 0.9, 1.1) / 10000
    except (KeyError, TypeError) as e:
        raise ValueError(f'calibration lacks {e}') from None
    if lens.get('id') != lens_id(lens_name, lens['trim_deg'], lens['focal_scale']):
        raise ValueError('calibration id does not match its values')
    if not any(cd) and scale == 1:
        # a camera reports this as raw
        return IDENTITY
    nominal = doc['hfov_deg']
    K = np.array(doc['K'], dtype=float)
    rot = Rotation.from_rotvec(trim_in_camera_basis(np.radians(np.array(cd) / 100.0))).as_matrix()
    for f in frames:
        if f.get('rotation') is not None:
            f['rotation'] = (np.array(f['rotation']) @ rot).tolist()
        f['provenance'].update(
            optics_state='applied', applied_trim_cd=cd, applied_cal_id=lens['id'])
    if doc.get('nominal_hfov_deg') is None:
        doc['nominal_hfov_deg'] = nominal
    doc['hfov_deg'] = math.degrees(2 * math.atan(math.tan(math.radians(nominal) / 2) / scale))
    K[0, 0] *= scale
    K[1, 1] *= scale
    doc['K'] = K.tolist()
    return 'applied trim %s cdeg, focal scale %.4f: hfov %.3f -> %.3f' % (
        cd, scale, nominal, doc['hfov_deg'])


def apply_file(path, calibration, lens):
    doc = json.loads(path.read_text())
    message = apply(doc, json.loads(calibration.read_text()), lens)
    if message not in (None, IDENTITY):
        with tempfile.TemporaryDirectory(dir=path.parent) as directory:
            tmp = Path(directory) / path.name
            tmp.write_text(json.dumps(doc, indent=1))
            tmp.chmod(path.stat().st_mode)
            tmp.replace(path)
    return message


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('workdir', type=Path)
    ap.add_argument('calibration', type=Path, help='file written by telemetry_trim.py --fit')
    ap.add_argument('--lens', choices=['wide', 'zoom', 'thermal'], default='thermal')
    args = ap.parse_args()
    path = args.workdir / 'frames.json'
    try:
        message = apply_file(path, args.calibration, args.lens)
    except KeyError as e:
        sys.exit(f'apply_trim: frames.json lacks {e}')
    except ValueError as e:
        sys.exit(f'apply_trim: {e}')
    if message is None:
        print('frames already carry an applied calibration: left as recorded')
        return
    print(message)


if __name__ == '__main__':
    main()
