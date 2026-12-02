/** Where a raw thermal frame's hottest pixel falls on that frame. Pure geometry. */
import { finite } from './time.js';

const pair = (value) =>
  Array.isArray(value) && value.length === 2 && value.every(Number.isInteger) ? value : null;
const fov = (value) => (finite(value) && value > 0 && value < 179 ? value : null);

/**
 * The record for a video frame marked from a raw thermal frame of the same recording, or null
 * when that frame does not go with it: it is later, or of another run of the stream.
 * sample is the thermal frame's rawThermalSample; hfov and thermalHfov are the two fields of view.
 */
export function pairedRecord(
  record,
  video,
  thermal,
  sample,
  hfov,
  thermalHfov,
  staleSeconds,
  rotation,
) {
  if (!video || !thermal || !sample) return null;
  if ((thermal.epoch ?? 0) !== (video.epoch ?? 0) || thermal.pts > video.pts) return null;
  const age = (video.pts - thermal.pts) * 1000;
  return {
    lens: record?.optics?.lens ?? 'wide',
    hfov_deg: hfov,
    thermal: {
      ...sample,
      hfov_deg: thermalHfov,
      rotated_180: rotation === 180,
      exact: age <= staleSeconds * 1000,
      age_ms: Math.round(age),
    },
  };
}

/** Pixel centre of a native sensor pixel in the displayed thermal image, 0..1 on each axis. */
export function sensorPoint(px, size, rotated) {
  const p = pair(px),
    s = pair(size);
  if (!p || !s || s[0] < 1 || s[1] < 1 || p[0] < 0 || p[1] < 0 || p[0] >= s[0] || p[1] >= s[1])
    return null;
  const x = (p[0] + 0.5) / s[0],
    y = (p[1] + 0.5) / s[1];
  return rotated ? { x: 1 - x, y: 1 - y } : { x, y };
}

/**
 * The sample of a raw thermal frame, measured from its own pixels as the camera measures one.
 * celsius(count) gives a temperature or null.
 */
export function rawThermalSample(data, width, height, celsius, calibration) {
  if (!(width > 0) || !(height > 0) || data.length < width * height) return null;
  let low = 0,
    high = 0;
  for (let i = 1; i < width * height; i++) {
    if (data[i] < data[low]) low = i;
    if (data[i] > data[high]) high = i;
  }
  return {
    minimum_count: data[low],
    maximum_count: data[high],
    minimum_c: celsius(data[low]),
    maximum_c: celsius(data[high]),
    maximum_px: [high % width, Math.floor(high / width)],
    size: [width, height],
    exact: true,
    temperature_calibration: calibration ?? null,
  };
}

/**
 * The hottest point of the record's thermal sample on a width x height frame.
 * Returns null without a usable sample, { reason } when it cannot be placed on this frame, and
 * otherwise the frame position, whether it is inside, and the nearest edge point when it is not.
 */
export function thermalMarker(record, width, height) {
  const sample = record?.thermal,
    size = pair(sample?.size),
    point = sensorPoint(sample?.maximum_px, size, sample?.rotated_180 === true);
  if (!point || !(width > 0) || !(height > 0)) return null;
  const result = {
    temperatureC: finite(sample.maximum_c) ? sample.maximum_c : null,
    held: sample.exact !== true,
    ageMs: sample.age_ms,
    estimated:
      sample.temperature_calibration == null
        ? !finite(sample.maximum_c)
        : sample.temperature_calibration !== 'sensor_kelvin_64',
  };
  let u, v;
  if (record.lens === 'thermal') {
    u = point.x;
    v = point.y;
  } else {
    if (record.lens === 'none') return { ...result, reason: 'side-by-side view' };
    const rgb = fov(record.hfov_deg),
      thermal = fov(sample.hfov_deg);
    if (!rgb || !thermal) return { ...result, reason: 'field of view unknown' };
    // Both lenses as pinholes on one axis: offsets scale with the tangent ratio.
    const ratio = Math.tan((thermal * Math.PI) / 360) / Math.tan((rgb * Math.PI) / 360);
    u = 0.5 + (point.x - 0.5) * ratio;
    v = 0.5 + ((point.y - 0.5) * ratio * (width / height)) / (size[0] / size[1]);
  }
  const inside = u >= 0 && u <= 1 && v >= 0 && v <= 1;
  result.x = u * width;
  result.y = v * height;
  result.inside = inside;
  if (!inside) {
    const du = u - 0.5,
      dv = v - 0.5,
      scale = 0.5 / Math.max(Math.abs(du), Math.abs(dv));
    result.edge = {
      x: (0.5 + du * scale) * width,
      y: (0.5 + dv * scale) * height,
      angle: Math.atan2(dv * height, du * width),
    };
  }
  return result;
}
