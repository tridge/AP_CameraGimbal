import { finite } from './time.js';

/** Camera calibration files (apcg.calibration.v1): a per-lens attitude trim and
 * focal scale. The trim is a rotation vector [roll, tilt, pan] in the camera's
 * forward/right/down axes with R_true = R_reported * exp(trim), where R_reported
 * maps those axes to north/east/down from level roll and pitch and earth yaw.
 */
const RAD = Math.PI / 180;
const LENSES = ['wide', 'zoom', 'thermal'];

function rotation(roll, pitch, yaw) {
  const cr = Math.cos(roll),
    sr = Math.sin(roll),
    cp = Math.cos(pitch),
    sp = Math.sin(pitch),
    cy = Math.cos(yaw),
    sy = Math.sin(yaw);
  return [
    [cy * cp, cy * sp * sr - sy * cr, cy * sp * cr + sy * sr],
    [sy * cp, sy * sp * sr + cy * cr, sy * sp * cr - cy * sr],
    [-sp, cp * sr, cp * cr],
  ];
}
function rotationVector([x, y, z]) {
  const angle = Math.hypot(x, y, z);
  if (angle < 1e-12)
    return [
      [1, 0, 0],
      [0, 1, 0],
      [0, 0, 1],
    ];
  const a = Math.sin(angle) / angle,
    b = (1 - Math.cos(angle)) / (angle * angle),
    c = Math.cos(angle);
  return [
    [c + b * x * x, b * x * y - a * z, b * x * z + a * y],
    [b * x * y + a * z, c + b * y * y, b * y * z - a * x],
    [b * x * z - a * y, b * y * z + a * x, c + b * z * z],
  ];
}
const multiply = (a, b) =>
  a.map((row) => [0, 1, 2].map((j) => row[0] * b[0][j] + row[1] * b[1][j] + row[2] * b[2][j]));

/** Level roll, pitch and earth yaw (radians) after a trim (radians, [roll, tilt, pan]). */
export function trimmedAngles(roll, pitch, yaw, trim) {
  const r = multiply(rotation(roll, pitch, yaw), rotationVector(trim)),
    horizontal = Math.hypot(r[0][0], r[1][0]);
  return {
    roll: horizontal > 1e-8 ? Math.atan2(r[2][1], r[2][2]) : 0,
    pitch: Math.atan2(-r[2][0], horizontal),
    yaw: horizontal > 1e-8 ? Math.atan2(r[1][0], r[0][0]) : Math.atan2(-r[0][1], r[1][1]),
  };
}

function lensId(tuple) {
  let crc = -1;
  for (const byte of new TextEncoder().encode(JSON.stringify(tuple))) {
    crc ^= byte;
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ (crc & 1 ? 0xedb88320 : 0);
  }
  return ~crc & 0x7fffffff || 1;
}

/** Validate a calibration file's JSON. Throws with a message for the user. */
export function parseCalibration(value) {
  if (value?.schema !== 'apcg.calibration.v1' || typeof value.lenses !== 'object' || !value.lenses)
    throw new Error('Not a camera calibration file (apcg.calibration.v1).');
  const lenses = {};
  for (const name of LENSES) {
    const lens = value.lenses[name];
    if (!lens) continue;
    const t = lens.trim_deg,
      trim = [t?.roll, t?.tilt, t?.pan],
      focal = lens.focal_scale;
    if (
      !trim.every((v) => finite(v) && Math.abs(v) <= 10) ||
      !finite(focal) ||
      focal < 0.9 ||
      focal > 1.1
    )
      throw new Error(`Calibration for the ${name} lens is out of range.`);
    const quantize = (v) => Math.sign(v) * Math.round(Math.abs(v));
    const trimCd = trim.map((v) => quantize(v * 100));
    const focalE4 = quantize(focal * 10000);
    if (lens.id !== lensId([name, ...trimCd, focalE4]))
      throw new Error(`Calibration checksum for the ${name} lens does not match.`);
    lenses[name] = {
      id: lens.id,
      trim: trimCd.map((v) => (v / 100) * RAD),
      trimDeg: trimCd.map((v) => v / 100),
      focalScale: focalE4 / 10000,
      status: lens.status === 'ok' ? 'ok' : 'caution',
      reasons: Array.isArray(lens.reasons) ? lens.reasons.map(String) : [],
    };
  }
  if (!Object.keys(lenses).length) throw new Error('The calibration file has no lenses.');
  return {
    id: finite(value.id) ? value.id : null,
    model: typeof value.camera_model === 'string' ? value.camera_model : null,
    note: typeof value.source?.note === 'string' ? value.source.note : null,
    lenses,
  };
}

