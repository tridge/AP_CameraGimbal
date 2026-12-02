import test from 'node:test';
import assert from 'node:assert/strict';
import {
  sensorPoint,
  thermalMarker,
  rawThermalSample,
  pairedRecord,
} from '../src/domain/thermal-marker.js';

const near = (a, b, tolerance = 1e-6) => assert.ok(Math.abs(a - b) < tolerance, `${a} vs ${b}`);
const sample = (extra = {}) => ({
  minimum_c: 12.04,
  maximum_c: 187.31,
  maximum_px: [493, 105],
  size: [640, 512],
  rotated_180: false,
  hfov_deg: 24.2,
  age_ms: 0,
  exact: true,
  temperature_calibration: 'assumed_sensor_kelvin_64',
  ...extra,
});
const frame = (lens, hfov_deg, thermal = sample()) => ({ lens, hfov_deg, thermal });

test('sensor pixels map to pixel centres, rotate with the mount and reject bad input', () => {
  assert.deepEqual(sensorPoint([0, 0], [640, 512], false), { x: 0.5 / 640, y: 0.5 / 512 });
  assert.deepEqual(sensorPoint([639, 511], [640, 512], false), { x: 639.5 / 640, y: 511.5 / 512 });
  // Rotation mirrors both axes about the image centre: opposite corners swap.
  assert.deepEqual(
    sensorPoint([0, 0], [640, 512], true),
    sensorPoint([639, 511], [640, 512], false),
  );
  for (const px of [null, [1], [1.5, 2], [640, 0], [0, 512], [-1, 0], ['1', 2]])
    assert.equal(sensorPoint(px, [640, 512], false), null);
  assert.equal(sensorPoint([0, 0], [0, 512], false), null);
  assert.equal(sensorPoint([0, 0], null, false), null);
});

test('a thermal frame takes the point directly, whatever its encoded size', () => {
  const native = thermalMarker(frame('thermal', 24.2), 640, 512);
  near(native.x, 493.5);
  near(native.y, 105.5);
  assert.equal(native.inside, true);
  assert.equal(native.edge, undefined);
  // MT11 stretches the 5:4 sensor to a 16:9 picture.
  const stretched = thermalMarker(frame('thermal', 24.2), 1280, 720);
  near(stretched.x, (493.5 / 640) * 1280);
  near(stretched.y, (105.5 / 512) * 720);
  const rotated = thermalMarker(frame('thermal', 24.2, sample({ rotated_180: true })), 1280, 720);
  near(rotated.x, 1280 - stretched.x);
  near(rotated.y, 720 - stretched.y);
});

test('an RGB frame places the point through the two fields of view', () => {
  // Independent pinhole calculation: angles of the point from the thermal axis.
  const rgb = 60,
    width = 1920,
    height = 1080,
    half = (deg) => Math.tan((deg * Math.PI) / 360),
    tanX = (493.5 / 640 - 0.5) * 2 * half(24.2),
    tanY = (105.5 / 512 - 0.5) * 2 * half(24.2) * (512 / 640),
    expectX = (0.5 + tanX / (2 * half(rgb))) * width,
    expectY = (0.5 + tanY / (2 * half(rgb) * (height / width))) * height;
  for (const lens of ['wide', 'zoom']) {
    const marker = thermalMarker(frame(lens, rgb), width, height);
    near(marker.x, expectX, 1e-9);
    near(marker.y, expectY, 1e-9);
    assert.equal(marker.inside, true);
  }
  // Equal fields of view: columns coincide, rows differ only by the two aspect ratios.
  const equal = thermalMarker(frame('zoom', 24.2), 1280, 720);
  near(equal.x, (493.5 / 640) * 1280);
  near(equal.y, (0.5 + ((105.5 / 512 - 0.5) * (1280 / 720)) / (640 / 512)) * 720);
});

test('a point outside the RGB view gets an edge indicator towards it', () => {
  const marker = thermalMarker(frame('zoom', 4), 1920, 1080);
  assert.equal(marker.inside, false);
  assert.ok(marker.x > 1920 && marker.y < 0);
  assert.ok(marker.edge.x >= 0 && marker.edge.x <= 1920);
  assert.ok(marker.edge.y >= 0 && marker.edge.y <= 1080);
  assert.ok(marker.edge.x === 1920 || marker.edge.y === 0);
  // The indicator lies on the line from the frame centre to the point.
  near(Math.atan2(marker.y - 540, marker.x - 960), marker.edge.angle);
  near(Math.atan2(marker.edge.y - 540, marker.edge.x - 960), marker.edge.angle);
  const below = thermalMarker(frame('zoom', 4, sample({ maximum_px: [320, 511] })), 1920, 1080);
  near(below.edge.y, 1080);
  near(below.edge.x, 960, 2);
});

test('no position without a known RGB field of view, or on composite frames', () => {
  for (const hfov of [null, undefined, 0, NaN, 180])
    assert.equal(thermalMarker(frame('zoom', hfov), 1920, 1080).reason, 'field of view unknown');
  assert.equal(
    thermalMarker(frame('wide', 60, sample({ hfov_deg: null })), 1920, 1080).reason,
    'field of view unknown',
  );
  const composite = thermalMarker(frame('none', 60), 1920, 1080);
  assert.equal(composite.reason, 'side-by-side view');
  assert.equal(composite.x, undefined);
  assert.equal(composite.temperatureC, 187.31);
});

