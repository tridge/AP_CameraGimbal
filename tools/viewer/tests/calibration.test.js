import assert from 'node:assert/strict';
import fs from 'node:fs';
import test from 'node:test';
import {
  applyCalibration,
  calibrationLens,
  parseCalibration,
  reviewCalibration,
  trimmedAngles,
  thermalSource,
} from '../src/domain/calibration.js';
import { cameraRay } from '../src/domain/geometry.js';

const RAD = Math.PI / 180;
// the vector the camera's C++ and the Python estimator are tested against
const golden = JSON.parse(
  fs.readFileSync(new URL('../../../tests/fixtures/calibration_rotation.json', import.meta.url)),
);
const file = (lenses) => ({ schema: 'apcg.calibration.v1', id: 7, camera_model: 'ZT30', lenses });
const zoom = {
  id: 281874411,
  trim_deg: { roll: 3, tilt: -4, pan: 2 },
  focal_scale: 1.01,
  status: 'ok',
};

test('compound trim matches the shared golden rotation', () => {
  const [, , vehicleYaw] = golden.vehicle_rpy_deg,
    [roll, pitch, yaw] = golden.gimbal_level_rp_vehicle_yaw_deg,
    t = trimmedAngles(
      roll * RAD,
      pitch * RAD,
      (vehicleYaw + yaw) * RAD,
      golden.trim_frd_deg.map((v) => v * RAD),
    ),
    [wantRoll, wantPitch, wantYaw] = golden.corrected_level_rp_vehicle_yaw_deg;
  assert.ok(Math.abs(t.roll / RAD - wantRoll) < 1e-9);
  assert.ok(Math.abs(t.pitch / RAD - wantPitch) < 1e-9);
  const relative = Math.atan2(
    Math.sin(t.yaw - vehicleYaw * RAD),
    Math.cos(t.yaw - vehicleYaw * RAD),
  );
  assert.ok(Math.abs(relative / RAD - wantYaw) < 1e-9);
});

test('a calibration file is validated', () => {
  const parsed = parseCalibration(file({ zoom }));
  assert.throws(() => parseCalibration(file({ zoom: { ...zoom, focal_scale: 1 } })), /checksum/);
  assert.deepEqual(Object.keys(parsed.lenses), ['zoom']);
  assert.equal(parsed.lenses.zoom.focalScale, 1.01);
  const precise = {
    ...zoom,
    trim_deg: { roll: 3.004, tilt: -4.003, pan: 2 },
    focal_scale: 1.01004,
  };
  assert.deepEqual(parseCalibration(file({ zoom: precise })).lenses, parsed.lenses);
  assert.throws(() => parseCalibration({ schema: 'other' }), /calibration file/);
  assert.throws(() => parseCalibration(file({})), /no lenses/);
  assert.throws(
    () =>
      parseCalibration(file({ zoom: { ...zoom, trim_deg: { roll: 30.001, tilt: 0, pan: 0 } } })),
    /out of range/,
  );
  assert.throws(
    () => parseCalibration(file({ zoom: { ...zoom, focal_scale: 2 } })),
    /out of range/,
  );
});

test('saved lens settings reopen without the calibration evidence', () => {
  const parsed = parseCalibration(file({ zoom: { ...zoom, evidence: { frames: [1, 2] } } }));
  const saved = reviewCalibration(parsed);
  assert.equal(saved.lenses.zoom.evidence, undefined);
  assert.deepEqual(parseCalibration(saved).lenses, parsed.lenses);
});

test('the lens follows the frame', () => {
  const both = parseCalibration(
      file({ zoom, wide: { ...zoom, id: 500320482 }, thermal: { ...zoom, id: 177552357 } }),
    ),
    one = parseCalibration(file({ zoom }));
  assert.equal(calibrationLens(both, { optics: { lens: 'wide' } }, false), 'wide');
  assert.equal(calibrationLens(both, {}, true), 'thermal');
  assert.equal(calibrationLens(both, {}, false), null); // two RGB lenses and the frame names neither
  assert.equal(calibrationLens(one, {}, thermalSource({}, 'flight_A.mp4')), 'zoom');
  assert.equal(calibrationLens(one, {}, thermalSource({}, 'flight.ts')), null);
  assert.equal(calibrationLens(both, {}, thermalSource({}, 'flight_I_next.ts')), 'thermal');
  assert.equal(thermalSource({}, 'flight_I_part0002.ts'), true);
  assert.equal(thermalSource({}, 'flight_A_part0002.ts'), false);
  assert.equal(thermalSource({ thermalMetadata: {} }, 'flight.mkv'), true);
  assert.equal(calibrationLens(one, {}, true), null);
  assert.equal(calibrationLens(one, { optics: { lens: 'wide' } }, false), null);
});

test('calibration moves the projected ray and is not applied twice', () => {
  const calibration = parseCalibration(
      file({ zoom: { ...zoom, id: 747050753, trim_deg: { roll: 0, tilt: -2, pan: 0 } } }),
    ),
    record = {
      position: { lat_e7: -353000000, lon_e7: 1490000000, alt_amsl_m: 700, age_ms: 10 },
      vehicle_attitude: { yaw_rad: 0.4, age_ms: 10 },
      gimbal_attitude: { roll_rad: 0, pitch_rad: -45 * RAD, yaw_rad: 0.1, age_ms: 10 },
      hfov_deg: 58.1,
      hfov_source: 'video telemetry',
    },
    applied = applyCalibration(record, calibration, false);
  // negative tilt: the camera really looks lower than reported
  assert.ok(Math.abs(applied.gimbal_attitude.pitch_rad / RAD + 47) < 1e-9);
  assert.ok(Math.abs(applied.gimbal_attitude.yaw_rad - 0.1) < 1e-9);
  assert.ok(applied.hfov_deg < record.hfov_deg);
  assert.equal(applied.calibration_applied, 'zoom');
  const before = cameraRay(record, 640, 360, 1281, 721),
    after = cameraRay(applied, 640, 360, 1281, 721);
  assert.ok(after.down > before.down);
  assert.equal(record.gimbal_attitude.pitch_rad, -45 * RAD); // the input is not modified
  const camera = { ...record, optics: { lens: 'zoom', state: 'applied' } };
  assert.equal(applyCalibration(camera, calibration, false), camera);
  assert.equal(applyCalibration(record, null, false), record);
  const kept = applyCalibration(record, calibration, false, { fovOverridden: true });
  assert.equal(kept.hfov_deg, record.hfov_deg);
});
