import test from 'node:test';
import assert from 'node:assert/strict';
import { distanceText, measureText } from '../src/domain/measure.js';

test('distances read in metres, then kilometres', () => {
  assert.equal(distanceText(6.04), '6.0 m');
  assert.equal(distanceText(60.26), '60.3 m');
  assert.equal(distanceText(612.4), '612 m');
  assert.equal(distanceText(999.7), '1.000 km');
  assert.equal(distanceText(99.97), '100 m');
  assert.equal(distanceText(1234.5), '1.234 km');
  assert.equal(distanceText(23456), '23.46 km');
  assert.equal(distanceText(NaN), '—');
});

test('the measuring readout follows the points placed', () => {
  assert.equal(measureText(null), 'click the map to start');
  assert.equal(measureText({ points: 0 }), 'click the map to start');
  assert.equal(measureText({ points: 1, totalM: 0, lastM: 0 }), 'click the next point');
  assert.equal(measureText({ points: 2, totalM: 152.3, lastM: 152.3, climbM: null }), '152 m');
  assert.equal(
    measureText({ points: 2, totalM: 152.3, lastM: 152.3, climbM: 12.4 }),
    '152 m · +12 m height',
  );
  assert.equal(
    measureText({ points: 3, totalM: 1520, lastM: 80.25, climbM: -31.6 }),
    '1.520 km · last leg 80.3 m · −32 m height',
  );
  assert.equal(measureText({ points: 2, totalM: 5, lastM: 5, climbM: -0.3 }), '5.0 m · 0 m height');
  assert.equal(measureText({ points: 2, totalM: 5, lastM: 5, climbM: 0.3 }), '5.0 m · 0 m height');
});