test('records without a complete sample give nothing', () => {
  assert.equal(thermalMarker(null, 640, 512), null);
  assert.equal(thermalMarker({ lens: 'thermal' }, 640, 512), null);
  assert.equal(
    thermalMarker(frame('thermal', 24.2, sample({ maximum_px: [640, 0] })), 640, 512),
    null,
  );
  assert.equal(thermalMarker(frame('thermal', 24.2), 0, 512), null);
});

test('a raw thermal frame is measured from its pixels: first extreme in scan order', () => {
  const data = new Uint16Array(8 * 4).fill(19000);
  data[2 * 8 + 5] = 30000;
  data[3 * 8 + 6] = 30000;
  data[1 * 8 + 1] = 100;
  const celsius = (count) => count / 64 - 273.15,
    made = rawThermalSample(data, 8, 4, celsius, 'sensor_kelvin_64');
  assert.deepEqual(made.maximum_px, [5, 2]);
  assert.deepEqual(made.size, [8, 4]);
  near(made.maximum_c, 30000 / 64 - 273.15);
  assert.deepEqual([made.minimum_count, made.maximum_count], [100, 30000]);
  const marker = thermalMarker({ lens: 'thermal', thermal: made }, 8, 4);
  assert.equal(marker.inside, true);
  assert.equal(marker.held, false);
  assert.equal(marker.estimated, false);
  const legacy = rawThermalSample(data, 8, 4, celsius);
  assert.equal(thermalMarker({ lens: 'thermal', thermal: legacy }, 8, 4).estimated, false);
  const assumed = rawThermalSample(data, 8, 4, celsius, 'assumed_sensor_kelvin_64');
  assert.equal(thermalMarker({ lens: 'thermal', thermal: assumed }, 8, 4).estimated, true);
  near(marker.x, 5.5);
  near(marker.y, 2.5);
  // no calibration: a position without a temperature
  const bare = thermalMarker(
    { lens: 'thermal', thermal: rawThermalSample(data, 8, 4, () => null) },
    8,
    4,
  );
  assert.equal(bare.temperatureC, null);
  assert.equal(bare.estimated, true);
  assert.equal(rawThermalSample(data, 8, 5, celsius), null);
});

test('a video frame is marked from the raw thermal frame that goes with it', () => {
  const raw = rawThermalSample(new Uint16Array(640 * 512).fill(1), 640, 512, () => 20),
    thermal = (pts, extra = {}) => ({
      pts,
      thermalMetadata: { rotation_deg: 0 },
      ...extra,
    }),
    made = pairedRecord({ optics: { lens: 'wide' } }, { pts: 10 }, thermal(9.75), raw, 60, 24.2, 1);
  assert.equal(made.lens, 'wide');
  assert.equal(made.hfov_deg, 60);
  assert.equal(made.thermal.hfov_deg, 24.2);
  assert.equal(made.thermal.exact, true);
  assert.equal(made.thermal.age_ms, 250);
  assert.equal(made.thermal.rotated_180, false);
  assert.equal(thermalMarker(made, 1280, 720).inside, true);
  // older than the limit is held, not this frame's; the age is not rounded first
  const older = pairedRecord(null, { pts: 10 }, thermal(8.9), raw, 60, 24.2, 1),
    held = thermalMarker(older, 1280, 720);
  assert.equal(held.held, true);
  assert.equal(held.ageMs, 1100);
  assert.equal(
    pairedRecord(null, { pts: 10 }, thermal(8.9996), raw, 60, 24.2, 1).thermal.exact,
    false,
  );
  // The inset can be turned independently of its recorded rotation.
  const turned = pairedRecord(null, { pts: 10 }, thermal(10), raw, 60, 24.2, 1, 180);
  const upright = thermalMarker(made, 1280, 720),
    flipped = thermalMarker(turned, 1280, 720);
  near(flipped.x, 1280 - upright.x);
  near(flipped.y, 720 - upright.y);
  // a later frame (after a seek back) or one of another run does not go with it
  assert.equal(pairedRecord(null, { pts: 10 }, thermal(10.1), raw, 60, 24.2, 1), null);
  assert.equal(
    pairedRecord(null, { pts: 10, epoch: 2 }, thermal(9, { epoch: 1 }), raw, 60, 24.2, 1),
    null,
  );
  assert.notEqual(
    pairedRecord(null, { pts: 10, epoch: 2 }, thermal(9, { epoch: 2 }), raw, 60, 24.2, 1),
    null,
  );
  assert.equal(pairedRecord(null, { pts: 10 }, null, raw, 60, 24.2, 1), null);
  assert.equal(pairedRecord(null, { pts: 10 }, thermal(9), null, 60, 24.2, 1), null);
  // without a field of view the point is known but not placed
  assert.equal(
    thermalMarker(pairedRecord(null, { pts: 10 }, thermal(9), raw, undefined, 24.2, 1), 1280, 720)
      .reason,
    'field of view unknown',
  );
});

test('the paired geometry follows the recorded lens', () => {
  const raw = rawThermalSample(new Uint16Array(64).fill(1), 8, 8, () => 20),
    frame = { pts: 1 };
  // thermal on the main stream takes the point directly; side by side is not marked
  const direct = thermalMarker(
    pairedRecord({ optics: { lens: 'thermal' } }, { pts: 1 }, frame, raw, 24, 24.2, 1),
    1280,
    720,
  );
  near(direct.x, 80);
  near(direct.y, 45);
  assert.equal(
    thermalMarker(
      pairedRecord({ optics: { lens: 'none' } }, { pts: 1 }, frame, raw, 60, 24.2, 1),
      1280,
      720,
    ).reason,
    'side-by-side view',
  );
});
