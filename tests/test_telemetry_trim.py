#!/usr/bin/env python3
"""Calibration geometry, observation eligibility, split isolation and file contract."""

from contextlib import redirect_stderr, redirect_stdout
from importlib.util import find_spec
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock
import zlib

import numpy as np
from scipy.spatial.transform import Rotation

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools' / 'GaussianSplat'))
import extract_ts_frames
import splat_common as sc
import telemetry_trim as tt

GOLD = json.loads((Path(__file__).parent / 'fixtures/calibration_rotation.json').read_text())


class Geometry(unittest.TestCase):
    def test_golden(self):
        def attitude(rpy):
            return dict(zip(('roll_rad', 'pitch_rad', 'yaw_rad'), np.radians(rpy)))

        vehicle = attitude(GOLD['vehicle_rpy_deg'])
        reported = sc.camera_rotation(
            dict(vehicle_attitude=vehicle, gimbal_attitude=attitude(GOLD['gimbal_level_rp_vehicle_yaw_deg']))
        )
        np.testing.assert_allclose(reported, GOLD['reported_enu_from_rdf'])
        np.testing.assert_allclose(sc.app_rotation(reported), GOLD['reported_ned_from_frd'])
        vec = sc.trim_in_camera_basis(GOLD['trim_frd_deg'])
        np.testing.assert_allclose(vec, GOLD['trim_rdf_deg'])
        corrected = reported @ Rotation.from_rotvec(vec, degrees=True).as_matrix()
        np.testing.assert_allclose(corrected, GOLD['corrected_enu_from_rdf'])
        np.testing.assert_allclose(sc.app_rotation(corrected), GOLD['corrected_ned_from_frd'])
        np.testing.assert_allclose(
            corrected,
            sc.camera_rotation(
                dict(
                    vehicle_attitude=vehicle,
                    gimbal_attitude=attitude(GOLD['corrected_level_rp_vehicle_yaw_deg']),
                )
            ),
        )
        klv = dict(zip(('roll', 'pitch', 'yaw'), GOLD['vehicle_rpy_deg']))
        klv.update(zip(('saz', 'sel', 'sroll'), GOLD['misb_relative_az_el_roll_deg']))
        np.testing.assert_allclose(corrected, extract_ts_frames.camera_rotation(klv))

    @unittest.skipUnless(find_spec('pycolmap'), 'requires pycolmap')
    def test_edge_ray(self):
        edge = GOLD['edge_ray']
        camera = sc.import_pycolmap().Camera(model='SIMPLE_PINHOLE', width=edge['width'],
            height=edge['height'], params=[edge['focal_px'], edge['width']/2, edge['height']/2])
        fit = tt.focal_report(camera, edge['nominal_hfov_deg'])
        self.assertAlmostEqual(fit['edge_scale'], edge['focal_scale'])
        self.assertAlmostEqual(fit['hfov_true_deg'], edge['true_hfov_deg'])
        self.assertEqual(tt.lens_id('zoom', dict(zip(tt.AXES, [1.25,-1.5,0])), 1.0026),
                         zlib.crc32(b'["zoom",125,-150,0,10026]') & 0x7fffffff)

    def test_recovery_uses_each_images_sei(self):
        frames = [dict(name='a', utc_us=1000, media_s=0), dict(name='b', utc_us=1000, media_s=0.04)]
        klv = {2: dict(utc_us=1000, measured_angles=True)}
        sei = {2: dict(lens='wide'), 2.04: dict(lens='zoom')}
        av = mock.MagicMock()
        video = av.open.return_value.__enter__.return_value.streams.video[0]
        video.start_time, video.time_base = 2, 1
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(sys.modules, av=av), \
                mock.patch.object(extract_ts_frames, 'recording_telemetry', return_value=(klv, sei)):
            work = Path(tmp)
            (work / 'frames.json').write_text(json.dumps(dict(frames=frames)))
            supplement = {}
            tt.recover_recording(Path('video.ts'), [work], supplement)
        rows = supplement[work.name]['frames']
        self.assertEqual((rows['a']['lens'], rows['b']['lens']), ('wide', 'zoom'))
        self.assertEqual((rows['a']['klv_offset_ms'], rows['b']['klv_offset_ms']), (0, -40))

    def test_equal_segments(self):
        angles = np.radians([[0, 0, 0.2]] * 90 + [[0, 0, 0.8]] * 10)
        fit, ci = tt.fit_rotations(Rotation.from_rotvec(angles), ['a'] * 90 + ['b'] * 10)
        self.assertAlmostEqual(tt.trim_dict(fit.as_rotvec())['roll'], 0.5)
        np.testing.assert_allclose(ci['roll'], [0.2, 0.8])
        errors = Rotation.from_rotvec(np.radians([[2, 0, 0]] * 40 + [[75, 0, 0]]))
        self.assertLess(np.degrees(tt.robust_mean(errors, np.ones(41)).as_rotvec()[0]), 2.04)


