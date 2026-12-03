#!/usr/bin/env python3
"""Calibration geometry, observation eligibility, split isolation and file contract."""

from contextlib import redirect_stderr, redirect_stdout
from importlib.util import find_spec
import io
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock
import zlib

import numpy as np
from scipy.spatial.transform import Rotation

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools' / 'GaussianSplat'))
import apply_trim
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


class ApplyTrim(unittest.TestCase):
    def doc(self):
        K = [[1500.0, 0, 320], [0, 1500.0, 256], [0, 0, 1]]
        return dict(hfov_deg=24.2, K=K, frames=[
            dict(name='a', rotation=np.eye(3).tolist(), provenance=dict(optics_state='raw'))])

    def cal(self, trim=None, scale=1.02):
        if trim is None:
            trim = dict(roll=1.004, tilt=-2.0, pan=4.0)
        lens = dict(id=tt.lens_id('thermal', trim, scale), trim_deg=trim, focal_scale=scale, nominal_hfov_deg=24.2)
        return dict(schema='apcg.calibration.v1', semantics='total', camera_model='MT11',
                    lenses=dict(thermal=lens))

    def test_apply(self):
        doc = dict(self.doc(), nominal_hfov_deg=None)
        self.assertIn('focal scale', apply_trim.apply(doc, self.cal(), 'thermal'))
        frame = doc['frames'][0]
        want = Rotation.from_rotvec(sc.trim_in_camera_basis([1.0, -2.0, 4.0]), degrees=True).as_matrix()
        np.testing.assert_allclose(frame['rotation'], want, atol=1e-12)
        self.assertEqual(frame['provenance']['applied_trim_cd'], [100, -200, 400])
        self.assertEqual(frame['provenance']['applied_cal_id'], self.cal()['lenses']['thermal']['id'])
        self.assertEqual(frame['provenance']['optics_state'], 'applied')
        self.assertAlmostEqual(doc['K'][0][0], 1530.0)
        self.assertEqual(doc['nominal_hfov_deg'], 24.2)
        self.assertLess(doc['hfov_deg'], 24.2)
        # a second pass, or frames from a calibrated camera, are left alone
        before = json.dumps(doc)
        self.assertIsNone(apply_trim.apply(doc, self.cal(), 'thermal'))
        self.assertEqual(json.dumps(doc), before)

    def test_recover_after_apply(self):
        doc = self.doc()
        frame = doc['frames'][0]
        frame.update(index=0, utc_us=1000)
        apply_trim.apply(doc, self.cal(), 'thermal')
        meta = dict(telemetry=dict(utc_us=1000, vehicle_attitude=dict(age_ms=0)), optics=dict(state='raw'))
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(tt, 'read_mkv_metadata', return_value=[(0, None, meta)]), \
                mock.patch.object(tt, 'camera_rotation', return_value=np.eye(3)):
            work = Path(tmp)
            path = work / 'frames.json'
            path.write_text(json.dumps(doc))
            supplement = {}
            tt.recover_recording(Path('orbit.mkv'), [work], supplement)
            self.assertEqual(supplement[work.name]['frames']['a']['optics_state'], 'applied')
            frame['rotation'] = np.eye(3).tolist()
            path.write_text(json.dumps(doc))
            with self.assertRaisesRegex(ValueError, 'disagrees with prior orientation'):
                tt.recover_recording(Path('orbit.mkv'), [work], {})

    def test_calibration_from_another_zoom(self):
        doc, cal = self.doc(), self.cal()
        cal['lenses']['thermal']['nominal_hfov_deg'] = 12.0
        apply_trim.apply(doc, cal, 'thermal')
        expected = 2 * math.atan(math.tan(math.radians(24.2) / 2) / 1.02)
        self.assertAlmostEqual(doc['hfov_deg'], math.degrees(expected))

    def test_camera_quantisation(self):
        # half away from zero, in centidegrees and 1e-4
        cal = self.cal(dict(roll=0.125, tilt=-0.125, pan=0), 1.00005)
        doc = self.doc()
        doc['frames'].append(dict(name='b', rotation=None, provenance=dict(optics_state='raw')))
        apply_trim.apply(doc, cal, 'thermal')
        self.assertEqual(doc['frames'][0]['provenance']['applied_trim_cd'], [13, -13, 0])
        self.assertAlmostEqual(doc['K'][0][0], 1500.0 * 1.0001)
        self.assertIsNone(doc['frames'][1]['rotation'])

    def test_missing_calibration_id(self):
        for fields in ({}, {'id': None}):
            cal = self.cal()
            lens = cal['lenses']['thermal']
            del lens['id']
            lens.update(fields)
            doc = self.doc()
            with self.subTest(fields=fields), self.assertRaisesRegex(ValueError, 'id does not match'):
                apply_trim.apply(doc, cal, 'thermal')
            self.assertEqual(doc, self.doc())

    def test_empty_frames(self):
        with self.assertRaisesRegex(ValueError, 'no frames'):
            apply_trim.apply(dict(self.doc(), frames=[]), self.cal(), 'thermal')

    def test_only_raw_frames(self):
        for state in ('unknown', 'applied'):
            doc = self.doc()
            doc['frames'].append(dict(name='b', rotation=np.eye(3).tolist(), provenance=dict(optics_state=state)))
            with self.assertRaises(ValueError):
                apply_trim.apply(doc, self.cal(), 'thermal')
        doc = self.doc()
        del doc['frames'][0]['provenance']
        with self.assertRaises(ValueError):
            apply_trim.apply(doc, self.cal(), 'thermal')

    def test_identity_and_fitted_poses(self):
        cal = self.cal(dict(roll=0, tilt=0, pan=0), 1.0)
        doc = self.doc()
        self.assertIn('identity', apply_trim.apply(doc, cal, 'thermal'))
        self.assertEqual(doc['frames'][0]['provenance'], dict(optics_state='raw'))
        with self.assertRaises(ValueError):
            apply_trim.apply(dict(self.doc(), pose_source='transferred'), self.cal(), 'thermal')
        cal = self.cal()
        cal['lenses']['thermal']['trim_deg']['roll'] = 2.0  # edited after the fit
        with self.assertRaises(ValueError):
            apply_trim.apply(self.doc(), cal, 'thermal')

    def test_malformed_calibration(self):
        for change in (dict(focal_scale=1.10004), dict(focal_scale=0.89999), dict(trim_deg=dict(roll=10.004, tilt=0, pan=0)),
                       dict(image=dict(width=320)),
                       dict(focal_scale=None), dict(focal_scale=float('inf')), dict(trim_deg=dict(roll=1)),
                       dict(trim_deg=dict(roll='x', tilt=0, pan=0))):
            cal = self.cal()
            cal['lenses']['thermal'].update(change)
            with self.assertRaises(ValueError):
                apply_trim.apply(self.doc(), cal, 'thermal')

    def test_replaced_pose_drops_camera_trim(self):
        optics = dict(state='applied', trim_cd=[100, 0, 0], cal_id=3)
        kept = sc.thermal_provenance(dict(optics=optics))
        self.assertEqual((kept['optics_state'], kept['applied_trim_cd']), ('applied', [100, 0, 0]))
        rebuilt = sc.thermal_provenance(dict(optics=optics, gimbal_pose_source=dict(source='siat')))
        self.assertEqual(rebuilt['optics_state'], 'unknown')
        self.assertNotIn('applied_trim_cd', rebuilt)
        self.assertNotIn('applied_cal_id', rebuilt)

    def test_refused(self):
        with self.assertRaises(ValueError):
            apply_trim.apply(self.doc(), self.cal(), 'zoom')
        with self.assertRaises(ValueError):
            apply_trim.apply(dict(self.doc(), camera_model='ZT30'), self.cal(), 'thermal')
        with self.assertRaises(ValueError):
            apply_trim.apply(self.doc(), dict(self.cal(), semantics='residual'), 'thermal')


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