/** Keep the lens settings needed to reopen this review. */
export function reviewCalibration(calibration) {
  if (!calibration) return null;
  const lenses = {};
  for (const [name, lens] of Object.entries(calibration.lenses)) {
    const [roll, tilt, pan] = lens.trimDeg;
    lenses[name] = {
      id: lens.id,
      trim_deg: { roll, tilt, pan },
      focal_scale: lens.focalScale,
      status: lens.status,
      reasons: lens.reasons,
    };
  }
  return { schema: 'apcg.calibration.v1', lenses };
}

/** Untagged footage can still identify its sensor by raw metadata or the camera's filename. */
export function thermalSource(frame, filename) {
  if (frame?.thermalMetadata) return true;
  const suffix = /_([AI])(?:_next)?(?:_part\d{4,})?\.(?:mp4|ts)$/i.exec(filename);
  if (suffix) return suffix[1].toUpperCase() === 'I';
  if (/^(?:Z1|RPI)_\d+_\d{9}(?:_part\d{4,})?\.(?:mp4|ts)$/i.test(filename)) return false;
  return null;
}

/** The file's lens for a frame: the lens the camera named, else thermal for a
 * thermal frame, else the file's only RGB lens. */
export function calibrationLens(calibration, record, thermal) {
  if (!calibration) return null;
  const named = record?.optics?.lens;
  if (calibration.lenses[named]) return named;
  // a lens the file lacks, or no single lens (side by side)
  if (named === 'none' || LENSES.includes(named)) return null;
  if (thermal) return calibration.lenses.thermal ? 'thermal' : null;
  if (thermal !== false) return null;
  const rgb = ['zoom', 'wide'].filter((name) => calibration.lenses[name]);
  return rgb.length === 1 ? rgb[0] : null;
}

/** A telemetry record with the calibration applied to its gimbal attitude and
 * field of view. A frame the camera already calibrated is returned unchanged,
 * and so is a field of view the user has overridden. */
export function applyCalibration(record, calibration, thermal, { fovOverridden = false } = {}) {
  const name = calibrationLens(calibration, record, thermal);
  if (!record || !name || record.optics?.state === 'applied') return record;
  const lens = calibration.lenses[name],
    g = record.gimbal_attitude,
    a = record.vehicle_attitude,
    result = { ...record, calibration_applied: name };
  if (g && [g.roll_rad, g.pitch_rad, g.yaw_rad].every(finite)) {
    // vehicle yaw cancels for a relative trim, so a missing vehicle attitude does not stop it
    const heading = finite(a?.yaw_rad) ? a.yaw_rad : 0,
      t = trimmedAngles(g.roll_rad, g.pitch_rad, heading + g.yaw_rad, lens.trim);
    result.gimbal_attitude = {
      ...g,
      roll_rad: t.roll,
      pitch_rad: t.pitch,
      yaw_rad: Math.atan2(Math.sin(t.yaw - heading), Math.cos(t.yaw - heading)),
    };
  }
  if (!fovOverridden && finite(record.hfov_deg) && record.hfov_deg > 0 && record.hfov_deg < 179) {
    result.hfov_deg =
      (2 * Math.atan(Math.tan((record.hfov_deg * RAD) / 2) / lens.focalScale)) / RAD;
    if (lens.focalScale !== 1)
      result.hfov_source = `${record.hfov_source ?? 'recorded'}, calibrated`;
  }
  return result;
}