def write_model(root):
    """Generate registered views with a known radial lens and a banked vehicle reference."""
    sparse = root / 'colmap/sparse/final'
    sparse.mkdir(parents=True)
    w, h, f, k = 640, 480, 600, -0.06
    (sparse / 'cameras.txt').write_text(f'1 SIMPLE_RADIAL {w} {h} {f} 320 240 {k}\n')
    cam = sc.import_pycolmap().Camera(model='SIMPLE_RADIAL', width=w, height=h, params=[f, 320, 240, k])
    nominal = 55.0
    image_rows, point_rows, frames = [], [], []
    for i in range(1, 8):
        turn = Rotation.from_euler('z', 23 * i, degrees=True).as_matrix()
        truth = turn @ GOLD['corrected_enu_from_rdf']
        reported = turn @ GOLD['reported_enu_from_rdf']
        quat = Rotation.from_matrix(truth.T).as_quat(scalar_first=True)
        name = f'{i}.png'
        pos = np.array([i, 0.0, 100.0])
        translation = -truth.T @ pos
        image_rows.append(' '.join(map(str, [i, *quat, *translation, 1, name])))
        uv = np.stack(np.meshgrid(np.linspace(10, 630, 26), np.linspace(10, 470, 20)), axis=-1).reshape(-1, 2)
        if i == 5:
            uv *= 0.1
        if i == 6:
            uv = uv[:499]
        rays = tt.unproject(cam, uv)
        xyz = pos + 130 * (rays @ truth.T)
        observations = []
        for j, ((x, y), pt) in enumerate(zip(uv, xyz)):
            pid = 1000 * i + j
            observations.extend((x, y, pid))
            point_rows.append(' '.join(map(str, [pid, *pt, 1, 1, 1, 0, i, j])))
        image_rows.append(' '.join(map(str, observations)))
        frames.append(
            dict(
                name=name,
                utc_us=i * 10**6,
                rotation=reported.tolist(),
                position=pos.tolist(),
                provenance=dict(
                    source='klv',
                    measured_angles=i != 7,
                    optics_state='raw',
                    group='fit' if i == 1 else 'test',
                    klv_offset_ms=101 if i == 4 else 0,
                ),
            )
        )
    (sparse / 'images.txt').write_text('\n'.join(image_rows) + '\n')
    (sparse / 'points3D.txt').write_text('\n'.join(point_rows) + '\n')
    (root / 'frames.json').write_text(
        json.dumps(
            dict(
                width=w,
                height=h,
                camera_model='fixture',
                lens='wide',
                fitted_zoom=1,
                digital_zoom=1,
                nominal_hfov_deg=nominal,
                flight_id='one',
                frames=frames,
            )
        )
    )
    return cam, nominal


class Estimate(unittest.TestCase):
    @unittest.skipUnless(find_spec('pycolmap'), 'requires pycolmap')
    def test_cli(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / 'work'
            cam, nominal = write_model(root)
            out = Path(temp) / 'out.json'
            cmd = [
                '--fit',
                str(root),
                '--fit-group',
                'fit',
                '--test',
                str(root),
                '--test-group',
                'test',
                '--out',
                str(out),
            ]
            tt.main(cmd)
            doc = json.loads(out.read_text())
            self.assertEqual(
                doc['id'],
                zlib.crc32(json.dumps(doc['lenses'], sort_keys=True, separators=(',', ':')).encode()),
            )
            lens = doc['lenses']['wide']
            np.testing.assert_allclose(
                [lens['trim_deg'][k] for k in tt.AXES], GOLD['trim_frd_deg'], atol=1e-9
            )
            self.assertEqual(lens['id'], tt.lens_id('wide', lens['trim_deg'], lens['focal_scale']))
            u = cam.cam_from_img([640.0, 240.0])[0]
            self.assertAlmostEqual(lens['focal_scale'], np.tan(np.radians(nominal / 2)) / u)
            evidence = lens['evidence']
            self.assertEqual(evidence['fit']['frames'], 1)
            self.assertEqual(evidence['holdout']['frames'], 2)
            self.assertLess(evidence['holdout']['rotation_rms_deg']['after'], 1e-8)
            self.assertEqual(len(evidence['rejected_by_input']['work']), 4)
            self.assertEqual(lens['status'], 'caution')
            with redirect_stdout(io.StringIO()) as stream:
                tt.main(['--report', str(root), '--fit-group', 'fit',
                         '--extra-test', str(root), '--extra-group', 'test'])
            extra = json.loads(stream.getvalue())['lenses']['wide']['evidence']
            self.assertFalse(extra['focal_holdout_independent'])
            self.assertEqual(extra['additional_holdout']['frames'], 2)
            old = out.read_bytes()
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as refusal:
                tt.main(cmd + ['--strict'])
            self.assertEqual(refusal.exception.code, 1)
            self.assertEqual(out.read_bytes(), old)
            with redirect_stdout(io.StringIO()) as stream:
                tt.main(['--report', str(root)])
            self.assertEqual(json.loads(stream.getvalue())['lenses']['wide']['evidence']['fit']['frames'], 3)
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                tt.main(['--fit', str(root), '--test', str(root), '--out', str(out)])
            metadata = root / 'frames.json'
            doc = json.loads(metadata.read_text())
            # A camera that already had a trim loaded: its poses carry that trim, and the fit
            # still gives the total, not what is left over.
            raw = metadata.read_text()
            loaded = [120, -80, 250]
            had = Rotation.from_rotvec(sc.trim_in_camera_basis(np.radians(np.array(loaded) / 100.0)))
            for frame in doc['frames']:
                frame['rotation'] = (np.array(frame['rotation']) @ had.as_matrix()).tolist()
                frame['provenance'].update(optics_state='applied', applied_trim_cd=loaded, applied_cal_id=7)
            metadata.write_text(json.dumps(doc))
            total = Path(temp) / 'total.json'
            tt.main(cmd[:-1] + [str(total)])
            again = json.loads(total.read_text())['lenses']['wide']
            np.testing.assert_allclose(
                [again['trim_deg'][k] for k in tt.AXES], GOLD['trim_frd_deg'], atol=1e-9
            )
            self.assertEqual(again['evidence']['includes_applied'], [dict(trim_cd=loaded, cal_id=7)])
            self.assertFalse(again['evidence']['legacy_raw_asserted'])
            metadata.write_text(raw)
            doc = json.loads(raw)
            self.assertEqual(lens['evidence']['includes_applied'], [])
            doc['frames'][0]['provenance']['optics_state'] = 'applied'
            metadata.write_text(json.dumps(doc))
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                tt.main(cmd + ['--assume-raw'])
            doc['pose_source'] = 'transferred'
            metadata.write_text(json.dumps(doc))
            with redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit):
                tt.main(cmd)
            self.assertIn('transferred', err.getvalue())
            self.assertEqual(out.read_bytes(), old)


if __name__ == '__main__':
    unittest.main()
